#!/usr/bin/env python3
"""Median and range per label, recomputed from the batches' summary.tsv files.

    analysis/run.sh claims.py [--ref LABEL] BATCH_DIR [BATCH_DIR ...]

GUPS batches (sweep-*): metric = avg_Mups (whole run) and last20s_Mups. Workload batches (sweepwl-*): metric =
primary (GAP s/trial, STREAM s/iter: lower is better; Redis ops/s: higher is better).
With --ref, each label also gets its median change vs the reference label's median (same metric), and "sep"
says whether the two sets of reps do not overlap at all (every rep better / every rep worse).
Labels are matched exactly; give several batch dirs to pool reps of the same label.
"""
import csv
import os
import statistics
import sys


def load(dirs):
    rows = {}
    for d in dirs:
        p = os.path.join(d, "summary.tsv")
        if not os.path.exists(p):
            continue
        for r in csv.DictReader(open(p), delimiter="\t"):
            lab = r["label"]
            if "avg_Mups" in r:
                vals = (r["avg_Mups"], r["last20s_Mups"])
                name = ("avg_Mups", "last20s_Mups")
            else:
                vals = (r["primary"], r.get("secondary", ""))
                name = (r.get("primary_name", "primary"), "secondary")
            try:
                v = tuple(float(x) if x not in ("", "-") else None for x in vals)
            except ValueError:
                continue
            e = rows.setdefault(lab, {"name": name, "v": [], "src": set()})
            e["v"].append(v)
            e["src"].add(os.path.basename(os.path.normpath(d)))
    return rows


def main(argv):
    ref = None
    if "--ref" in argv:
        i = argv.index("--ref")
        ref = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    if not argv:
        print(__doc__)
        return 1
    rows = load(argv)
    print("label\tn\tmetric\tmedian\tmin\tmax\tvs_ref\tsep\tmetric2_median\tbatches")
    refv = [v[0] for v in rows[ref]["v"]] if ref and ref in rows else None
    for lab in sorted(rows):
        e = rows[lab]
        a = [v[0] for v in e["v"] if v[0] is not None]
        b = [v[1] for v in e["v"] if v[1] is not None]
        if not a:
            continue
        med = statistics.median(a)
        vs = sep = ""
        if refv:
            rm = statistics.median(refv)
            vs = f"{100 * (med / rm - 1):+.1f}%"
            sep = "below" if max(a) < min(refv) else "above" if min(a) > max(refv) else "overlap"
        print(f"{lab}\t{len(a)}\t{e['name'][0]}\t{med:.4g}\t{min(a):.4g}\t{max(a):.4g}\t{vs}\t{sep}\t"
              f"{statistics.median(b):.4g}\t{','.join(sorted(e['src']))}" if b else
              f"{lab}\t{len(a)}\t{e['name'][0]}\t{med:.4g}\t{min(a):.4g}\t{max(a):.4g}\t{vs}\t{sep}\t-\t{','.join(sorted(e['src']))}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
