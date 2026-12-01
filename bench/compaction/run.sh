#!/usr/bin/env bash
set -euo pipefail
umask 077

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
LABEL="${1:-run}"
shift || true
TASKS=("$@")
if [ "${#TASKS[@]}" -eq 0 ]; then
  TASKS=(direct-qa research-files code-multi-step code-large-output supervise-code long-synth)
fi

STAMP="$(date +%Y%m%d-%H%M%S)"
STATE="${LAC_BENCH_STATE:-$HOME/.local/share/lac-bench/$LABEL-$STAMP}"
PORT="${LAC_BENCH_PORT:-18091}"
POLL="${LAC_BENCH_POLL:-20}"
TASK_TIMEOUT="${LAC_BENCH_TASK_TIMEOUT:-3600}"
RESULTS="$HERE/results"
WORK="$STATE/work"
OUT="${LAC_BENCH_OUT:-$RESULTS/$LABEL-$(date +%F).json}"
LAC="$ROOT/scripts/lac"
BIN="${LAC_BIN:-$ROOT/build/local-agent-core}"

mkdir -p "$STATE" "$WORK" "$RESULTS"
export LAC_BIN="$BIN"
export LAC_API_PORT="$PORT"
export LAC_TOKEN_FILE="$STATE/api-token"
if [ -z "${LAC_LLM_API_KEY_FILE:-}" ] && [ -f "$HOME/.local/share/local-agent-core/llm-api-key" ]; then
  export LAC_LLM_API_KEY_FILE="$HOME/.local/share/local-agent-core/llm-api-key"
fi
export LAC_MODEL="${LAC_MODEL:-hyperqwen}"

"$LAC" build >/dev/null

serve_pid=""
cleanup() {
  if [ -n "$serve_pid" ] && kill -0 "$serve_pid" 2>/dev/null; then
    kill "$serve_pid" 2>/dev/null || true
    wait "$serve_pid" 2>/dev/null || true
  fi
}
trap cleanup EXIT

"$BIN" --state-dir "$STATE" --llm-url "${LAC_LLM_URL:-http://127.0.0.1:18020/v1}" --model "$LAC_MODEL" \
  --port "$PORT" --bind 127.0.0.1 serve >"$STATE/serve.log" 2>&1 &
serve_pid=$!
for _ in $(seq 1 60); do
  [ -f "$STATE/serve.json" ] && [ -f "$LAC_TOKEN_FILE" ] && break
  sleep 0.5
done
if ! kill -0 "$serve_pid" 2>/dev/null; then
  echo "bench: serve failed to start; see $STATE/serve.log" >&2
  exit 1
fi

LIST="$STATE/runs.tsv"
: >"$LIST"
for t in "${TASKS[@]}"; do
  prompt="$HERE/prompts/$t.txt"
  [ -f "$prompt" ] || { echo "bench: unknown task $t" >&2; exit 2; }
  cwd="$WORK/$t"
  rm -rf "$cwd"
  cp -r "$HERE/fixture" "$cwd"
  extra=()
  [ "$t" = "supervise-code" ] && extra=(--supervise)
  start_ms="$(date +%s%3N)"
  id="$("$LAC" task submit --state-dir "$STATE" --title "bench $t" --cwd "$cwd" "${extra[@]}" --prompt-file "$prompt" \
        | python3 -c 'import json,sys; print(json.load(sys.stdin)["id"])')"
  echo "bench: $t -> $id"
  state="queued"
  deadline=$(( $(date +%s) + TASK_TIMEOUT ))
  while :; do
    state="$("$LAC" task status "$id" --state-dir "$STATE" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("state",""))')"
    case "$state" in done|failed|canceled) break ;; esac
    if [ "$(date +%s)" -ge "$deadline" ]; then
      "$LAC" task cancel "$id" --state-dir "$STATE" >/dev/null || true
      state="timeout"
      break
    fi
    sleep "$POLL"
  done
  end_ms="$(date +%s%3N)"
  echo "bench: $t $state $(( (end_ms - start_ms) / 1000 ))s"
  printf '%s\t%s\t%s\t%s\t%s\n' "$t" "$id" "$state" "$start_ms" "$end_ms" >>"$LIST"
done

python3 "$HERE/summarize.py" --state "$STATE" --runs "$LIST" --label "$LABEL" \
  --rev "$(git -C "$ROOT" rev-parse --short HEAD)" --out "$OUT"
echo "bench: wrote $OUT"
