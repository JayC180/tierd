#!/bin/bash
# Offline policy-logic check on synthetic traces (no NUMA/PEBS needed; any Linux, including WSL):
#   bash analysis/replay_check.sh          (TIERD=path/to/tierd if not build/tierd; W=work dir, default /tmp/tierd-replay)
set -e
here=$(cd "$(dirname "$0")" && pwd)
TIERD=${TIERD:-$here/../build/tierd}
W=${W:-/tmp/tierd-replay}
mkdir -p "$W"
gen() { [ -f "$W/$1.bin" ] || bash "$here/run.sh" gen_trace.py --kind "$2" --out "$W/$1.bin" ${3:+--density $3}; }
gen gups-sparse gups 0.0069     # ~ period 5003 on gups
gen gups-dense  gups 0.035      # ~ period 1009
gen gap-like    sparse
gen stream-like uniform
gen gap-wobble wobble
declare -A P=(
  [none]="--policy none"
  [topk]="--policy topk --param min_score=0.2"
  [topk-guard]="--policy topk --param min_score=0.2 --param guard=1"
  [recency]="--policy recency"
  [adaptive]="--policy adaptive"
  [adaptive-pb2]="--policy adaptive --param guard_phase_big=2"
)
for t in gups-sparse gups-dense gap-like gap-wobble stream-like; do
  for p in none topk topk-guard recency adaptive adaptive-pb2; do
    "$TIERD" --replay "$W/$t.bin" --fast-ratio 0.25 ${P[$p]} --out "$W/$t.$p.jsonl" 2> "$W/$t.$p.err" || { echo "FAIL $t $p"; tail "$W/$t.$p.err"; }
  done
done
bash "$here/run.sh" replay_compare.py "$W"/*.jsonl
