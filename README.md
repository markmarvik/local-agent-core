# Webui (local-agent-core)

Head of Staff agent with a built-in LAN web UI. C++20, POSIX sockets only, zero
external dependencies. Talks to a local OpenAI-compatible server (default: Strata at `http://127.0.0.1:8080/v1`);
`LlmClient::chat` throws `LlmError` on a missing `choices[0].message` envelope or
an `"error"` member — it never returns the raw body.

## Run

```bash
./scripts/verify.sh                      # compile + offline tests + smoke
./scripts/lac serve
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

## Persistent daemon

`scripts/lac-daemon` runs one long-lived serve for the companion and Relay plugins.

```
./scripts/lac-daemon install [ref]
lac-daemon start|stop|restart|status
```

- `install [ref]` builds `ref` (default: this checkout) in a throwaway worktree and installs the binary to `~/.local/lib/local-agent-core/local-agent-core` and the wrapper to `~/.local/bin/lac-daemon`. Run `lac-daemon restart` afterwards.
- The API listens on `127.0.0.1:18090`. State, `api-token` (0600), the pidfile and `logs/lac-daemon.log` live in `~/.local/share/local-agent-core`.
- The LLM key is read from the `strata` provider in `~/.pi/agent/models.json` into a 0600 `llm-api-key` file on each start. Set `LAC_LLM_API_KEY_FILE` to use another file. Defaults: `--llm-url http://127.0.0.1:8080/v1`, `--model qwen4-35b-a3b-balanced` (override with `LAC_LLM_URL` / `LAC_MODEL`).
- `start` is idempotent, clears a stale pidfile and refuses to start if the port is taken. `login` is a quiet `start` for session startup scripts, e.g. `command -v lac-daemon >/dev/null && (lac-daemon login >/dev/null 2>&1 &)` in `~/.xinitrc`.

## Test

```bash
./scripts/verify.sh                      # everything, 100% offline
./build/test_core                        # unit tests only (mocked HttpTransport)
cmake -B build-cmake && cmake --build build-cmake && ctest --test-dir build-cmake
```


## Using from Grok Bot

Grok Bot should use short, non-interactive commands. Long work is detached;
poll `task status` until `state` is `done` or `failed`.

```bash
./scripts/lac build
./scripts/lac serve                          # loopback API on 127.0.0.1:18090 (or $LAC_API_PORT)
./scripts/lac task submit --prompt-file F    # prints compact JSON with id, returns immediately
./scripts/lac task status <id>
./scripts/lac task result <id>
./scripts/lac task list
./scripts/lac task cancel <id>
```

Equivalent binary:

```bash
./build/local-agent-core task submit --prompt-file F --state-dir ~/.local/share/local-agent-core
./build/local-agent-core task status <id>
./build/local-agent-core task result <id>
```

`--prompt-file -` or a piped stdin prompt is also accepted. The Head of Staff
talks to HyperQwen at `http://127.0.0.1:18020/v1`. It confirms Qwen 3.8+
from `/v1/models` metadata (`id`, `root`, `owned_by`, and other string
fields), so aliases such as `hyperqwen` are accepted when the served root
or metadata identifies a Qwen 3.8+ model. If metadata is insufficient,
`LAC_MODEL` / `LAC_MODEL_ALLOWLIST` (comma-separated, plus a built-in
`hyperqwen` entry) is the fallback. Context length is `max_model_len`
from `/v1/models` when reported, else `163840` (`LAC_CONTEXT_LEN` sets
or caps it). Compaction runs at about 70% of that window, minus
room for the reply (`LAC_COMPACT_AT` overrides the threshold). Coding
steps are delegated to the same Pi invocation the companion job queue
uses (`LAC_PI_BIN`, `LAC_PI_THINKING`, `LAC_PI_TIMEOUT`). Code steps share
one Pi session until it grows past `LAC_PI_SESSION_BUDGET` tokens
(default 32768); the next code step then starts a fresh session with a
short handoff. If
HyperQwen is down, submit still returns an id and the worker fails fast
with a JSON `error` on status/result (non-zero exit on the worker only).
This process does not start or configure HyperQwen. When the server
requires a bearer token, set `LAC_LLM_API_KEY` or put it in a 0600 file at
`~/.config/local-agent-core/llm-api-key` (or `LAC_LLM_API_KEY_FILE`); never
print the key. Model calls are serialized (`LAC_MAX_CONCURRENT_LLM`,
default 1) with a 600000 ms read timeout.

An optional supervisor reviews each finished step and returns one of
continue, retry with guidance, redirect, pause or stop. It has no tools,
and anything outside that set becomes pause. Turn it on per task with
`--supervise` or `"supervise": true`, or for every task with
`LAC_SUPERVISOR=1`. See the Supervisor section of `docs/plugin-api.md`.

Panel mode runs 3 to 6 text-only agents on one topic, then merges them into agreements, disagreements and a recommendation: `lac panel submit --topic-file F --n 4 [--personas-file P]`, or `"kind":"panel"` on `POST /api/v1/tasks`. Agents share the `LAC_MAX_CONCURRENT_LLM` limit, so with the default of 1 they run one at a time. See Panel mode in `docs/plugin-api.md`.

The versioned API (`docs/plugin-api.md`) listens on `127.0.0.1:18090` and
requires a bearer token from `~/.local/share/local-agent-core/api-token`
(override with `LAC_TOKEN_FILE`). Do not print the token. Relay should
proxy `/api/plugins/lac/*` to `http://127.0.0.1:18090/api/v1/*`.
