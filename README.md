# Webui (local-agent-core)

Head of Staff agent with a built-in LAN web UI. C++20, POSIX sockets only, zero
external dependencies. Talks to a local vLLM server (`http://127.0.0.1:18020/v1`);
`LlmClient::chat` throws `LlmError` on a missing `choices[0].message` envelope or
an `"error"` member — it never returns the raw body.

## Run

```bash
./scripts/verify.sh                      # compile + offline tests + smoke
./build/local-agent-core --web --bind 0.0.0.0 --port 8080 --state-dir ./state
```

Then open `http://<lan-ip>:8080` (or your Tailscale IP) from any device.
Flags: `--local-only`, `--llm-url`, `--model`, `--api-key`, `--timeout`, `--index PATH`.
Without `--web` it runs a stdin REPL.

## API

- `GET /` — dashboard (chat, live state, event feed)
- `GET /api/state` — agent, context tokens/compactions, sub-agents, tasks
- `GET /api/events?since=ID` — tool calls, sub-agent switches, compactions
- `POST /api/chat` `{"prompt": "..."}` — one turn; `503` JSON when vLLM is busy

## Test

```bash
./scripts/verify.sh                      # everything, 100% offline
./build/test_core                        # unit tests only (mocked HttpTransport)
cmake -B build-cmake && cmake --build build-cmake && ctest --test-dir build-cmake
```
