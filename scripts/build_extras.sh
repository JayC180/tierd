#!/bin/bash
# One-time: build memtier_benchmark from source (Redis load generator) and fetch the STREAM source.
#   sudo bash scripts/build_extras.sh
set -u
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
OWNER=${SUDO_USER:-root}
OWNER_HOME=$(getent passwd "$OWNER" | cut -d: -f6)
if [ -d /mydata ] && [ -w /mydata ]; then DATA=/mydata/tiering; else DATA="$OWNER_HOME/tiering-data"; fi
mkdir -p "$DATA"; chown "$OWNER" "$DATA"
run_as() { if [ "$OWNER" = root ]; then "$@"; else sudo -u "$OWNER" "$@"; fi; }

export DEBIAN_FRONTEND=noninteractive
apt-get -o DPkg::Lock::Timeout=300 -y install autoconf automake libtool pkg-config \
  libevent-dev zlib1g-dev libssl-dev libpcre3-dev libpcre2-dev || echo "WARN: some build deps failed"

if ! command -v memtier_benchmark >/dev/null; then
  echo "== building memtier_benchmark"
  [ -d "$DATA/memtier_benchmark" ] || run_as git clone --depth 1 https://github.com/RedisLabs/memtier_benchmark.git "$DATA/memtier_benchmark"
  ( cd "$DATA/memtier_benchmark" && run_as autoreconf -ivf && run_as ./configure && run_as make -j"$(nproc)" && make install ) \
    || echo "WARN: memtier_benchmark build failed (needed for the redis workload)"
fi
command -v memtier_benchmark >/dev/null && memtier_benchmark --version | head -1

echo "== STREAM source"
[ -f "$DATA/stream.c" ] || run_as curl -fsSL -o "$DATA/stream.c" https://www.cs.virginia.edu/stream/FTP/Code/stream.c \
  || echo "WARN: could not download stream.c (put it at $DATA/stream.c manually)"
ls -l "$DATA/stream.c" 2>/dev/null
echo "== GAP"
ls "$DATA"/gapbs/pr "$DATA"/gapbs/bfs "$DATA"/gapbs/cc 2>/dev/null || echo "GAP not built (scripts/node_setup.sh builds it)"
