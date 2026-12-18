#!/usr/bin/env python3
"""One line per run directory: label, signal/period, app metric, events, promoted, CPU.

    analysis/run.sh summary.py RESULTS_ROOT [RESULTS_ROOT ...]

Walks the roots for directories containing run.jsonl (tierd arms) or metrics.txt (any arm).
"""
import json
import os
import re
import sys


def summary_row(d):
    out = {"dir": d}
    m = os.path.join(d, "metrics.txt")
    if os.path.exists(m):
        for line in open(m):
            k, _, v = line.strip().partition("=")
            out[k] = v
    g = os.path.join(d, "gups.txt")
    if os.path.exists(g):
        for line in open(g):
            if '"type":"summary"' in line:
                out["primary_name"] = "gups_Mups"
                out["primary"] = f'{json.loads(line)["updates_per_s"] / 1e6:.1f}'
    j = os.path.join(d, "run.jsonl")
    if os.path.exists(j):
        for line in open(j):
            if '"type":"summary"' in line:
                s = json.loads(line)
                out.update(events=s["events"], promoted=s["promoted"], demoted=s["demoted"],
                           cpu=round(s["cpu_user_s"] + s["cpu_sys_s"], 1), wall=s["wall_s"])
        e = os.path.join(d, "tierd.err")
        if os.path.exists(e):
            m2 = re.search(r"policy (\S+) params:(.*)", open(e).read())
            if m2:
                out["policy"] = m2.group(1)
                out["params"] = m2.group(2).strip()
    return out


def main():
    rows = []
    for root in sys.argv[1:]:
        for dp, dn, fn in os.walk(root):
            if "run.jsonl" in fn or "metrics.txt" in fn:
                rows.append(summary_row(dp))
    rows.sort(key=lambda r: r["dir"])
    cols = ["dir", "policy", "params", "primary_name", "primary", "events", "promoted", "demoted", "cpu", "wall"]
    print("\t".join(cols))
    for r in rows:
        print("\t".join(str(r.get(c, "-")) for c in cols))


if __name__ == "__main__":
    main()
