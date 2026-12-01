# Compaction benchmark

Six fixed tasks that measure prompt tokens per task through `llm.usage`.

```bash
./bench/compaction/run.sh baseline
./bench/compaction/run.sh after code-multi-step code-large-output
```

`run.sh` builds `build/local-agent-core`, starts an isolated loopback `serve` on `LAC_BENCH_PORT` (default 18091) with its own state dir under `~/.local/share/lac-bench/`, and submits each task serially with `./scripts/lac task submit --prompt-file`. Each task gets a fresh copy of `fixture/` as its cwd. The LLM key comes from `LAC_LLM_API_KEY_FILE` or the daemon's key file; it is never printed. Model calls still share the global LLM slot, so tasks queue behind other workers instead of running concurrently.

Results go to `results/<label>-<date>.json` and `.csv`: per task state, wall time (including any wait for the LLM slot), model time (sum of `llm.usage` `duration_ms`), `usage.totals` prompt and completion tokens and calls, the sum of `llm.usage` prompt tokens, the largest single prompt, Pi call count, compaction count and per-sub-agent prompt tokens.

Environment: `LAC_BENCH_PORT`, `LAC_BENCH_STATE`, `LAC_BENCH_POLL` (seconds, default 20), `LAC_BENCH_TASK_TIMEOUT` (seconds, default 3600), `LAC_BENCH_OUT`, `LAC_BIN`, `LAC_LLM_URL`.
