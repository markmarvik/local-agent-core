# local-agent-core plugin API (v1)

Stable, versioned, **loopback-only** HTTP API for Relay (proxied at
`/api/plugins/lac/*`) and for Grok Bot. This document is the contract.
The light standalone web UI on the same process is unchanged; Relay
should proxy only `/api/v1/*`.

## Bind address and port

- Listen address: `127.0.0.1` only for `serve`.
- Default port: **18090**.
- Override: `--port N` or environment variable `LAC_API_PORT`.
- Non-loopback peers receive `403` `{"error":"API is loopback-only","code":"forbidden"}`.

Start:

```bash
./scripts/lac serve
# or
./build/local-agent-core serve --state-dir ~/.local/share/local-agent-core
```

Base URL (on the PC): `http://127.0.0.1:18090/api/v1`

## Auth

Every `/api/v1/*` request requires:

```
Authorization: Bearer <token>
```

The token is read from a `0600` file, created on first `serve` if missing:

- Default path: `~/.local/share/local-agent-core/api-token`
- Override: `LAC_TOKEN_FILE`

Never log, echo, or commit the token. Missing or wrong credentials return
`401` `{"error":"missing or invalid bearer token","code":"unauthorized"}`.

## Error shape

All error responses are JSON with an HTTP status:

```json
{"error": "human readable message", "code": "stable_snake_case_code"}
```

| code | typical status | when |
| --- | --- | --- |
| `unauthorized` | 401 | missing/invalid bearer token |
| `forbidden` | 403 | request is not from loopback |
| `not_found` | 404 | unknown path or task id |
| `method_not_allowed` | 405 | wrong HTTP method |
| `invalid_json` | 422 | body is not JSON |
| `invalid_request` | 422 | schema / type / missing field |
| `payload_too_large` | 413 | title or prompt over the cap |
| `idempotency_conflict` | 409 | Idempotency-Key reused with a different body |
| `stale_approval` | 409 | `approval_id` missing, stale, or mismatched |
| `conflict` | 409 | illegal state for pause/resume/cancel |
| `unavailable` | 503 | API or agent not configured |
| `bind_failed` | 1 (process) | listen failed |
| `internal_error` | 500/1 | unexpected failure |

## Field caps

| field | max | oversize |
| --- | --- | --- |
| `title` | 200 characters | 413 `payload_too_large` |
| `prompt` / `brief` | 65536 characters | 413 `payload_too_large` |
| `cwd` | 1024 characters | 413 `payload_too_large` |
| `project` | 200 characters | 413 `payload_too_large` |
| `Idempotency-Key` | 128 characters, `[A-Za-z0-9._:-]+` | 422 |
| `limit` (query) | default 20, max 100 (clamped) | clamped, not rejected |
| event `data` | 4096 characters | stored/returned with `"truncated": true` |
| `result` / `summary` in task JSON | 4096 / 2048 | `"result_truncated": true` |
| task id | `t` + 7–39 `[A-Za-z0-9_-]` | 404 |
| approval id | `a` + 7–39 `[A-Za-z0-9_-]` | 422 |

Full transcripts stay on disk under
`~/.local/share/local-agent-core/tasks/<id>/transcript.json`.

## Pagination

`GET /api/v1/tasks?limit=20&cursor=<id>`

Response:

```json
{
  "tasks": [ { "id": "t0123456789abcdef", "title": "Summarize", "state": "queued" } ],
  "next_cursor": "t0123456789abcdef"
}
```

`next_cursor` is `null` on the last page. Pass it as `cursor` to get the
next page (exclusive, newest first). `limit` is clamped to 100.

`GET /api/v1/tasks/<id>/events?since=<seq>&limit=20`

```json
{
  "events": [ { "seq": 1, "ts_ms": 0, "type": "task.created", "task_id": "t0123456789abcdef", "data": { "title": "Summarize" }, "truncated": false } ],
  "next_since": 1
}
```

`since` is exclusive. Poll with `since=next_since`.

## Idempotency

Optional header on `POST /api/v1/tasks`:

```
Idempotency-Key: <key>
```

- Same key and same body (at least 24 hours): returns the original task (`200`).
- Same key and a different body: `409` `idempotency_conflict`.
- Keys expire after 24 hours.

## Endpoints

### `GET /api/v1/health`

```json
{
  "api": "v1",
  "version": "1.0.0",
  "model": "Qwen3.8-27B",
  "hyperqwen": { "ok": true, "url": "http://127.0.0.1:18020/v1" }
}
```

`model` is `null` and `hyperqwen.ok` is `false` when the server at
`http://127.0.0.1:18020/v1` is unreachable. This process never starts,
stops, or reconfigures HyperQwen.

### `GET /api/v1/state`

Head of Staff overview (agent name, context token counts, sub-agents).

### `GET /api/v1/tasks` / `GET /api/v1/tasks/<id>`

Task model:

```json
{
  "id": "t0123456789abcdef",
  "title": "Summarize the notes",
  "state": "running",
  "parent_id": null,
  "cwd": "/home/tux/projects/local-agent-core",
  "project": "local-agent-core",
  "agents": [
    { "id": "hos", "name": "Head of Staff", "role": "head_of_staff", "status": "active" },
    { "id": "research", "name": "Researcher", "role": "research", "status": "idle" },
    { "id": "code", "name": "Coder", "role": "code", "status": "idle" },
    { "id": "write", "name": "Writer", "role": "writing", "status": "idle" }
  ],
  "created_ms": 0,
  "updated_ms": 0,
  "usage": {
    "totals": { "prompt_tokens": 128, "completion_tokens": 32, "total_tokens": 160, "calls": 1 },
    "last": {
      "call_id": "c0123456789abcdef",
      "task_id": "t0123456789abcdef",
      "subagent_id": "hos",
      "session_id": null,
      "model": "hyperqwen",
      "prompt_tokens": 128,
      "completion_tokens": 32,
      "total_tokens": 160,
      "ttft_ms": 210,
      "duration_ms": 840,
      "prompt_tok_s": 609.5238095238095,
      "gen_tok_s": 50.79365079365079,
      "finish_reason": "stop",
      "error_code": null
    },
    "by_subagent": {
      "hos": { "prompt_tokens": 128, "completion_tokens": 32, "total_tokens": 160, "calls": 1 }
    }
  },
  "checkpoint": { "seq": 1, "ts_ms": 0, "summary": "…" },
  "summary": "…",
  "result": "…",
  "result_truncated": false,
  "error": null,
  "model": "Qwen3.8-27B"
}
```

`state` is one of: `queued`, `running`, `waiting_approval`, `done`, `failed`, `canceled`.

### `POST /api/v1/tasks`

```json
{ "title": "Summarize the notes", "prompt": "…", "parent_id": null, "cwd": "/path/to/project", "project": "local-agent-core", "require_approval": false }
```

- `prompt` is required (alias: `brief`).
- `title` is optional (default `untitled`).
- `require_approval`, if true, moves the task to `waiting_approval` after the first checkpoint and emits `approval.requested`.
- `cwd` is an optional working directory the harness (and later, Pi-driven sub-agents) should use.
- `project` is an optional project or companion id. Both are stored and returned; they do not execute anything.
- Returns `201` and the task model (worker starts detached).

### Control verbs (POST, JSON object body; `{}` is allowed except approve/deny)

- `POST /api/v1/tasks/<id>/cancel`
- `POST /api/v1/tasks/<id>/pause`
- `POST /api/v1/tasks/<id>/resume`
- `POST /api/v1/tasks/<id>/approve` body: `{ "approval_id": "a0123456789abcdef" }`
- `POST /api/v1/tasks/<id>/deny` body: `{ "approval_id": "a0123456789abcdef" }`

`approval.requested` events carry a stable `approval_id`. Approve/deny
require that exact id; a stale or mismatched id returns `409`
`stale_approval`. There is no generic exec verb.

The same `usage` object is returned by `GET /api/v1/tasks/<id>` and by
`lac task status` / `task result`. `totals` sums server-reported
`prompt_tokens` and `completion_tokens` across calls. `totals.total_tokens`
is the sum of server-reported `total_tokens` only when every counted call
reported it; it is never computed as prompt plus completion, and it is
`null` if any counted call omitted it. `last` is the most recent call (or
`null` before the first call). `by_subagent` is keyed by `subagent_id`.
These field names are proposed to Relay and may change slightly.

### Events (poll)

`GET /api/v1/tasks/<id>/events?since=<seq>&limit=20`

A non-numeric or negative `since` (and an invalid `Last-Event-ID` on the
SSE stream) returns `400` `invalid_request`.

### Events (SSE)

`GET /api/v1/events`

- `Content-Type: text/event-stream`
- Monotonic `id: <seq>`
- Resume with `Last-Event-ID` and/or `?since=<seq>`
- Event types: `task.created`, `task.state`, `agent.spawned`,
  `agent.message`, `checkpoint`, `compaction`, `approval.requested`,
  `task.result`, `error`, `llm.usage`

Each time context is actually compacted, the worker emits exactly one
`compaction` event. `data` includes `agent` (the compacting agent name),
`subagent_id`, `before_tokens` and `after_tokens` (estimated history
size), and `compactions` (the agent's cumulative count after this
compact). The event is emitted wherever the compact happens, including
inside a model turn; callers must not drop it when a later
`compact_if_needed` sees no further change.

Each completed model call (success or failure) emits one `llm.usage`
event. The envelope is the same as other events; `data` holds the call
record. `seq` and `ts` in `data` match the envelope `seq` and `ts_ms`.
The payload never includes prompts, completions, tool arguments, or keys.

```json
{
  "seq": 8,
  "ts_ms": 1733050000000,
  "type": "llm.usage",
  "task_id": "t0123456789abcdef",
  "data": {
    "seq": 8,
    "ts": 1733050000000,
    "call_id": "c0123456789abcdef",
    "task_id": "t0123456789abcdef",
    "subagent_id": "hos",
    "session_id": null,
    "model": "hyperqwen",
    "prompt_tokens": 128,
    "completion_tokens": 32,
    "total_tokens": 160,
    "ttft_ms": 210,
    "duration_ms": 840,
    "prompt_tok_s": 609.5238095238095,
    "gen_tok_s": 50.79365079365079,
    "finish_reason": "stop",
    "error_code": null
  },
  "truncated": false
}
```

Chat completions are requested with `stream: true` and
`stream_options.include_usage`. `ttft_ms` is measured from request send
to the first streamed token. `prompt_tok_s` is `prompt_tokens / (ttft_ms/1000)`
and `gen_tok_s` is `completion_tokens / ((duration_ms - ttft_ms)/1000)`.
Any unmeasured field is `null` (never invented). `ttft_ms` (and therefore
both rates) is `null` when the call did not stream or the first-token
boundary was not observed. `total_tokens` is `null` unless the server
reported it. `error_code` is `null` on success.


Example stream frame:

```
id: 7
event: approval.requested
data: {"seq":7,"ts_ms":0,"type":"approval.requested","task_id":"t0123456789abcdef","data":{"approval_id":"a0123456789abcdef","reason":"review required before completing the task"},"truncated":false}

```

## Model and compaction

Workers call `GET /v1/models` on the configured LLM base URL (default
`http://127.0.0.1:18020/v1`). A model is accepted when any of `id`,
`root`, `owned_by`, or other string metadata parses as Qwen 3.8 or
newer, or when its `id` is listed in `LAC_MODEL` / `LAC_MODEL_ALLOWLIST`
(the built-in allowlist includes `hyperqwen`). Auto-pick prefers the
`hyperqwen` alias when it is served and acceptable.

The context window defaults to `60000` (ops cap) even if `/v1/models`
reports a larger `max_model_len`. `LAC_CONTEXT_LEN` overrides that
default. Compaction triggers at about 70% of the window minus a reply
reserve (~4096 tokens).

`--bind ::1` is treated as loopback, same as `127.0.0.1`. On a
non-loopback `--web` listener, `GET /api/state`, `GET /api/events`, and
`POST /api/chat` require the same bearer token as `/api/v1`. A bad
`since=` on those event routes is `400`.

The Head of Staff plans the work, checkpoints after each step, and
delegates coding steps to Pi with the same invocation the companion job
queue uses (`--mode json --print --offline --provider hyperqwen --model
hyperqwen --thinking <level> --session-dir <dir> --continue`). Resume
after a worker or serve restart continues from the last checkpoint.

Environment (never print secret values):

- `LAC_LLM_API_KEY` — bearer token for the LLM server
- `LAC_MODEL` — preferred model id
- `LAC_MODEL_ALLOWLIST` — extra comma-separated accepted ids
- `LAC_CONTEXT_LEN` — override context window
- `LAC_COMPACT_AT` — override compaction threshold (tokens)

## CLI (same store)


```bash
./scripts/lac task submit --prompt-file ./prompt.txt
./scripts/lac task status <id>
./scripts/lac task result <id>
./scripts/lac task list
./scripts/lac task cancel <id>
```

The CLI writes the same task store the HTTP API uses and prints compact
JSON (no token, no non-loopback addresses).
