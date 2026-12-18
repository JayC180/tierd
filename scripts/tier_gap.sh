#!/bin/bash
# Testbed validation: does it matter whether memory is on node 0 (local) or node 1 (remote)?
# Runs gups with CPUs on node 0 and ALL memory bound to node 0, then to node 1, at several
# thread counts. If node 1 is not clearly slower, tiering policies cannot show a benefit with
# this workload. Run with no tierhog active.
#   bash scripts/tier_gap.sh [size_gb=8] [duration_s=20]
cd "$(dirname "$0")/.."
SIZE_GB=${1:-8}; DUR=${2:-20}
[ -x build/gups ] || { echo "build first"; exit 1; }
for hf in 0.9 0.0; do                      # 0.9 = hot set 1 GB, 0.0 = uniform over everything
  for t in 1 4 16; do
    for n in 0 1; do
      r=$(numactl --cpunodebind=0 --membind=$n build/gups --size-gb "$SIZE_GB" --hot-gb 1 \
            --hot-frac "$hf" --threads "$t" --duration "$DUR" | grep summary)
      ups=$(echo "$r" | sed -n 's/.*"updates_per_s":\([0-9.]*\).*/\1/p')
      printf 'hot_frac=%s threads=%-2s mem_on_node=%s  updates/s=%s\n' "$hf" "$t" "$n" "$ups"
    done
  done
done
