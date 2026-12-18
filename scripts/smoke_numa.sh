#!/bin/bash
# Real-migration smoke test on a 2-node machine (CloudLab). Changes global kernel knobs via
# setup_tiers.sh. Usage:
#   sudo bash scripts/smoke_numa.sh [size_gb=8] [fast_ratio=0.25] [policy=topk] [signal=pebs]
# Output directory: smoke-HHMMSS/ (override with OUT=...).
set -u
cd "$(dirname "$0")/.."

SIZE_GB=${1:-8}; RATIO=${2:-0.25}; POLICY=${3:-topk}; SIGNAL=${4:-pebs}
OUT=${OUT:-smoke-$(date +%H%M%S)}
# pebs counts L3-miss loads (~100M/s on gups): period 5003 -> ~20-50k samples/s.
# pebs-lat uses mem-loads, which the hardware undercounts ~50x: needs a much lower period.
if [ "$SIGNAL" = pebs-lat ]; then PERIOD=${PERIOD:-250}; else PERIOD=${PERIOD:-5003}; fi

[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
for b in tierd gups tierhog; do
  [ -x "build/$b" ] || { echo "missing build/$b (build first: cmake -S . -B build && cmake --build build -j)"; exit 1; }
done
mkdir -p "$OUT"

HOG=""; GUPS=""; TIERD=""; EVPID=""
source scripts/hwprof.sh   # optional hardware counters (PERF_STAT=1)
source scripts/slowhog.sh   # optional slower slow tier (SLOW_HOG=N)
cleanup() {
  hw_stop
  slowhog_stop
  [ -n "$TIERD" ] && kill "$TIERD" 2>/dev/null
  [ -n "$GUPS" ] && kill "$GUPS" 2>/dev/null
  [ -n "$HOG" ] && kill "$HOG" 2>/dev/null
  [ -n "${SAMPLER:-}" ] && kill "$SAMPLER" 2>/dev/null
  [ -n "$EVPID" ] && kill -TERM "$EVPID" 2>/dev/null && wait "$EVPID" 2>/dev/null
  [ "${DAMON_ON:-0}" = 1 ] && bash scripts/damon_tier.sh stop >> "$OUT/damon.txt" 2>&1
}
trap cleanup EXIT

bash scripts/probe_env.sh >"$OUT/probe.txt" 2>&1
bash scripts/quiet_check.sh 3 | tee "$OUT/quiet.txt"
case "$POLICY" in autonuma|kerneltier|damon) SETUP=$POLICY ;; *) SETUP=tierd ;; esac
bash scripts/setup_tiers.sh "$SETUP" >"$OUT/setup.txt" 2>&1

# Leave cap + HEADROOM_MB free on node 0. The headroom covers node-0 memory the workload can never get (zone
# watermarks and the DMA32 reserve, ~490 MB on c220g5); 600 MB puts the fast tier within 50 MB of its cap there.
# On another machine, measure it with scripts/headroom_check.sh.
EXTRA=${EXTRA:-}   # extra tierd args, e.g. EXTRA="--param min_score=0.2"
HEADROOM_MB=${HEADROOM_MB:-600}
LEAVE_MB=$(awk -v s="$SIZE_GB" -v r="$RATIO" -v h="$HEADROOM_MB" 'BEGIN{printf "%d", s*1024*r+h}')
HOT_GB=${HOT_GB:-$(awk -v s="$SIZE_GB" 'BEGIN{printf "%.3f", s/8}')}
SHIFT_S=${SHIFT_S:-50}      # hot-set shift period (s); 0 = static hot set
HOT_FRAC=${HOT_FRAC:-0.9}   # fraction of updates that go to the hot window
DURATION=${DURATION:-150}   # gups run time (s)
# Server mode (opt-in, scripts/server.sh): GUPS_SCHEDULE="DUR:RATE[s],..." (see bench/gups.c) makes gups an open-loop server with a
# time-varying load; the run lasts the sum of the segments. EVENTS="T:ACTION,..." changes server conditions at T seconds
# after the start: slowon / slowoff (slow-tier bandwidth neighbour, EVENT_SLOW_HOG threads, default 5) and
# fasthogon / fasthogoff (fast-tier memory neighbour: a second tierhog leaving EVENT_FAST_LEAVE_MB free, default 350;
# leaving 100 made the kernel OOM-kill the cap balloon).
GUPS_SCHEDULE=${GUPS_SCHEDULE:-}; EVENTS=${EVENTS:-}; SCHED_ARGS=""
if [ -n "$GUPS_SCHEDULE" ]; then
  DURATION=$(tr ',' '
' <<< "$GUPS_SCHEDULE" | awk -F: '{s+=$1} END{printf "%d", s+0.999}')
  SCHED_ARGS="--schedule $GUPS_SCHEDULE --req-updates ${REQ_UPDATES:-16}"
fi
# Opt-in GUPS_SEED=N: gups --seed N (default 1). The seed places the hot windows: with seed 1 the 2nd-5th windows overlap the
# 1st by up to 74%; seed 34 gives five disjoint 1 GB windows in 8 GB.
[ -n "${GUPS_SEED:-}" ] && SCHED_ARGS="$SCHED_ARGS --seed $GUPS_SEED"
# Everything needed to identify this run later (analysis/figures.py reads config.txt).
{
  echo "workload=gups"; echo "size_gb=$SIZE_GB"; echo "hot_gb=$HOT_GB"; echo "shift_s=$SHIFT_S"; echo "hot_frac=$HOT_FRAC"; echo "duration_s=$DURATION"; echo "ratio=$RATIO"
  echo "policy=$POLICY"; echo "signal=$SIGNAL"; echo "period=$PERIOD"; echo "extra=$EXTRA"
  echo "headroom_mb=$HEADROOM_MB"; echo "hog_args=${HOG_ARGS:-}"; echo "host=$(hostname -s)"
  echo "slow_hog=${SLOW_HOG:-0}"
  [ -n "$GUPS_SCHEDULE" ] && { echo "schedule=$GUPS_SCHEDULE"; echo "req_updates=${REQ_UPDATES:-16}"; echo "events=$EVENTS"; }
  [ -n "${GUPS_SEED:-}" ] && echo "gups_seed=$GUPS_SEED"
} > "$OUT/config.txt"
CPUS=$(cat /sys/devices/system/node/node0/cpulist)

echo "== hog: leave ${LEAVE_MB} MB free on node 0"
build/tierhog --node 0 --leave-mb "$LEAVE_MB" ${HOG_ARGS:-} >"$OUT/hog.txt" 2>&1 &
HOG=$!
for _ in $(seq 1 900); do grep -q HOGGING "$OUT/hog.txt" 2>/dev/null && break; sleep 1; done
grep HOGGING "$OUT/hog.txt" || { echo "tierhog failed:"; cat "$OUT/hog.txt"; exit 1; }
slowhog_start "$OUT" || { echo "slowhog failed"; exit 1; }
# Kernel tiering demotes only through kswapd: clear a sticky node_unreclaimable left by earlier arms.
if [ "$POLICY" = kerneltier ] || [ "$POLICY" = damon ]; then
  build/tierhog --node 0 --revive >> "$OUT/hog.txt" 2>&1 || echo "WARNING: node 0 still unreclaimable"
  grep REVIVE "$OUT/hog.txt"
fi

echo "== gups: ${SIZE_GB} GB, hot ${HOT_GB} GB, waiting for start file"
# Kernel-only arms run under the default local policy: --preferred lacks MPOL_F_MOF, so NUMA balancing
# would skip the workload's VMAs (see run_arm.sh). Placement is the same: node 0 first, then node 1.
case "$POLICY" in autonuma|kerneltier|damon) MEMPOL="" ;; *) MEMPOL="--preferred=0" ;; esac
numactl --cpunodebind=0 $MEMPOL build/gups --size-gb "$SIZE_GB" --hot-gb "$HOT_GB" \
  --hot-frac "$HOT_FRAC" --threads 16 --duration "$DURATION" --shift-s "$SHIFT_S" $SCHED_ARGS --start-file "$OUT/go" >"$OUT/gups.txt" 2>&1 &
GUPS=$!
for _ in $(seq 1 600); do grep -q READY "$OUT/gups.txt" 2>/dev/null && break; sleep 1; done
PID=$(sed -n 's/^READY pid=\([0-9]*\).*/\1/p' "$OUT/gups.txt")
[ -n "$PID" ] || { echo "gups did not become ready:"; cat "$OUT/gups.txt"; exit 1; }
echo "== gups pid $PID"
# Node-0 free memory once a second (MB) and its watermarks: how much room the fast node has for promotions.
( while :; do echo "$(date +%s) $(awk '/MemFree/{print int($4/1024)}' /sys/devices/system/node/node0/meminfo)"; sleep 1; done ) > "$OUT/node0_free.txt" 2>/dev/null &
SAMPLER=$!
# Timed server-condition events (EVENTS, opt-in), started right after the go file; log in events.txt.
events_run() {
  local out=$1 spec=$2 t0 ev t act d FH="" SL=0
  trap 'slowhog_stop; [ -n "$FH" ] && kill "$FH" 2>/dev/null; exit 0' TERM
  t0=$(date +%s.%N)
  for ev in ${spec//,/ }; do
    t=${ev%%:*}; act=${ev#*:}
    d=$(awk -v t0="$t0" -v t="$t" -v now="$(date +%s.%N)" 'BEGIN{x=t0+t-now; printf "%.2f", (x>0?x:0)}')
    sleep "$d" & wait $!
    case $act in
      slowon)     SLOW_HOG=${EVENT_SLOW_HOG:-5} slowhog_start "$out" > /dev/null ;;
      slowoff)    slowhog_stop ;;
      fasthogon)  build/tierhog --node 0 --leave-mb "${EVENT_FAST_LEAVE_MB:-350}" > "$out/fasthog.txt" 2>&1 & FH=$!
                  echo 1000 > "/proc/$FH/oom_score_adj" 2>/dev/null ;;   # if memory runs out, the neighbour dies, not the cap balloon
      fasthogoff) [ -n "$FH" ] && kill "$FH" 2>/dev/null; FH="" ;;
      *) echo "unknown event $act" ;;
    esac
    echo "$(awk -v t0="$t0" -v now="$(date +%s.%N)" 'BEGIN{printf "%.1f", now-t0}') $act node0_free_mb=$(awk '/MemFree/{print int($4/1024)}' /sys/devices/system/node/node0/meminfo)" >> "$out/events.txt"
  done
  while :; do sleep 5 & wait $!; done   # hold neighbours until killed at the end of the run
}
start_events() { [ -n "$EVENTS" ] || return 0; events_run "$OUT" "$EVENTS" & EVPID=$!; }

grep -A8 "Node 0, zone *Normal" /proc/zoneinfo | grep -E " (min|low|high|promo) " > "$OUT/node0_watermarks.txt" 2>/dev/null

if [ "$POLICY" = autonuma ] || [ "$POLICY" = kerneltier ] || [ "$POLICY" = damon ]; then   # B2 / B3 / B4: kernel only, no tierd
  echo "== $POLICY: no tierd"
  VMS="pgpromote_success|pgpromote_candidate|pgdemote_kswapd|pgdemote_direct|pgscan_kswapd|pgsteal_kswapd|numa_pte_updates|numa_hint_faults |numa_pages_migrated|pgmigrate_success|pgmigrate_fail|oom_kill"
  grep -E "$VMS" /proc/vmstat > "$OUT/vmstat_start.txt"; grep -m1 node_unreclaimable /proc/zoneinfo > "$OUT/node0_unreclaimable_start.txt"
  if [ "$POLICY" = damon ]; then
    env $EXTRA bash scripts/damon_tier.sh start > "$OUT/damon.txt" 2>&1 || { echo "DAMON start failed"; cat "$OUT/damon.txt"; exit 1; }
    DAMON_ON=1; cat "$OUT/damon.txt"
  fi
  sleep 3; touch "$OUT/go"; start_events
  hw_start "$OUT" "$PID" 1   # kernel-only arm: no PEBS user, full event set
  wait "$GUPS"; GUPS=""
  hw_stop
  if [ "${DAMON_ON:-0}" = 1 ]; then bash scripts/damon_tier.sh stop >> "$OUT/damon.txt" 2>&1; DAMON_ON=0; grep "^kdamond.*nr_tried" "$OUT/damon.txt"; fi
  echo "$POLICY: numa_balancing=$(cat /proc/sys/kernel/numa_balancing) demotion_enabled=$(cat /sys/kernel/mm/numa/demotion_enabled)" > "$OUT/tierd.err"
  grep -E "$VMS" /proc/vmstat > "$OUT/vmstat_end.txt"; grep -m1 node_unreclaimable /proc/zoneinfo > "$OUT/node0_unreclaimable_end.txt"
  grep '"type":"summary"' "$OUT/gups.txt"; echo "results in $OUT/"; exit 0
fi

echo "== tierd: policy=$POLICY signal=$SIGNAL ratio=$RATIO"
build/tierd --pid "$PID" --backend numa --signal "$SIGNAL" --policy "$POLICY" --fast-ratio "$RATIO" \
  --cpus "$CPUS" --period "$PERIOD" --duration-s $((DURATION + 10)) $EXTRA --out "$OUT/run.jsonl" 2>"$OUT/tierd.err" &
TIERD=$!
for _ in $(seq 1 300); do grep -q "numa attach" "$OUT/tierd.err" 2>/dev/null && break; sleep 1; done
sleep 3
touch "$OUT/go"; start_events   # release gups only after tierd has attached
hw_start "$OUT" "$PID" 0   # tierd holds a PEBS counter (also with policy none): reduced event set

wait "$TIERD"; TIERD=""
wait "$GUPS"; GUPS=""
hw_stop

echo; echo "== tierd log"; cat "$OUT/tierd.err"
echo; echo "== first / last epoch rows"
grep '"type":"epoch"' "$OUT/run.jsonl" | sed -n '1p;$p'
echo; echo "== epochs with events > 0: $(grep '"type":"epoch"' "$OUT/run.jsonl" | grep -vc '"events":0,') of $(grep -c '"type":"epoch"' "$OUT/run.jsonl")"
echo; echo "== summaries"
grep '"type":"summary"' "$OUT/run.jsonl"; grep '"type":"summary"' "$OUT/gups.txt"
echo; echo "== gups throughput (first 5 / last 5 seconds)"
grep updates_per_s "$OUT/gups.txt" | grep -v summary | sed -n '1,5p'
grep updates_per_s "$OUT/gups.txt" | grep -v summary | tail -5
echo; echo "results in $OUT/"
