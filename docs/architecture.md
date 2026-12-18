# tierd architecture

This document describes how `tierd` is built. Section numbers are referenced from comments in `src/`.

## 1. Goal

`tierd` is a user-space tiered-memory manager in which the *signal* (what the daemon learns about page accesses) and
the *policy* (the rule that decides which pages to move) can be swapped independently, on top of one fixed
*migration mechanism* (the actuator). Two runs can therefore differ only in their signal and their policy.

The fast and slow tiers are two NUMA nodes: the workload runs on node 0's CPUs, node 0's memory is the fast tier and
node 1's memory is the slow tier. `tierd` manages one process's private anonymous memory at 4 KB granularity.
It needs no kernel changes.

Non-goals: managing several processes, huge-page-aware placement, kernel-side mechanisms.

## 2. Data flow

```
                 +----------------------------- tierd (one thread) -------------------------------+
 workload pid    |                                                                                |
   |  PEBS ring  |  SignalSource --events--> PageTable.ingest()                                   |
   |------------>|   - PerfSampler (pebs, pebs-lat)        |  cnt/wsum per page                   |
   |  pagemap +  |   - IdleScanner (abit)                  |                                      |
   |  page_idle  |   - TraceSource (replay)                v                                      |
   |------------>|                                   epoch close (every --epoch-ms)               |
   |             |                                   PageTable.fold(): ewma_s / ewma_l / hist     |
   |             |                                         |                                      |
   |             |                          EpochCtx{table, capacity, budget, stats}              |
   |             |                                         v                                      |
   |             |                              Policy::decide() -> Decision{promote, demote}     |
   |             |                                         |                                      |
   | move_pages  <-- NumaActuator <---- demote first, then promote (<= free capacity)             |
   |             |    or ShadowActuator (virtual tiers)    |                                      |
   |             |                                         v                                      |
   |             |                             JSONL metrics (+ optional --trace-out)             |
   +-------------+--------------------------------------------------------------------------------+
```

Loop (`src/daemon/runner.cpp`):
```
attach: read /proc/pid/maps -> ranges -> PageTable; actuator.attach() fills the initial tiers
repeat:
    until the epoch deadline: source.poll(events) ; table.ingest(events)       # slices of ~20 ms
    table.fold(epoch)                                                         # close the epoch
    policy.decide(ctx, decision)
    filter the decision (right tier, per-epoch budget)
    actuator.migrate(demote -> Slow) ; cap promotions to the free room ; actuator.migrate(promote -> Fast)
    write one JSONL row ; every --range-refresh epochs, re-read the process's mappings
```
In replay the deadline is virtual: events carry the timestamps with which they were ingested, so the assignment of
events to epochs, and hence every decision, reproduces the recorded run.

## 3. Core types (`src/common/types.h`)

- `PageIdx = uint32_t`: index into the dense page table (up to 2^32 pages = 16 TiB).
- `Tier : uint8_t { Fast, Slow, Unknown }`.
- `AccessKind { Load, Store, IdleBit }`.
- `AccessEvent { uint64_t t_ns; uint64_t vaddr; uint32_t weight; AccessKind kind; }`. `weight` is the load latency
  in cycles for PEBS loads, otherwise a neutral value chosen by the source.

## 4. Page table (`src/state/page_table.{h,cpp}`)

A dense array of 24-byte `PageRec`s covering the tracked ranges (64 GB of RSS needs 384 MB):

| field | type | meaning |
|---|---|---|
| `ewma_s` | float | short moving average of effective samples per epoch (valid as of `fold_epoch`) |
| `ewma_l` | float | long moving average |
| `fold_epoch` | uint32 | last epoch in which the page was touched (0 = never) |
| `lat` | uint16 | moving average of the mean sample weight (load latency, cycles) |
| `last_mig` | uint16 | epoch (mod 2^16) of the last migration, 0 = never |
| `cnt` | uint16 | events in the open epoch (saturating) |
| `wsum` | uint16 | sum of event weights in the open epoch (saturating) |
| `hist` | uint8 | touched bits, bit 0 = `fold_epoch`, shifted lazily |
| `tier` | uint8 | `Tier` |

- `ingest(event)` maps the address to an index (binary search over the ranges), bumps `cnt`/`wsum`, appends the page to
  the touched list on its first event of the epoch, and counts the event as a fast, slow or unknown sample by the
  page's *current* tier. Events outside the tracked ranges are counted as `dropped`.
- `fold(epoch)` updates only the pages touched in the epoch. Each moving average first decays by `alpha^gap` for the
  epochs the page was not touched, then takes the epoch's effective count:
  `ewma = alpha * ewma + (1 - alpha) * eff`, where `eff = cnt`, or `wsum / lat_ref` for `pebs-lat`.
- `score(i, epoch) = w_s * ewma_s + w_l * ewma_l`, both decayed to `epoch`. The defaults are `alpha_s = 0.3`,
  `alpha_l = 0.9` (retention per epoch) and `w_s = w_l = 0.5`, so **one sample in an epoch gives a score of
  0.5 x 0.7 + 0.5 x 0.1 = 0.4**, and a page sampled r times in every epoch settles at a score of r. Absolute
  thresholds on this score therefore depend on the signal's sampling rate (paper, Section 5.1).
- Other accessors: `touched()`, `tier_of`, `set_tier`, `count(tier)`, `age`, `hist_at`, `since_migration`,
  `vaddr_of`, `index_of`. `rebuild(ranges)` makes a new table and copies records by address.

## 5. Signals (`src/signals/`)

```cpp
class SignalSource {
  virtual bool open(std::string* err) = 0;
  virtual void poll(uint64_t now_ns, std::vector<AccessEvent>& out) = 0;   // non-blocking
  virtual bool exhausted() const { return false; }                         // true for a finished trace
  virtual uint64_t lost() const { return 0; }                              // samples the source dropped
  virtual const char* name() const = 0;
};
```

- **`PerfSampler`** (`pebs`, `pebs-lat`). One `perf_event_open` per CPU: `sample_type = TID | TIME | ADDR | WEIGHT`,
  `precise_ip = 2`, user space only, `pid = -1` on each of the given CPUs (the workload is pinned there). `pebs` uses
  `MEM_LOAD_RETIRED.L3_MISS` (`event=0xd1,umask=0x20`, the same encoding from Haswell to Ice Lake) with one sample per
  `--period` events. `pebs-lat` uses the `mem-loads` alias with a load-latency threshold (`--ldlat`, default 30
  cycles) and weights every sample by its latency. Each ring buffer (1 + 2^8 pages) is drained by reading `data_head`
  with acquire semantics, copying records across the wrap, and writing `data_tail` with release semantics. Only
  samples of the target process with a user-space address are kept; `PERF_RECORD_LOST` is counted.
- **`IdleScanner`** (`abit`). Every `--scan-ms` (default: one epoch) it reads `/proc/PID/pagemap` for the tracked
  ranges, looks up each present page's idle bit in `/sys/kernel/mm/page_idle/bitmap` (coalescing nearby bitmap
  words), emits an event for every page whose idle bit was cleared, i.e. that was accessed since the last sweep, and
  re-arms the bits. `--scan-frac` sweeps only part of the range per interval. Needs root and
  `CONFIG_IDLE_PAGE_TRACKING`. Re-arming clears the PTE accessed bits, which also affects the kernel's LRU aging
  (harmless with swap off).
- **`TraceSource`** (replay) reads a binary trace (`src/signals/trace_io.h`: header, tracked ranges, then fixed 24-byte
  records `{t_ns, vaddr, weight, kind}`) and releases the events with `t_ns < now`.
- **Recording**: `--trace-out FILE` writes every ingested event with the time of the poll that delivered it (not the
  PEBS timestamp), so a replay assigns events to the same epochs. The header stores only the initial tracked ranges.

## 6. Policies (`src/policy/`)

```cpp
struct EpochCtx {
  uint32_t epoch; double epoch_sec;
  const PageTable* table;
  uint64_t fast_cap_pages, fast_used_pages;
  uint32_t max_promote, max_demote;   // per-epoch budget in pages, from --budget-mbps
  EpochStats stats;                   // events, fast/slow samples, measured ns per migrated page
};
struct Decision { std::vector<PageIdx> promote, demote; };   // promote: slow -> fast, best first
class Policy {
  virtual void configure(const Params&) {}
  virtual void decide(const EpochCtx&, Decision&) = 0;
  virtual const char* name() const = 0;
  virtual std::string metrics_json() const;   // extra fields for the epoch row
};
```
Policies are created by name in `registry.cpp`, and their parameters arrive as `--param key=value`. Policies must be
deterministic (no wall clock, no unseeded randomness), so that a replayed trace produces the same decisions.

| policy | rule | main parameters (default) |
|---|---|---|
| `none` | never migrates (first-touch baseline plus the signal's cost) | |
| `threshold` | promotes slow pages touched this epoch whose score reaches `hot`; demotes fast pages whose score is below `cold`, only as needed to make room (HeMem-like) | `hot=2.0 cold=0.25 min_residency=2` |
| `recency` | promotes slow pages touched this epoch and in at least `min_touches` of the last `window` epochs; demotes fast pages untouched for at least `window` epochs, oldest first, only as needed (TPP/LRU-like) | `window=4 min_touches=2` |
| `topk` | ranks: swaps the hottest slow pages with the coldest fast pages while `score_p > (1+hyst) score_q + margin`, optionally gated by a migration cost-benefit test (Memtis/ARMS-like) | `min_score=0.5 hyst=0.25 margin=0.25 cost_gate=1` |
| `adaptive` | ranks like `topk` on a blend of the two averages that trusts the short one more for 20 epochs after the hot set moves (ARMS-like), and checks afterwards whether its swaps paid off (below) | `min_score=0.2 window=8 w_hist=0.3 w_recent=0.8` |
| `pingpong` | moves random pages back and forth without changing the placement, to measure what migration costs the workload | `rate=4096 hot=0` |

The paper's experiments use `topk` with `min_score=0.2`. Calibrated `threshold` uses `hot=0.2 cold=0.05`, calibrated
`recency` uses `window=8 min_touches=1`.

**Payoff check** (`ThrashGuard` in `policy_util.h`; opt-in for the other ranking policies with `guard=1`, built into
`adaptive`). Six epochs after each batch of swaps, it compares how often the promoted and the demoted pages were
sampled again (`lift`). In `adaptive`, a lift below 2 raises an evidence level, so that candidates must be touched in
one more of the last eight epochs; a lift above 3 lowers it; a level left without a judgement for 10 epochs decays by
one; and a sudden jump of the slow-tier sample share (the hot set moved) resets it. At the top level a failed check
closes promotions for a while.

Victims are found by `find_cold_fast()`, a clock-hand scan over the fast pages that returns the `n` pages with the
lowest key (score, or negative age for `recency`), examining at most `scan_limit` pages per call. Pages migrated
within `min_residency` epochs are never chosen.

## 7. Actuator (`src/actuator/`)

```cpp
class Actuator {
  virtual bool attach(PageTable&, std::string* err) = 0;   // fill the initial tiers
  virtual void sync_new(PageTable&) {}                     // tiers of pages added by a range rebuild
  virtual MigrateResult migrate(PageTable&, const std::vector<PageIdx>&, Tier dst) = 0;
  virtual const char* name() const = 0;
};
```
- **`NumaActuator`** queries every page's node at attach with `move_pages(pid, n, pages, NULL, status, 0)` (4,096
  pages per call). `migrate()` splits the list into batches of 4,096 pages and moves them on `--migrators` threads
  with `move_pages(..., MPOL_MF_MOVE)`. A page counts as moved if its status equals the destination node. The time
  per page feeds `EpochStats.mig_ns_per_page`, which `topk`'s cost gate uses once it is known.
- **`ShadowActuator`** keeps tiers as labels only (single-node machines, replay). A page is placed when it is first
  seen: fast while there is room, else slow.

## 8. Runner, command line, output (`src/daemon/`)

```
tierd (--pid PID | --replay TRACE) [options]
  --backend numa|shadow            (replay forces shadow)
  --signal pebs|pebs-lat|abit      (replay: pebs-lat only turns on latency weighting)
  --policy none|threshold|recency|topk|adaptive|pingpong   --param key=value (repeatable)
  --fast-node N --slow-node N      (0 / 1)
  --fast-ratio R | --fast-cap-mb N fast tier size; R = fast / tracked RSS
  --fast-free-floor-mb N           numa: keep the fast node's MemFree >= N MB (0 = off)
  --fast-free-floor-net 0|1        the floor limits net growth only; swaps continue (0)
  --epoch-ms N (500) --budget-mbps X (1000) --migrators N (4)
  --budget-busy-mbps X --busy-events N   epochs with >= N events migrate at most X MB/s (off)
  --cpus LIST (all online) --period N (1009) --stores 0|1 --ldlat N (30) --event "event=0x..,umask=0x.." --lat-ref X (100)
  --scan-ms N --scan-frac F        (abit)
  --min-range-mb N (4) --range-refresh N (10 epochs, 0 = off)
  --alpha-s X --alpha-l X --w-s X --w-l X   score: moving-average retention and blend
  --duration-s S --out FILE.jsonl --trace-out FILE
```
The scripts pass `--period 5003` for `pebs` (the paper's default) and `--period 100` for `pebs-lat`.

- **Capacity.** `--fast-ratio` is resolved once at attach (fast pages = ratio x tracked pages). Each epoch the runner
  drops decisions for pages already in the target tier, truncates both lists to the per-epoch budget, demotes first,
  and then promotes at most the free room.
- **Free floors** (numa backend). The software capacity only knows `tierd`'s own pages, but the workload's new
  allocations also need room on the fast node. `--fast-free-floor-mb N` stops promotions that would take the node's
  `MemFree` below N MB. With `--fast-free-floor-net 1` the floor limits only the *net* growth of the fast tier: the
  policy is told it has only `max(0, MemFree - N)` free slots, so it pairs further promotions with demotions, and each
  epoch may promote at most that spare plus the pages it just demoted.
- **Load-aware budget.** With `--budget-busy-mbps X --busy-events N`, an epoch with at least N signal events migrates
  at most X MB/s instead of `--budget-mbps`.
- **Policy defaults set by the runner**: `sample_scale = period` for the PEBS signals (1 for `abit`), and
  `cost_gate = 0` for `abit`.
- **Output** is JSONL with three row types: `config` (once), `epoch` (every epoch) and `summary` (at the end).
  Epoch rows contain `epoch, t_s, events, fast_samples, slow_samples, fast_share, dropped, lost, touched,
  promote_req, promote_done, demote_req, demote_done, failed, fast_used, ns_per_page, cpu_user_s, cpu_sys_s,
  ingest_ms, fold_ms, policy_ms, loop_ms`, plus the policy's own fields (`guard_*`, `ad_need`, `ad_w`) and, with a
  floor, `node_free_mb` and `floor_cut`. CPU times are cumulative. The summary row has `epochs, events, promoted,
  demoted, failed, lost, table_bytes, cpu_user_s, cpu_sys_s, wall_s, floor_cut` (and `busy_epochs`).
- The daemon stops at `--duration-s`, when the workload exits, on SIGINT/SIGTERM, or at the end of a trace.
- Root (or `perf_event_paranoid <= 0`) is needed for system-wide PEBS, `page_idle`, and `move_pages` on another
  process.

## 9. Benchmarks

- `bench/gups.c`: random updates to a table, a fraction of which (`--hot-frac`) goes to a contiguous hot window
  (`--hot-gb`) that jumps every `--shift-s` seconds. `--schedule` turns it into an open-loop server with Poisson
  request arrivals and per-request latency (see the file header).
- `bench/tierhog.c`: a balloon that pins node-0 memory until only `--leave-mb` remains free, which caps the fast tier
  physically for every arm, including the kernel baselines. `--hugetlb` uses the node's huge-page pool instead, so
  that the kernel can still reclaim (and demote) everything else on the node.
- `bench/memlat.c`: dependent-load latency for a range of buffer sizes (testbed characterization).

## 10. Pitfalls

1. `move_pages` with `MPOL_MF_MOVE` moves only pages mapped by the target process alone; that covers private
   anonymous memory. Pages that are not present return `-ENOENT`.
2. The fast node can refuse a promotion (`-ENOMEM`) although the software capacity has room: kernel watermarks and
   reserves live on the same node. The harness leaves `fast_ratio x RSS + HEADROOM_MB` free (600 MB on our machine;
   measure it with `scripts/headroom_check.sh`). Failed moves are counted in `failed`, not fatal.
3. PEBS addresses are virtual: kernel addresses and `addr == 0` are dropped. With `pebs-lat`, only loads slower than
   the `ldlat` threshold are sampled.
4. THP must be off (the scripts set `never`). Otherwise a sampled 4 KB address belongs to a 2 MB page, and
   `move_pages` moves all of it.
5. `numa_balancing` must be 0 while `tierd` runs, or the kernel migrates pages behind its back.
6. The kernel's memory tiering mode only promotes from a lower tier whose node has no CPUs, and it demotes only
   through kswapd, which stops for good once a node is marked unreclaimable. See `scripts/tier_online.sh` and
   `tierhog --hugetlb`/`--revive`.
