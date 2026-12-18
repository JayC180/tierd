#!/bin/bash
# Correctness checks in a KVM guest before anything touches the host's boot:
#   A  stock Ubuntu kernel: scripts/kexec_pmem.sh + scripts/tier_online.sh give two memory tiers, and the
#      kernel's tiering mode then demotes under pressure (A2)
#   B  the DAMON kernel from scripts/build_damon_kernel.sh boots, and DAMON migrate_hot moves a busy
#      process's pages from node 1 to node 0
# Guest: 4 vCPUs in 2 NUMA nodes (2 GB + 1 GB; q35 then puts node 1 at 4-5 GB, one aligned range like the
# host's; a range below 4 GB came out 1023 MB and pmem refused it as misaligned), Ubuntu 24.04 cloud
# image, user-mode networking. The guest runs scripts/vm_stage.sh at every boot. Performance numbers from a
# guest are not used (no PEBS in a guest on this CPU, and nested paging changes TLB-miss cost).
#   bash scripts/vm_check.sh [A|B|AB]      (FETCH_ONLY=1: download the image only)
# Results: ~/vm/{a,b}.serial, summary lines "RESULT-...".
set -u
cd "$(dirname "$0")/.." || exit 1
WHICH=${1:-AB}
V=$HOME/vm
mkdir -p "$V"
IMG=$V/noble.img
[ -f "$IMG" ] || wget -q -O "$IMG" https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-amd64.img || { echo "image download failed"; exit 1; }
[ "${FETCH_ONLY:-0}" = 1 ] && { echo "image in $IMG"; exit 0; }
command -v qemu-system-x86_64 >/dev/null && command -v cloud-localds >/dev/null ||
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -q qemu-system-x86 qemu-utils cloud-image-utils >/dev/null

b64() { base64 -w0 "$1"; }
cat > "$V/user-data" <<EOF
#cloud-config
password: tiercheck
chpasswd: { expire: false }
packages: [numactl, python3]
write_files:
  - path: /opt/s/kexec_pmem.sh
    permissions: '0755'
    encoding: b64
    content: $(b64 scripts/kexec_pmem.sh)
  - path: /opt/s/tier_online.sh
    permissions: '0755'
    encoding: b64
    content: $(b64 scripts/tier_online.sh)
  - path: /opt/s/vm_stage.sh
    permissions: '0755'
    encoding: b64
    content: $(b64 scripts/vm_stage.sh)
  - path: /etc/systemd/system/tiercheck.service
    content: |
      [Unit]
      Description=tierd VM checks
      After=multi-user.target
      [Service]
      Type=oneshot
      ExecStart=/opt/s/vm_stage.sh
      [Install]
      WantedBy=multi-user.target
runcmd:
  - [systemctl, daemon-reload]
  - [systemctl, enable, tiercheck.service]
  - [systemctl, start, --no-block, tiercheck.service]
EOF
echo "instance-id: tiercheck-$(date +%s)" > "$V/meta-data"
cloud-localds "$V/seed.iso" "$V/user-data" "$V/meta-data"

vm() {  # name timeout_s [qemu args...]
  local name=$1 to=$2; shift 2
  sudo rm -f "$V/$name.qcow2" "$V/$name.serial"   # qemu runs as root (/dev/kvm is root:kvm)
  qemu-img create -q -f qcow2 -b "$IMG" -F qcow2 "$V/$name.qcow2" 10G
  # Guest on node-1 CPUs and memory, so a running host batch (node-0 CPUs) is disturbed as little as possible.
  sudo timeout "$to" numactl --cpunodebind=1 --membind=1 qemu-system-x86_64 -enable-kvm -machine q35 -cpu host \
    -smp 4,sockets=2,cores=2,threads=1 -m 3072M \
    -object memory-backend-ram,id=m0,size=2048M -object memory-backend-ram,id=m1,size=1024M \
    -numa node,nodeid=0,cpus=0-1,memdev=m0 -numa node,nodeid=1,cpus=2-3,memdev=m1 \
    -drive file="$V/$name.qcow2",if=virtio -drive file="$V/seed.iso",if=virtio,format=raw \
    -nic user,model=virtio-net-pci -display none -serial file:"$V/$name.serial" "$@"
  echo "== $name (exit $?)"; grep -a -E "STAGE|RESULT|^  " "$V/$name.serial" | grep -av "cloud-init\|ci-info" | head -40
}

case "$WHICH" in *A*) vm a 1500 ;; esac
case "$WHICH" in *B*)
  KB=$(ls -t "$HOME"/kbuild/vmlinuz-*-damon 2>/dev/null | head -1)
  [ -n "$KB" ] || { echo "no DAMON kernel in ~/kbuild (scripts/build_damon_kernel.sh)"; exit 1; }
  # vda1 = cloudimg root; no initrd: the build has virtio/ext4/vfat/iso9660 built in.
  vm b 1500 -kernel "$KB" -append "root=/dev/vda1 rw console=ttyS0"
;; esac
grep -ah "RESULT" "$V"/*.serial 2>/dev/null
