#!/bin/bash
# How the slow tier changes with load on node 1 (testbed knob for "a slower slow tier", scripts/slowhog.sh).
# For each SLOW_HOG level N: memlat (one CPU on node 0, memory local / remote) and GUPS (16 threads, 8 GB, 20 s, memory
# local / remote), with N STREAM threads loading node 1's memory controller.
#   sudo bash scripts/tier_curve.sh ["levels" = "0 2 5 10"]        -> tiercurve-MMDD-HHMM/summary.tsv
# With OFFLINE=1 the same is measured with node 1's CPUs taken offline (no hog; levels ignored), then brought back:
# tests why remote memory is cheaper in the kernel-tiering boot, where node 1 has no CPUs.
set -u
cd "$(dirname "$0")/.."
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
for b in memlat gups; do [ -x "build/$b" ] || { echo "missing build/$b"; exit 1; }; done
LEVELS=${1:-"0 2 5 10"}
OUT=${OUT:-tiercurve-$(date +%m%d-%H%M)}
mkdir -p "$OUT"
source scripts/slowhog.sh
SIZES="65536 262144 4194304"
N1CPUS=$(cat /sys/devices/system/node/node1/cpulist)
expand() { echo "$1" | tr ',' '\n' | awk -F- '{if ($2=="") print $1; else for (i=$1;i<=$2;i++) print i}'; }
cpus_online() { for c in $(expand "$N1CPUS"); do echo "$1" > /sys/devices/system/cpu/cpu$c/online; done; }
trap 'slowhog_stop; [ "${OFFLINE:-0}" = 1 ] && cpus_online 1' EXIT

measure() {  # tag
  local tag=$1 m0 m1 g0 g1
  numactl --physcpubind=0 --membind=0 build/memlat $SIZES > "$OUT/$tag-memlat0.txt"
  numactl --physcpubind=0 --membind=1 build/memlat $SIZES > "$OUT/$tag-memlat1.txt"
  for n in 0 1; do
    numactl --cpunodebind=0 --membind=$n build/gups --size-gb 8 --hot-gb 1 --hot-frac 0.9 --threads 16 --duration 20 \
      | grep summary > "$OUT/$tag-gups$n.txt"
  done
  m0=$(awk -F'ns_per_load=' '{split($2,a," "); printf "%s ", a[1]}' "$OUT/$tag-memlat0.txt")
  m1=$(awk -F'ns_per_load=' '{split($2,a," "); printf "%s ", a[1]}' "$OUT/$tag-memlat1.txt")
  g0=$(sed -n 's/.*"updates_per_s":\([0-9.]*\).*/\1/p' "$OUT/$tag-gups0.txt")
  g1=$(sed -n 's/.*"updates_per_s":\([0-9.]*\).*/\1/p' "$OUT/$tag-gups1.txt")
  printf '%s\t%s\t%s\t%s\t%s\n' "$tag" "$m0" "$m1" "$g0" "$g1" >> "$OUT/summary.tsv"
}

printf 'tag\tlocal_ns(64M 256M 4G)\tremote_ns(64M 256M 4G)\tgups_local\tgups_remote\n' > "$OUT/summary.tsv"
bash scripts/setup_tiers.sh static > "$OUT/setup.txt" 2>&1
if [ "${OFFLINE:-0}" = 1 ]; then
  measure node1-online
  cpus_online 0; echo "node 1 cpus now: '$(cat /sys/devices/system/node/node1/cpulist)'" >> "$OUT/setup.txt"
  measure node1-offline
  cpus_online 1; echo "node 1 cpus back: '$(cat /sys/devices/system/node/node1/cpulist)'" >> "$OUT/setup.txt"
else
  for N in $LEVELS; do
    SLOW_HOG=$N slowhog_start "$OUT/" > /dev/null 2>&1 || true
    [ "$N" -gt 0 ] && mv "$OUT/slowhog.txt" "$OUT/hog$N-slowhog.txt" 2>/dev/null
    measure "hog$N"
    slowhog_stop
  done
fi
column -t -s "$(printf '\t')" "$OUT/summary.tsv"
echo "results in $OUT/"
