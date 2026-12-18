#!/bin/bash
# Read-only capability probe. Changes nothing. Run it on every machine you use, and keep the output
# with the results (run_arm.sh and smoke_numa.sh save it as probe.txt in every run directory).
#   bash scripts/probe_env.sh | tee probe-$(hostname).txt

hr() { printf '\n== %s ==\n' "$1"; }
have() { command -v "$1" >/dev/null 2>&1; }
cat_if() { [ -r "$1" ] && printf '%s: %s\n' "$1" "$(cat "$1" 2>/dev/null | tr '\n' ' ')" || printf '%s: (missing)\n' "$1"; }

hr "host"
date -u +"%Y-%m-%dT%H:%M:%SZ"
hostname
uname -a
[ -r /etc/os-release ] && . /etc/os-release && echo "distro: $PRETTY_NAME"
echo "uid: $(id -u) ($(id -un))"

hr "cpu"
if have lscpu; then lscpu | grep -E 'Model name|Vendor ID|^CPU\(s\)|Socket|Thread|Core|NUMA node|L3' ; fi
grep -m1 -o -E 'hypervisor' /proc/cpuinfo >/dev/null && echo "hypervisor flag: PRESENT (VM -> PEBS likely unavailable)" || echo "hypervisor flag: absent (bare metal)"
have systemd-detect-virt && echo "virt: $(systemd-detect-virt 2>/dev/null)"
grep -m1 -o -E '\bpebs\b' /proc/cpuinfo >/dev/null && echo "cpuinfo flag pebs: yes" || echo "cpuinfo flag pebs: no"
grep -m1 -o -E '\bpts\b' /proc/cpuinfo >/dev/null && echo "cpuinfo flag pts: yes" || true

hr "memory / numa"
grep -E 'MemTotal|MemFree|SwapTotal|HugePages_Total' /proc/meminfo
ls -d /sys/devices/system/node/node* 2>/dev/null | tr '\n' ' '; echo
for n in /sys/devices/system/node/node[0-9]*; do
  [ -d "$n" ] || continue
  echo "$(basename "$n"): cpus=$(cat "$n/cpulist" 2>/dev/null) memtotal_kB=$(awk '/MemTotal/{print $4}' "$n/meminfo" 2>/dev/null) distance=$(cat "$n/distance" 2>/dev/null)"
done
have numactl && numactl -H 2>/dev/null | head -20
cat_if /proc/sys/kernel/numa_balancing
cat_if /sys/kernel/mm/numa/demotion_enabled
[ -d /sys/devices/virtual/memory_tiering ] && { echo "memory tiers:"; for t in /sys/devices/virtual/memory_tiering/memory_tier*; do echo "  $(basename "$t"): nodes=$(cat "$t/nodelist" 2>/dev/null)"; done; } || echo "memory_tiering sysfs: (missing)"
cat_if /sys/kernel/mm/transparent_hugepage/enabled
swapon --show 2>/dev/null | sed 's/^/swap: /'

hr "perf / PEBS (tierd signals pebs, pebs-lat)"
cat_if /proc/sys/kernel/perf_event_paranoid
cat_if /proc/sys/kernel/perf_event_max_sample_rate
cat_if /proc/sys/kernel/perf_cpu_time_max_percent
for p in cpu cpu_core cpu_atom; do
  d=/sys/bus/event_source/devices/$p
  [ -d "$d" ] || continue
  echo "core PMU: $p (type $(cat $d/type))"
  for e in mem-loads mem-stores; do
    printf '  %s: %s\n' "$e" "$(cat $d/events/$e 2>/dev/null || echo '(missing)')"
  done
  printf '  format ldlat: %s\n' "$(cat $d/format/ldlat 2>/dev/null || echo '(missing)')"
  printf '  format event/umask: %s / %s\n' "$(cat $d/format/event 2>/dev/null)" "$(cat $d/format/umask 2>/dev/null)"
done
echo "uncore/CHA PMUs (stretch signals crit/latbal): $(ls /sys/bus/event_source/devices 2>/dev/null | grep -E 'cha|imc' | tr '\n' ' ')"
if have perf; then echo "perf: $(perf --version)"; else echo "perf: not installed"; fi

hr "abit signal (idle page tracking) and DAMON"
[ -e /sys/kernel/mm/page_idle/bitmap ] && echo "page_idle bitmap: present" || echo "page_idle bitmap: MISSING (abit unavailable)"
[ -d /sys/kernel/mm/damon/admin ] && echo "DAMON sysfs: present" || echo "DAMON sysfs: missing"
[ -d /sys/kernel/mm/damon/admin ] && cat /sys/kernel/mm/damon/admin/kdamonds/0/contexts/0/avail_operations 2>/dev/null
if [ -r /proc/config.gz ]; then
  zcat /proc/config.gz | grep -E 'CONFIG_(IDLE_PAGE_TRACKING|PAGE_IDLE_FLAG|DAMON|DAMON_SYSFS|DAMON_PADDR|DAMON_VADDR|NUMA_BALANCING|MEMORY_TIERING|ACPI_HMAT|TRANSPARENT_HUGEPAGE)\b'
elif [ -r "/boot/config-$(uname -r)" ]; then
  grep -E 'CONFIG_(IDLE_PAGE_TRACKING|PAGE_IDLE_FLAG|DAMON|DAMON_SYSFS|DAMON_PADDR|DAMON_VADDR|NUMA_BALANCING|ACPI_HMAT|TRANSPARENT_HUGEPAGE)\b' "/boot/config-$(uname -r)"
else
  echo "kernel config: not readable"
fi

hr "migration"
echo "move_pages syscall: libc/kernel always present on NUMA kernels; real test needs >= 2 nodes"
[ "$(ls -d /sys/devices/system/node/node[0-9]* 2>/dev/null | wc -l)" -ge 2 ] && echo "numa nodes >= 2: yes (numa backend usable)" || echo "numa nodes >= 2: NO (use --backend shadow / replay)"

hr "toolchain"
for t in gcc g++ cmake make python3 numactl perf redis-server redis-benchmark memtier_benchmark git; do
  if have "$t"; then printf '%-18s %s\n' "$t" "$($t --version 2>&1 | head -1)"; else printf '%-18s (not found)\n' "$t"; fi
done
echo
echo "done"
