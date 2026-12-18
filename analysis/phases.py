#!/usr/bin/env python3
"""Per-run timeline analysis of tierd run directories (run.jsonl + workload output).

GUPS (gups.txt has the hot-set position each second): the run is split into phases at each hot-set
shift. For every phase it reports the plateau throughput (last 10 s), the time to recover 90% of the
way from the post-shift dip to that plateau (t90), the fast-tier sample share at the plateau, the
pages promoted during the phase, and the promotion rate during the plateau (steady-state churn).
Other workloads: fast-tier share early vs late, promotion rate in the second half.

Runs are grouped by label (directory name without the -rN suffix); medians over runs are printed.
    bash analysis/run.sh phases.py ROOT... [--match REGEX] [--exclude REGEX] [--per-run]
"""
import argparse
import json
import os
import re
import statistics as st
from collections import defaultdict


def read_kv(path):
    d = {}
    try:
        with open(path) as f:
            for line in f:
                if "=" in line:
                    k, v = line.rstrip("\n").split("=", 1)
                    d[k] = v
    except OSError:
        pass
    return d


def epochs(path):
    rows = []
    try:
        with open(path) as f:
            for line in f:
                if '"type":"epoch"' in line:
                    try:
                        rows.append(json.loads(line))
                    except ValueError:
                        pass
    except OSError:
        pass
    return rows


def gups_series(path):
    pts = []
    try:
        with open(path) as f:
            for line in f:
                if line.startswith('{"t"'):
                    o = json.loads(line)
                    pts.append((o["t"], o["updates_per_s"] / 1e6, o.get("hot_page")))
    except OSError:
        pass
    return pts


def med(xs):
    xs = [x for x in xs if x is not None]
    return st.median(xs) if xs else None


def window(ep, t0, t1):
    return [e for e in ep if t0 <= e["t_s"] < t1]


def gups_run(d):
    pts = gups_series(os.path.join(d, "gups.txt"))
    if len(pts) < 20:
        return None
    ep = epochs(os.path.join(d, "run.jsonl"))
    bounds = [0.0]
    for (t0, _, h0), (t1, _, h1) in zip(pts, pts[1:]):
        if h1 != h0:
            bounds.append(t1 - 1.0)  # the sample at t1 covers (t1-1, t1]
    bounds.append(pts[-1][0])
    phases = []
    for a, b in zip(bounds, bounds[1:]):
        ph = [(t, v) for t, v, _ in pts if a < t <= b]
        if len(ph) < 15:
            continue
        plateau = st.mean(v for t, v in ph if t > b - 10)
        # the first sample of a phase can still be pre-shift: search for recovery only after the dip
        i_dip = min(range(min(4, len(ph))), key=lambda i: ph[i][1])
        dip = ph[i_dip][1]
        t90 = None
        if plateau - dip > 0.05 * plateau:
            target = dip + 0.9 * (plateau - dip)
            t90 = next((t - a for t, v in ph[i_dip:] if v >= target), None)
        late = window(ep, b - 10, b)
        fs = st.mean(e["fast_share"] for e in late) if late else None
        prom = sum(e["promote_done"] for e in window(ep, a, b))
        churn = sum(e["promote_done"] for e in late) / 10.0 if late else None
        phases.append(dict(plateau=plateau, dip=dip, t90=t90, fs=fs, prom=prom, churn=churn))
    return phases


def other_run(d):
    ep = epochs(os.path.join(d, "run.jsonl"))
    if len(ep) < 20:
        return None
    T = ep[-1]["t_s"]
    early = window(ep, 0, 20)
    late = window(ep, T / 2, T + 1)
    with_samples = [e for e in late if e["fast_samples"] + e["slow_samples"] > 0]
    return dict(
        fs_early=st.mean(e["fast_share"] for e in early if e["fast_samples"] + e["slow_samples"] > 0) if early else None,
        fs_late=st.mean(e["fast_share"] for e in with_samples) if with_samples else None,
        prom_rate_late=sum(e["promote_done"] for e in late) / max(T / 2, 1),
        prom_total=sum(e["promote_done"] for e in ep),
        demote_total=sum(e["demote_done"] for e in ep),
    )


def fmt(x, f="{:.1f}"):
    return "-" if x is None else f.format(x)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("roots", nargs="+")
    ap.add_argument("--match", default="")
    ap.add_argument("--exclude", default="")
    ap.add_argument("--per-run", action="store_true")
    a = ap.parse_args()
    groups = defaultdict(list)
    for root in a.roots:
        for sw in sorted(os.listdir(root)):
            p = os.path.join(root, sw)
            if not os.path.isdir(p):
                continue
            for r in sorted(os.listdir(p)):
                d = os.path.join(p, r)
                if not os.path.isfile(os.path.join(d, "config.txt")):
                    continue
                label = re.sub(r"-r\d+$", "", r)
                key = f"{sw}/{r}"
                if a.match and not re.search(a.match, key):
                    continue
                if a.exclude and re.search(a.exclude, key):
                    continue
                cfg = read_kv(os.path.join(d, "config.txt"))
                wl = cfg.get("workload", "gups")
                if wl == "gap":
                    wl = "gap-" + cfg.get("gap_kernel", "bfs")
                res = gups_run(d) if wl == "gups" else other_run(d)
                if res:
                    groups[(wl, label)].append((key, res))

    gl = sorted(k for k in groups if k[0] == "gups")
    if gl:
        print("GUPS: phases after a shift (phase 2+); medians over runs and shift phases")
        print(f"{'label':28s} {'n':>2s} {'ramp1':>6s} {'plat':>6s} {'t90_s':>6s} {'fs':>5s} {'prom/shift':>10s} {'churn/s':>8s}")
        for k in gl:
            runs = groups[k]
            ph1 = [r[0] for _, r in runs if r]
            later = [p for _, r in runs for p in r[1:]]
            print(f"{k[1]:28s} {len(runs):2d} {fmt(med([p['t90'] for p in ph1]), '{:.0f}'):>6s} "
                  f"{fmt(med([p['plateau'] for p in later])):>6s} {fmt(med([p['t90'] for p in later]), '{:.0f}'):>6s} "
                  f"{fmt(med([p['fs'] for p in later]), '{:.2f}'):>5s} {fmt(med([p['prom'] for p in later]), '{:.0f}'):>10s} "
                  f"{fmt(med([p['churn'] for p in later]), '{:.0f}'):>8s}")
            if a.per_run:
                for key, r in runs:
                    print("    " + key + "  " + "  ".join(
                        f"[plat {p['plateau']:.1f} t90 {fmt(p['t90'], '{:.0f}')} fs {fmt(p['fs'], '{:.2f}')} prom {p['prom']}]" for p in r))
    ol = sorted(k for k in groups if k[0] != "gups")
    if ol:
        print("\nOther workloads: fast-tier sample share (first 20 s / second half), promotions")
        print(f"{'workload':12s} {'label':30s} {'n':>2s} {'fs_early':>8s} {'fs_late':>7s} {'prom/s late':>11s} {'prom total':>10s}")
        for k in ol:
            rs = [r for _, r in groups[k]]
            print(f"{k[0]:12s} {k[1]:30s} {len(rs):2d} {fmt(med([r['fs_early'] for r in rs]), '{:.3f}'):>8s} "
                  f"{fmt(med([r['fs_late'] for r in rs]), '{:.3f}'):>7s} {fmt(med([r['prom_rate_late'] for r in rs]), '{:.0f}'):>11s} "
                  f"{fmt(med([r['prom_total'] for r in rs]), '{:.0f}'):>10s}")


if __name__ == "__main__":
    main()
