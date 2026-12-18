#!/usr/bin/env python3
"""Synthetic tierd traces (TIERTRC1 format, src/signals/trace_io.h) for offline policy checks.

    analysis/run.sh gen_trace.py --kind gups|sparse|uniform --out t.bin [--pages N] [--density D]
                                 [--epochs E] [--seed S]

Each epoch draws Poisson(density * pages) samples from a per-page rate profile:
  gups     hot 1/8 of pages gets 90% of accesses; the hot window jumps every --shift epochs
  sparse   GAP-like: the first 20% of pages (first-touched, so the shadow placer puts them in
           the fast tier) are 3.3x hotter than the rest; very sparse sampling (default density
           0.0013 samples/page/epoch, as measured for GAP-bfs at period 5003)
  uniform  STREAM-like: every page equally hot
Epoch 0 starts with one "allocation" touch per page in address order (first-touch placement).
Replay assumes instant, free migrations and tier-independent sampling: this checks policy
*logic* (what gets promoted, does the controller move), not performance.
"""
import argparse
import struct

import numpy as np

PAGE = 4096
BASE = 0x7F0000000000


def profile(kind, n, epoch, shift, rng, state):
    if kind == "gups":
        hot = n // 8
        phase = epoch // shift
        if state.get("phase") != phase:
            state["phase"] = phase
            state["start"] = int(rng.integers(0, n - hot))
        w = np.full(n, 0.1 / (n - hot))
        w[state["start"]:state["start"] + hot] = 0.9 / hot
        return w
    if kind == "wobble":
        # GAP-bfs-like: sparse sampling, a hot 20% that partially changes every --shift epochs (a new
        # BFS source touches different frontier pages): 25% of the hot pages swap with cold ones.
        phase = epoch // shift
        if "hot" not in state:
            state["hot"] = np.arange(n // 5)
            state["phase"] = 0
        while state["phase"] < phase:
            state["phase"] += 1
            hot = state["hot"].copy()
            k = len(hot) // 4
            out = rng.choice(len(hot), size=k, replace=False)
            cold = np.setdiff1d(np.arange(n), hot, assume_unique=True)
            hot[out] = rng.choice(cold, size=k, replace=False)
            state["hot"] = hot
        w = np.ones(n)
        w[state["hot"]] = 3.3
        return w / w.sum()
    if kind == "sparse":
        w = np.ones(n)
        w[: n // 5] = 3.3
        return w / w.sum()
    return np.full(n, 1.0 / n)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kind", choices=["gups", "sparse", "uniform", "wobble"], required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--pages", type=int, default=524288)
    ap.add_argument("--density", type=float, default=None, help="samples per page per epoch")
    ap.add_argument("--epochs", type=int, default=300)
    ap.add_argument("--shift", type=int, default=None, help="epochs between hot-set changes (gups 100, wobble 40)")
    ap.add_argument("--epoch-ms", type=int, default=500)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    dens = a.density if a.density is not None else {"gups": 0.0069, "sparse": 0.0013, "uniform": 0.002, "wobble": 0.0013}[a.kind]
    if a.shift is None:
        a.shift = 40 if a.kind == "wobble" else 100
    rng = np.random.default_rng(a.seed)
    ens = a.epoch_ms * 1_000_000
    n = a.pages
    rec = np.dtype([("t", "<u8"), ("va", "<u8"), ("w", "<u4"), ("k", "u1"), ("pad", "u1", 3)])
    with open(a.out, "wb") as f:
        f.write(b"TIERTRC1" + struct.pack("<IIQ4Q", 1, 1, ens, 0, 0, 0, 0))
        f.write(struct.pack("<QQ", BASE, BASE + n * PAGE))
        # first-touch allocation pass, all inside the first 10% of epoch 0
        r = np.zeros(n, dtype=rec)
        r["t"] = np.linspace(0, ens // 10, n, endpoint=False).astype(np.uint64)
        r["va"] = BASE + np.arange(n, dtype=np.uint64) * PAGE
        r["w"] = 100
        f.write(r.tobytes())
        state = {}
        total = 0
        for e in range(a.epochs):
            w = profile(a.kind, n, e, a.shift, rng, state)
            k = rng.poisson(dens * n)
            pages = rng.choice(n, size=k, p=w)
            t = np.sort(rng.integers(e * ens + (ens // 10 if e == 0 else 0), (e + 1) * ens, size=k))
            r = np.zeros(k, dtype=rec)
            r["t"] = t.astype(np.uint64)
            r["va"] = BASE + pages.astype(np.uint64) * PAGE
            r["w"] = 100
            f.write(r.tobytes())
            total += k
    print(f"{a.out}: kind={a.kind} pages={n} density={dens} epochs={a.epochs} samples={total}")


if __name__ == "__main__":
    main()
