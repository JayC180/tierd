#!/bin/bash
# Applies the kernel knobs for one experiment arm.
#   sudo bash scripts/setup_tiers.sh tierd|autonuma|kerneltier|damon|static [--dry-run]
# Prints every change. Restores nothing automatically; run `scripts/setup_tiers.sh show` to see state.
# NOTE: this changes global machine settings (NUMA balancing, THP, swap, CPU governor). Use a dedicated machine.
set -u

mode="${1:-show}"
dry=0
[ "${2:-}" = "--dry-run" ] && dry=1

setv() {  # setv <file> <value>
  local f="$1" v="$2"
  if [ ! -e "$f" ]; then echo "skip (missing): $f"; return; fi
  printf '%-62s %s -> %s\n' "$f" "$(cat "$f" | tr '\n' ' ')" "$v"
  [ "$dry" -eq 1 ] || echo "$v" > "$f" || echo "  FAILED to write $f"
}

show() {
  for f in /proc/sys/kernel/numa_balancing /sys/kernel/mm/numa/demotion_enabled \
           /sys/kernel/mm/transparent_hugepage/enabled /proc/sys/kernel/perf_event_paranoid \
           /proc/sys/kernel/perf_event_max_sample_rate /proc/sys/kernel/perf_cpu_time_max_percent \
           /proc/sys/kernel/numa_balancing_promote_rate_limit_MBps; do
    [ -e "$f" ] && printf '%-62s %s\n' "$f" "$(cat "$f" | tr '\n' ' ')"
  done
  swapon --show 2>/dev/null | sed 's/^/swap: /'
}

common() {
  setv /sys/kernel/mm/transparent_hugepage/enabled "${THP_MODE:-never}"   # THP_MODE=always: opt-in huge-page test
  if [ "$dry" -eq 0 ]; then swapoff -a 2>/dev/null && echo "swapoff -a"; else echo "(dry) swapoff -a"; fi
  setv /sys/kernel/mm/numa/demotion_enabled 0
  for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    [ -e "$g" ] && { [ "$dry" -eq 1 ] || echo performance > "$g" 2>/dev/null; }
  done
  echo "cpu governor -> performance (where available)"
  if [ "$dry" -eq 0 ]; then sync; echo 3 > /proc/sys/vm/drop_caches && echo "dropped page cache"; fi
}

case "$mode" in
  show) show ;;
  tierd)
    common
    setv /proc/sys/kernel/numa_balancing 0           # kernel must not migrate behind tierd
    setv /proc/sys/kernel/perf_event_paranoid -1
    setv /proc/sys/kernel/perf_event_max_sample_rate 1000000   # avoid PEBS throttling
    setv /proc/sys/kernel/perf_cpu_time_max_percent 0
    ;;
  autonuma)
    common
    setv /proc/sys/kernel/numa_balancing 1           # B2: stock AutoNUMA
    ;;
  kerneltier)
    # B3: kernel memory-tiering mode (TPP-style): needs node 1 registered as a lower memory tier
    # (scripts/tier_online.sh after booting with scripts/kexec_pmem.sh); demotes on reclaim, promotes on hint faults.
    common
    setv /sys/kernel/mm/numa/demotion_enabled 1
    setv /proc/sys/kernel/numa_balancing 2
    [ "$(ls -d /sys/devices/virtual/memory_tiering/memory_tier* 2>/dev/null | wc -l)" -ge 2 ] || echo "WARNING: only one memory tier; kernel tiering will not demote"
    ;;
  damon)
    # B4: DAMON migrate_hot/migrate_cold (scripts/damon_tier.sh, -damon kernel). No NUMA balancing; kswapd
    # demotion stays on as the backstop when DAMON promotions fill node 0.
    common
    setv /sys/kernel/mm/numa/demotion_enabled 1
    setv /proc/sys/kernel/numa_balancing 0
    ;;
  static)
    common
    setv /proc/sys/kernel/numa_balancing 0           # B0 / B1
    ;;
  *) echo "usage: $0 tierd|autonuma|kerneltier|damon|static|show [--dry-run]"; exit 2 ;;
esac
echo; echo "state now:"; show
