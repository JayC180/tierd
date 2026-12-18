#!/bin/bash
# Runs inside the KVM guest of scripts/vm_check.sh at every boot (tiercheck.service). Prints RESULT lines on the
# serial console, then powers the guest off.
#   stock kernel, normal boot  -> check A, stage 1: kexec into the same kernel with node 1 reserved as pmem
#   stock kernel, memmap= boot -> check A, stage 2: online the pmem as a lower tier; then demote under pressure
#   *-damon kernel             -> check B: DAMON migrate_hot moves a busy process's pages from node 1 to node 0
out() { echo "$*" > /dev/ttyS0; echo "$*" >> /var/log/tiercheck.log; }
tiers() { ls -d /sys/devices/virtual/memory_tiering/memory_tier* 2>/dev/null | wc -l; }
S=/opt/s

check_damon() {
  out "STAGE-B $(uname -r)"
  D=/sys/kernel/mm/damon/admin
  [ -d $D ] || { out "RESULT-B FAIL: no $D"; return; }
  # Busy process on a node-1 CPU: first touch puts its 256 MB on node 1; it keeps touching every page.
  taskset -c 2,3 python3 -c '
b = bytearray(256 << 20)
while True:
    for i in range(0, len(b), 4096):
        b[i] = (b[i] + 1) & 255' &
  P=$!
  sleep 10
  pages() { awk -v n="N$1=" '{for (i = 1; i <= NF; i++) if (index($i, n) == 1) s += substr($i, length(n) + 1)} END {print s + 0}' /proc/$P/numa_maps; }
  out "  before: N0=$(pages 0) N1=$(pages 1) pages"
  read -r s e < <(journalctl -k -b 0 --no-pager | sed -nE 's/.*node +1: \[mem (0x[0-9a-f]+)-(0x[0-9a-f]+)\].*/\1 \2/p' | head -1)
  K=$D/kdamonds/0; C=$K/contexts/0; SC=$C/schemes/0
  { echo 1 > $D/kdamonds/nr_kdamonds && echo 1 > $K/contexts/nr_contexts && echo paddr > $C/operations &&
    echo 1 > $C/targets/nr_targets && echo 1 > $C/targets/0/regions/nr_regions &&
    echo $((s)) > $C/targets/0/regions/0/start && echo $((e + 1)) > $C/targets/0/regions/0/end &&
    echo 1 > $C/schemes/nr_schemes && echo migrate_hot > $SC/action && echo 0 > $SC/target_nid &&
    echo 4096 > $SC/access_pattern/sz/min && echo $((1 << 40)) > $SC/access_pattern/sz/max &&
    echo 1 > $SC/access_pattern/nr_accesses/min && echo 4294967295 > $SC/access_pattern/nr_accesses/max &&
    echo 0 > $SC/access_pattern/age/min && echo 4294967295 > $SC/access_pattern/age/max &&
    echo on > $K/state; } 2>/tmp/damon.err || { out "RESULT-B FAIL: DAMON sysfs setup: $(cat /tmp/damon.err)"; return; }
  sleep 40
  echo update_schemes_stats > $K/state 2>/dev/null
  n0=$(pages 0); n1=$(pages 1)
  out "  after 40 s: N0=$n0 N1=$n1 pages; scheme sz_applied=$(cat $SC/stats/sz_applied 2>/dev/null) nr_applied=$(cat $SC/stats/nr_applied 2>/dev/null)"
  echo off > $K/state
  kill $P
  if [ "$n0" -gt "$n1" ]; then out "RESULT-B PASS"; else out "RESULT-B FAIL: pages did not move to node 0"; fi
}

if uname -r | grep -q damon; then
  check_damon
elif ! grep -q 'memmap=' /proc/cmdline; then
  out "STAGE-A1 $(uname -r): $(tiers) memory tier(s); node 1 $(grep MemTotal /sys/devices/system/node/node1/meminfo | awk '{print $4, $5}')"
  DEBIAN_FRONTEND=noninteractive apt-get install -y -q "linux-modules-extra-$(uname -r)" >/dev/null 2>&1
  GO=1 bash $S/kexec_pmem.sh > /tmp/k.log 2>&1 &
  sleep 20
  while read -r l; do out "  kexec: $l"; done < /tmp/k.log
  sleep 300   # systemctl kexec returns at once; the kexec happens while we wait
  out "RESULT-A FAIL: kexec did not happen: $(tail -3 /tmp/k.log | tr '\n' ' ')"
else
  out "STAGE-A2 cmdline: $(cat /proc/cmdline)"
  for d in /sys/kernel/boot_params/data/*; do [ -e "$d/type" ] && out "  setup_data $(basename $d): type $(cat $d/type)"; done
  journalctl -k -b 0 --no-pager | grep -E "user: .*(persistent|usable)" | tail -3 | while read -r l; do out "  $l"; done
  if bash $S/tier_online.sh > /tmp/t.log 2>&1; then out "RESULT-A PASS ($(tiers) tiers)"; else out "RESULT-A FAIL: tier_online"; fi
  while read -r l; do out "  $l"; done < /tmp/t.log
  # Tiering mode under pressure: fill node 0 from a node-0 CPU and check that the kernel demotes to node 1.
  echo 1 > /sys/kernel/mm/numa/demotion_enabled; echo 2 > /proc/sys/kernel/numa_balancing
  d0=$(awk '/^pgdemote_kswapd /{print $2}' /proc/vmstat)
  timeout 60 taskset -c 0,1 python3 -c '
import time
bufs = []
for _ in range(18):
    bufs.append(bytearray(64 << 20)); time.sleep(0.2)
time.sleep(10)' 2>/dev/null
  d1=$(awk '/^pgdemote_kswapd /{print $2}' /proc/vmstat)
  out "  tiering mode: pgdemote_kswapd $d0 -> $d1"
  if [ "$d1" -gt "$d0" ]; then out "RESULT-A2 PASS (kernel demoted $((d1 - d0)) pages)"; else out "RESULT-A2 FAIL: no demotion"; fi
fi
sleep 2
poweroff
