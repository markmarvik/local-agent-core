# local-agent-core

C++ multi-agent foundation for HyperQwen (Qwen3.8-27B on a single RTX 3090).

The model stays loaded in VRAM. This core manages agent contexts, smart compaction, hierarchy, and scheduling so long-running work stays coherent instead of collapsing under context limits.

## How it works

You talk only to the **Head of Staff**.  
It creates Project / Task Managers.  
Those create short-lived Workers (which can run in parallel).  

Each agent keeps its own context. Only the active agent’s history is sent to HyperQwen. When a context grows past ~80k tokens it is compacted into a structured summary (goal, open tasks, decisions, next action) so the agent stays focused.

## Build & Run

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j
./local-agent-core
```

Requires HyperQwen running at `http://127.0.0.1:18020/v1`.

Open **http://127.0.0.1:8080** for the local web UI (simple chat page).

## Layout

- `include/` — agent context, context manager, HyperQwen client, hierarchy, tools, scheduler
- `src/` — implementations (skeleton ready for the local AI to finish)
- `agents/` — default system prompts
- `PLAN.md` — full design and implementation order

## Status

Skeleton + basic local web UI. The local AI (Head of Staff running on HyperQwen) is expected to implement the remaining pieces in the order listed in `PLAN.md`.
