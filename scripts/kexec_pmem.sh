#!/bin/bash
# One-shot kexec boot, for kernel baselines that need a different kernel or boot options. kexec skips the
# firmware POST and does not touch GRUB, so any later reboot or power cycle comes back to the normal setup.
#
# Default (PMEM=1): the *same* kernel with all of node 1's RAM reserved as legacy persistent memory
# (memmap=SIZE!START), so scripts/tier_online.sh can hand it back through kmem as a lower memory tier: a real
# two-tier setup for the stock kernel's tiering mode (B3) without rebuilding anything.
# With KERNEL=/path/vmlinuz INITRD=/path/initrd PMEM=0: boot another kernel (e.g. the DAMON build) as-is.
#
#   sudo bash scripts/kexec_pmem.sh            # check + load only (dry run)
#   sudo GO=1 bash scripts/kexec_pmem.sh       # load and boot into it (ssh drops; back in ~1-2 min)
#
# The pmem range must cover ALL of node 1's RAM, or node 1 keeps its DRAM tier. It is read from the boot log
# ("node 1: [mem ...]"; must be one contiguous range) unless RANGE=SIZE!START is given.
# Example (c220g5): node 1 = [0x1840000000, 0x3040000000) = 96 GB -> RANGE 98304M!0x1840000000.
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
PMEM=${PMEM:-1}
K=${KERNEL:-/boot/vmlinuz-$(uname -r)}
I=${INITRD:-/boot/initrd.img-$(uname -r)}
[ -f "$K" ] && [ -f "$I" ] || { echo "missing kernel $K or initrd $I"; exit 1; }

EXTRA=""
if [ "$PMEM" = 1 ]; then
  if grep -q 'memmap=' /proc/cmdline; then
    # Already in the pmem boot. FORCE=1 reboots into it again (fresh state, same memmap=).
    [ "${FORCE:-0}" = 1 ] || { echo "already booted with memmap= ($(cat /proc/cmdline)); FORCE=1 to redo"; exit 0; }
    RANGE=$(grep -o 'memmap=[^ ]*' /proc/cmdline | head -1 | cut -d= -f2)
    SAME=1
  fi
  if [ -z "${RANGE:-}" ]; then
    log=$(journalctl -k -b 0 --no-pager 2>/dev/null || dmesg)
    n=$(echo "$log" | grep -cE 'node +1: \[mem 0x' || true)
    [ "$n" = 1 ] || { echo "node 1 has $n RAM ranges in the boot log (need exactly 1); give RANGE=SIZE!START"; exit 1; }
    read -r s e < <(echo "$log" | sed -nE 's/.*node +1: \[mem (0x[0-9a-f]+)-(0x[0-9a-f]+)\].*/\1 \2/p' | head -1)
    RANGE="$(( (e + 1 - s) >> 20 ))M!$s"
  fi
  [ "${SAME:-0}" = 1 ] || EXTRA="memmap=$RANGE"
  echo "node 1 RAM -> pmem: $RANGE"
  # kexec places its segments and setup data at the top of RAM, which is inside node 1. That splits the
  # pmem range into misaligned pieces (seen in the VM check), so keep everything below node 1.
  # -c (kexec_load): with kexec-tools' default kexec_file_load the kernel places the segments itself and
  # ignores --mem-max. Needs no Secure Boot lockdown (legacy-BIOS CloudLab nodes have none).
  MEMMAX=(-c --mem-max="$(printf '0x%x' $(( ${RANGE#*!} - 1 )))")
fi

export DEBIAN_FRONTEND=noninteractive
# kexec-tools must not take over normal reboots.
echo "kexec-tools kexec-tools/load_kexec boolean false" | debconf-set-selections
command -v kexec >/dev/null || apt-get install -y -q kexec-tools >/dev/null
if [ "$PMEM" = 1 ]; then
  { command -v ndctl && command -v daxctl; } >/dev/null || apt-get install -y -q ndctl daxctl >/dev/null
fi
CMD="$(sed 's/^BOOT_IMAGE=[^ ]* //' /proc/cmdline) $EXTRA"
echo "kernel $K"; echo "initrd $I"; echo "cmdline: $CMD"
echo "kexec ${MEMMAX[*]:-}"
kexec -l "$K" --initrd="$I" --append="$CMD" ${MEMMAX[@]+"${MEMMAX[@]}"}
echo "loaded."
[ "${GO:-0}" = 1 ] || { echo "dry run: rerun with GO=1 to boot into it"; exit 0; }
sync
systemctl kexec
