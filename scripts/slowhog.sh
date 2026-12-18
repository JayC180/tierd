#!/bin/bash
# Optional "slower slow tier" (sourced by run_arm.sh and smoke_numa.sh). Off unless SLOW_HOG=N (N > 0), so runs without
# it behave exactly as before.
#   SLOW_HOG=N   run a STREAM loop with N threads on node 1's CPUs with its memory on node 1. It loads node 1's memory
#                controller, so every remote (slow-tier) access from node 0 waits longer: the tier gap widens while the
#                fast tier is untouched. Measure the resulting latency with memlat (scripts/tier_curve.sh does).
#   slowhog_start OUT   start it (waits until it streams); writes OUT/slowhog.txt
#   slowhog_stop        stop it (safe to call twice)
SLOWHOG_PID=""

slowhog_start() {
  local out=$1 n=${SLOW_HOG:-0} owner home data bin
  [ "$n" -gt 0 ] 2>/dev/null || return 0
  owner=${SUDO_USER:-root}; home=$(getent passwd "$owner" | cut -d: -f6)
  if [ -d /mydata ] && [ -w /mydata ]; then data=/mydata/tiering; else data="$home/tiering-data"; fi
  data=${TIER_DATA:-$data}
  bin="$data/stream-hog4g-n1000"
  if [ ! -x "$bin" ]; then
    [ -f "$data/stream.c" ] || { echo "slowhog: no $data/stream.c"; return 1; }
    # 4 GB of arrays, 1000 iterations per start, restarted in a loop below. NTIMES must stay small: STREAM keeps its
    # timing table (4 x NTIMES doubles) on the stack, and NTIMES=1e6 segfaults.
    gcc -O3 -fopenmp -mcmodel=medium -DSTREAM_ARRAY_SIZE=$((4 * 1073741824 / 3 / 8)) -DNTIMES=1000 \
        "$data/stream.c" -o "$bin" || return 1
  fi
  # own process group (setsid), so slowhog_stop kills the loop and the running STREAM together
  setsid bash -c "while :; do numactl --cpunodebind=1 --membind=1 env OMP_NUM_THREADS=$n stdbuf -oL $bin; done" \
    > "$out/slowhog.txt" 2>&1 &
  SLOWHOG_PID=$!
  for _ in $(seq 1 120); do grep -q "Each test below will take" "$out/slowhog.txt" 2>/dev/null && break; sleep 1; done
  sleep 2
  echo "slowhog: $n threads on node 1 (pid $SLOWHOG_PID)"
}

slowhog_stop() {
  [ -n "$SLOWHOG_PID" ] || return 0
  kill -- -"$SLOWHOG_PID" 2>/dev/null; kill "$SLOWHOG_PID" 2>/dev/null; wait "$SLOWHOG_PID" 2>/dev/null
  pkill -x stream-hog4g-n1 2>/dev/null   # in case the group kill missed the running STREAM (comm = first 15 chars)
  SLOWHOG_PID=""
}
