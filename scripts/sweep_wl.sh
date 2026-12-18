#!/bin/bash
# Runs a list of (workload, arm, policy, ...) configurations through run_arm.sh and prints a table.
#   sudo bash scripts/sweep_wl.sh [config_file=configs/wl_matrix.cfg]     REPS=3  ONLY=gap
# Config lines: label|workload|arm|policy|signal|period|fast_ratio|extra tierd args
cd "$(dirname "$0")/.."
CFG=${1:-configs/wl_matrix.cfg}
REPS=${REPS:-1}
ONLY=${ONLY:-}
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -f "$CFG" ] || { echo "no config file $CFG"; exit 1; }

SW=sweepwl-$(date +%m%d-%H%M)
mkdir -p "$SW"
TSV="$SW/summary.tsv"
printf 'label\trep\tworkload\tarm\tprimary_name\tprimary\tsecondary\tpromoted\ttierd_cpu_s\n' > "$TSV"

kv() { sed -n "s/^$2=//p" "$1" 2>/dev/null | tail -1; }

while IFS='|' read -r label wl arm policy signal period ratio extra; do
  extra=${extra%$'\r'}  # tolerate CRLF config files (Windows checkout): a stray CR reached tierd as an argument
  case "$label" in ''|\#*) continue ;; esac
  [ -n "$ONLY" ] && [ "$wl" != "$ONLY" ] && continue
  for rep in $(seq 1 "$REPS"); do
    d="$SW/$label-r$rep"
    echo "=== $(date +%T) $label rep $rep: $wl $arm policy=$policy signal=$signal period=$period ratio=$ratio extra='$extra'"
    OUT="$d" POLICY="$policy" SIGNAL="$signal" PERIOD="$period" EXTRA="$extra" \
      bash scripts/run_arm.sh "$wl" "$arm" "$ratio" > "$SW/$label-r$rep.log" 2>&1
    if [ -s "$d/metrics.txt" ]; then
      pn=$(kv "$d/metrics.txt" primary_name); pv=$(kv "$d/metrics.txt" primary); sv=$(kv "$d/metrics.txt" secondary)
      prom=$(sed -n 's/.*"type":"summary".*"promoted":\([0-9]*\).*/\1/p' "$d/run.jsonl" 2>/dev/null)
      cpu=$(sed -n 's/.*"type":"summary".*"cpu_user_s":\([0-9.]*\),"cpu_sys_s":\([0-9.]*\).*/\1 \2/p' "$d/run.jsonl" 2>/dev/null | awk '{printf "%.1f",$1+$2}')
      printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$label" "$rep" "$wl" "$arm" "${pn:--}" "${pv:--}" "${sv:--}" "${prom:--}" "${cpu:--}" >> "$TSV"
    else
      echo "  FAILED (see $SW/$label-r$rep.log)"
    fi
  done
done < "$CFG"

echo; echo "== $TSV"
column -t -s "$(printf '\t')" "$TSV"
