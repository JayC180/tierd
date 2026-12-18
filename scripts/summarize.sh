#!/bin/bash
# Compact view of a smoke_numa.sh result directory: tierd progress and gups throughput.
#   bash scripts/summarize.sh smoke-192440 [every_n_epochs=10]
D=${1:?usage: summarize.sh DIR [every_n_epochs]}
N=${2:-10}
echo "== tierd (every $N epochs): epoch t_s fast_share promoted demoted failed fast_used"
grep '"type":"epoch"' "$D/run.jsonl" |
  sed -n 's/.*"epoch":\([0-9]*\),"t_s":\([0-9.]*\).*"fast_share":\([0-9.]*\).*"promote_done":\([0-9]*\).*"demote_done":\([0-9]*\),"failed":\([0-9]*\),"fast_used":\([0-9]*\).*/\1 \2 \3 \4 \5 \6 \7/p' |
  awk -v n="$N" 'NR%n==0 {printf "%5d %7.1f  %.3f  %7d %7d %5d %8d\n",$1,$2,$3,$4,$5,$6,$7}'
echo
echo "== gups (every 10 s): t updates/s(M) hot_page"
grep updates_per_s "$D/gups.txt" | grep -v summary |
  sed -n 's/.*"t":\([0-9.]*\),"updates_per_s":\([0-9]*\),"hot_page":\([0-9]*\).*/\1 \2 \3/p' |
  awk 'NR%10==0 {printf "%6.0f  %7.1f  %d\n",$1,$2/1e6,$3}'
echo
grep '"type":"summary"' "$D/run.jsonl" "$D/gups.txt"
