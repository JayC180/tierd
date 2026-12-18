#!/bin/bash
# Runs a list of tierd configurations unattended (each = one smoke_numa.sh run on gups) and
# prints a summary table.
#   sudo bash scripts/sweep.sh [config_file=configs/gups_matrix.cfg] [size_gb=8]      REPS=3 for repeats
# Config file lines:  label|policy|signal|period|fast_ratio|extra tierd args   (# = comment)
cd "$(dirname "$0")/.."
CFG=${1:-configs/gups_matrix.cfg}
SIZE_GB=${2:-8}
REPS=${REPS:-1}
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -f "$CFG" ] || { echo "no config file $CFG"; exit 1; }

SW=sweep-$(date +%m%d-%H%M)
mkdir -p "$SW"
TSV="$SW/summary.tsv"
printf 'label\trep\tavg_Mups\tlast20s_Mups\tpromoted\tfailed\ttierd_cpu_s\tevents\n' > "$TSV"

summarize_one() {  # label rep dir
  local d=$3
  local avg last prom fail cpu ev
  avg=$(sed -n 's/.*"type":"summary".*"updates_per_s":\([0-9.]*\).*/\1/p' "$d/gups.txt" | tail -1 | awk '{printf "%.1f",$1/1e6}')
  last=$(grep updates_per_s "$d/gups.txt" | grep -v summary |
         sed -n 's/.*"t":\([0-9.]*\),"updates_per_s":\([0-9]*\).*/\1 \2/p' |
         awk '{t[NR]=$1; v[NR]=$2} END{m=t[NR]-20; for(i=1;i<=NR;i++) if(t[i]>=m){s+=v[i];n++} if(n) printf "%.1f", s/n/1e6}')
  prom=$(sed -n 's/.*"type":"summary".*"promoted":\([0-9]*\).*/\1/p' "$d/run.jsonl")
  fail=$(sed -n 's/.*"type":"summary".*"failed":\([0-9]*\).*/\1/p' "$d/run.jsonl")
  ev=$(sed -n 's/.*"type":"summary".*"events":\([0-9]*\).*/\1/p' "$d/run.jsonl")
  cpu=$(sed -n 's/.*"type":"summary".*"cpu_user_s":\([0-9.]*\),"cpu_sys_s":\([0-9.]*\).*/\1 \2/p' "$d/run.jsonl" | awk '{printf "%.1f",$1+$2}')
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "${avg:--}" "${last:--}" "${prom:--}" "${fail:--}" "${cpu:--}" "${ev:--}" >> "$TSV"
}

while IFS='|' read -r label policy signal period ratio extra; do
  extra=${extra%$'\r'}  # tolerate CRLF config files (Windows checkout): a stray CR reached tierd as an argument
  case "$label" in ''|\#*) continue ;; esac
  for rep in $(seq 1 "$REPS"); do
    d="$SW/$label-r$rep"
    echo "=== $(date +%T) $label rep $rep: policy=$policy signal=$signal period=$period ratio=$ratio extra='$extra'"
    OUT="$d" PERIOD="$period" EXTRA="$extra" bash scripts/smoke_numa.sh "$SIZE_GB" "$ratio" "$policy" "$signal" > "$SW/$label-r$rep.log" 2>&1
    if { [ -f "$d/run.jsonl" ] || [ "$policy" = autonuma ] || [ "$policy" = kerneltier ] || [ "$policy" = damon ]; } && [ -f "$d/gups.txt" ]; then summarize_one "$label" "$rep" "$d"; else echo "  FAILED (see $SW/$label-r$rep.log)"; fi
  done
done < "$CFG"

echo; echo "== $TSV"
column -t -s "$(printf '\t')" "$TSV"
