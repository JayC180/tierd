#!/bin/bash
# GUPS as an open-loop server (Section 6 of the paper): runs the rows of a sweep.sh config under one load schedule.
#   sudo bash scripts/server.sh SCENARIO [config=configs/server.cfg]
# Rates are in M updates/s offered (requests of 16 updates arriving as a Poisson process, see bench/gups.c):
# MID = normal load, HI2 = a burst first-touch can still serve, HI = a burst above first-touch's capacity. The defaults
# (80 / 120 / 140) are calibrated for an 8 GB GUPS on c220g5 at a 1/4 fast tier, where first-touch saturates at ~128
# and adaptive at ~150; set MID/HI2/HI for another machine.
# SCENARIO:
#   idle-burst  30 s at MID, then 4 x (40 s idle, 15 s burst at HI2, HI, HI2, HI); the hot set never moves
#   new-burst   as idle-burst, but every burst moves the hot set (new content); GUPS_SEED=34 by default
#   long-burst  30 s at MID, then 3 x (40 s idle, 60 s burst at HI on a new hot set); GUPS_SEED=34 by default
#   neighbour   150 s at MID; a slow-tier bandwidth neighbour (STREAM, 5 threads on node 1) runs from 50 s to 100 s
#   steady      120 s at MID
# GUPS_SEED places the hot windows: with seed 34 the five windows of an 8 GB table are disjoint, so each burst
# really brings new content (with the default seed 1 later windows overlap the first by up to 74%).
# Env: REPS (default 3), ARMS (regex of config labels to run, default all), MID / HI2 / HI, SLOW_HOG (steady slow-tier
# neighbour for the whole run), GUPS_SEED.
# Output: one sweep-MMDD-HHMM/ directory (scripts/sweep.sh) with labels prefixed by the scenario name.
#   analysis/run.sh server.py sweep-MMDD-HHMM
set -u
cd "$(dirname "$0")/.." || exit 1
SCEN=${1:?usage: server.sh idle-burst|new-burst|long-burst|neighbour|steady [config]}
CFG=${2:-configs/server.cfg}
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -f "$CFG" ] || { echo "no config file $CFG"; exit 1; }
for b in tierd gups tierhog; do [ -x "build/$b" ] || { echo "missing build/$b (build first)"; exit 1; }; done

MID=${MID:-80}; HI2=${HI2:-120}; HI=${HI:-140}
cyc() { local s="30:$MID" r; for r in $HI2 $HI $HI2 $HI; do s="$s,40:1,15:$r$1"; done; echo "$s"; }  # $1 = "s" moves the hot set
EV=""
case "$SCEN" in
  idle-burst) SCHED=$(cyc "") ;;
  new-burst)  SCHED=$(cyc s); export GUPS_SEED=${GUPS_SEED:-34} ;;
  long-burst) SCHED="30:$MID,40:1,60:${HI}s,40:1,60:${HI}s,40:1,60:${HI}s"; export GUPS_SEED=${GUPS_SEED:-34} ;;
  neighbour)  SCHED="150:$MID"; EV="50:slowon,100:slowoff" ;;
  steady)     SCHED="120:$MID" ;;
  *) echo "unknown scenario '$SCEN' (idle-burst|new-burst|long-burst|neighbour|steady)"; exit 2 ;;
esac

TMP=$(mktemp /tmp/server-XXXXXX.cfg)
trap 'rm -f "$TMP"' EXIT
grep -v '^#' "$CFG" | tr -d '\r' | grep -E "^(${ARMS:-.*})\|" | sed "s/^/$SCEN-/" > "$TMP"
[ -s "$TMP" ] || { echo "no rows of $CFG match ARMS='${ARMS:-.*}'"; exit 1; }
echo "== $SCEN: GUPS_SCHEDULE=$SCHED${EV:+ EVENTS=$EV}${GUPS_SEED:+ GUPS_SEED=$GUPS_SEED} SLOW_HOG=${SLOW_HOG:-0}"
cat "$TMP"
REPS=${REPS:-3} GUPS_SCHEDULE="$SCHED" EVENTS="$EV" bash scripts/sweep.sh "$TMP"
