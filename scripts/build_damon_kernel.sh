#!/bin/bash
# Build a 6.12 LTS kernel with DAMON (6.11+ has the migrate_hot / migrate_cold actions) on the node itself, with
# Ubuntu's toolchain and the running kernel's config trimmed to the modules loaded now. Installs its modules
# under /lib/modules/<ver> and writes the kernel + initrd to ~/kbuild/, but never registers it with GRUB:
# it is only ever booted one-shot through kexec:
#   sudo KERNEL=~/kbuild/vmlinuz-<ver> INITRD=~/kbuild/initrd.img-<ver> PMEM=0 GO=1 bash scripts/kexec_pmem.sh
# Do not run while a batch is measuring (it uses every core for ~10-20 min).
#   bash scripts/build_damon_kernel.sh          (FETCH_ONLY=1: only download the source)
set -eu
B=$HOME/kbuild
mkdir -p "$B"
if [ ! -d "$B/linux" ]; then
  git clone -q --depth 1 -b linux-6.12.y https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git "$B/linux"
fi
[ "${FETCH_ONLY:-0}" = 1 ] && { echo "source in $B/linux ($(make -s -C "$B/linux" kernelversion))"; exit 0; }

sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -q build-essential flex bison bc libelf-dev libssl-dev \
  dwarves cpio kmod rsync zstd >/dev/null
cd "$B/linux"
cp "/boot/config-$(uname -r)" .config
yes '' | make localmodconfig >/dev/null 2>&1    # keep only modules loaded on this host (+ the ones forced below)
# DAMON; pmem/dax so the pmem tier also works on this kernel; virtio, ext4, vfat, iso9660 built in so the same
# image boots as a KVM guest without an initrd (scripts/vm_check.sh); no debug info, no Ubuntu signing keys.
scripts/config --set-str LOCALVERSION -damon --disable LOCALVERSION_AUTO \
  --enable DAMON --enable DAMON_VADDR --enable DAMON_PADDR --enable DAMON_SYSFS \
  --module LIBNVDIMM --module BLK_DEV_PMEM --module ND_PFN --module DEV_DAX --module DEV_DAX_PMEM \
  --module DEV_DAX_KMEM --enable X86_PMEM_LEGACY \
  --enable VIRTIO --enable VIRTIO_MENU --enable VIRTIO_PCI --enable VIRTIO_BLK --enable VIRTIO_NET \
  --enable VIRTIO_CONSOLE --enable SCSI_VIRTIO --enable EXT4_FS --enable FAT_FS --enable VFAT_FS \
  --enable NLS_CODEPAGE_437 --enable NLS_ISO8859_1 --enable NLS_ASCII --enable ISO9660_FS \
  --set-str SYSTEM_TRUSTED_KEYS "" --set-str SYSTEM_REVOCATION_KEYS "" --disable MODULE_SIG_FORCE \
  --disable DEBUG_INFO_BTF --disable DEBUG_INFO_DWARF5 --disable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
  --enable DEBUG_INFO_NONE
make olddefconfig >/dev/null
echo "== config:"; grep -E "^CONFIG_(DAMON[A-Z_]*|VIRTIO_BLK|ISO9660_FS|DEV_DAX_KMEM|X86_PMEM_LEGACY)=" .config
for c in DAMON DAMON_PADDR DAMON_SYSFS VIRTIO_BLK; do
  grep -q "^CONFIG_$c=y" .config || { echo "CONFIG_$c is not built in"; exit 1; }
done
time make -j"$(nproc)" bzImage modules > "$B/build.log" 2>&1 || { tail -30 "$B/build.log"; exit 1; }
ver=$(make -s kernelrelease)
sudo make modules_install > /dev/null
cp arch/x86/boot/bzImage "$B/vmlinuz-$ver"
sudo mkinitramfs -o "$B/initrd.img-$ver" "$ver"
sudo chown "$(id -u):$(id -g)" "$B/initrd.img-$ver"
echo "BUILD OK $ver: $B/vmlinuz-$ver $B/initrd.img-$ver"
