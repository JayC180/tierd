#!/bin/bash
# Samples CPU use for a few seconds and warns if something else is running on the node.
# Called at the start of every run so contaminated runs are recognisable afterwards.
#   bash scripts/quiet_check.sh [seconds=3]      exit status 0 always; prints one line (+ top procs if busy)
S=${1:-3}
read -r _ u1 n1 s1 i1 w1 q1 sq1 st1 _ < /proc/stat
sleep "$S"
read -r _ u2 n2 s2 i2 w2 q2 sq2 st2 _ < /proc/stat
busy=$(( (u2-u1)+(n2-n1)+(s2-s1)+(q2-q1)+(sq2-sq1)+(st2-st1) ))
tot=$(( busy + (i2-i1) + (w2-w1) ))
pct=$(awk -v b="$busy" -v t="$tot" 'BEGIN{printf "%.1f", t? 100*b/t : 0}')
echo "quiet-check: $(date +%T) busy=${pct}% load=$(cut -d' ' -f1-3 /proc/loadavg)"
if awk -v p="$pct" 'BEGIN{exit !(p>3.0)}'; then
  echo "WARN: node not idle before the run (busy ${pct}%); top CPU users:"
  ps -eo pcpu,pid,comm --sort=-pcpu | head -6
fi
