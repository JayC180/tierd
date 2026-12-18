#!/usr/bin/env python3
"""Summarise replay JSONL files: mean sampled fast share (whole run and 2nd half), promotions,
guard closures/levels.   analysis/run.sh replay_compare.py OUT.jsonl [...]"""
import json
import sys


def main():
    print(f"{'run':44} {'fshare':>7} {'fs_2nd':>7} {'promoted':>9} {'closures':>8} {'lvl_max':>7} {'lvl_end':>7}")
    for p in sys.argv[1:]:
        ep = []
        summ = {}
        for line in open(p):
            r = json.loads(line)
            if r.get("type") == "epoch":
                ep.append(r)
            elif r.get("type") == "summary":
                summ = r
        fs = [r["fast_share"] for r in ep if r["events"] > 0]
        half = fs[len(fs) // 2:]
        lv = [r.get("guard_level", 0) for r in ep]
        cl = ep[-1].get("guard_closures", 0) if ep else 0
        print(f"{p.split('/')[-1]:44} {sum(fs)/len(fs):7.3f} {sum(half)/len(half):7.3f} "
              f"{summ.get('promoted', 0):9d} {cl:8} {max(lv):7} {lv[-1] if lv else 0:7}")


if __name__ == "__main__":
    main()
