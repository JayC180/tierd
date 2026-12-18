#!/usr/bin/env python3
"""Testbed evidence per run: memory placement, node-0 free memory, and hardware counters (PERF_STAT=1 runs).

    analysis/run.sh hwchar.py RESULTS_ROOT [RESULTS_ROOT ...]     (any dir tree; picks dirs with perf_core.csv)
    analysis/run.sh hwchar.py --all ROOT                           (also dirs without counters: placement only)

Columns (one row per run directory):
  run          batch/label
  wl arm r     workload, arm (b0/b1/tierd/...), fast ratio
  rss_gb       workload RSS at attach (GUPS: 8 GB table)
  cap_mb       ratio x RSS (the fast-tier target); hog_mb = node-0 MemFree left by tierhog
  n0_mb n1_mb  workload pages per node at attach (numastat -p; tierd's own count when numastat is missing)
  pg_fast      n0 / (n0 + n1): fraction of the workload's pages in the fast tier at attach
  floor_mb     lowest node-0 MemFree after the first 5 s (the level at which allocations spill to node 1)
  free2_mb     median node-0 MemFree over the second half of the run (free fast memory left unused)
  dram_local   L3-miss loads served by local DRAM / (local + remote): fraction of DRAM loads that hit the fast tier
  ipc          instructions / cycles over node-0 CPUs
  l3miss_M/s   (local + remote) L3-miss loads per second (millions), node-0 CPUs
  stall_l3     CYCLE_ACTIVITY.STALLS_L3_MISS / cycles (FULL arms only: no PEBS user)
  walk_M/s     completed DTLB load walks per second (millions; FULL arms only)
  rd0 rd1 wr0 wr1  memory-controller read/write GB/s per socket (mean over the run)
  ghz          cycles / busy CPU-seconds on node 0 (actual clock of the busy CPUs)
  cpu0 cpu1    average busy CPUs on node 0 / node 1 during the run (cpu1 > 0 without a node-1 client = tierd ran there)
  pebs/pmu     tierd samples / (PMU L3-miss loads / period): 1.0 = PEBS saw every sampled miss of the node
  pebs_fast    tierd's fast share of samples (all epochs): compare with dram_local
  cnt%         lowest "% of time counted" over the core events (100 = no multiplexing)
  metric       the run's primary metric
Values are verified data: computed from the run's own files, nothing estimated.
"""
import os
import re
import statistics
import sys


def read(p):
    try:
        return open(p).read()
    except OSError:
        return ""


def numastat(p):
    t = read(p)
    m = re.search(r"^Total\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)", t, re.M)
    return (float(m.group(1)), float(m.group(2))) if m else None


def perf_core(p):
    tot, cnt = {}, {}
    t0 = t1 = None
    for line in read(p).splitlines():
        if not line or line.startswith("#"):
            continue
        f = line.split(",")
        if len(f) < 6:
            continue
        try:
            ts, v, ev, pct = float(f[0]), f[1], f[3], f[5]
        except ValueError:
            continue
        if not re.match(r"^[\d.]+$", v):
            continue
        t0 = ts if t0 is None else t0
        t1 = ts
        tot[ev] = tot.get(ev, 0) + float(v)
        try:
            cnt[ev] = min(cnt.get(ev, 100.0), float(pct))
        except ValueError:
            pass
    # the first interval is 10 s long: the span is t1 (first stamp is the end of interval 1)
    return tot, cnt, (t1 or 0)


def perf_imc(p):
    acc = {}
    for line in read(p).splitlines():
        if not line or line.startswith("#"):
            continue
        f = line.split(",")
        if len(f) < 6:
            continue
        try:
            sock, mib, ev = f[1], float(f[3]), f[5]
        except ValueError:
            continue
        k = (sock, "rd" if "read" in ev else "wr")
        acc.setdefault(k, []).append(mib)
    return {k: statistics.mean(v) / 1024 for k, v in acc.items()}  # GiB per 1 s interval = GB/s


def cpu_busy(p0, p1):
    """(node-0 busy CPU-seconds, node-1 busy CPU-seconds) between two /proc/stat snapshots."""
    def parse(p):
        out = {}
        for line in read(p).splitlines():
            f = line.split()
            if f and f[0].startswith("cpu") and f[0][3:].isdigit():
                v = [int(x) for x in f[1:]]
                out[int(f[0][3:])] = v[0] + v[1] + v[2] + v[5] + v[6]  # user nice system irq softirq
        return out
    a, b = parse(p0), parse(p1)
    if not a or not b:
        return None
    n0 = node_cpus(0)
    s0 = sum(b[c] - a[c] for c in b if c in a and c in n0) / 100
    s1 = sum(b[c] - a[c] for c in b if c in a and c not in n0) / 100
    return s0, s1


def node_cpus(n):
    # c220g5: node 0 = CPUs 0-9 and 20-29 (recorded in every run's probe.txt / hw_config.txt)
    return set(range(0, 10)) | set(range(20, 30)) if n == 0 else set()


def pebs(p):
    """(tierd sample count, sample-weighted fast share) from run.jsonl, or None."""
    ev = fs = 0.0
    total = None
    for line in read(p).splitlines():
        if '"type":"epoch"' in line:
            m1 = re.search(r'"fast_samples":(\d+),"slow_samples":(\d+)', line)
            if m1:
                a, b = int(m1.group(1)), int(m1.group(2))
                ev += a + b
                fs += a
        elif '"type":"summary"' in line:
            m2 = re.search(r'"events":(\d+)', line)
            total = int(m2.group(1)) if m2 else None
    if total is None:
        return None
    return total, (fs / ev if ev else None)


def kv(p):
    out = {}
    for line in read(p).splitlines():
        k, _, v = line.strip().partition("=")
        if k:
            out[k] = v
    return out


def row(d):
    cfg = kv(os.path.join(d, "config.txt"))
    met = kv(os.path.join(d, "metrics.txt"))
    wl = cfg.get("workload", "?")
    arm = cfg.get("arm") or cfg.get("policy", "?")
    if wl == "gups":
        arm = {"none": "b1"}.get(cfg.get("policy"), cfg.get("policy"))
        if cfg.get("ratio") == "1.0":
            arm = "b0"
    r = cfg.get("ratio", "?")
    rss = read(os.path.join(d, "rss_gb.txt")).strip() or cfg.get("size_gb", "")
    hog = re.search(r"free_mb=(d+)", read(os.path.join(d, "hog.txt")))
    try:
        cap = float(rss) * 1024 * float(r) if arm != "b0" or wl == "gups" else None
    except ValueError:
        cap = None
    ns = numastat(os.path.join(d, "numastat_start.txt"))
    if ns is None:
        m = re.search(r"numa attach: \d+ pages: (d+) fast.*?(d+) slow", read(os.path.join(d, "tierd.err")))
        if m:
            ns = (int(m.group(1)) * 4 / 1024, int(m.group(2)) * 4 / 1024)
    free = [int(x.split()[1]) for x in read(os.path.join(d, "node0_free.txt")).splitlines() if len(x.split()) == 2]
    floor = min(free[5:]) if len(free) > 10 else None
    late = statistics.median(free[len(free) // 2:]) if len(free) > 10 else None
    tot, cnt, span = perf_core(os.path.join(d, "perf_core.csv"))
    imc = perf_imc(os.path.join(d, "perf_imc.csv"))
    loc, rem = tot.get("l3miss_local_dram"), tot.get("l3miss_remote_dram")
    # CPU busy time per socket (/proc/stat, USER_HZ=100) over the counter window, and clock = cycles / busy time
    busy = cpu_busy(os.path.join(d, "cpu_start.txt"), os.path.join(d, "cpu_end.txt"))
    ghz = tot["cycles"] / busy[0] / 1e9 if busy and busy[0] > 0 and tot.get("cycles") else None
    # PEBS check (tierd arms): samples seen by tierd vs L3-miss loads counted by the PMU / period; and tierd's
    # own fast share (sample-weighted over epochs) vs the PMU's local-DRAM share
    pe = pebs(os.path.join(d, "run.jsonl"))
    per = float(cfg.get("period", "5003") or 5003)
    pebs_ratio = pe[0] / ((loc + rem) / per) if pe and loc and rem else None
    metric = met.get("primary", "")
    if wl == "gups":
        m = re.search(r'"type":"summary".*"updates_per_s":([\d.]+)', read(os.path.join(d, "gups.txt")))
        metric = f"{float(m.group(1)) / 1e6:.1f}M" if m else ""
    f = lambda x, fmt: (fmt % x) if x is not None else "-"
    return [
        os.path.relpath(d, start=os.path.dirname(os.path.dirname(d))),
        wl, arm, r,
        rss,
        f(cap, "%.0f"),
        hog.group(1) if hog else "-",
        f(ns[0] if ns else None, "%.0f"), f(ns[1] if ns else None, "%.0f"),
        f(ns[0] / (ns[0] + ns[1]) if ns and ns[0] + ns[1] > 0 else None, "%.3f"),
        f(floor, "%.0f"), f(late, "%.0f"),
        f(loc / (loc + rem) if loc is not None and rem and loc + rem > 0 else None, "%.3f"),
        f(tot["instructions"] / tot["cycles"] if tot.get("cycles") else None, "%.2f"),
        f((loc + rem) / span / 1e6 if loc is not None and rem is not None and span else None, "%.1f"),
        f(tot["stalls_l3_miss"] / tot["cycles"] if "stalls_l3_miss" in tot and tot.get("cycles") else None, "%.3f"),
        f(tot["dtlb_load_walks"] / span / 1e6 if "dtlb_load_walks" in tot and span else None, "%.1f"),
        f(imc.get(("S0", "rd")), "%.1f"), f(imc.get(("S1", "rd")), "%.1f"),
        f(imc.get(("S0", "wr")), "%.1f"), f(imc.get(("S1", "wr")), "%.1f"),
        f(ghz, "%.2f"), f(busy[0] / span if busy and span else None, "%.1f"), f(busy[1] / span if busy and span else None, "%.2f"),
        f(pebs_ratio, "%.2f"), f(pe[1] if pe else None, "%.3f"),
        f(min(cnt.values()) if cnt else None, "%.0f"),
        metric,
    ]


def main(argv):
    want_all = "--all" in argv
    roots = [a for a in argv if a != "--all"]
    if not roots:
        print(__doc__)
        return 1
    hdr = ["run", "wl", "arm", "r", "rss_gb", "cap_mb", "hog_mb", "n0_mb", "n1_mb", "pg_fast", "floor_mb", "free2_mb",
           "dram_local", "ipc", "l3miss_M/s", "stall_l3", "walk_M/s", "rd0", "rd1", "wr0", "wr1", "ghz", "cpu0", "cpu1", "pebs/pmu", "pebs_fast", "cnt%", "metric"]
    rows = []
    for root in roots:
        for d, _, files in os.walk(root):
            if "config.txt" in files and ("perf_core.csv" in files or want_all):
                rows.append(row(d))
    rows.sort(key=lambda x: x[0])
    print("\t".join(hdr))
    for r in rows:
        print("\t".join(str(x) for x in r))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
