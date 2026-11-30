# Local Agent Core — Architecture Plan

Clean C++ foundation for a multi-agent system that runs on top of HyperQwen (vLLM serving Qwen3.8-27B on RTX 3090).

The model stays resident in VRAM. This core manages agent contexts, smart compaction, hierarchy, scheduling, and tool calling so that long-running, multi-step work does not collapse under context pressure.

## Goals

- Single main chat with the **Head of Staff** (the human talks only to this agent).
- Fast context switching: load only the active agent's history + system prompt into the next HyperQwen call.
- Smart compaction at ~80k tokens (configurable, VRAM-aware) that keeps task state, decisions, open work, and agent relationships while discarding chat noise.
- Hierarchy: Head of Staff → Project / Task Managers → Workers.
- Workers can run in parallel via HyperQwen's concurrent / batch mode.
- Persistent timeline / scheduler for cron-style and long-running jobs.
- Modular tools (each tool is a small, isolated function).
- Everything that needs to be fast (state, switching, scheduling, serialization) is C++. The model does the reasoning.

## Runtime Model

```
Human
  │
  ▼
Head of Staff  (always-loaded context, main REPL)
  │
  ├── creates / calls ──► Project Managers / Task Managers
  │                         │
  │                         └── spawns ──► Workers (can be parallel)
  │
  └── schedules cron / long tasks
```

- Main model (HyperQwen) never unloads.
- Each agent has its own `AgentContext` stored on disk (or in memory + periodic flush).
- When switching agents, the core serializes the previous context, loads the next, and sends only that agent's messages to HyperQwen.
- Compaction is triggered per-agent when its token estimate crosses the threshold.

## Folder Structure

```
local-agent-core/
├── CMakeLists.txt
├── README.md
├── PLAN.md                    ← this file
├── include/
│   ├── agent.hpp              # AgentContext, AgentId, Role
│   ├── context_manager.hpp    # load / save / compact / estimate
│   ├── hyperqwen_client.hpp   # OpenAI-compatible client
│   ├── hierarchy.hpp          # create, switch, parent/child
│   ├── scheduler.hpp          # cron + timeline
│   ├── tool_registry.hpp      # modular tools
│   └── config.hpp
├── src/
│   ├── main.cpp               # Head-of-Staff REPL + main loop
│   ├── agent.cpp
│   ├── context_manager.cpp
│   ├── hyperqwen_client.cpp
│   ├── hierarchy.cpp
│   ├── scheduler.cpp
│   └── tool_registry.cpp
├── tools/                     # one .cpp/.hpp per tool (or grouped)
│   ├── file_tools.hpp
│   ├── shell_tools.hpp
│   ├── github_tools.hpp
│   └── ...
├── agents/
│   ├── head_of_staff_prompt.txt
│   ├── project_manager_prompt.txt
│   └── worker_prompt.txt
└── data/                      # runtime (gitignored)
    ├── agents/                # one JSON per agent
    └── timeline.db            # optional sqlite
```

## Key Types & Functions

### AgentContext (include/agent.hpp)

```cpp
struct AgentContext {
    std::string id;
    std::string role;                  // "head_of_staff", "project_manager", "worker"
    std::string system_prompt;
    std::vector<Message> messages;     // {role, content, timestamp}
    size_t estimated_tokens = 0;
    std::string parent_id;             // empty for Head of Staff
    std::vector<std::string> children;
    std::string status;                // "active", "waiting", "done", "compacted"
    std::map<std::string, std::string> metadata; // task goal, open questions, etc.
};

struct Message {
    std::string role;   // system / user / assistant / tool
    std::string content;
    std::string tool_call_id; // optional
};
```

### ContextManager

- `load(id) → AgentContext`
- `save(const AgentContext&)`
- `estimate_tokens(const AgentContext&) → size_t`  (simple char/4 or better)
- `needs_compaction(const AgentContext&) → bool`
- `compact(AgentContext&)`  
  Calls HyperQwen with a special compaction prompt that must return a structured summary:
  - current goal
  - open tasks / blockers
  - key decisions
  - relevant facts
  - next action
  Then replaces the long message history with a short system message + the summary.

### HyperQwenClient

- `chat(const std::vector<Message>&, stream_callback) → string`
- Handles Bearer token, streaming SSE, reasoning deltas if present.
- Configurable base URL (default `http://127.0.0.1:18020/v1`).

### Hierarchy

- `create_agent(role, system_prompt, parent_id, initial_goal) → id`
- `switch_to(id)`  // saves current, loads next
- `get_current() → AgentContext&`
- `spawn_workers(task_description, count) → vector of ids` (for parallel mode)

### Scheduler

- Simple in-process cron (or use a lightweight library later).
- `add_job(cron_expr, agent_id, prompt)`
- `tick()` called from the main loop.

### ToolRegistry

- Tools are registered by name.
- Head of Staff and Project Managers get a broad set; Workers get a restricted set.
- Tool results are appended as messages with role "tool".

## Compaction Strategy (critical)

When an agent's context crosses ~80k tokens:

1. Extract the last N messages + the original system prompt.
2. Call HyperQwen with a fixed compaction system prompt:
   ```
   You are compacting an agent context. Output ONLY a structured JSON summary:
   {
     "goal": "...",
     "open_tasks": [...],
     "key_decisions": [...],
     "important_facts": [...],
     "next_action": "..."
   }
   Do not invent. Preserve exact task names and IDs.
   ```
3. Replace the message history with:
   - original system prompt
   - one assistant message containing the JSON summary
   - a short user message: "Continue from the compacted state above."

This keeps the agent task-focused and frees the majority of the context window.

## Parallel Workers

For tasks that can be split (research, code generation of independent files, etc.):

- Head of Staff or a Project Manager decides the split.
- Core creates N temporary Worker agents.
- Sends concurrent requests to HyperQwen (batch mode preferred when available).
- Collects results and folds them back into the parent agent's context.

## Libraries (CMake)

- nlohmann/json (single-header or submodule)
- libcurl (or cpp-httplib)
- optional: sqlite3 for timeline persistence
- C++20 or later (std::filesystem, ranges if useful)

## Integration with Pi / existing setup

This binary can:

1. Run as the main REPL the human talks to (replaces the simple Python local-bot).
2. Or expose a local HTTP endpoint that a Pi extension calls (`ask_head_of_staff` tool).
3. Persist all agent states under `~/.local/share/local-agent-core/` so they survive restarts.

## Implementation Order (for the local AI)

1. Skeleton + HyperQwenClient + simple single-agent REPL (prove the model call works).
2. AgentContext + ContextManager (save/load JSON).
3. Compaction.
4. Hierarchy (create / switch).
5. ToolRegistry with 2–3 basic tools (read file, write file, shell).
6. Scheduler.
7. Parallel worker support.
8. Polish prompts and default Head of Staff system prompt.

## Head of Staff System Prompt (starting point)

```
You are the Head of Staff. The human talks only to you.
You manage a hierarchy of agents:
- You create Project Managers or Task Managers for ongoing domains (a repo, research, system maintenance, etc.).
- Those managers create short-lived Workers for concrete subtasks.
- You can schedule work with cron.
- You keep a clear timeline of what is happening.
When a task is complex, break it down, create the right agents, and sequence or parallelize them.
Always report back clearly what was done and what is still open.
```

This plan is intentionally modular so each piece can be implemented and tested independently. The local AI should start with the client + single-agent loop, then add persistence and compaction before building the full hierarchy.
