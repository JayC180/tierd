#!/bin/bash
# Where does the fast-tier cap really end? (testbed check for the balloon formula leave = ratio x RSS + HEADROOM_MB)
# For each headroom H: tierhog leaves 2048+H MB free on node 0 (as for an 8 GB workload at 1/4), then an 8 GB gups
# table is first-touched with numactl --cpunodebind=0 --preferred=0, exactly as in a GUPS B1 run (gups waits for a
# start file that never comes, so it only allocates). Records how many of its pages landed on node 0, node 0's free
# memory per zone at that moment, and the zone watermarks / lowmem reserves that decide where allocations spill.
#   sudo bash scripts/headroom_check.sh ["H list" = "0 200 400 500 600 800 1000"]      -> headroom-MMDD-HHMM/
# summary.tsv: H leave_mb hog_free_mb n0_mb n1_mb n0_minus_cap_mb free_mb normal_free_mb dma32_free_mb dma_free_mb
# Expectation: n0 = 2048 + H - F, with F = memory the workload can never get on node 0 (watermarks, DMA32 reserve).
set -u
cd "$(dirname "$0")/.."
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
for b in gups tierhog; do [ -x "build/$b" ] || { echo "missing build/$b"; exit 1; }; done
pgrep -x tierhog >/dev/null && { echo "tierhog already running"; exit 1; }
HS=${1:-"0 200 400 500 600 800 1000"}
CAP=2048
OUT=${OUT:-headroom-$(date +%m%d-%H%M)}
mkdir -p "$OUT"
bash scripts/setup_tiers.sh static > "$OUT/setup.txt" 2>&1
zone_free() {  # free MB of node 0's Normal, DMA32, DMA zones
  awk '/^Node 0, zone/{z=$4} /^Node 1, zone/{z=""} z!="" && /^ +pages free/{f[z]=$3}
       END{printf "%d\t%d\t%d", f["Normal"]*4/1024, f["DMA32"]*4/1024, f["DMA"]*4/1024}' /proc/zoneinfo
}
node_free() { awk '/MemFree/{print int($4/1024)}' /sys/devices/system/node/node0/meminfo; }
awk '/^Node 0, zone/{p=1} /^Node 1, zone/{p=0} p && /zone|managed|min |low |high |protection/' /proc/zoneinfo > "$OUT/zones.txt"
printf 'H\tleave_mb\thog_free_mb\tn0_mb\tn1_mb\tn0_minus_cap_mb\tfree_mb\tnormal_free_mb\tdma32_free_mb\tdma_free_mb\n' > "$OUT/summary.tsv"
for H in $HS; do
  LEAVE=$((CAP + H)); d="$OUT/h$H"; mkdir -p "$d"
  sync; echo 3 > /proc/sys/vm/drop_caches
  build/tierhog --node 0 --leave-mb "$LEAVE" > "$d/hog.txt" 2>&1 &
  HOG=$!
  for _ in $(seq 1 600); do grep -q HOGGING "$d/hog.txt" && break; sleep 1; done
  hogfree=$(sed -n 's/.*free_mb=\([0-9]*\).*/\1/p' "$d/hog.txt")
  echo "before $(date +%T) free=$(node_free) zones(normal,dma32,dma)=$(zone_free | tr '\t' ,)" > "$d/state.txt"
  numactl --cpunodebind=0 --preferred=0 build/gups --size-gb 8 --hot-gb 1 --threads 16 --duration 1 \
    --start-file "$d/never" > "$d/gups.txt" 2>&1 &
  G=$!
  for _ in $(seq 1 300); do grep -q READY "$d/gups.txt" && break; sleep 1; done
  sleep 2
  numastat -p "$G" > "$d/numastat.txt" 2>&1
  zf=$(zone_free); nf=$(node_free)
  echo "after  $(date +%T) free=$nf zones(normal,dma32,dma)=$(echo "$zf" | tr '\t' ,)" >> "$d/state.txt"
  grep -E "^Node 0, zone|pages free|nr_free_pages" /proc/zoneinfo | head -12 >> "$d/state.txt"
  read -r n0 n1 < <(awk '/^Total/{print int($2), int($3)}' "$d/numastat.txt")
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$H" "$LEAVE" "$hogfree" "$n0" "$n1" "$((n0 - CAP))" "$nf" "$zf" >> "$OUT/summary.tsv"
  kill "$G" 2>/dev/null; wait "$G" 2>/dev/null
  kill "$HOG" 2>/dev/null; wait "$HOG" 2>/dev/null
  sleep 3
done
column -t -s "$(printf '\t')" "$OUT/summary.tsv"
echo "results in $OUT/"
