#!/bin/bash
# B4: DAMON-based tiering with DAMOS migrate_hot / migrate_cold (Linux >= 6.11, physical-address monitoring), the
# design of SK hynix's HMSDK and the upstream DAMON tiering example: kdamond 0 watches node 1 (slow) and promotes
# hot regions to node 0; kdamond 1 watches node 0 (fast) and demotes cold regions to node 1. Each direction is
# capped by a DAMOS quota; within the quota DAMOS applies the action to the hottest (coldest) regions first.
# Needs the -damon kernel (scripts/build_damon_kernel.sh) in the pmem-tiered boot (kexec_pmem.sh + tier_online.sh).
#   sudo bash scripts/damon_tier.sh start|stop|stats
# Env knobs: DAMON_{SAMPLE,AGGR,UPDATE}_US DAMON_PROMO_MIN DAMON_DEMO_MAX DAMON_DEMO_AGE DAMON_QUOTA_MB DAMON_NR_{MIN,MAX}
# (run_arm.sh/smoke_numa.sh pass a b4 row's extra field, e.g. "DAMON_QUOTA_MB=32", through env).
# Defaults are DAMON's usual intervals (5 ms sample, 100 ms aggregation, so nr_accesses is 0..20), not tuned.
# 6.12 has no per-node quota goals (those came in 6.16), so demotion runs whenever cold regions exist;
# kswapd demotion (demotion_enabled=1) stays on as the backstop when promotions fill node 0.
set -u
D=/sys/kernel/mm/damon/admin
SAMPLE_US=${DAMON_SAMPLE_US:-5000}; AGGR_US=${DAMON_AGGR_US:-100000}; UPDATE_US=${DAMON_UPDATE_US:-1000000}
PROMO_MIN=${DAMON_PROMO_MIN:-5}    # hot: sampled accessed in >= 5 of the 20 samples per aggregation
DEMO_MAX=${DAMON_DEMO_MAX:-0}      # cold: no sampled access ...
DEMO_AGE=${DAMON_DEMO_AGE:-30}     # ... for >= 30 aggregations (3 s)
QUOTA_MB=${DAMON_QUOTA_MB:-256}    # MB per second, each direction
NR_MIN=${DAMON_NR_MIN:-10}; NR_MAX=${DAMON_NR_MAX:-1000}  # adaptive region count bounds per kdamond
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -d $D ] || { echo "no $D: not a DAMON kernel ($(uname -r))"; exit 1; }

node_range() {  # physical [start, end) spanned by a node's memory blocks
  local bs ids
  bs=$((0x$(cat /sys/devices/system/memory/block_size_bytes)))
  ids=$(ls -d /sys/devices/system/node/node"$1"/memory[0-9]* | sed 's/.*memory//' | sort -n)
  echo $(( $(echo "$ids" | head -1) * bs )) $(( ($(echo "$ids" | tail -1) + 1) * bs ))
}

setup_kdamond() {  # index monitored_node action target_nid nr_min nr_max age_min
  local K=$D/kdamonds/$1 C S s e
  C=$K/contexts/0; S=$C/schemes/0
  read -r s e < <(node_range "$2")
  echo 1 > $K/contexts/nr_contexts
  echo paddr > $C/operations
  echo "$SAMPLE_US" > $C/monitoring_attrs/intervals/sample_us
  echo "$AGGR_US" > $C/monitoring_attrs/intervals/aggr_us
  echo "$UPDATE_US" > $C/monitoring_attrs/intervals/update_us
  echo "$NR_MIN" > $C/monitoring_attrs/nr_regions/min
  echo "$NR_MAX" > $C/monitoring_attrs/nr_regions/max
  echo 1 > $C/targets/nr_targets
  echo 1 > $C/targets/0/regions/nr_regions
  echo "$s" > $C/targets/0/regions/0/start
  echo "$e" > $C/targets/0/regions/0/end
  echo 1 > $C/schemes/nr_schemes
  echo "$3" > $S/action
  echo "$4" > $S/target_nid
  echo 4096 > $S/access_pattern/sz/min
  echo $((1 << 40)) > $S/access_pattern/sz/max
  echo "$5" > $S/access_pattern/nr_accesses/min
  echo "$6" > $S/access_pattern/nr_accesses/max
  echo "$7" > $S/access_pattern/age/min
  echo 4294967295 > $S/access_pattern/age/max
  echo $((QUOTA_MB << 20)) > $S/quotas/bytes
  echo 1000 > $S/quotas/reset_interval_ms
  printf "kdamond %s: node %s [0x%x, 0x%x) %s -> node %s, nr_accesses %s..%s, age >= %s, quota %s MB/s\n" \
    "$1" "$2" "$s" "$e" "$3" "$4" "$5" "$6" "$7" "$QUOTA_MB"
}

stop() {
  local k
  for k in $D/kdamonds/[0-9]*; do
    [ -e "$k/state" ] && [ "$(cat $k/state)" = on ] && echo off > $k/state
  done
  echo 0 > $D/kdamonds/nr_kdamonds 2>/dev/null
  return 0
}

stats() {
  local k S
  for k in $D/kdamonds/[0-9]*; do
    [ -e "$k/state" ] || continue
    [ "$(cat $k/state)" = on ] && echo update_schemes_stats > $k/state
    S=$k/contexts/0/schemes/0
    echo "kdamond $(basename $k) $(cat $S/action) -> node $(cat $S/target_nid):" \
      "nr_tried=$(cat $S/stats/nr_tried) sz_tried=$(cat $S/stats/sz_tried) nr_applied=$(cat $S/stats/nr_applied)" \
      "sz_applied=$(cat $S/stats/sz_applied) qt_exceeds=$(cat $S/stats/qt_exceeds)"
  done
}

case "${1:-}" in
  start)
    stop
    echo 2 > $D/kdamonds/nr_kdamonds
    setup_kdamond 0 1 migrate_hot 0 "$PROMO_MIN" 4294967295 0 || exit 1
    setup_kdamond 1 0 migrate_cold 1 0 "$DEMO_MAX" "$DEMO_AGE" || exit 1
    echo on > $D/kdamonds/0/state && echo on > $D/kdamonds/1/state || { echo "DAMON start failed"; exit 1; }
    echo "intervals sample ${SAMPLE_US} us aggr ${AGGR_US} us update ${UPDATE_US} us; regions ${NR_MIN}..${NR_MAX}"
    echo "DAMON tiering on" ;;
  stop) stats; stop; echo "DAMON tiering off" ;;
  stats) stats ;;
  *) echo "usage: $0 start|stop|stats"; exit 2 ;;
esac
