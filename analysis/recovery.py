#!/usr/bin/env python3
"""Fast-share recovery after each GUPS hot-set shift, from tierd JSONL (live or replay).

    python3 analysis/recovery.py RUN.jsonl [...]   (stdlib only; runs on the node too)

A shift shows up as a sharp drop in the per-epoch sampled fast share. For each shift: the dip,
the plateau (mean share over the last 10 s before the next shift or the end of the run), and
t50/t90 = seconds from the shift until the share first reaches dip + 50%/90% of (plateau - dip).
Also prints promotions in the 30 s after the shift.
"""
import json
import sys


def load(path):
    ep = []
    for line in open(path):
        if not line.startswith("{"):
            continue
        r = json.loads(line)
        if r.get("type") == "epoch" and r.get("events", 0) > 0:
            ep.append(r)
    return ep


def shifts(ep, drop=0.3, win=4):
    """Indices where the share falls by > drop below the mean of the previous `win` epochs."""
    out = []
    for i in range(win, len(ep)):
        prev = sum(e["fast_share"] for e in ep[i - win:i]) / win
        if prev - ep[i]["fast_share"] > drop and (not out or ep[i]["t_s"] - ep[out[-1]]["t_s"] > 10):
            out.append(i)
    return out


def report(path):
    ep = load(path)
    sh = shifts(ep)
    res = []
    for k, i in enumerate(sh):
        j_end = sh[k + 1] if k + 1 < len(sh) else len(ep)
        t0 = ep[i]["t_s"]
        t_end = ep[j_end - 1]["t_s"]
        plat_rows = [e["fast_share"] for e in ep[i:j_end] if e["t_s"] > t_end - 10]
        if not plat_rows or t_end - t0 < 15:
            continue
        plat = sum(plat_rows) / len(plat_rows)
        dip_i = min(range(i, min(i + 6, j_end)), key=lambda q: ep[q]["fast_share"])
        dip = ep[dip_i]["fast_share"]
        t50 = t90 = None
        for q in range(dip_i, j_end):
            f = ep[q]["fast_share"]
            if t50 is None and f >= dip + 0.5 * (plat - dip):
                t50 = ep[q]["t_s"] - t0
            if f >= dip + 0.9 * (plat - dip):
                t90 = ep[q]["t_s"] - t0
                break
        prom = sum(e.get("promote_done", 0) for e in ep[i:j_end] if e["t_s"] <= t0 + 30)
        res.append((t0, dip, plat, t50, t90, prom))
    name = path.split("/")[-1]
    if not res:
        print(f"{name:40} no shifts found ({len(ep)} epochs)")
        return
    for (t0, dip, plat, t50, t90, prom) in res:
        f = lambda x: "-" if x is None else f"{x:.1f}"
        print(f"{name:40} shift@{t0:6.1f}s dip {dip:.2f} plat {plat:.2f} t50 {f(t50):>5} t90 {f(t90):>5} prom30s {prom}")


def main():
    for p in sys.argv[1:]:
        report(p)


if __name__ == "__main__":
    main()
