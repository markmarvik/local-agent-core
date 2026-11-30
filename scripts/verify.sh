#!/usr/bin/env bash
# 100% offline verification: compile, unit tests, dashboard sync, local smoke.
set -euo pipefail
cd "$(dirname "$0")/.."

CXX="${CXX:-g++}"
CXXFLAGS="-std=c++20 -O2 -Wall -Wextra -pthread"
BUILD="build"
CORE_SRC="src/json.cpp src/http.cpp src/llm_client.cpp src/agent.cpp src/web_server.cpp"

mkdir -p "$BUILD"

echo "==> [1/4] compile local-agent-core"
$CXX $CXXFLAGS -Iinclude -o "$BUILD/local-agent-core" $CORE_SRC src/main.cpp

echo "==> [2/4] compile + run offline unit tests (mocked HttpTransport, no vLLM)"
$CXX $CXXFLAGS -Iinclude -o "$BUILD/test_core" tests/test_core.cpp $CORE_SRC
"$BUILD/test_core"

echo "==> [3/4] index.html is in sync with the embedded dashboard"
tmp="$(mktemp)"
sed -n '/^const char kEmbeddedPage\[\] = R"WEBPAGE($/,/^)WEBPAGE";$/p' src/web_server.cpp \
  | sed '1d;$d' > "$tmp"
diff -u "$tmp" index.html
rm -f "$tmp"

echo "==> [4/4] live smoke test (local socket only; /api/state needs no vLLM)"
PORT="${WEBUI_SMOKE_PORT:-8091}"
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

kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null || true
trap - EXIT

echo "verify: all offline checks passed"
