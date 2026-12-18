#!/usr/bin/env python3
"""Report figures and tables from tierd run directories.

    analysis/run.sh figures.py RESULTS_DIR [--out analysis/out] [--node-label c220g5]

Walks RESULTS_DIR for run directories (smoke_numa / run_arm / sweep / sweep_wl output), groups
repetitions of the same configuration, normalises every workload to its own baselines and writes:

  table.tsv            one row per (workload, configuration): n, median/min/max of the app metric,
                       of the fraction of the B1->B0 gap closed, migrations, events, tierd CPU
  fig_gap_closed.pdf   per workload: fraction of the B1 (first-touch) -> B0 (all-fast) gap each
                       configuration closes; dot = median, bar = min-max over repetitions
  fig_churn.pdf        per workload: pages promoted vs gap closed (cost vs benefit)
  fig_gups_timeline.pdf  GUPS throughput over time for the baselines and a few configurations
(.png copies too). Configurations are identified from config.txt or, for runs without one, from
the tierd.err build line and the directory label.

Colours are fixed per policy (topk, recency, adaptive, threshold), baselines are neutral greys.
Some colours are below 3:1 contrast on white, so every mark is direct-labelled and table.tsv is
the table view.
"""
import argparse
import json
import math
import os
import re
import statistics as st

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

INK, INK2, MUTED, GRID, AXIS = "#0b0b0b", "#52514e", "#898781", "#e1e0d9", "#c3c2b7"
POLICY_COLOR = {"topk": "#2a78d6", "recency": "#eb6834", "adaptive": "#1baf7a", "threshold": "#eda100"}
BASE_STYLE = {"b0": (INK2, "--"), "b1": (MUTED, "-"), "b2": (AXIS, ":")}
BASE_NAME = {"b0": "B0 all-fast", "b1": "B1 first-touch", "b2": "B2 AutoNUMA"}
WL_NAME = {"gups": "GUPS (8 GB, hot set moves every 50 s)", "gap-bfs": "GAP bfs (scale 26)",
           "gap-cc": "GAP cc (scale 26)", "gap-pr": "GAP pr (scale 26)", "stream": "STREAM (12 GB)",
           "redis": "Redis (16M keys)"}
HIGHER_BETTER = {"gups": True, "redis": True}  # everything else is a time: lower is better


# ---------------------------------------------------------------------------------------------
# loading
def read_kv(path):
    out = {}
    if os.path.exists(path):
        for line in open(path):
            k, sep, v = line.rstrip("\n").partition("=")
            if sep:
                out[k.strip()] = v.strip()
    return out


def gups_series(path):
    s = []
    for line in open(path):
        if line.startswith("{") and '"t"' in line:
            r = json.loads(line)
            s.append((r["t"], r["updates_per_s"] / 1e6))
    return s


def stream_iter_s(path):
    tot, n = 0.0, 0
    for line in open(path):
        m = re.match(r"^(Copy|Scale|Add|Triad):\s+\S+\s+(\S+)", line)
        if m:
            tot += float(m.group(2))
            n += 1
    return tot if n == 4 else None


def load_run(d):
    files = set(os.listdir(d))
    cfg = read_kv(os.path.join(d, "config.txt"))
    name = os.path.basename(d.rstrip("/"))
    m = re.match(r"(.+)-r(\d+)$", name)
    label = m.group(1) if m else name

    if "gups.txt" in files:
        wl = "gups"
    elif "gap-trials.txt" in files:
        wl = "gap"
    elif "stream.txt" in files:
        wl = "stream"
    elif any(f.startswith("memtier-phase") for f in files):
        wl = "redis"
    else:
        return None

    policy, params = None, {}
    err = os.path.join(d, "tierd.err")
    if os.path.exists(err):
        mm = re.search(r"policy (\S+) params:(.*)", open(err).read())
        if mm:
            policy = mm.group(1)
            params = dict(kv.split("=", 1) for kv in mm.group(2).split() if "=" in kv)

    m2 = re.match(r"run-(\w+)-(b0|b1|b2|tierd)-\d+$", name)
    arm = cfg.get("arm") or (m2.group(2) if m2 else None)
    if arm is None:
        arm = next((a for a in ("b0", "b1", "b2") if re.search(rf"(^|-){a}(-|$)", label)), None)
        if arm is None and policy == "none":
            arm = "b1" if float(cfg.get("ratio", "0.25")) < 1 else "b0"
        arm = arm or "tierd"
    if arm == "tierd" and policy in (None, "none"):
        return None  # unidentifiable (no policy recorded) or a monitoring-cost run

    r = {"dir": d, "label": label, "arm": arm, "policy": policy if arm == "tierd" else arm,
         "params": params, "workload": wl}

    # metric (primary; "higher" says which direction is better)
    if wl == "gups":
        s = gups_series(os.path.join(d, "gups.txt"))
        if not s:
            return None
        tmax = s[-1][0]
        r["series"] = s
        r["value"] = st.mean(v for t, v in s if t > tmax - 20)          # steady state
        r["value_avg"] = st.mean(v for t, v in s)
        r["metric"] = "M updates/s (last 20 s)"
    elif wl == "gap":
        trials = [float(x) for x in open(os.path.join(d, "gap-trials.txt")).read().split()]
        if not trials:
            return None
        h = len(trials) // 2
        r["value"] = st.mean(trials[h:])
        r["metric"] = "s per trial (last half)"
        kern = cfg.get("gap_kernel")
        if not kern:  # runs before config.txt existed: pr trials take seconds; bfs trials vary
            cv = st.pstdev(trials) / st.mean(trials)  # (random sources), cc trials are flat
            kern = "pr" if r["value"] > 5 else ("bfs" if cv > 0.03 else "cc")
        r["workload"] = f"gap-{kern}"
    elif wl == "stream":
        v = stream_iter_s(os.path.join(d, "stream.txt"))
        if v is None:
            return None
        r["value"] = v
        r["metric"] = "s per STREAM iteration"
    else:
        mk = read_kv(os.path.join(d, "metrics.txt"))
        if "primary" not in mk:
            return None
        r["value"] = float(mk["primary"])
        r["metric"] = mk.get("primary_name", "ops/s")

    j = os.path.join(d, "run.jsonl")
    if os.path.exists(j):
        for line in open(j):
            if '"type":"summary"' in line:
                s = json.loads(line)
                r.update(events=s["events"], promoted=s["promoted"], cpu=s["cpu_user_s"] + s["cpu_sys_s"])

    # workload variant: fast-tier ratio (not for B0, which is all-fast) and non-default GUPS knobs
    tags = []
    if wl == "gups":
        hot, shift, dur = (float(cfg.get(k, d)) for k, d in (("hot_gb", 1.0), ("shift_s", 50), ("duration_s", 150)))
        if abs(hot - 1.0) > 1e-6:
            tags.append(f"hot{hot:g}GB")
        if shift != 50:
            tags.append(f"shift{shift:g}s")
        if dur != 150 and shift == 50 and abs(hot - 1.0) < 1e-6:
            tags.append(f"{dur:g}s")
    r["wl_base"] = r["workload"] + ("".join(f" {t}" for t in tags))
    ratio = float(cfg.get("ratio", "0.25"))
    if arm != "b0" and abs(ratio - 0.25) > 1e-6:
        tags.append(f"1/{round(1 / ratio)}" if ratio < 1 else f"{ratio:g}")
    r["workload"] = r["workload"] + ("".join(f" {t}" for t in tags))

    # configuration key + display name
    if arm == "tierd":
        p = dict(params)
        period = cfg.get("period") or p.get("sample_scale", "?")
        p.pop("sample_scale", None)
        signal = cfg.get("signal") or ("pebs-lat" if "pebslat" in label else "abit" if "abit" in label else "pebs")
        guard = p.pop("guard", "0") not in ("0", "false", "no", "off")
        if policy == "topk" and p.get("min_score") == "0.2":
            p.pop("min_score")  # our de-facto topk setting; only show deviations
        extras = " ".join(f"{k}={v}" for k, v in sorted(p.items()))
        r["config"] = f"{policy} {signal}/{period}" + (f" {extras}" if extras else "") + \
                      (" +guard" if guard and policy != "adaptive" else "")
        r["guard"] = guard or policy == "adaptive"
    else:
        r["config"] = BASE_NAME[arm]
        r["guard"] = False
    return r


def load_all(root, exclude=None):
    runs = []
    for dp, dn, fn in os.walk(root):
        if exclude and re.search(exclude, dp.replace(os.sep, "/")):
            continue
        if any(f in fn for f in ("gups.txt", "gap-trials.txt", "stream.txt")) or \
           any(f.startswith("memtier-phase") for f in fn):
            r = load_run(dp)
            if r:
                runs.append(r)
    return runs


# ---------------------------------------------------------------------------------------------
# aggregation
def closed(r, b0, b1):
    """Fraction of the B1 -> B0 gap closed by run r (0 = first-touch, 1 = all-fast, < 0 = harm).
    None when B1 is not worse than B0 (STREAM at 1/2: split placement uses both nodes' bandwidth)."""
    if b0 is None or b1 is None or b0 == b1:
        return None
    if abs(b0 - b1) < 0.03 * abs(b0):
        return None  # gap too small for a fraction to mean anything (Redis: 1%)
    higher = r["workload"].startswith(("gups", "redis"))
    if (b0 - b1 > 0) != higher:
        return None
    return (r["value"] - b1) / (b0 - b1)  # same formula for both directions (signs cancel)


def aggregate(runs):
    base = {}
    for wl in {r["workload"] for r in runs}:
        for a in ("b0", "b1"):
            v = [r["value"] for r in runs if r["workload"] == wl and r["arm"] == a]
            base[(wl, a)] = st.median(v) if v else None
    b0s = {}  # B0 is all-fast: shared across fast-tier ratios, separate per GUPS variant
    for w in {r["wl_base"] for r in runs}:
        v = [r["value"] for r in runs if r["wl_base"] == w and r["arm"] == "b0"]
        b0s[w] = st.median(v) if v else None
    for r in runs:
        base[(r["workload"], "b0")] = b0s.get(r["wl_base"])
        r["closed"] = closed(r, b0s.get(r["wl_base"]), base.get((r["workload"], "b1")))
    groups = {}
    for r in runs:
        groups.setdefault((r["workload"], r["config"]), []).append(r)
    rows = []
    for (wl, cfg), rs in sorted(groups.items()):
        vals = [x["value"] for x in rs]
        cl = [x["closed"] for x in rs if x["closed"] is not None]
        row = {"workload": wl, "config": cfg, "arm": rs[0]["arm"], "policy": rs[0]["policy"],
               "guard": rs[0]["guard"], "n": len(rs), "metric": rs[0]["metric"],
               "median": st.median(vals), "min": min(vals), "max": max(vals),
               "closed_med": st.median(cl) if cl else None, "closed_min": min(cl) if cl else None,
               "closed_max": max(cl) if cl else None}
        for k in ("promoted", "events", "cpu"):
            v = [x[k] for x in rs if k in x]
            row[k] = st.median(v) if v else None
        row["runs"] = rs
        rows.append(row)
    return rows, base


def write_table(rows, path):
    cols = ["workload", "config", "n", "metric", "median", "min", "max", "closed_med", "closed_min",
            "closed_max", "promoted", "events", "cpu"]
    with open(path, "w") as f:
        f.write("\t".join(cols) + "\n")
        for r in rows:
            out = []
            for c in cols:
                v = r[c]
                if v is None:
                    out.append("-")
                elif isinstance(v, float):
                    out.append(f"{v:.3f}" if c.startswith("closed") else f"{v:.4g}")
                else:
                    out.append(str(v))
            f.write("\t".join(out) + "\n")


# ---------------------------------------------------------------------------------------------
# figures
def style(ax):
    ax.set_facecolor("white")
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(AXIS)
    ax.tick_params(colors=INK2, labelsize=8, length=3)
    ax.grid(True, color=GRID, linewidth=0.6)
    ax.set_axisbelow(True)


def color_of(policy):
    return POLICY_COLOR.get(policy, INK2)


def save(fig, out, name):
    for ext in ("pdf", "png"):
        fig.savefig(os.path.join(out, f"{name}.{ext}"), dpi=200, bbox_inches="tight", facecolor="white")
    plt.close(fig)


def fig_gap_closed(rows, out, title_suffix):
    wls = [w for w in WL_NAME if any(r["workload"] == w and r["arm"] == "tierd" and r["closed_med"] is not None
                                     for r in rows)]
    if not wls:
        return None
    per = {w: sorted([r for r in rows if r["workload"] == w and r["arm"] == "tierd" and r["closed_med"] is not None],
                     key=lambda r: r["closed_med"]) for w in wls}
    heights = [max(2, len(per[w])) * 0.28 + 0.7 for w in wls]
    lo = min(-0.25, min(r["closed_min"] for w in wls for r in per[w]) - 0.05)
    hi = max(1.05, max(r["closed_max"] for w in wls for r in per[w]) + 0.05)
    fig, axes = plt.subplots(len(wls), 1, figsize=(6.4, sum(heights)), sharex=True,
                             gridspec_kw={"height_ratios": heights})
    axes = [axes] if len(wls) == 1 else list(axes)
    for ax, w in zip(axes, wls):
        style(ax)
        ax.grid(False, axis="y")
        rs = per[w]
        for x, lab in ((0.0, "B1"), (1.0, "B0")):
            ax.axvline(x, color=MUTED if x == 0 else INK2, linewidth=1.0, linestyle="-" if x == 0 else "--",
                       zorder=1)
        for i, r in enumerate(rs):
            c = color_of(r["policy"])
            if r["n"] > 1:
                ax.plot([r["closed_min"], r["closed_max"]], [i, i], color=c, linewidth=2, solid_capstyle="round",
                        zorder=2)
            ax.plot(r["closed_med"], i, "o", markersize=6.5, color=c, markeredgecolor="white",
                    markeredgewidth=1.0, zorder=3)
            ax.annotate(f'{r["closed_med"]:+.2f}' + (f'  (n={r["n"]})' if r["n"] > 1 else ""),
                        (max(r["closed_med"], r["closed_max"]), i), xytext=(6, 0), textcoords="offset points",
                        va="center", fontsize=7, color=INK2)
        ax.set_yticks(range(len(rs)))
        ax.set_yticklabels([r["config"] for r in rs], fontsize=7.5, color=INK)
        ax.set_ylim(-0.7, len(rs) - 0.3)
        b = [r for r in rows if r["workload"] == w and r["arm"] in ("b0", "b1")]
        bl = ", ".join(f'{r["config"].split()[0]} {r["median"]:.4g}' for r in sorted(b, key=lambda r: r["arm"]))
        ax.set_title(f"{WL_NAME[w]}   [{bl}; {b[0]['metric'] if b else ''}]", fontsize=8.5, color=INK,
                     loc="left")
    axes[-1].set_xlim(lo, hi)
    axes[-1].set_xlabel("fraction of the B1 (first-touch) → B0 (all-fast) gap closed   (< 0 = worse than "
                        "first-touch)", fontsize=8, color=INK2)
    fig.suptitle(f"How much of the tiering gap each configuration recovers{title_suffix}", fontsize=10,
                 color=INK, x=0.02, ha="left", y=1.0)
    fig.tight_layout()
    save(fig, out, "fig_gap_closed")
    return "fig_gap_closed"


def place_labels(ax, pts, fontsize=6.5):
    """Direct labels next to scatter points, avoiding overlaps (greedy, in display pixels)."""
    fig = ax.figure
    fig.canvas.draw()
    taken = []
    px_per_pt = fig.dpi / 72.0
    h = fontsize * 1.25 * px_per_pt
    for x, y, text in sorted(pts, key=lambda p: (-p[1], p[0])):
        X, Y = ax.transData.transform((x, y))
        w = len(text) * fontsize * 0.55 * px_per_pt
        for dx, dy, ha in ((5, 3, "left"), (5, -11, "left"), (-5, 3, "right"), (-5, -11, "right"),
                           (5, 12, "left"), (5, -20, "left"), (-5, 12, "right"), (-5, -20, "right")):
            x0 = X + dx * px_per_pt - (w if ha == "right" else 0)
            y0 = Y + dy * px_per_pt
            box = (x0, y0, x0 + w, y0 + h)
            if not any(b[0] < box[2] and box[0] < b[2] and b[1] < box[3] and box[1] < b[3] for b in taken):
                break
        taken.append(box)
        ax.annotate(text, (x, y), xytext=(dx, dy), textcoords="offset points", ha=ha, va="bottom",
                    fontsize=fontsize, color=INK2)


def fig_churn(rows, out, title_suffix):
    wls = [w for w in WL_NAME if any(r["workload"] == w and r["arm"] == "tierd" and r.get("promoted")
                                     and r["closed_med"] is not None for r in rows)]
    if not wls:
        return None
    fig, axes = plt.subplots(1, len(wls), figsize=(3.3 * len(wls), 3.2), sharey=False)
    axes = [axes] if len(wls) == 1 else list(axes)
    for ax, w in zip(axes, wls):
        style(ax)
        rs = [r for r in rows if r["workload"] == w and r["arm"] == "tierd" and r.get("promoted")
              and r["closed_med"] is not None]
        ax.axhline(0, color=MUTED, linewidth=1.0)
        ax.axhline(1, color=INK2, linewidth=1.0, linestyle="--")
        for r in rs:
            c = color_of(r["policy"])
            hollow = r["guard"] and r["policy"] != "adaptive"
            ax.plot(r["promoted"], r["closed_med"], "o", markersize=7, color=c,
                    markerfacecolor="white" if hollow else c, markeredgewidth=1.6 if hollow else 1.0,
                    markeredgecolor=c if hollow else "white", zorder=3)
        ax.set_xscale("log")
        lo_y = min(-0.1, min(r["closed_med"] for r in rs) - 0.1)
        ax.set_ylim(lo_y, 1.08)
        place_labels(ax, [(r["promoted"], r["closed_med"],
                           r["config"].replace("pebs-lat", "lat").replace("pebs/", "").replace(" +guard", "+g"))
                          for r in rs])
        ax.set_title(WL_NAME[w], fontsize=8.5, color=INK, loc="left")
        ax.set_xlabel("pages promoted per run (log)", fontsize=8, color=INK2)
    axes[0].set_ylabel("fraction of B1→B0 gap closed", fontsize=8, color=INK2)
    handles = [plt.Line2D([], [], marker="o", linestyle="", color=c, markeredgecolor="white", markersize=7, label=p)
               for p, c in POLICY_COLOR.items() if any(r["policy"] == p for r in rows)]
    handles.append(plt.Line2D([], [], marker="o", linestyle="", color=INK2, markerfacecolor="white",
                              markersize=7, label="+guard (hollow)"))
    fig.legend(handles=handles, loc="upper right", fontsize=7.5, frameon=False, ncol=len(handles))
    fig.suptitle(f"Migration volume vs benefit{title_suffix}", fontsize=10, color=INK, x=0.02, ha="left")
    fig.tight_layout(rect=(0, 0, 1, 0.93))
    save(fig, out, "fig_churn")
    return "fig_churn"


def fig_gups_timeline(runs, out, title_suffix, max_configs=4):
    g = [r for r in runs if r["workload"] == "gups" and "series" in r]
    if not g:
        return None
    pick = []
    for a in ("b0", "b1"):
        b = [r for r in g if r["arm"] == a]
        if b:
            pick.append(b[0])
    pref = ["adaptive pebs/5003", "topk pebs/5003", "adaptive pebs/1009", "topk pebs/1009 +guard",
            "recency pebs/1009", "topk pebs/1009"]
    have = {}
    for r in g:
        if r["arm"] == "tierd":
            have.setdefault(r["config"], r)
    chosen = [have[c] for c in pref if c in have][:max_configs]
    pick += chosen
    fig, ax = plt.subplots(figsize=(6.4, 3.0))
    style(ax)
    tmax = max(r["series"][-1][0] for r in pick)
    for x in range(50, int(tmax), 50):
        ax.axvline(x, color=GRID, linewidth=1.2, zorder=0)
        ax.annotate("hot set moves", (x, 1.0), xycoords=("data", "axes fraction"), xytext=(2, -10),
                    textcoords="offset points", fontsize=6.5, color=MUTED)
    used = set()
    for r in pick:
        xs = [t for t, _ in r["series"]][:-1]   # last second is a partial shutdown sample
        ys = [v for _, v in r["series"]][:-1]
        if r["arm"] in BASE_STYLE:
            c, ls = BASE_STYLE[r["arm"]]
            lw = 1.4
        else:
            c, ls = color_of(r["policy"]), ("--" if r["guard"] and r["policy"] != "adaptive" else "-")
            lw = 1.6
        ax.plot(xs, ys, color=c, linestyle=ls, linewidth=lw, label=r["config"])
        # direct label at the right end, nudged to avoid exact overlaps
        y = ys[-1]
        while any(abs(y - u) < 3.5 for u in used):
            y -= 3.5
        used.add(y)
        ax.annotate(r["config"], (xs[-1], y), xytext=(4, 0), textcoords="offset points", va="center",
                    fontsize=6.5, color=INK2)
    ax.set_xlabel("time since GUPS start (s)", fontsize=8, color=INK2)
    ax.set_ylabel("M updates/s", fontsize=8, color=INK2)
    ax.legend(fontsize=7, frameon=False, loc="lower left", ncol=2)
    ax.set_title(f"GUPS throughput over time (25% fast tier){title_suffix}", fontsize=10, color=INK, loc="left")
    fig.tight_layout()
    save(fig, out, "fig_gups_timeline")
    return "fig_gups_timeline"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root", nargs="+", help="one or more results directories")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out"))
    ap.add_argument("--node-label", default="", help="e.g. 'c220g5' — appended to titles")
    ap.add_argument("--exclude", default=None,
                    help="regex on run-directory paths to skip (superseded settings, e.g. old headroom)")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    runs = [r for root in a.root for r in load_all(root, a.exclude)]
    rows, base = aggregate(runs)
    write_table(rows, os.path.join(a.out, "table.tsv"))
    suffix = f" — {a.node_label}" if a.node_label else ""
    made = [f for f in (fig_gap_closed(rows, a.out, suffix), fig_churn(rows, a.out, suffix),
                        fig_gups_timeline(runs, a.out, suffix)) if f]
    print(f"{len(runs)} runs, {len(rows)} configurations -> {a.out}/table.tsv, " +
          ", ".join(f"{m}.pdf/.png" for m in made))
    missing = sorted({w for (w, arm), v in base.items() if v is None})
    if missing:
        print("no B0/B1 baseline (gap-closed not computed) for: " + ", ".join(missing))


if __name__ == "__main__":
    main()
