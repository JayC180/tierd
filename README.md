# tierd: signal or policy in tiered memory?

In OS, the published tiered-memory systems each bundle their own access signal, placement policy and migration mechanism, which makes it hard to tell which part produces their results. `tierd` is a user-space daemon that separates them: three signals and four policies modelled on prior systems run as interchangeable modules over one fixed `move_pages` mechanism, on a two-socket server whose remote socket serves as the slow tier.

The resulting paper is at [`paper/`](./paper.pdf) (*Signal or Policy? An Anatomy of Tiered Memory*). Main findings:

- **Absolute thresholds belong to the signal.** With its default bar, the HeMem-style `threshold` policy promotes nothing under PEBS sampling at period 5003, because one sample only lifts a page's score to 0.4. Rescaled so that one sample is enough, it ties the best ranking policies on GUPS.
- **Tracking speed belongs to the signal.** After the hot set moves, every policy that acts on the first sample needs 23-24 s at period 5003 to recover 90% of the lost throughput, and the policies stay within 0.3% of each other. With the hot set moving every 25 s, sampling five times as often raises the share of the first-touch-to-all-fast difference that is closed from 39% to 60%; sampling even more often costs more than it gains.
- **Robustness belongs to the policy.** With the denser `pebs-lat` signal, `topk` acts on noise on STREAM: it moves four times as many pages and loses about half of its gain. `adaptive`, which ranks the same way but checks afterwards whether its swaps paid off, moves about 1 M pages with either signal.
- **Free fast memory has value.** On graph workloads (GAP) first-touch beats every ranking policy, because the fast memory it leaves free is where the next search's arrays are allocated. A floor on the fast tier's *net* growth restores this while still allowing swaps, and makes `tierd` improve on first-touch on GUPS, GAP-bfs, GAP-cc and STREAM. None of the Linux mechanisms (AutoNUMA, the kernel's memory tiering mode, DAMON) improves on first-touch at a 1/4 fast tier.
- **Placement becomes capacity.** Under bursty server load, a better placement lets a GUPS-based server sustain a higher load, but migration raises tail latency while pages are moving.

## Repository layout

```
src/        tierd (C++17): signals/, state/ (page table), policy/, actuator/, daemon/ (epoch loop, CLI)
bench/      gups.c (moving hot set, optional open-loop server mode), tierhog.c (fast-tier balloon), memlat.c
scripts/    machine setup, one run (smoke_numa.sh = GUPS, run_arm.sh = GAP/STREAM/Redis), batches (sweep.sh,
            sweep_wl.sh, server.sh), kernel baselines (kexec_pmem.sh, tier_online.sh, damon_tier.sh), testbed checks
configs/    the batch configurations behind the paper's tables and figures
analysis/   Python (uv project): summaries, medians and ranges, per-phase recovery, server latency, trace replay
docs/       architecture.md: how tierd works
```

## Requirements

- Bare-metal x86-64 Linux with two NUMA nodes and root access. The `pebs` and `pebs-lat` signals need an Intel CPU with PEBS (tested on Skylake-SP; PEBS is usually unavailable in VMs). `abit` needs `CONFIG_IDLE_PAGE_TRACKING`.
- CMake >= 3.16 and a C++17 compiler; Python >= 3.11 with [uv](https://docs.astral.sh/uv/) for the analysis.
- The paper's testbed: a CloudLab c220g5 (2 x Xeon Silver 4114, 10 cores and ~95 GB of DRAM per socket) running Ubuntu with Linux 6.8. Workloads run on socket 0, so socket 1's memory is the slow tier (1.64x the latency of local memory for dependent loads).

## Build

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```
This builds `build/tierd`, `build/gups`, `build/tierhog` and `build/memlat`.

Without a NUMA machine you can still run every policy offline. `analysis/replay_check.sh` generates synthetic traces and replays them through `tierd`'s policies on virtual tiers:
```
bash analysis/replay_check.sh
```

## Running on a two-node machine

```
sudo bash scripts/node_setup.sh          # packages, GAP benchmark, build, persistent kernel settings
sudo reboot
sudo bash scripts/node_setup.sh check    # verify after the reboot
sudo bash scripts/build_extras.sh        # STREAM source (and memtier_benchmark for the optional Redis workload)
```
`node_setup.sh` disables THP, swap and NUMA balancing, allows unrestricted `perf`, and sets the performance CPU
governor. Use a machine dedicated to the experiments.

One GUPS run (8 GB table, 1 GB hot window, 1/4 fast tier, `adaptive` on PEBS):
```
sudo bash scripts/smoke_numa.sh 8 0.25 adaptive pebs      # -> smoke-HHMMSS/
bash scripts/summarize.sh smoke-HHMMSS
```
One GAP or STREAM run (run the `b0` arm first on a new machine: it records the RSS that sizes the fast tier):
```
sudo bash scripts/run_arm.sh gap b0 1.0
sudo POLICY=adaptive SIGNAL=pebs PERIOD=5003 bash scripts/run_arm.sh gap tierd 0.25
```
Each run caps the fast tier with `tierhog`, which pins node-0 memory until only `fast_ratio x RSS + 600 MB` stays free; the 600 MB covers node-0 memory that the kernel keeps for itself (`HEADROOM_MB`; measure it on other machines with `scripts/headroom_check.sh`). Arms: `b0` all-fast, `b1` first-touch (no migration), `b2` AutoNUMA, `b3` the kernel's memory tiering mode, `b4` DAMON, `tierd`.

`tierd` can also attach to any running process whose memory is split across the two nodes:
```
sudo build/tierd --pid PID --signal pebs --period 5003 --policy adaptive --fast-ratio 0.25 --cpus 0-9 --out run.jsonl
```
See [`docs/architecture.md`](docs/architecture.md) for all options and the JSONL output.

## Reproducing the paper

Every batch writes `sweep-MMDD-HHMM/` (GUPS) or `sweepwl-MMDD-HHMM/` (GAP, STREAM) with one directory per run and a `summary.tsv`. The paper reports the median of three runs (`REPS=3`); `analysis/run.sh claims.py --ref LABEL DIR` prints medians, ranges and the change against a reference arm. Each config file lists its exact commands.

| Paper | Configs | Notes |
|---|---|---|
| Table 2, Figure 2: signal x policy matrix | `gups_matrix.cfg`, `wl_matrix.cfg` | 1/4 fast tier |
| Section 5.2: tracking a moving hot set | `gups_tracking.cfg`, `gups_trace.cfg` | `SHIFT_S=10/25/100`; traces replay offline |
| Table 3, Section 5.3: free fast memory, net floor | `floor_gups.cfg`, `floor_wl.cfg` | `SLOW_HOG=2` for the slower tier, `GAP_KERNEL=cc` |
| Figure 3, Section 5.4: Linux mechanisms | `linux_gups.cfg`, `linux_wl.cfg` | 6.12 kernel, tiered boot (below) |
| Table 4, Figure 4, Section 6: GUPS as a server | `server.cfg`, `server_migration.cfg`, `server_busy.cfg` | `scripts/server.sh SCENARIO` |
| Section 4.1: testbed numbers | | `scripts/testbed_char.sh`, `tier_curve.sh`, `headroom_check.sh` |

For example:
```
sudo REPS=3 bash scripts/sweep.sh configs/gups_matrix.cfg
sudo REPS=3 bash scripts/sweep_wl.sh configs/wl_matrix.cfg
sudo ARMS='b0|b1|adaptive|adaptive-1009' bash scripts/server.sh long-burst configs/server.cfg
```
Numbers from different machines or kernel boots are not comparable; compare arms within one batch or boot. `PERF_STAT=1` adds hardware counters to a run (`scripts/hwprof.sh`), but it changes run times by about 1%, so the paper's performance numbers were measured without it.

### Linux baselines

The kernel's memory tiering mode only promotes from a lower tier whose node has no CPUs, and DAMON's migration actions need Linux 6.11 or later. The paper therefore runs all arms of Section 5.4 in one special boot:
1. Build a 6.12 kernel with DAMON on the machine: `bash scripts/build_damon_kernel.sh` (it is not added to GRUB). `scripts/vm_check.sh` can test steps 2-3 in a KVM guest first.
2. Boot it once with `kexec`, with node 1's RAM reserved as legacy persistent memory (any later reboot returns to the normal boot): `sudo KERNEL=~/kbuild/vmlinuz-<ver> INITRD=~/kbuild/initrd.img-<ver> GO=1 bash scripts/kexec_pmem.sh`. Without `KERNEL`/`INITRD` the running kernel is used, which is enough for the kernel tiering mode alone.
3. `sudo bash scripts/tier_online.sh` gives node 1's memory back as a lower memory tier and takes node 1's CPUs offline.
4. Run the `linux_*.cfg` batches with `HOG_ARGS=--hugetlb`, so that the balloon stays off the kernel's LRU lists.

## Analysis

```
analysis/run.sh summary.py sweep-MMDD-HHMM                  # one line per run
analysis/run.sh claims.py --ref b1-static sweep-MMDD-HHMM   # median [range] per label, change vs a reference
analysis/run.sh phases.py sweep-MMDD-HHMM                   # per-phase throughput and recovery after shifts
analysis/run.sh timeline.py sweep-MMDD-HHMM/LABEL-r1        # one run over time
analysis/run.sh server.py sweep-MMDD-HHMM                   # server mode: throughput and latency per segment
```

## License

MIT, see [LICENSE](LICENSE).
