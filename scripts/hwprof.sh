#!/bin/bash
# Optional hardware profile of one run (sourced by run_arm.sh and smoke_numa.sh). Off unless PERF_STAT=1,
# so runs without it behave exactly as before.
#   hw_start OUT PID FULL   FULL=1: no PEBS user in this arm, so more core events fit (see below)
#   hw_stop                 stop the collectors (call after the workload finished or tierd stopped)
# Files in OUT:
#   hw_config.txt     what was collected and how (perf version, events, nmi_watchdog)
#   perf_core.csv     node-0 CPUs, every 10 s: cycles, instructions, L3-miss loads served by local DRAM
#                     (node 0) and by remote DRAM (node 1); FULL adds stall cycles and page walks
#   perf_imc.csv      memory-controller reads/writes per socket, every 1 s (uncore IMC CAS counts, MiB)
#   cpu_start.txt / cpu_end.txt   /proc/stat per-CPU lines (busy time of each CPU)
#   numastat_start.txt, numastat_mid.txt   per-node memory of the workload process (at attach, +60 s)
#   top_mid.txt       per-thread CPU use of the workload at +60 s
# HW_PARTS (default "core imc snap"): which collectors run, to find which one changes the workload's speed
# (we saw about ±1.2% with PERF_STAT=1). core = perf_core.csv, imc = perf_imc.csv, snap = numastat at attach + the +60 s
# numastat/top snapshot. Opt-in only: corefix = perf_core.csv with cycles,instructions only (fixed counters);
# nm = one read of /proc/PID/numa_maps at attach (the page-table walk numastat does, without numastat).
# Core events use the node-0 CPUs system-wide (the workload is pinned there), so threads created later are
# counted too. When tierd runs it holds one general-purpose counter per CPU for PEBS; the default event set
# (2 general-purpose events + fixed counters) leaves room for it and the NMI watchdog, so tierd's sampling is
# not multiplexed. perf_core.csv reports the fraction of time each event was counted: check it is 100%.
HW_PIDS=""; HW_SNAP=""; HW_OUT=""

hw_start() {
  [ "${PERF_STAT:-0}" = 1 ] || return 0
  # HW_FULL=0 (opt-in) forces the reduced core set in kernel-only arms too: the full set does not fit with HT and the NMI
  # watchdog on, is multiplexed (57-71% counted) and slows GAP by ~1.3%.
  local out=$1 pid=$2 full=${HW_FULL:-${3:-0}}
  local cpus ev perfbin parts=" ${HW_PARTS:-core imc snap} "
  cpus=$(cat /sys/devices/system/node/node0/cpulist)
  perfbin=$(command -v perf || true)
  # Raw encodings (Skylake-SP, Intel SDM vol. 4): no dependence on perf's event tables.
  ev="cycles,instructions"
  ev="$ev,cpu/event=0xd3,umask=0x01,name=l3miss_local_dram/"    # MEM_LOAD_L3_MISS_RETIRED.LOCAL_DRAM
  ev="$ev,cpu/event=0xd3,umask=0x02,name=l3miss_remote_dram/"   # MEM_LOAD_L3_MISS_RETIRED.REMOTE_DRAM
  if [[ $parts == *" corefix "* ]]; then   # opt-in: fixed counters only (no programmable event), see header
    ev="cycles,instructions"; parts="$parts core "
  elif [ "$full" = 1 ]; then
    ev="$ev,cpu/event=0xa3,umask=0x06,cmask=6,name=stalls_l3_miss/"  # CYCLE_ACTIVITY.STALLS_L3_MISS
    ev="$ev,cpu/event=0xa3,umask=0x04,cmask=4,name=stalls_total/"    # CYCLE_ACTIVITY.STALLS_TOTAL
    ev="$ev,cpu/event=0x08,umask=0x0e,name=dtlb_load_walks/"         # DTLB_LOAD_MISSES.WALK_COMPLETED
  fi
  {
    echo "perf=${perfbin:-missing} $($perfbin --version 2>/dev/null)"
    echo "kernel=$(uname -r) nmi_watchdog=$(cat /proc/sys/kernel/nmi_watchdog 2>/dev/null)"
    echo "pid=$pid full=$full node0_cpus=$cpus"
    echo "core_events=$ev"
    echo "imc_events=uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ (per socket, 1 s)"
    echo "hw_parts=$parts"
  } > "$out/hw_config.txt"
  grep '^cpu[0-9]' /proc/stat > "$out/cpu_start.txt"
  if [[ $parts == *" snap "* ]]; then
    command -v numastat >/dev/null && numastat -p "$pid" > "$out/numastat_start.txt" 2>&1
  fi
  if [[ $parts == *" nm "* ]]; then   # opt-in: the page-table walk of numastat alone (one numa_maps read at attach)
    wc -c < "/proc/$pid/numa_maps" > "$out/numamaps_read.txt" 2>&1
  fi
  if [ -n "$perfbin" ]; then
    if [[ $parts == *" core "* ]]; then
      "$perfbin" stat -a -C "$cpus" -I 10000 -x, -e "$ev" -o "$out/perf_core.csv" 2>> "$out/hw_errors.txt" &
      HW_PIDS="$HW_PIDS $!"
    fi
    if [[ $parts == *" imc "* ]]; then
      "$perfbin" stat -a --per-socket -I 1000 -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ \
        -o "$out/perf_imc.csv" 2>> "$out/hw_errors.txt" &
      HW_PIDS="$HW_PIDS $!"
    fi
  else
    echo "perf not found: no counters" >> "$out/hw_errors.txt"
  fi
  # One mid-run snapshot of placement and per-thread CPU use (cheap; reading numa_maps walks the page tables).
  if [[ $parts == *" snap "* ]]; then
    ( sleep 60
      kill -0 "$pid" 2>/dev/null || exit 0
      command -v numastat >/dev/null && numastat -p "$pid" > "$out/numastat_mid.txt" 2>&1
      top -H -b -n 1 -p "$pid" 2>/dev/null | head -40 > "$out/top_mid.txt"
    ) &
    HW_SNAP=$!
  fi
  HW_OUT=$out
}

# Safe to call twice (normal end + the EXIT trap).
hw_stop() {
  [ -n "$HW_OUT" ] || return 0
  local p
  # perf stat installs its own SIGINT handler (prints totals, flushes the file), so SIGINT reaches it even
  # though a script's background jobs start with SIGINT ignored. The snapshot subshell gets SIGTERM.
  for p in $HW_PIDS; do kill -INT "$p" 2>/dev/null; done
  [ -n "$HW_SNAP" ] && kill -TERM "$HW_SNAP" 2>/dev/null
  for p in $HW_PIDS $HW_SNAP; do wait "$p" 2>/dev/null; done
  grep '^cpu[0-9]' /proc/stat > "$HW_OUT/cpu_end.txt"
  HW_PIDS=""; HW_SNAP=""; HW_OUT=""
}
