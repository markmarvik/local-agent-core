import argparse
import csv
import json
import os
import sys


def load_events(path):
    out = []
    if not os.path.exists(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                out.append(json.loads(line))
            except ValueError:
                pass
    return out


def summarize(state, task, tid, status, start_ms, end_ms):
    tdir = os.path.join(state, "tasks", tid)
    item = {}
    p = os.path.join(tdir, "task.json")
    if os.path.exists(p):
        with open(p, encoding="utf-8") as f:
            item = json.load(f)
    events = load_events(os.path.join(tdir, "events.jsonl"))
    usage = [e["data"] for e in events if e.get("type") == "llm.usage"]
    comps = [e["data"] for e in events if e.get("type") == "compaction"]
    totals = item.get("usage_totals") or {}
    by_sub = {}
    for u in usage:
        sid = u.get("subagent_id") or "hos"
        b = by_sub.setdefault(sid, {"prompt_tokens": 0, "completion_tokens": 0, "calls": 0})
        b["prompt_tokens"] += u.get("prompt_tokens") or 0
        b["completion_tokens"] += u.get("completion_tokens") or 0
        b["calls"] += 1
    prompts = [u.get("prompt_tokens") or 0 for u in usage]
    model_ms = sum(u.get("duration_ms") or 0 for u in usage)
    return {
        "task": task,
        "id": tid,
        "state": status,
        "wall_s": round((int(end_ms) - int(start_ms)) / 1000.0, 1),
        "model_s": round(model_ms / 1000.0, 1),
        "prompt_tokens": totals.get("prompt_tokens"),
        "completion_tokens": totals.get("completion_tokens"),
        "calls": totals.get("calls"),
        "llm_usage_prompt_tokens_sum": sum(prompts),
        "llm_usage_events": len(usage),
        "max_prompt_tokens": max(prompts) if prompts else 0,
        "pi_calls": sum(1 for u in usage if (u.get("call_id") or "").startswith("pi-")),
        "compactions": len(comps),
        "by_subagent": by_sub,
        "error": item.get("error") or None,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--state", required=True)
    ap.add_argument("--runs", required=True)
    ap.add_argument("--label", required=True)
    ap.add_argument("--rev", default="")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    rows = []
    with open(a.runs, encoding="utf-8") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) == 5:
                rows.append(summarize(a.state, *parts))
    doc = {
        "label": a.label,
        "rev": a.rev,
        "tasks": rows,
        "total_prompt_tokens": sum(r["prompt_tokens"] or 0 for r in rows),
        "total_calls": sum(r["calls"] or 0 for r in rows),
        "total_wall_s": round(sum(r["wall_s"] for r in rows), 1),
        "total_model_s": round(sum(r["model_s"] for r in rows), 1),
    }
    with open(a.out, "w", encoding="utf-8") as f:
        json.dump(doc, f, indent=2)
        f.write("\n")
    csv_path = os.path.splitext(a.out)[0] + ".csv"
    cols = ["task", "state", "wall_s", "model_s", "prompt_tokens", "completion_tokens", "calls",
            "llm_usage_prompt_tokens_sum", "max_prompt_tokens", "pi_calls", "compactions"]
    with open(csv_path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(cols + ["by_subagent_prompt_tokens"])
        for r in rows:
            w.writerow([r[c] for c in cols] +
                       [";".join(f"{k}={v['prompt_tokens']}" for k, v in r["by_subagent"].items())])
    w = csv.writer(sys.stdout, delimiter="\t")
    w.writerow(cols)
    for r in rows:
        w.writerow([r[c] for c in cols])


if __name__ == "__main__":
    main()
