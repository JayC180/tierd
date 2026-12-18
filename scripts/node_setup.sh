#!/bin/bash
# One-time CloudLab node setup (Ubuntu 22.04/24.04). Idempotent: safe to re-run.
#
#   scp the project to the node, then on the node:
#   sudo bash scripts/node_setup.sh            # install, build, persist kernel settings
#   sudo reboot
#   sudo bash scripts/node_setup.sh check      # after the reboot: verify everything
#
# Per-arm knobs (numa_balancing 1 for AutoNUMA, etc.) are still set by scripts/setup_tiers.sh;
# this script only fixes the things that should hold for every run.
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
OWNER=${SUDO_USER:-root}
OWNER_HOME=$(getent passwd "$OWNER" | cut -d: -f6)
if [ -d /mydata ] && [ -w /mydata ]; then DATA=/mydata/tiering; else DATA="$OWNER_HOME/tiering-data"; fi

[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
run_as() { if [ "$OWNER" = root ]; then "$@"; else sudo -u "$OWNER" "$@"; fi; }

check() {
  echo "== repo:  $REPO"
  echo "== data:  $DATA"
  for f in /proc/sys/kernel/numa_balancing /proc/sys/kernel/perf_event_paranoid \
           /proc/sys/kernel/perf_event_max_sample_rate /proc/sys/kernel/perf_cpu_time_max_percent \
           /sys/kernel/mm/transparent_hugepage/enabled /sys/kernel/mm/numa/demotion_enabled; do
    printf '%-58s %s\n' "$f" "$(cat $f 2>/dev/null | tr '\n' ' ')"
  done
  echo "swap: $(swapon --show --noheadings | wc -l) active (want 0)"
  echo "governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
  echo "tierd-boot.service: $(systemctl is-enabled tierd-boot.service 2>&1) / $(systemctl is-active tierd-boot.service 2>&1)"
  echo "numa nodes: $(ls -d /sys/devices/system/node/node[0-9]* | wc -l)"
  for b in tierd gups tierhog; do [ -x "$REPO/build/$b" ] && echo "built: build/$b" || echo "MISSING: build/$b"; done
  ls -d "$DATA"/* 2>/dev/null | sed 's/^/data dir: /'
  df -h / "$DATA" 2>/dev/null | sed 's/^/df: /'
  echo "cmake: $(cmake --version 2>/dev/null | head -1)"
}

if [ "${1:-}" = check ]; then check; exit 0; fi

exec > >(tee -a "$REPO/node_setup.log") 2>&1
echo "== node_setup $(date -u +%FT%TZ) repo=$REPO owner=$OWNER data=$DATA"

# ---- 1. keep background apt jobs from interfering with installs and benchmarks ------------
echo "== stopping unattended upgrades / apt timers"
systemctl disable --now unattended-upgrades apt-daily.timer apt-daily-upgrade.timer 2>/dev/null

# ---- 2. packages --------------------------------------------------------------------------
echo "== apt install"
export DEBIAN_FRONTEND=noninteractive
APT="apt-get -o DPkg::Lock::Timeout=300 -y"
$APT update
$APT install build-essential cmake numactl git rsync curl \
     python3 python3-numpy python3-pandas python3-matplotlib \
     redis-server redis-tools || echo "WARN: some packages failed to install"
$APT install "linux-tools-$(uname -r)" 2>/dev/null || echo "note: perf tools for $(uname -r) not installed (perf may already exist)"
# Redis is started per experiment by the harness, not as a service.
systemctl disable --now redis-server 2>/dev/null

# ---- 3. directories -----------------------------------------------------------------------
echo "== directories under $DATA"
mkdir -p "$DATA"/{results,graphs,redis,logs}
chown -R "$OWNER":"$(id -gn "$OWNER")" "$DATA"
if [ ! -e "$REPO/results" ]; then run_as ln -s "$DATA/results" "$REPO/results"; fi

# ---- 4. GAP benchmark suite (optional; needs internet) ------------------------------------
if [ ! -x "$DATA/gapbs/pr" ]; then
  echo "== building GAP"
  [ -d "$DATA/gapbs" ] || run_as git clone --depth 1 https://github.com/sbeamer/gapbs.git "$DATA/gapbs"
  run_as make -C "$DATA/gapbs" -j"$(nproc)" || echo "WARN: GAP build failed (not needed for the first experiments)"
fi

# ---- 5. build the project -----------------------------------------------------------------
echo "== building project"
if [ -f "$REPO/CMakeLists.txt" ]; then
  run_as cmake -S "$REPO" -B "$REPO/build" -DCMAKE_BUILD_TYPE=Release \
    && run_as cmake --build "$REPO/build" -j"$(nproc)" \
    || echo "WARN: project build failed; fix the errors above and re-run"
else
  echo "WARN: no CMakeLists.txt in $REPO"
fi

# ---- 6. kernel settings that must survive the reboot --------------------------------------
echo "== persistent sysctl: /etc/sysctl.d/99-tierd.conf"
cat > /etc/sysctl.d/99-tierd.conf <<'EOF'
# tiering experiments: PEBS needs unrestricted perf and a high sample-rate limit
kernel.perf_event_paranoid = -1
kernel.perf_event_max_sample_rate = 1000000
kernel.perf_cpu_time_max_percent = 0
# default off so the kernel never migrates behind tierd; scripts/setup_tiers.sh autonuma turns it on for B2
kernel.numa_balancing = 0
EOF
sysctl --system >/dev/null

echo "== boot service: THP never, no swap, no demotion, performance governor"
cat > /usr/local/sbin/tierd-boot.sh <<'EOF'
#!/bin/bash
echo never > /sys/kernel/mm/transparent_hugepage/enabled
echo never > /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null
echo 0 > /sys/kernel/mm/numa/demotion_enabled 2>/dev/null
swapoff -a 2>/dev/null
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
  [ -e "$g" ] && echo performance > "$g" 2>/dev/null
done
exit 0
EOF
chmod +x /usr/local/sbin/tierd-boot.sh
cat > /etc/systemd/system/tierd-boot.service <<'EOF'
[Unit]
Description=Kernel settings for tiering experiments
After=sysinit.target

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/tierd-boot.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable --now tierd-boot.service

echo
check
echo
echo "Setup done (log: $REPO/node_setup.log). Now: sudo reboot, then: sudo bash scripts/node_setup.sh check"
