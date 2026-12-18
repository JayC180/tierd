#!/usr/bin/env python3
"""Per-run timeline: tierd epoch rows bucketed in time, next to the workload's own metric.

    uv run --project analysis analysis/timeline.py RUN_DIR [RUN_DIR ...] [--bucket 10]

RUN_DIR is a smoke-*/, sweep-*/<label>-r1/ or sweepwl-*/<label>-r1/ directory (needs run.jsonl;
gups.txt / gap-trials.txt are used when present). Also prints the [tierd guard] lines.
"""
import argparse
import json
import os
import sys


def load_jsonl(path):
    rows, summary = [], None
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                r = json.loads(line)
            except json.JSONDecodeError:
                continue
            if r.get("type") == "epoch":
                rows.append(r)
            elif r.get("type") == "summary":
                summary = r
    return rows, summary


def gups_series(path):
    out = []
    with open(path) as f:
        for line in f:
            if line.startswith("{") and '"t"' in line:
                r = json.loads(line)
                out.append((r["t"], r["updates_per_s"] / 1e6))
    return out


def trial_series(path):
    with open(path) as f:
        return [float(x) for x in f.read().split()]


def bucket_mean(series, t0, t1):
    v = [y for (t, y) in series if t0 < t <= t1]
    return sum(v) / len(v) if v else float("nan")


def report(d, bucket_s):
    rows, summ = load_jsonl(os.path.join(d, "run.jsonl"))
    print(f"\n=== {d}")
    err = os.path.join(d, "tierd.err")
    if os.path.exists(err):
        for line in open(err):
            if "[tierd guard]" in line or "build" in line or "attach" in line:
                print("  " + line.rstrip())
    if not rows:
        print("  (no epoch rows)")
        return
    gups = gups_series(os.path.join(d, "gups.txt")) if os.path.exists(os.path.join(d, "gups.txt")) else None
    trials = trial_series(os.path.join(d, "gap-trials.txt")) if os.path.exists(os.path.join(d, "gap-trials.txt")) else None

    hdr = f"  {'t_s':>6} {'ev/ep':>7} {'fshare':>6} {'prom':>8} {'dem':>8} {'fast_used':>9} {'gclosed':>7} {'glift':>6}"
    if gups:
        hdr += f" {'Mups':>6}"
    print(hdr)
    t_end = rows[-1]["t_s"]
    t = 0.0
    while t < t_end:
        b = [r for r in rows if t < r["t_s"] <= t + bucket_s]
        t += bucket_s
        if not b:
            continue
        n = len(b)
        ev = sum(r["events"] for r in b) / n
        fs = [r["fast_share"] for r in b if r["events"] > 0]
        fs = sum(fs) / len(fs) if fs else float("nan")
        pr = sum(r["promote_done"] for r in b)
        dm = sum(r["demote_done"] for r in b)
        gc = sum(r.get("guard_closed", 0) for r in b) / n if "guard_closed" in b[0] else float("nan")
        gl = b[-1].get("guard_lift", float("nan"))
        line = f"  {t:6.0f} {ev:7.0f} {fs:6.3f} {pr:8d} {dm:8d} {b[-1]['fast_used']:9d} {gc:7.2f} {gl:6.2f}"
        if gups:
            line += f" {bucket_mean(gups, t - bucket_s, t):6.1f}"
        print(line)
    if summ:
        cpu = summ.get("cpu_user_s", 0) + summ.get("cpu_sys_s", 0)
        print(f"  summary: promoted={summ['promoted']} demoted={summ['demoted']} failed={summ['failed']} "
              f"events={summ['events']} cpu={cpu:.1f}s")
    if trials:
        k = max(1, len(trials) // 10)
        chunks = [trials[i:i + k] for i in range(0, len(trials), k)]
        print("  trial-time deciles (mean s): " + " ".join(f"{sum(c)/len(c):.4f}" for c in chunks))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--bucket", type=float, default=10.0, help="seconds per row")
    a = ap.parse_args()
    for d in a.dirs:
        if not os.path.exists(os.path.join(d, "run.jsonl")):
            print(f"\n=== {d}: no run.jsonl", file=sys.stderr)
            continue
        report(d, a.bucket)


if __name__ == "__main__":
    main()
