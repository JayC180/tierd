#!/bin/bash
# After booting with scripts/kexec_pmem.sh: turn the legacy pmem region (node 1's RAM) into a devdax device and
# online it as system RAM through kmem. kmem registers it with the default dax memory type, which is a lower
# memory tier than DRAM: node 0 = fast tier, node 1 = slow tier, as the kernel's tiering mode expects.
#   sudo bash scripts/tier_online.sh
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
grep -q 'memmap=' /proc/cmdline || { echo "not booted with memmap= (run scripts/kexec_pmem.sh)"; exit 1; }
modprobe -a nd_e820 nd_pmem dax_pmem kmem 2>/dev/null || true   # nd_e820 drives memmap= (legacy) pmem
# Linux counts every memory tier that contains a node with CPUs as top tier: no promotion out of it and no
# hint-fault scanning of its pages (mm/memory-tiers.c, top_tier_adistance). Real slow memory (CXL, PMEM) is
# CPU-less, so take node 1's CPUs offline, as TPP's evaluation does. Workloads and tierd use node-0 CPUs only.
# (With node 1's CPUs online, tiering mode demoted but never promoted: 0 hint faults.)
if [ "${KEEP_NODE1_CPUS:-0}" != 1 ]; then
  for c in /sys/devices/system/node/node1/cpu[0-9]*; do
    [ -e "$c/online" ] && [ "$(cat $c/online)" = 1 ] && echo 0 > "$c/online"
  done
  echo "node 1 CPUs online: $(cat /sys/devices/system/node/node1/cpulist 2>/dev/null) (empty = all offline)"
fi
if ! daxctl list 2>/dev/null | grep -q chardev; then
  # -i: include idle namespaces (a legacy pmem region's namespace0.0 is idle until a mode is set).
  ns=$(ndctl list -N -i | grep -o '"dev":"namespace[0-9.]*"' | head -1 | cut -d'"' -f4)
  ns=${ns:-namespace0.0}
  echo "namespace: $ns"; ndctl list -RNi
  # --map=dev keeps the 1.5 GB of struct pages on node 1 itself, as for normal node-1 RAM.
  ndctl create-namespace --force --reconfig="$ns" --mode=devdax --map=dev
fi
dax=$(daxctl list | grep -o '"chardev":"dax[0-9.]*"' | head -1 | cut -d'"' -f4)
if ! daxctl list -d "$dax" | grep -q '"mode":"system-ram"'; then
  # daxctl refuses while the kernel auto-onlines new memory (Ubuntu's default); it onlines the blocks itself
  # (as ZONE_MOVABLE). Turn auto-online off for this step and restore it after.
  AO=/sys/devices/system/memory/auto_online_blocks
  old=$(cat $AO 2>/dev/null || echo offline)
  echo offline > $AO 2>/dev/null || true
  daxctl reconfigure-device --mode=system-ram "$dax"; rc=$?
  echo "$old" > $AO 2>/dev/null || true
  [ $rc -eq 0 ] || exit $rc
fi
# The top tier is recomputed on memory hotplug, not on CPU hotplug: cycle one node-1 memory block so the
# CPU-offline above takes effect even when the memory was onlined earlier.
blk=$(ls -d /sys/devices/system/node/node1/memory[0-9]* | tail -1)
if [ -n "$blk" ] && echo offline > "$blk/state" 2>/dev/null; then
  echo online_movable > "$blk/state" || echo online > "$blk/state"
  echo "cycled $(basename "$blk") to recompute the top tier"
else
  echo "WARNING: could not cycle a node-1 memory block; the top tier may still include node 1"
fi
echo; numactl -H | sed -n '1,4p;/node 1 size/p;/node 1 free/p'
echo; for t in /sys/devices/virtual/memory_tiering/memory_tier*; do echo "$(basename $t): nodes $(cat $t/nodelist)"; done
n=$(ls -d /sys/devices/virtual/memory_tiering/memory_tier* | wc -l)
[ "$n" -ge 2 ] && echo "OK: $n memory tiers" || { echo "FAILED: only one memory tier"; exit 1; }
