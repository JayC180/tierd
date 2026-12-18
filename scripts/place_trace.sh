#!/bin/bash
# Placement timeline of one workload process (testbed check; diagnostic runs only: numastat walks the page tables).
# Waits for the newest process named COMM, then every INTERVAL seconds appends one line until it exits:
#   t_s  node0_free_mb  proc_node0_mb  proc_node1_mb
#   sudo bash scripts/place_trace.sh COMM OUTFILE [interval_s=2] [wait_s=600]
# Used beside run_arm.sh to see where a workload's memory goes while it builds its data and while it runs
# (e.g. GAP: graph build temporaries vs the arrays every trial allocates).
# NUMAMAPS_EVERY=K (default 0 = off): also copy /proc/PID/numa_maps every K lines to OUTFILE.nm/T.txt (per-VMA pages
# on each node: which arrays sit in the fast tier).
set -u
COMM=${1:?usage: place_trace.sh COMM OUTFILE [interval_s] [wait_s]}; OUTF=${2:?}; IV=${3:-2}; WAIT=${4:-600}
pid=""
for _ in $(seq 1 "$WAIT"); do pid=$(pgrep -nx "$COMM") && break; sleep 1; done
[ -n "$pid" ] || { echo "no process $COMM" > "$OUTF"; exit 1; }
t0=$(date +%s.%N)
echo "# pid=$pid comm=$COMM start=$(date +%T) interval=${IV}s   columns: t_s node0_free_mb proc_node0_mb proc_node1_mb" > "$OUTF"
n=0
while kill -0 "$pid" 2>/dev/null; do
  nf=$(awk '/MemFree/{print int($4/1024)}' /sys/devices/system/node/node0/meminfo)
  read -r a b < <(numastat -p "$pid" 2>/dev/null | awk '/^Total/{print $2, $3}')
  t=$(awk -v a="$(date +%s.%N)" -v b="$t0" 'BEGIN{printf "%.1f", a-b}')
  echo "$t $nf ${a:--} ${b:--}" >> "$OUTF"
  n=$((n + 1))
  if [ "${NUMAMAPS_EVERY:-0}" -gt 0 ] && [ $((n % NUMAMAPS_EVERY)) = 0 ]; then
    mkdir -p "$OUTF.nm"; cat "/proc/$pid/numa_maps" > "$OUTF.nm/$t.txt" 2>/dev/null
  fi
  sleep "$IV"
done
echo "# exited $(date +%T)" >> "$OUTF"
