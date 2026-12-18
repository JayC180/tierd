#!/bin/bash
# One experiment arm on one workload (redis | gap | stream), with the fast tier capped by tierhog.
#   sudo bash scripts/run_arm.sh WORKLOAD ARM [FAST_RATIO=0.25]
#     ARM: b0 (all fast, no hog) | b1 (static first-touch) | b2 (stock AutoNUMA) | b3 (kernel tiering mode, needs scripts/tier_online.sh) | tierd
#          | b4 (DAMON migrate_hot/cold, scripts/damon_tier.sh; -damon kernel + tier_online.sh)
#          | bslow (all memory on node 1, CPUs on node 0, no hog: the workload's whole tier sensitivity; opt-in, testbed check)
#   env: POLICY=topk SIGNAL=pebs PERIOD=5003 EXTRA="--param min_score=0.2" OUT=dir
#        REDIS_KEYS REDIS_VALUE REDIS_PHASES REDIS_PHASE_S  GAP_KERNEL GAP_SCALE GAP_TRIALS  STREAM_GB
# Run ARM=b0 first for a workload: it records the measured RSS (results/rss/<key>.gb) that the
# other arms use to size the fast tier.
# Output: $OUT/{metrics.txt,run.jsonl,tierd.err,...}. metrics.txt has primary=... (higher/lower noted).
set -u
cd "$(dirname "$0")/.."
WL=${1:?usage: run_arm.sh WORKLOAD ARM [RATIO]}; ARM=${2:?}; RATIO=${3:-0.25}
POLICY=${POLICY:-topk}; SIGNAL=${SIGNAL:-pebs}; PERIOD=${PERIOD:-5003}; EXTRA=${EXTRA:-}
OUT=${OUT:-run-$WL-$ARM-$(date +%H%M%S)}
HEADROOM_MB=${HEADROOM_MB:-600}   # node-0 memory the workload cannot get; see smoke_numa.sh

REDIS_KEYS=${REDIS_KEYS:-16000000}; REDIS_VALUE=${REDIS_VALUE:-1000}
REDIS_PHASES=${REDIS_PHASES:-"0.25 0.75 0.25"}; REDIS_PHASE_S=${REDIS_PHASE_S:-60}
REDIS_PORT=${REDIS_PORT:-6380}; REDIS_PIPELINE=${REDIS_PIPELINE:-16}
GAP_KERNEL=${GAP_KERNEL:-bfs}; GAP_SCALE=${GAP_SCALE:-26}
# trials are short (c220g5, 10 threads: bfs 0.4 s, cc 0.8 s, pr 12 s); aim for a ~150-170 s monitored run
case "$GAP_KERNEL" in bfs) _T=400 ;; cc) _T=200 ;; *) _T=15 ;; esac
GAP_TRIALS=${GAP_TRIALS:-$_T}
STREAM_GB=${STREAM_GB:-12}; STREAM_NTIMES=${STREAM_NTIMES:-200}

[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
OWNER=${SUDO_USER:-root}
OWNER_HOME=$(getent passwd "$OWNER" | cut -d: -f6)
if [ -d /mydata ] && [ -w /mydata ]; then DATA=/mydata/tiering; else DATA="$OWNER_HOME/tiering-data"; fi
# TIER_DATA overrides: after a kexec boot fstab can mount a /mydata that does not hold our data.
DATA=${TIER_DATA:-$DATA}
mkdir -p "$OUT" results/rss
CPUS=$(cat /sys/devices/system/node/node0/cpulist)
# cpulist may use ranges ("0-9,20-29") or single CPUs ("0,2,4,..."): count CPUs, not comma fields
NCPUS=$(echo "$CPUS" | tr ',' '\n' | awk -F- '{n += ($2 != "" ? $2-$1+1 : 1)} END{print n}')
THREADS=${WL_THREADS:-$(( NCPUS / 2 ))}     # default: one thread per physical core (SMT siblings idle); WL_THREADS overrides
[ "$THREADS" -ge 1 ] || THREADS=1
NUMA="numactl --cpunodebind=0 --preferred=0"
# Kernel-only arms: an explicit --preferred policy lacks MPOL_F_MOF, and NUMA balancing skips VMAs whose
# policy is not migrate-on-fault, so it would never scan the workload. The default local policy places
# first-touch pages the same way (node 0 first, then node 1) and keeps MOF.
case "$ARM" in b2|b3|b4) NUMA="numactl --cpunodebind=0" ;; esac
[ "$ARM" = bslow ] && NUMA="numactl --cpunodebind=0 --membind=1"

case "$ARM" in b0|b1|b2|b3|b4|tierd|bslow) ;; *) echo "ARM must be b0|b1|b2|b3|b4|tierd|bslow"; exit 1 ;; esac
[ "$ARM" = tierd ] && [ ! -x build/tierd ] && { echo "build first"; exit 1; }
case "$ARM" in b0|bslow) NEEDHOG=0 ;; *) NEEDHOG=1 ;; esac

# ---- workload identity and size estimate -------------------------------------------------
case "$WL" in
  redis)  KEY="redis-$REDIS_KEYS-$REDIS_VALUE"
          EST_GB=$(awk -v k="$REDIS_KEYS" -v v="$REDIS_VALUE" 'BEGIN{printf "%.2f",k*(v+90)/1073741824}') ;;
  gap)    KEY="gap-$GAP_KERNEL-$GAP_SCALE"
          EST_GB=$(awk -v s="$GAP_SCALE" 'BEGIN{printf "%.2f",(2^s)*16*2*4/1073741824*1.2+(2^s)*16/1073741824}') ;;
  stream) KEY="stream-$STREAM_GB"; EST_GB=$STREAM_GB ;;
  *) echo "WORKLOAD must be redis|gap|stream"; exit 1 ;;
esac
if [ -f "results/rss/$KEY.gb" ]; then NOMINAL_GB=$(cat "results/rss/$KEY.gb")
else
  NOMINAL_GB=$EST_GB
  [ "$ARM" != b0 ] && echo "WARNING: no measured RSS for $KEY (run ARM=b0 first); using estimate ${EST_GB} GB"
fi
CAP_MB=$(awk -v g="$NOMINAL_GB" -v r="$RATIO" 'BEGIN{printf "%d", g*1024*r}')
LEAVE_MB=$((CAP_MB + HEADROOM_MB))
echo "== $WL arm=$ARM ratio=$RATIO nominal=${NOMINAL_GB} GB cap=${CAP_MB} MB hog_leave=${LEAVE_MB} MB -> $OUT"

HOG=""; WL_PID=""; TIERD=""; REDIS_PID=""
# Optional hardware counters (PERF_STAT=1, scripts/hwprof.sh). Core-event set: tierd arms hold a PEBS counter.
source scripts/hwprof.sh
[ "$ARM" = tierd ] && HWFULL=0 || HWFULL=1
source scripts/slowhog.sh   # optional slower slow tier (SLOW_HOG=N)
cleanup() {
  hw_stop
  slowhog_stop
  [ -n "$TIERD" ] && kill "$TIERD" 2>/dev/null
  [ -n "$WL_PID" ] && kill "$WL_PID" 2>/dev/null
  [ -n "$HOG" ] && kill "$HOG" 2>/dev/null
  pkill -f "memtier_benchmark.*-p $REDIS_PORT" 2>/dev/null
  [ -n "${SAMPLER:-}" ] && kill "$SAMPLER" 2>/dev/null
  [ "${DAMON_ON:-0}" = 1 ] && bash scripts/damon_tier.sh stop >> "$OUT/damon.txt" 2>&1
}
trap cleanup EXIT

wait_for() {  # file pattern timeout_s
  for _ in $(seq 1 "$3"); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 1; done; return 1
}

# ---- machine state -------------------------------------------------------------------------
bash scripts/probe_env.sh > "$OUT/probe.txt" 2>&1
bash scripts/quiet_check.sh 3 | tee "$OUT/quiet.txt"
# Everything needed to identify this run later (analysis/figures.py reads config.txt).
{
  echo "workload=$WL"; echo "arm=$ARM"; echo "ratio=$RATIO"; echo "policy=$POLICY"
  echo "signal=$SIGNAL"; echo "period=$PERIOD"; echo "extra=$EXTRA"; echo "headroom_mb=$HEADROOM_MB"; echo "hog_args=${HOG_ARGS:-}"
  echo "threads=$THREADS"; echo "gap_kernel=$GAP_KERNEL"; echo "gap_scale=$GAP_SCALE"
  echo "slow_hog=${SLOW_HOG:-0}"; echo "thp=${THP_MODE:-never}"
  echo "gap_trials=$GAP_TRIALS"; echo "stream_gb=$STREAM_GB"; echo "redis_pipeline=$REDIS_PIPELINE"
  echo "host=$(hostname -s)"
} > "$OUT/config.txt"
case "$ARM" in b0|b1|bslow) MODE=static ;; b2) MODE=autonuma ;; b3) MODE=kerneltier ;; b4) MODE=damon ;; tierd) MODE=tierd ;; esac
bash scripts/setup_tiers.sh "$MODE" > "$OUT/setup.txt" 2>&1
if [ "$NEEDHOG" = 1 ]; then
  build/tierhog --node 0 --leave-mb "$LEAVE_MB" ${HOG_ARGS:-} > "$OUT/hog.txt" 2>&1 &
  HOG=$!
  wait_for "$OUT/hog.txt" HOGGING 900 || { echo "tierhog failed"; cat "$OUT/hog.txt"; exit 1; }
  grep HOGGING "$OUT/hog.txt"
fi
slowhog_start "$OUT" || { echo "slowhog failed"; exit 1; }
# Kernel tiering demotes only through kswapd; earlier arms (demotion off, no swap) can leave node 0 flagged
# node_unreclaimable, which stops kswapd for good. Clear it now that demotion is on.
if [ "$MODE" = kerneltier ] || [ "$MODE" = damon ]; then
  build/tierhog --node 0 --revive >> "$OUT/hog.txt" 2>&1 || echo "WARNING: node 0 still unreclaimable"
  grep REVIVE "$OUT/hog.txt"
fi

record_rss() {
  local kb gb
  kb=$(awk '/VmRSS/{print $2}' "/proc/$WL_PID/status" 2>/dev/null)
  gb=$(awk -v k="${kb:-0}" 'BEGIN{printf "%.2f", k/1048576}')
  echo "$gb" > "$OUT/rss_gb.txt"
  echo "== workload RSS ${gb} GB (nominal used for sizing: ${NOMINAL_GB} GB)"
  [ "$ARM" = b0 ] && echo "$gb" > "results/rss/$KEY.gb"
}

start_tierd() {
  [ "$ARM" = tierd ] || return 0
  build/tierd --pid "$WL_PID" --backend numa --signal "$SIGNAL" --policy "$POLICY" \
    --fast-cap-mb "$CAP_MB" --cpus "$CPUS" --period "$PERIOD" $EXTRA \
    --out "$OUT/run.jsonl" 2> "$OUT/tierd.err" &
  TIERD=$!
  wait_for "$OUT/tierd.err" "numa attach" 600 || { echo "tierd attach failed:"; cat "$OUT/tierd.err"; exit 1; }
  grep -h "numa attach" "$OUT/tierd.err"
  sleep 3
}

stop_tierd() {
  [ -n "$TIERD" ] || return 0
  kill "$TIERD" 2>/dev/null; wait "$TIERD" 2>/dev/null; TIERD=""
}

: > "$OUT/metrics.txt"

# ---- redis ---------------------------------------------------------------------------------
run_redis() {
  command -v memtier_benchmark >/dev/null || { echo "memtier_benchmark missing: sudo bash scripts/build_extras.sh"; exit 1; }
  $NUMA redis-server --port "$REDIS_PORT" --save "" --appendonly no --protected-mode no \
        --bind 127.0.0.1 > "$OUT/redis.log" 2>&1 &
  WL_PID=$!
  for _ in $(seq 1 30); do redis-cli -p "$REDIS_PORT" ping 2>/dev/null | grep -q PONG && break; sleep 1; done
  echo "== loading $REDIS_KEYS keys x $REDIS_VALUE B"
  numactl --cpunodebind=1 --membind=1 memtier_benchmark -s 127.0.0.1 -p "$REDIS_PORT" --protocol=redis \
    --threads=4 --clients=50 --ratio=1:0 --key-pattern=P:P --key-minimum=1 --key-maximum="$REDIS_KEYS" \
    -n allkeys --data-size="$REDIS_VALUE" --hide-histogram > "$OUT/memtier-load.txt" 2>&1
  record_rss
  start_tierd
  hw_start "$OUT" "$WL_PID" "$HWFULL"
  local i=0 med mid
  for med in $REDIS_PHASES; do
    i=$((i+1))
    mid=$(awk -v k="$REDIS_KEYS" -v m="$med" 'BEGIN{printf "%d", k*m}')
    echo "== phase $i: gaussian hot spot at ${med} of keyspace"
    numactl --cpunodebind=1 --membind=1 memtier_benchmark -s 127.0.0.1 -p "$REDIS_PORT" --protocol=redis \
      --threads=4 --clients=25 --pipeline="$REDIS_PIPELINE" --ratio=1:4 --key-pattern=G:G --key-minimum=1 --key-maximum="$REDIS_KEYS" \
      --key-median="$mid" --key-stddev=$((REDIS_KEYS/20)) --data-size="$REDIS_VALUE" \
      --test-time="$REDIS_PHASE_S" --hide-histogram > "$OUT/memtier-phase$i.txt" 2>&1
  done
  stop_tierd
  hw_stop
  # Totals line columns: Type Ops/sec Hits/sec Misses/sec Avg.Lat p50 p99 p99.9 KB/sec
  for f in "$OUT"/memtier-phase*.txt; do awk '/^Totals/ {print $2, $5, $6, $7; exit}' "$f"; done > "$OUT/redis-phases.txt"
  cat "$OUT/redis-phases.txt" | sed 's/^/phase ops avg_ms p50_ms p99_ms: /'
  awk '{o+=$1; a+=$2; p+=$4; n++} END{ if(n){printf "primary_name=ops_per_s_mean\nprimary=%.0f\nsecondary_name=p99_ms_mean\nsecondary=%.3f\n", o/n, p/n} }' \
      "$OUT/redis-phases.txt" >> "$OUT/metrics.txt"
}

# ---- gap -----------------------------------------------------------------------------------
run_gap() {
  [ -x "$DATA/gapbs/$GAP_KERNEL" ] || { echo "GAP binary $DATA/gapbs/$GAP_KERNEL missing (node_setup.sh builds it)"; exit 1; }
  stdbuf -oL $NUMA env OMP_NUM_THREADS="$THREADS" "$DATA/gapbs/$GAP_KERNEL" -g "$GAP_SCALE" -n "$GAP_TRIALS" \
      > "$OUT/gap.txt" 2>&1 &
  WL_PID=$!
  # attach after the first trial: RSS at "Build Time" still includes builder temporaries (it varied 8.5-13.9 GB)
  wait_for "$OUT/gap.txt" "Trial Time" 3600 || { echo "GAP did not reach its first trial"; tail "$OUT/gap.txt"; exit 1; }
  record_rss
  start_tierd
  hw_start "$OUT" "$WL_PID" "$HWFULL"
  wait "$WL_PID"; WL_PID=""
  stop_tierd
  hw_stop
  grep "Trial Time" "$OUT/gap.txt" | awk '{print $NF}' > "$OUT/gap-trials.txt"
  echo "trials: $(wc -l < "$OUT/gap-trials.txt")  (first/last: $(head -1 "$OUT/gap-trials.txt") / $(tail -1 "$OUT/gap-trials.txt") s)"
  awk '{t[NR]=$1} END{ if(NR){ for(i=1;i<=NR;i++) a+=t[i]; h=int(NR/2); for(i=h+1;i<=NR;i++) b+=t[i];
        printf "primary_name=trial_s_last_half_mean\nprimary=%.4f\nsecondary_name=trial_s_all_mean\nsecondary=%.4f\n", b/(NR-h), a/NR } }' \
      "$OUT/gap-trials.txt" >> "$OUT/metrics.txt"
}

# ---- stream --------------------------------------------------------------------------------
run_stream() {
  local n bin="$DATA/stream-${STREAM_GB}g"
  n=$(awk -v g="$STREAM_GB" 'BEGIN{printf "%d", g*1073741824/3/8}')
  if [ ! -x "$bin" ]; then
    [ -f "$DATA/stream.c" ] || { echo "no $DATA/stream.c (sudo bash scripts/build_extras.sh)"; exit 1; }
    gcc -O3 -fopenmp -mcmodel=medium -DSTREAM_ARRAY_SIZE="$n" -DNTIMES="$STREAM_NTIMES" "$DATA/stream.c" -o "$bin" || exit 1
  fi
  stdbuf -oL $NUMA env OMP_NUM_THREADS="$THREADS" "$bin" > "$OUT/stream.txt" 2>&1 &
  WL_PID=$!
  wait_for "$OUT/stream.txt" "Each test below will take" 600 || { echo "stream did not start"; tail "$OUT/stream.txt"; exit 1; }
  record_rss
  start_tierd
  hw_start "$OUT" "$WL_PID" "$HWFULL"
  wait "$WL_PID"; WL_PID=""
  stop_tierd
  hw_stop
  grep -E "^(Copy|Scale|Add|Triad):" "$OUT/stream.txt"
  # Columns: Function best_MB/s avg_s min_s max_s. Primary = seconds per STREAM iteration (sum of
  # the four kernels' average times; lower is better). Triad alone misleads with split placement:
  # on c220g5, B1 beat B0 on Triad (reads from node 1 + writes to node 0 use two memory controllers)
  # while Copy/Scale/Add got 12-40% slower.
  awk '/^(Copy|Scale|Add|Triad):/ {s+=$3; if ($1=="Triad:") tr=$2*$4/$3}
       END{printf "primary_name=stream_iter_s\nprimary=%.4f\nsecondary_name=triad_avg_MBps\nsecondary=%.0f\n", s, tr}' \
      "$OUT/stream.txt" >> "$OUT/metrics.txt"
}

VMS="pgpromote_success|pgpromote_candidate|pgdemote_kswapd|pgdemote_direct|pgscan_kswapd|pgsteal_kswapd|numa_pte_updates|numa_hint_faults |numa_pages_migrated|pgmigrate_success|pgmigrate_fail|oom_kill"
grep -E "$VMS" /proc/vmstat > "$OUT/vmstat_start.txt"   # kernel migration counters (B2/B3)
grep -m1 node_unreclaimable /proc/zoneinfo > "$OUT/node0_unreclaimable_start.txt"
# Node-0 free memory once a second (MB) and its watermarks: room for promotions, and (gap) whether per-trial
# allocations land in the "free" fast memory.
( while :; do echo "$(date +%s) $(awk '/MemFree/{print int($4/1024)}' /sys/devices/system/node/node0/meminfo)"; sleep 1; done ) > "$OUT/node0_free.txt" 2>/dev/null &
SAMPLER=$!
grep -A8 "Node 0, zone *Normal" /proc/zoneinfo | grep -E " (min|low|high|promo) " > "$OUT/node0_watermarks.txt" 2>/dev/null
# B4: DAMON runs for the whole workload, like B3 (which is active from the first allocation).
if [ "$ARM" = b4 ]; then
  env $EXTRA bash scripts/damon_tier.sh start > "$OUT/damon.txt" 2>&1 || { echo "DAMON start failed"; cat "$OUT/damon.txt"; exit 1; }
  DAMON_ON=1; cat "$OUT/damon.txt"
fi
case "$WL" in redis) run_redis ;; gap) run_gap ;; stream) run_stream ;; esac
if [ "${DAMON_ON:-0}" = 1 ]; then bash scripts/damon_tier.sh stop >> "$OUT/damon.txt" 2>&1; DAMON_ON=0; grep "^kdamond.*nr_tried" "$OUT/damon.txt"; fi
grep -E "$VMS" /proc/vmstat > "$OUT/vmstat_end.txt"
grep -m1 node_unreclaimable /proc/zoneinfo > "$OUT/node0_unreclaimable_end.txt"

echo; echo "== metrics"; cat "$OUT/metrics.txt"
[ -f "$OUT/run.jsonl" ] && grep '"type":"summary"' "$OUT/run.jsonl"
echo "results in $OUT/"
