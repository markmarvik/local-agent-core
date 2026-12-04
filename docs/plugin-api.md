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
  "hyperqwen": { "ok": true, "url": "http://127.0.0.1:18020/v1" },
  "features": ["schedules", "diff", "rerun", "attachments", "model_select"]
}
```

`features` lists only the capabilities this process actually supports, chosen
from `schedules`, `diff`, `rerun`, `attachments`, and `model_select`.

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
  "schedule_id": null,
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
{ "title": "Summarize the notes", "prompt": "…", "parent_id": null, "cwd": "/path/to/project", "project": "local-agent-core", "require_approval": false, "supervise": true, "model": "swift", "max_calls": 256, "max_tokens": 4096, "max_prompt_tokens": 1500000, "thinking": false }
```

- `prompt` is required (aliases: `brief`, `topic`).
- `kind` is `task` (default) or `panel`. A panel also takes `panel_size` (integer 3 to 6, default 4) and `personas` (optional array of at most `panel_size` strings, each 1 to 200 characters). `require_approval` is not supported for panels. Invalid panel fields are `422`. The task model includes `kind`, and for panels also `panel_size` and `personas`.
- `title` is optional (default `untitled`).
- `require_approval`, if true, moves the task to `waiting_approval` after the first checkpoint and emits `approval.requested`.
- `supervise`, if true, runs the supervisor after every step (see Supervisor below). When omitted it defaults to `LAC_SUPERVISOR`; a non-boolean value is `422`. The task model includes `supervise`.
- `cwd` is an optional working directory the harness (and later, Pi-driven sub-agents) should use.
- `project` is an optional project or companion id. Both are stored and returned; they do not execute anything.
- `files` is optional: `[{ "name", "mime", "data_b64" }]`, at most 16 files, 1 MB decoded each. Names are
  limited to `A-Za-z0-9._-` and are written under the task folder at `attachments/<name>`.
- `model` is optional. It must be a model id the companion lists at `GET /api/pi/models`. If
  `LAC_COMPANION_URL` is set, lac uses that endpoint (with `LAC_COMPANION_TOKEN` when set). If the
  companion is unset or cannot be reached, lac reads `LAC_PI_MODELS`, else `ARTIXRICE_PI_MODELS`, else
  `~/.pi/agent/models.json`. If that file is missing, it uses `GET /v1/models` on the configured LLM
  base URL. Unknown ids return `422` `{ "error", "code": "unknown_model" }`. Disabled ids (including
  `enabled: false`, `disabled: true`, or companion `present: false`) return `422`
  `{ "error", "code": "model_disabled" }`. If no list can be loaded, the code is `models_unavailable`.
  The id is stored on the task and passed to Pi (`--model`). The planner still uses the model
  currently served at `/v1/models` when the selected id is not in that list.
- `thinking: false` turns Pi thinking off for this task (`--thinking off`), overriding
  `LAC_PI_THINKING`. Omitted or `true` keeps the process default.
- `max_calls` is an optional per-task value for counted model calls (default `LAC_TASK_MAX_CALLS`, 256).
  It is stored on the task and does not fail the task.
- `max_prompt_tokens` is an optional per-task value for cumulative prompt tokens (default
  `LAC_TASK_MAX_PROMPT_TOKENS`, 1500000). It is stored on the task and does not fail the task.
- `max_tokens` is an optional per-call completion cap sent as `max_tokens` in each chat body.
  It overrides `LAC_LLM_MAX_TOKENS`. When neither is set, the field is omitted.
- `schedule_id` is set when a schedule fires the task, otherwise `null`.
- Returns `201` and the task model (worker starts detached).

### Control verbs (POST, JSON object body; `{}` is allowed except approve/deny)

- `POST /api/v1/tasks/<id>/cancel`
- `POST /api/v1/tasks/<id>/pause`
- `POST /api/v1/tasks/<id>/resume`
- `POST /api/v1/tasks/<id>/approve` body: `{ "approval_id": "a0123456789abcdef" }`
- `POST /api/v1/tasks/<id>/deny` body: `{ "approval_id": "a0123456789abcdef" }`
- `POST /api/v1/tasks/<id>/rerun` body: `{ "model"? }`. Returns `201` and a new task that reuses the
  original prompt, title, cwd, project, `require_approval`, model, caps, and thinking setting. If
  `model` is given, it is validated like create and replaces the original.

### `GET /api/v1/tasks/<id>/diff`

Returns the git change in the task's `cwd` since the task started:

```json
{
  "base": "abc123...",
  "files": [{ "path": "src/a.cpp", "status": "M", "additions": 3, "deletions": 1 }],
  "patch": "diff --git a/src/a.cpp b/src/a.cpp\n...",
  "truncated": false
}
```

`base` is the `HEAD` sha recorded at start. `status` is `A`, `M`, `D`, or `R`. `patch` is a unified
diff, truncated at 200000 characters when needed (`truncated` is then `true`). Git is run with
`fork`/`execve`, never a shell. If `cwd` is missing or is not a git repository, the response is
`422` `{ "error": "...", "code": "not_a_repository" }`.

### Schedules

Times are 5-field cron in the PC's local timezone. Missed runs are not caught up: a due schedule
creates one normal task (with `schedule_id` set) and then advances to the next future occurrence.

Schedule model `S`:

```json
{
  "id": "s0123456789abcdef",
  "title": "Morning",
  "prompt": "do digest",
  "cron": "0 10 * * *",
  "cwd": "/path/or/null",
  "enabled": true,
  "require_approval": false,
  "next_run_ms": 0,
  "last_run_ms": null,
  "last_task_id": null,
  "last_state": null,
  "created_ms": 0,
  "updated_ms": 0
}
```

`id` is `s` plus 7–39 characters in `[A-Za-z0-9_-]`. `cwd` may be `null`. `last_run_ms`,
`last_task_id`, and `last_state` are `null` until the first run.

- `GET /api/v1/schedules` returns `{ "schedules": [S] }`.
- `POST /api/v1/schedules` body: `{ "title?", "prompt", "cron", "cwd?", "enabled?", "require_approval?", "model?" }`.
  Returns `201` `S`. `prompt` and `cron` are required.
- `POST /api/v1/schedules/<id>/update` with any subset of those fields, `/pause`, `/resume`, and
  `/delete`, each with a JSON object body (`{}` is allowed), return `200` `S`.
- Errors use `{ "error", "code" }` (`invalid_cron`, `invalid_request`, `not_found`, …).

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
- Monotonic `id: <seq>`, unique across processes: every append takes an
  exclusive `flock` on `<state-dir>/events.lock` and writes each event line
  with one `O_APPEND` write
- Resume with `Last-Event-ID` and/or `?since=<seq>`
- Event types: `task.created`, `task.state`, `agent.spawned`,
  `agent.message`, `checkpoint`, `compaction`, `approval.requested`,
  `task.result`, `error`, `llm.usage`, `supervisor.decision`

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

## Planning and steps

The Head of Staff first plans. For a question or short reply that needs no
files, it answers directly (`{"direct":true,"answer":"..."}`): the task
finishes with that answer and no sub-agent or Pi step runs. Otherwise it
returns a plan with as few steps as the task needs. Only `code` steps run
Pi, and each Pi prompt ends with a rule to create or change only the files
that step asks for.

Step ids must match `[A-Za-z0-9_-]{1,32}`; any other id becomes `s<N>`, and
duplicates get a `-2`, `-3` suffix. A `pi_session` loaded from
`harness.json` is used only if it is the expected session directory for
that task; otherwise it is discarded.

A Pi step that is canceled, or whose worker gets SIGTERM, does not count as
done: the plan position is saved without advancing, so a resumed worker
runs that step again. A Pi step that times out or exits with an error
fails the task. Pi errors are reported as fixed codes (`pi model error`,
`pi request failed`, `pi timed out`, `pi exited with code N`, ...), never
the raw upstream message.

Pi runs with an allowlisted environment: `HOME`, `USER`, `LOGNAME`,
`SHELL`, `LANG`, `LANGUAGE`, `LC_*`, `TMPDIR`, `TZ`, `XDG_*` and `PI_*`
(Pi reads its own config from `$HOME/.pi/agent`), plus a fixed `PATH`,
`TERM=dumb`, `NO_COLOR=1` and `NODE_DISABLE_COLORS=1`. Nothing else is
passed, so Pi never sees `LAC_LLM_API_KEY`, `LAC_LLM_API_KEY_FILE`,
`LAC_TOKEN_FILE` or any other secret in the worker's environment.
`worker.lock` stays private to the worker (opened `O_CLOEXEC`, never
inherited by Pi). The worker records its own start time and, while a Pi
step runs, Pi's process group id and start time (field 22 of
`/proc/<pid>/stat`). Cancel signals the worker only if the lock is held and
the pid still has the recorded start time. Otherwise, it signals Pi's
process group only if the group leader still has the recorded start time.
Before a respawn, `serve` skips a task whose lock is held and stops a
verified orphan Pi group. A reused pid, or a leftover child such as a dev
server whose Pi leader has exited, is never signalled and never blocks the
respawn.
The Pi binary must be an absolute path (`LAC_PI_BIN`) or a bare name found
on an absolute `PATH` entry; anything else fails the step.

Each worker holds an exclusive lock on `tasks/<id>/worker.lock` while it
runs. Cancel sends SIGTERM to the recorded pid only while that lock is
held, `serve` does not respawn a task whose lock is held, and a second
worker for the same task exits at once.

Pi coding steps emit `pi.started`, `pi.progress` (after each Pi model call and about every
two seconds while Pi is running), and `pi.done`. After each Pi step the worker
reads the assistant messages that step added to its Pi session files
(`<session-dir>/*.jsonl`, entries with `timestamp` at or after the step's
start) and emits one `llm.usage` per Pi model call, with `subagent_id`
set to the plan step id and `session_id` set to the Pi session id.
Mapping from Pi's `message.usage`:

- `prompt_tokens` = `input + cacheRead + cacheWrite` (Pi splits the
  server's prompt tokens by cache state)
- `completion_tokens` = `output`, `total_tokens` = `totalTokens`
- `duration_ms` = `durationMs` when present
- `finish_reason` = `rawStopReason`, else `stopReason`
- `model` = `responseModel`, else `model`; `call_id` = `pi-<responseId>`
  when present

Code steps share one Pi session (`--continue`) so later steps see earlier
work. After each Pi step the worker keeps the size of that session, taken
as `prompt_tokens + completion_tokens` of the step's last Pi call. When the
next code step starts and that size is over `LAC_PI_SESSION_BUDGET`, the
step runs in a fresh session directory instead, and its prompt starts with a
short handoff: the task prompt, the plan with each step marked done,
current or pending, the files changed in the cwd by earlier code steps, and
the last code step's result, each clipped. The worker emits one
`compaction` event with `agent` `Pi`, `subagent_id` set to the step id,
`before_tokens` the old session size, `after_tokens` the estimated size of
the new prompt, `compactions` the task's rotation count and `reason`
`pi session budget`. Pi `llm.usage` events are recorded as before.

Growth inside one Pi step is bounded too. While Pi runs, the worker reads
each assistant `message_end` from Pi's JSON stream; when
`input + cacheRead + cacheWrite + output` of that call exceeds
`LAC_PI_STEP_CAP`, it sends SIGTERM to Pi's process group before the next
model call. The step then continues in a fresh session whose prompt starts
with the handoff plus a note that the step was interrupted, and the worker
emits a `compaction` event with `reason` `pi step cap`. A step is resumed at
most 3 times; after that it ends with the error `pi session capped`. Code
step prompts also tell Pi never to print whole large files or long command
output.

Pi does not record time to first token, so `ttft_ms`, `prompt_tok_s` and
`gen_tok_s` are always `null` for Pi calls. A Pi call that ended with
`stopReason` `error` or `aborted` has `error_code` `pi_error` or
`pi_aborted` and `null` token fields, because Pi reports zeros there
rather than server counts. Pi's error text is never copied.


Example stream frame:

```
id: 7
event: approval.requested
data: {"seq":7,"ts_ms":0,"type":"approval.requested","task_id":"t0123456789abcdef","data":{"approval_id":"a0123456789abcdef","reason":"review required before completing the task"},"truncated":false}

```

## Supervisor

Opt-in per task (`"supervise": true`, CLI `--supervise` / `--no-supervise`)
or for every task by default with `LAC_SUPERVISOR=1`. It is strictly
sequential and there is no supervisor process: the worker runs a step to
completion, then makes one supervisor model call about that step before it
starts the next one.

The supervisor uses the same model with its own context budget
(`LAC_SUPERVISOR_CONTEXT`, default 30000 tokens) and a fresh context each
pass. Its system message follows the same byte-stable pattern as the other
agents, with a fixed supervisor role preamble. It sees the step's id,
role, instructions, status, retries used, the remaining plan and the
step's result and logs, clipped to fit its budget.

The supervisor has no tools. Its reply is parsed into a closed set of
decisions, and anything else becomes `pause`:

- `continue`: go on to the next step.
- `retry`: run the same step again. The step's role and instructions stay
  the same; the supervisor's `guidance` (at most 500 characters) is appended
  for that retry only, framed as a note that cannot add work. Retries are
  capped per step (`LAC_SUPERVISOR_MAX_RETRIES`, default 2). A retry past
  the cap becomes `pause`.
- `redirect`: drop or reorder the remaining steps. `plan` is a list of
  remaining step ids (`["c","b"]`). Redirect can never add a step, change a
  step's role, or change its instructions; a plan with new steps, prompts,
  roles or unknown ids becomes `pause`, and so does an empty plan.
  Redirects are capped per task (`LAC_SUPERVISOR_MAX_REDIRECTS`, default
  2), and one past the cap becomes `pause`.
- `pause`: keep the step's result and pause the task with the normal pause
  flag. `POST /api/v1/tasks/<id>/resume` continues with the next step.
- `stop`: end the task as `canceled` with error `stopped by supervisor`.

Capability limit: the supervisor has no tools and can only continue,
retry, redirect, pause or stop. The hard limits are structural: it cannot
add steps, change roles or instructions, or run anything itself.
In addition, retry guidance that mentions deleting, `rm`, pushing,
sending, email, publishing, deploying, merging, buying, paying, spending or
transferring becomes `pause` with reason `capability limit: ...`. This word
list is a best-effort denylist, not a security boundary. An unknown
decision, missing guidance or malformed output also becomes `pause`. If the
supervisor call fails, the result is `pause`, and the failed call still
emits `llm.usage` with `subagent_id` `supervisor`. If the worker is
canceled or stopped during the supervisor call, the task halts the same
way as any other cancel, without pausing.

Failed steps: with `supervise` on, a Pi step that fails or times out goes
to the supervisor instead of failing the task right away. `retry`
reruns it. `pause` keeps the step, and resume reruns it. `stop` ends the
task as `canceled`. `continue` or `redirect` after a failed step fails the
task with the step's error. A canceled Pi step never reaches the
supervisor.

Each pass emits one `llm.usage` with `subagent_id` `supervisor` and one
`supervisor.decision` event:

```json
{"type":"supervisor.decision","data":{"decision":"retry","step":"build","reason":"tests fail on empty input","retry":1,"max_retries":2}}
```

`reason` is one line of at most 200 characters. Guidance and plan text are
not copied into events. `retry` and `max_retries` appear only on retry,
and `plan_steps` only on redirect. While the supervisor runs, the task's
`agents` list shows a `supervisor` node as `active`.

## Panel mode

A panel runs N agents (3 to 6) on one topic, each with its own fresh
context (`LAC_PANEL_CONTEXT`, default 24000 tokens) and an optional
persona, then a synthesizer merges their answers into one result with
agreements, disagreements and a recommendation.

Relay plugin verb `panel`: send `POST /api/v1/tasks` with
`{"kind":"panel","topic":"...","panel_size":4,"personas":["Skeptic","Pragmatist"]}`,
then follow the task's events and read the result like any other task.
Cancel, pause and resume use the normal control verbs. The CLI form is
`lac panel submit --topic-file F [--n 4] [--personas-file P]` (one persona
per line).

- Panel agents have no tools and never run Pi; each makes one text-only
  model call. Their system message is the stable shared prompt plus a fixed
  panel preamble with their number and persona.
- They start at the same time, but every model call takes a slot from the
  `LAC_MAX_CONCURRENT_LLM` semaphore. With the default of `1`, the panel
  effectively runs one agent at a time. Real overlap needs a higher
  limit, and a server that accepts that many concurrent sequences.
- Each agent emits `llm.usage` with `subagent_id` `panel-<i>` (1-based), and
  the synthesizer emits one with `subagent_id` `synthesizer`. A failed agent
  still emits its error `llm.usage`.
- A failed agent does not sink the panel. If at least 2 agents answer, the
  synthesizer runs and is told which agents failed and why (`Failed
  panelists: panel-2 (...)`). With fewer than 2 answers the task fails with
  `panel: fewer than 2 panelists answered`.
- Cancel stops everything: agents still waiting for a slot give up, any
  answer that arrives later is discarded, and the synthesizer never runs.
  If the worker itself is stopped, the panel is rerun from the start when it
  resumes.
- Agents appear in the task's `agents` list as `panel-<i>` (role
  `panelist`) and `synthesizer`.

## Model and compaction

Workers call `GET /v1/models` on the configured LLM base URL (default
`http://127.0.0.1:18020/v1`). A model is accepted when any of `id`,
`root`, `owned_by`, or other string metadata parses as Qwen 3.8 or
newer, or when its `id` is listed in `LAC_MODEL` / `LAC_MODEL_ALLOWLIST`
(the built-in allowlist includes `hyperqwen`). Auto-pick prefers the
`hyperqwen` alias when it is served and acceptable.

The context window is `max_model_len` from `/v1/models` when the server
reports it, otherwise `163840`. `LAC_CONTEXT_LEN` sets the window when the
server reports nothing and caps it when the server reports more.
Compaction triggers at about 70% of the window minus a reply reserve
(~4096 tokens).

Prompts are cache-friendly for vLLM prefix caching. Every agent's first
message is one byte-stable system prompt: the shared Head of Staff prompt
followed by a fixed role preamble for that agent's role. No timestamps,
ids or state go into it, and no tool schema is sent. Changing content
comes only after it, in later messages. Compaction always keeps that
first message unchanged and drops only older middle turns.

Model calls are serialized on the client side because the server runs
with `max_num_seqs 1`. Each call takes one slot of a cross-process
semaphore (`flock` on slot files in `LAC_LLM_SLOT_DIR`, default
`$XDG_RUNTIME_DIR/local-agent-core`, keyed by LLM base URL) before it is
sent, so queued calls wait locally instead of timing out on the server.
`LAC_MAX_CONCURRENT_LLM` sets the slot count (default `1`, `0` disables
the limit). A Pi coding step holds one slot for its whole run, because Pi
makes its own model calls. With `LAC_MAX_CONCURRENT_LLM=1` (the default),
every other task's model calls and Pi steps wait until that Pi step
finishes, which can take many minutes. Waiting for a slot stops when the task is
canceled or the worker gets SIGTERM. The slot directory must be a real
directory owned by the current user with mode 0700, and slot files are
opened without following symlinks; otherwise the call fails. The
upstream read timeout defaults to 600000 ms (`--timeout` or
`LAC_LLM_TIMEOUT_MS`) to cover long time to first token.

`--bind ::1` is treated as loopback, same as `127.0.0.1`. On a
non-loopback `--web` listener, `GET /api/state`, `GET /api/events`, and
`POST /api/chat` require the same bearer token as `/api/v1`. A bad
`since=` on those event routes is `400`.

The Head of Staff plans the work, checkpoints after each step, and
delegates coding steps to Pi with the same invocation the companion job
queue uses (`--mode json --print --offline --provider hyperqwen --model
<task model or hyperqwen> --thinking <level or off> --session-dir <dir> --continue`). Resume
after a worker or serve restart continues from the last checkpoint.

Environment (never print secret values):

- `LAC_LLM_API_KEY` — bearer token for the LLM server
- `LAC_LLM_API_KEY_FILE` — file holding that token (default
  `~/.config/local-agent-core/llm-api-key`). It must be a regular file
  owned by the user with mode 0600 or it is ignored with a warning. The
  order is `--api-key`, then `LAC_LLM_API_KEY`, then the file.
- `LAC_LLM_TIMEOUT_MS` — upstream read timeout (default 600000)
- `LAC_SUPERVISOR` — supervise tasks by default (`1`/`true`)
- `LAC_SUPERVISOR_MAX_RETRIES` — retries per step before pausing (default 2)
- `LAC_SUPERVISOR_MAX_REDIRECTS` — redirects per task before pausing (default 2)
- `LAC_SUPERVISOR_CONTEXT` — supervisor context budget in tokens (default 30000)
- `LAC_PANEL_CONTEXT` — context budget per panel agent in tokens (default 24000)
- `LAC_MAX_CONCURRENT_LLM` — concurrent model calls (default 1)
- `LAC_LLM_SLOT_DIR` — semaphore slot directory
- `LAC_MODEL` — preferred model id
- `LAC_MODEL_ALLOWLIST` — extra comma-separated accepted ids
- `LAC_COMPANION_URL` — companion base URL used to load `GET /api/pi/models` when selecting a model
- `LAC_COMPANION_TOKEN` — optional bearer token for that request
- `LAC_PI_MODELS` — Pi `models.json` used when the companion cannot be reached
- `LAC_TASK_MAX_CALLS` — default stored per-task call value (256); does not fail the task
- `LAC_TASK_MAX_PROMPT_TOKENS` — default stored per-task cumulative prompt-token value (1500000); does not fail the task
- `LAC_LLM_MAX_TOKENS` — optional `max_tokens` sent on each LLM chat request
- `LAC_CONTEXT_LEN` — context window when the server reports none, cap otherwise
- `LAC_COMPACT_AT` — override compaction threshold (tokens)
- `LAC_PI_STEP_CAP` — Pi session size in tokens that ends a code step's Pi run early so it resumes in a fresh session with a handoff (default 65536, `0` disables)
- `LAC_PI_SESSION_BUDGET` — Pi session size in tokens before the next code step starts a fresh session (default 32768, `0` keeps one session)

## CLI (same store)


```bash
./scripts/lac task submit --prompt-file ./prompt.txt
./scripts/lac task submit --supervise --prompt-file ./prompt.txt
./scripts/lac task status <id>
./scripts/lac task result <id>
./scripts/lac task list
./scripts/lac task cancel <id>
```

The CLI writes the same task store the HTTP API uses and prints compact
JSON (no token, no non-loopback addresses).

A running `serve` holds an exclusive lock on `<state-dir>/serve.lock` for
its whole life and writes `<state-dir>/serve.json` (mode 0600: pid, API
port and token path, never the token), which it removes on shutdown.
`task submit` from a shell checks that file first. It counts the serve as
alive only when the file is a regular 0600 file owned by the current user
(read without following symlinks), the pid answers signal 0, and
`serve.lock` is held. When that serve is alive, it
posts the task to `POST /api/v1/tasks` so the worker inherits the serve's
LLM key and environment. When no serve is up, or the serve does not
answer, it creates the task locally and the worker resolves the LLM key
from `--api-key`, `LAC_LLM_API_KEY` or the key file.
