#!/usr/bin/env bash
# Offline verification: compile, unit tests, dashboard sync, UI smoke, task e2e.
set -euo pipefail
cd "$(dirname "$0")/.."

CXX="${CXX:-g++}"
CXXFLAGS="-std=c++20 -O2 -Wall -Wextra -Werror -pthread"
BUILD="build"
CORE_SRC="src/json.cpp src/http.cpp src/llm_client.cpp src/agent.cpp src/web_server.cpp"
CORE_SRC="$CORE_SRC src/model_check.cpp src/api_auth.cpp src/task_store.cpp src/cli.cpp src/task_runner.cpp src/api_v1.cpp src/pi_invoker.cpp src/harness.cpp src/cron.cpp src/run_cmd.cpp src/git_work.cpp src/schedule_store.cpp src/model_select.cpp src/session_store.cpp"

mkdir -p "$BUILD"
export LAC_LLM_SLOT_DIR="$(pwd)/$BUILD/llm-slots"
unset LAC_LLM_API_KEY LAC_LLM_API_KEY_FILE

echo "==> [1/7] compile local-agent-core"
# shellcheck disable=SC2086
$CXX $CXXFLAGS -Iinclude -o "$BUILD/local-agent-core" $CORE_SRC src/main.cpp -lsqlite3

echo "==> [2/7] compile + run offline unit tests (mocked HttpTransport, no vLLM)"
# shellcheck disable=SC2086
$CXX $CXXFLAGS -Iinclude -o "$BUILD/test_core" tests/test_core.cpp $CORE_SRC -lsqlite3
"$BUILD/test_core"
# shellcheck disable=SC2086
$CXX $CXXFLAGS -Iinclude -o "$BUILD/test_api" tests/test_api.cpp $CORE_SRC -lsqlite3
"$BUILD/test_api"

echo "==> [3/7] index.html is in sync with the embedded dashboard"
tmp="$(mktemp)"
sed -n '/^const char kEmbeddedPage\[\] = R"WEBPAGE($/,/^)WEBPAGE";$/p' src/web_server.cpp \
  | sed '1d;$d' > "$tmp"
diff -u "$tmp" index.html
rm -f "$tmp"

echo "==> [4/7] live smoke test (local socket only; /api/state needs no vLLM)"
PORT="${WEBUI_SMOKE_PORT:-8091}"
export LAC_TOKEN_FILE="$BUILD/smoke-token"
rm -f "$LAC_TOKEN_FILE"
"$BUILD/local-agent-core" --web --bind 127.0.0.1 --port "$PORT" \
  --state-dir "$BUILD/state-smoke" > "$BUILD/smoke.log" 2>&1 &
srv=$!
trap 'kill "$srv" 2>/dev/null || true' EXIT

up=""
for _ in $(seq 1 50); do
  if curl -sf "http://127.0.0.1:$PORT/api/state" > /dev/null 2>&1; then
    up=1
    break
  fi
  sleep 0.1
done
if [ -z "$up" ]; then
  echo "server did not come up:"
  cat "$BUILD/smoke.log"
  exit 1
fi

curl -s "http://127.0.0.1:$PORT/api/state" \
  | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["agent"]=="Head of Staff" and "context" in d and "subagents" in d and "tasks" in d; print("  /api/state OK:", d["agent"])'
curl -s "http://127.0.0.1:$PORT/api/events" \
  | python3 -c 'import json,sys; d=json.load(sys.stdin); assert isinstance(d, list); print("  /api/events OK:", len(d), "events")'
curl -s "http://127.0.0.1:$PORT/" | grep -q "Head of Staff" \
  && echo "  / dashboard OK"

# v1 requires a bearer token; do not print it
tok=$(python3 -c 'from pathlib import Path; import sys; p=Path(sys.argv[1]); print(p.read_text().strip() if p.exists() else "")' "$LAC_TOKEN_FILE")
code=$(curl -s -o /tmp/lac-health-unauth.json -w "%{http_code}" "http://127.0.0.1:$PORT/api/v1/health")
test "$code" = "401"
echo "  /api/v1/health 401 without token OK"
if [ -n "$tok" ]; then
  curl -sf -H "Authorization: Bearer $tok" "http://127.0.0.1:$PORT/api/v1/health" \
    | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["api"]=="v1"; print("  /api/v1/health OK")'
fi

kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null || true
trap - EXIT

echo "==> [5/7] detached task e2e against a mock OpenAI server"
python3 tests/mock_openai_server.py > "$BUILD/mock.port" 2>"$BUILD/mock.log" &
mock=$!
trap 'kill "$mock" 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do
  if [ -s "$BUILD/mock.port" ]; then break; fi
  sleep 0.05
done
MOCK_PORT=$(tr -d "[:space:]" < "$BUILD/mock.port")
test -n "$MOCK_PORT"
export LLM="http://127.0.0.1:${MOCK_PORT}/v1"
E2E="$BUILD/e2e-state"
rm -rf "$E2E"
mkdir -p "$E2E"
PI_STUB="$(pwd)/$BUILD/e2e-pi"
cat > "$PI_STUB" <<'STUB'
#!/bin/sh
echo "ok"
exit 0
STUB
chmod 700 "$PI_STUB"
export LAC_PI_BIN="$PI_STUB"
export LAC_PI_TIMEOUT=5000
trap 'pkill -f "local-agent-core task run .*--state-dir ${E2E}" 2>/dev/null || true; kill "$mock" 2>/dev/null || true' EXIT

"$BUILD/local-agent-core" task submit --prompt-file /dev/stdin \
  --title e2e --state-dir "$E2E" --llm-url "$LLM" --timeout 5000 <<'PROMPT' > "$BUILD/e2e-submit.json"
say ok
PROMPT
python3 - <<PY
import json,sys,time,subprocess,os
from pathlib import Path
sub=json.loads(Path("build/e2e-submit.json").read_text())
assert "id" in sub, sub
tid=sub["id"]
print("  submit OK:", tid)
bin="build/local-agent-core"
state="build/e2e-state"
url=os.environ["LLM"]
item=None
for _ in range(80):
    raw=subprocess.check_output([bin,"task","status",tid,"--state-dir",state,"--llm-url",url], text=True)
    item=json.loads(raw)
    if item["state"] in ("done","failed","canceled"):
        break
    time.sleep(0.1)
assert item and item["state"]=="done", item
res=json.loads(subprocess.check_output([bin,"task","result",tid,"--state-dir",state,"--llm-url",url], text=True))
assert res.get("result")=="E2E_OK" or res.get("summary")=="E2E_OK", res
print("  status/result OK:", res["state"])
PY

pkill -f "local-agent-core task run .*--state-dir ${E2E}" 2>/dev/null || true
kill "$mock" 2>/dev/null || true
wait "$mock" 2>/dev/null || true
trap - EXIT

echo "==> [6/7] shell submit with a key-protected mock: key file locally, serve API when a serve is up"
KEY_VALUE="mock-key-$RANDOM$RANDOM"
MOCK_REQUIRE_KEY="$KEY_VALUE" python3 tests/mock_openai_server.py > "$BUILD/mock2.port" 2>"$BUILD/mock2.log" &
mock2=$!
E2K="$BUILD/e2e-key-state"
rm -rf "$E2K"
mkdir -p "$E2K"
trap 'kill "${serve2:-0}" 2>/dev/null || true; pkill -f "local-agent-core task run .*--state-dir ${E2K}" 2>/dev/null || true; kill "$mock2" 2>/dev/null || true' EXIT
for _ in $(seq 1 50); do
  if [ -s "$BUILD/mock2.port" ]; then break; fi
  sleep 0.05
done
MOCK2_PORT=$(tr -d "[:space:]" < "$BUILD/mock2.port")
test -n "$MOCK2_PORT"
LLM2="http://127.0.0.1:${MOCK2_PORT}/v1"
KEY_FILE="$(pwd)/$BUILD/e2e-llm-key"
(umask 077 && printf '%s\n' "$KEY_VALUE" > "$KEY_FILE")
wait_state() {
  python3 - "$1" "$2" "$3" <<'PY'
import json,subprocess,sys,time
tid,state,want=sys.argv[1],sys.argv[2],sys.argv[3]
item=None
for _ in range(100):
    item=json.loads(subprocess.check_output(["build/local-agent-core","task","status",tid,"--state-dir",state],text=True))
    if item["state"] in ("done","failed","canceled"):
        break
    time.sleep(0.1)
assert item and item["state"]==want, (want, item.get("state"), item.get("error"))
PY
}
tid=$(echo "say ok" | env -u LAC_LLM_API_KEY LAC_LLM_API_KEY_FILE=/nonexistent "$BUILD/local-agent-core" task submit \
  --prompt-file /dev/stdin --title nokey --state-dir "$E2K" --llm-url "$LLM2" --timeout 5000 | python3 -c 'import json,sys;print(json.load(sys.stdin)["id"])')
wait_state "$tid" "$E2K" failed
echo "  no key, no serve: failed as expected"
tid=$(echo "say ok" | env -u LAC_LLM_API_KEY LAC_LLM_API_KEY_FILE="$KEY_FILE" "$BUILD/local-agent-core" task submit \
  --prompt-file /dev/stdin --title keyfile --state-dir "$E2K" --llm-url "$LLM2" --timeout 5000 | python3 -c 'import json,sys;print(json.load(sys.stdin)["id"])')
wait_state "$tid" "$E2K" done
echo "  key file, no serve: done"
API2_PORT=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')
LAC_TOKEN_FILE="$(pwd)/$BUILD/e2e-key-token" LAC_LLM_API_KEY_FILE="$KEY_FILE" "$BUILD/local-agent-core" serve \
  --state-dir "$E2K" --port "$API2_PORT" --llm-url "$LLM2" --timeout 5000 > "$BUILD/serve2.log" 2>&1 &
serve2=$!
for _ in $(seq 1 50); do
  if [ -s "$E2K/serve.json" ]; then break; fi
  sleep 0.1
done
test -s "$E2K/serve.json"
out=$(echo "say ok" | env -u LAC_LLM_API_KEY LAC_LLM_API_KEY_FILE=/nonexistent "$BUILD/local-agent-core" task submit \
  --prompt-file /dev/stdin --title viaserve --state-dir "$E2K" --llm-url "$LLM2" --timeout 5000 2>"$BUILD/submit2.err")
tid=$(echo "$out" | python3 -c 'import json,sys;print(json.load(sys.stdin)["id"])')
wait_state "$tid" "$E2K" done
if grep -q "submitting locally" "$BUILD/submit2.err"; then echo "submit fell back to local"; exit 1; fi
if grep -rqs "$KEY_VALUE" "$BUILD/serve2.log" "$BUILD/submit2.err" "$E2K"; then echo "key leaked into logs or state"; exit 1; fi
echo "  no key in shell, serve up: done via serve API"
kill "$serve2" 2>/dev/null || true
wait "$serve2" 2>/dev/null || true
test ! -e "$E2K/serve.json"
pkill -f "local-agent-core task run .*--state-dir ${E2K}" 2>/dev/null || true
kill "$mock2" 2>/dev/null || true
wait "$mock2" 2>/dev/null || true
trap - EXIT

echo "==> [7/7] lac-daemon: idempotent start, stale pidfile, status, stop"
D="$(pwd)/$BUILD/daemon"
rm -rf "$D"
mkdir -p "$D/models"
printf '%s\n' '{"providers":{"hyperqwen":{"apiKey":"daemon-test-key-0123456789"}}}' > "$D/models/models.json"
DPORT=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')
lacd() {
  env -u LAC_TOKEN_FILE -u LAC_LLM_API_KEY_FILE LAC_HOME="$D/home" LAC_LIB="$D/lib" \
    LAC_BIN="$(pwd)/$BUILD/local-agent-core" LAC_API_PORT="$DPORT" LAC_PI_MODELS="$D/models/models.json" \
    LAC_LLM_URL="http://127.0.0.1:9/v1" LAC_STOP_WAIT=5 ./scripts/lac-daemon "$@"
}
trap 'lacd stop >/dev/null 2>&1 || true' EXIT
set +e; lacd status >/dev/null; rc=$?; set -e
test "$rc" = 3
echo "$$" > "$D/home/lac-daemon.pid"
lacd start | grep -q "started"
grep -q "removed stale pidfile" "$D/home/logs/lac-daemon.log"
pid1=$(cat "$D/home/lac-daemon.pid")
lacd start | grep -q "already running (pid $pid1"
lacd status | grep -q '"api":"v1"'
test "$(stat -c %a "$D/home/api-token")" = 600
test "$(stat -c %a "$D/home/llm-api-key")" = 600
grep -qx "daemon-test-key-0123456789" "$D/home/llm-api-key"
if grep -qs "daemon-test-key" "$D/home/logs/lac-daemon.log"; then echo "key leaked into daemon log"; exit 1; fi
lacd restart | grep -q "started"
pid2=$(cat "$D/home/lac-daemon.pid")
test "$pid1" != "$pid2"
if kill -0 "$pid1" 2>/dev/null; then echo "old serve still alive"; exit 1; fi
test "$(pgrep -fc -- "--state-dir $D/home .*serve")" = 1
lacd stop | grep -q "stopped"
if kill -0 "$pid2" 2>/dev/null; then echo "old serve still alive"; exit 1; fi
test ! -e "$D/home/lac-daemon.pid"
lacd stop | grep -q "not running"
trap - EXIT
echo "  start/stop/restart/status ok"

echo "verify: all offline checks passed"
