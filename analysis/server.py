#!/usr/bin/env python3
"""Server-mode GUPS runs (gups --schedule, scripts/server.sh): latency and throughput per arm, median over reps.

    analysis/run.sh server.py RESULTS_DIR [RESULTS_DIR ...] [--burst MUPS] [--per-seg]

A run is any directory with gups.txt containing "seg" lines; its label is the directory name without "-rN".
Burst segments are those offered at least --burst M updates/s (default: the largest rate in the schedule).
Columns (median over reps, [min-max] for the burst p99):
  total p50/p99/p99.9   all requests of the run
  burst p99             p99 over all burst segments' seconds (median of the per-burst p99s)
  burst start p99       worst per-second p99 in the first 5 s of each burst, median over bursts
  done/offered          completed / offered updates in burst segments (< 1: the server fell behind)
"""
import json
import os
import re
import statistics as st
import sys
from collections import defaultdict


def load(run):
    segs, secs, total = [], {}, None
    with open(os.path.join(run, "gups.txt")) as f:
        for line in f:
            if not line.startswith("{"):
                continue
            r = json.loads(line)
            t = r.get("type")
            if t == "seg":
                segs.append(r)
            elif t == "lat_sec":
                secs[r["t"]] = r
            elif t == "lat_total":
                total = r
    return segs, secs, total


def run_metrics(run, burst_min):
    segs, secs, total = load(run)
    if not segs or total is None:
        return None
    top = max(s["rate_mups"] for s in segs)
    thr = burst_min if burst_min else top
    bursts = [s for s in segs if s["rate_mups"] >= thr and s["rate_mups"] > 0]
    start_p99 = []
    for s in bursts:
        t0 = int(s["t0"] + 0.999)
        w = [secs[t]["p99_us"] for t in range(t0, t0 + 5) if t in secs and secs[t]["reqs"] > 0]
        if w:
            start_p99.append(max(w))
    offered = sum(s["rate_mups"] * int(s["dur"]) for s in bursts)
    done = sum(s["done_mups"] * int(s["dur"]) for s in bursts)
    return {
        "p50": total["p50_us"], "p99": total["p99_us"], "p999": total["p999_us"],
        "burst_p99": st.median([s["p99_us"] for s in bursts]) if bursts else 0.0,
        "burst_start_p99": st.median(start_p99) if start_p99 else 0.0,
        "done_frac": done / offered if offered else 0.0,
        "segs": segs,
    }


def fmt_us(x):
    return f"{x/1000:.2f}ms" if x >= 1000 else f"{x:.1f}us"


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    burst = 0.0
    if "--burst" in sys.argv:
        burst = float(sys.argv[sys.argv.index("--burst") + 1])
        args = [a for a in args if a != sys.argv[sys.argv.index("--burst") + 1]]
    per_seg = "--per-seg" in sys.argv
    groups = defaultdict(list)
    for d in args:
        for root, _dirs, files in os.walk(d):
            if "gups.txt" in files:
                m = run_metrics(root, burst)
                if m:
                    label = re.sub(r"-r\d+$", "", os.path.basename(root))
                    groups[label].append(m)
    print(f"{'label':40} {'n':>2} {'p50':>9} {'p99':>9} {'p99.9':>9} {'burst p99 [range]':>28} {'start p99':>10} {'done/off':>8}")
    for label in sorted(groups):
        ms = groups[label]
        med = lambda k: st.median(m[k] for m in ms)
        bp = [m["burst_p99"] for m in ms]
        print(f"{label:40} {len(ms):2} {fmt_us(med('p50')):>9} {fmt_us(med('p99')):>9} {fmt_us(med('p999')):>9} "
              f"{fmt_us(st.median(bp)):>9} [{fmt_us(min(bp))}-{fmt_us(max(bp))}]".ljust(0) +
              f" {fmt_us(med('burst_start_p99')):>10} {med('done_frac'):8.3f}")
        if per_seg:
            nseg = min(len(m["segs"]) for m in ms)
            for i in range(nseg):
                s0 = ms[0]["segs"][i]
                p99 = st.median(m["segs"][i]["p99_us"] for m in ms)
                done = st.median(m["segs"][i]["done_mups"] for m in ms)
                print(f"    seg {i:2} t0 {s0['t0']:6.1f} rate {s0['rate_mups']:6.1f} hot {s0['hot']}  done {done:7.2f}  p99 {fmt_us(p99)}")


if __name__ == "__main__":
    main()
