#!/bin/bash
# Testbed characterization (~10 min): what the machine is and how its two tiers behave, measured directly.
#   sudo bash scripts/testbed_char.sh        (stock boot, nothing else running, no tierhog balloon)
# Output: char-MMDD-HHMM/
#   sysinfo.txt        CPU, caches, NUMA layout, zones/watermarks, DIMMs, kernel knobs
#   memlat_node0.txt   dependent-load latency vs buffer size, CPU on node 0, memory on node 0 (local)
#   memlat_node1.txt   same with memory on node 1 (remote): the latency ratio of the two tiers
#   stream_bw.txt      STREAM bandwidth (10 threads on node 0) with memory local / remote / interleaved
#   selftest/          hwprof.sh collectors run for ~12 s: proves the counters used by PERF_STAT=1 runs work
set -u
cd "$(dirname "$0")/.."
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -x build/memlat ] || { echo "build/memlat missing: cmake -S . -B build && cmake --build build -j"; exit 1; }
pgrep -x tierhog >/dev/null && { echo "tierhog is running: stop it first (it would distort node 0)"; exit 1; }
OWNER=${SUDO_USER:-root}
OWNER_HOME=$(getent passwd "$OWNER" | cut -d: -f6)
if [ -d /mydata ] && [ -w /mydata ]; then DATA=/mydata/tiering; else DATA="$OWNER_HOME/tiering-data"; fi
DATA=${TIER_DATA:-$DATA}
OUT=${OUT:-char-$(date +%m%d-%H%M)}
mkdir -p "$OUT"
CPUS0=$(cat /sys/devices/system/node/node0/cpulist)
CPU0=$(echo "$CPUS0" | cut -d, -f1 | cut -d- -f1)
NCPUS=$(echo "$CPUS0" | tr ',' '\n' | awk -F- '{n += ($2 != "" ? $2-$1+1 : 1)} END{print n}')
THREADS=$(( NCPUS / 2 ))   # one per physical core, as in run_arm.sh
echo "== testbed characterization -> $OUT (node-0 CPUs $CPUS0, latency on CPU $CPU0, bandwidth with $THREADS threads)"

# ---- 1. what the machine is ------------------------------------------------------------------
{
  echo "== date: $(date -u +%FT%TZ)   host: $(hostname)"
  echo "== kernel: $(uname -r)   cmdline: $(cat /proc/cmdline)"
  echo; echo "== lscpu"; lscpu
  echo; echo "== caches (lscpu -C)"; lscpu -C 2>/dev/null
  echo; echo "== numactl -H"; numactl -H
  echo; echo "== per-node memory"
  for n in /sys/devices/system/node/node[0-9]*; do echo "-- $(basename "$n")"; head -5 "$n/meminfo"; done
  echo; echo "== node 0 zones: present/managed pages, watermarks, lowmem protection"
  awk '/^Node 0, zone/{p=1} /^Node 1, zone/{p=0} p && /zone|present|managed|min |low |high |protection/' /proc/zoneinfo
  echo; echo "== kernel knobs"
  for f in /sys/kernel/mm/transparent_hugepage/enabled /proc/sys/kernel/numa_balancing \
           /sys/kernel/mm/numa/demotion_enabled /proc/sys/kernel/nmi_watchdog /proc/sys/kernel/perf_event_paranoid \
           /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor /sys/devices/system/cpu/intel_pstate/no_turbo; do
    printf '%-58s %s\n' "$f" "$(cat "$f" 2>/dev/null)"
  done
  echo; echo "== DIMMs (dmidecode -t memory)"
  dmidecode -t memory 2>/dev/null | grep -E '^\s+(Size|Locator|Type|Speed|Configured Memory Speed|Rank):'
} > "$OUT/sysinfo.txt" 2>&1
grep -E 'Model name|^L1d|^L2|^L3|NUMA node[0-9]' "$OUT/sysinfo.txt" | head -8

# ---- 2. latency: local vs remote, every cache level ----------------------------------------------
# Sizes in KB: inside L1 (32K) / L2 (1M) / L3 (13.75M) / DRAM, up to 4 GB (TLB reach matters with 4 KB pages).
SIZES="16 32 64 256 512 1024 4096 8192 16384 32768 65536 262144 1048576 4194304"
for n in 0 1; do
  echo "== latency, memory on node $n"
  numactl --physcpubind="$CPU0" --membind="$n" build/memlat $SIZES | tee "$OUT/memlat_node$n.txt"
done
paste <(sed 's/.*size_kb=\([0-9]*\).*ns_per_load=\([0-9.]*\).*/\1 \2/' "$OUT/memlat_node0.txt") \
      <(sed 's/.*ns_per_load=\([0-9.]*\).*/\1/' "$OUT/memlat_node1.txt") \
  | awk 'BEGIN{print "size_kb local_ns remote_ns remote/local"} {printf "%s %s %s %.2f\n", $1, $2, $3, $3/$2}' \
  | tee "$OUT/memlat_summary.txt" | column -t

# ---- 3. bandwidth: local vs remote vs interleaved ---------------------------------------------
bin="$DATA/stream-12g-n20"
if [ ! -x "$bin" ] && [ -f "$DATA/stream.c" ]; then
  n=$(awk 'BEGIN{printf "%d", 12*1073741824/3/8}')
  gcc -O3 -fopenmp -mcmodel=medium -DSTREAM_ARRAY_SIZE="$n" -DNTIMES=20 "$DATA/stream.c" -o "$bin"
fi
if [ -x "$bin" ]; then
  : > "$OUT/stream_bw.txt"
  for mem in "--membind=0" "--membind=1" "--interleave=0,1"; do
    echo "== STREAM 12 GB, $THREADS threads on node 0, memory $mem" | tee -a "$OUT/stream_bw.txt"
    numactl --cpunodebind=0 $mem env OMP_NUM_THREADS="$THREADS" "$bin" 2>&1 \
      | grep -E '^(Copy|Scale|Add|Triad):' | tee -a "$OUT/stream_bw.txt"
  done
else
  echo "no STREAM source at $DATA/stream.c (sudo bash scripts/build_extras.sh): bandwidth skipped" | tee "$OUT/stream_bw.txt"
fi

# ---- 4. counter self-test (the collectors PERF_STAT=1 runs use) -----------------------------
echo "== counter self-test (~12 s)"
mkdir -p "$OUT/selftest"
PERF_STAT=1
source scripts/hwprof.sh
hw_start "$OUT/selftest" $$ 1
sleep 12
hw_stop
ok=1
for e in cycles instructions l3miss_local_dram l3miss_remote_dram stalls_l3_miss stalls_total dtlb_load_walks; do
  line=$(grep -m1 ",$e" "$OUT/selftest/perf_core.csv" 2>/dev/null)
  if [ -z "$line" ] || echo "$line" | grep -q 'not supported\|not counted'; then echo "  FAIL core event $e"; ok=0
  else echo "  ok   core event $e"; fi
done
if grep -q 'cas_count_read' "$OUT/selftest/perf_imc.csv" 2>/dev/null && ! grep -q 'not supported' "$OUT/selftest/perf_imc.csv"; then
  echo "  ok   memory-controller counters (per socket: $(grep -c cas_count_read "$OUT/selftest/perf_imc.csv") lines)"
else echo "  FAIL memory-controller counters"; ok=0; fi
[ -s "$OUT/selftest/hw_errors.txt" ] && { echo "  perf errors:"; sed 's/^/    /' "$OUT/selftest/hw_errors.txt" | head -5; }
[ "$ok" = 1 ] && echo "== self-test passed" || echo "== self-test FAILED: PERF_STAT runs will lack some counters (performance numbers are unaffected)"
echo "results in $OUT/"
