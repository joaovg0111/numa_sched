# numa_sched

A Linux `sched_ext` (eBPF) NUMA-aware CPU scheduler project.

## Project status

**Phase 1 (benchmarking and baseline groundwork) is done; Phase 2 (the NUMA-aware scheduler `scx_numa`) is in progress: M2 is being measured, M3 is implemented and awaiting calibration.**

1. **`numa_migr`** (`schedulers/migr/`): a deliberately NUMA-oblivious `sched_ext` scheduler that forces a target process (`tgid`) to hop round-robin across NUMA nodes every *N* ms. It is a stressor that simulates worst-case cross-node migration cost and records CPU/node migration telemetry. It is **not** a candidate scheduler.
2. **`scx_numa`** (`schedulers/numa/`): the NUMA-aware scheduler under development. It needs no hints and no changes to the programs it schedules; each milestone builds on the previous one and ends with a measurable gate.
3. **Benchmark suite** (`benchmark/`): microbenchmarks and standard multi-threaded workloads covering memory latency, memory bandwidth, irregular graph traversal, random DRAM lookups and analytical SQL.
4. **Evaluation harness** (`bench.py`, `tools/`): runs any workload under hardware bounds (`local`, `remote`, `remote_far`), the stock Linux scheduler (`cfs`), controlled migration (`migr`) and pluggable custom schedulers (`custom`), writes everything to one results folder, and compares cases with noise-aware pass/fail gates.

### Milestones of `scx_numa`

Final goal: beat the stock Linux scheduler on NUMA-sensitive workloads without regressing general workloads. Every milestone is measured against the previous one (`PREV_BIN` in `tools/run_matrix.sh`) and against `local`, `cfs` and `scx_simple` where relevant.

| Milestone | What it adds | Gate | State |
|---|---|---|---|
| **M0** Topology | sysfs topology: nodes, SMT siblings, distance matrix, nearest-first spill tiers | `make test` passes on 2- and 4-node fixtures | done |
| **M1** Skeleton | per-node vtime queues, nearest-first stealing, stats line, no NUMA policy | within 5% of `scx_simple` on `schbench`, `sched_msg`, `sched_pipe` | done, passed with caveats (gate quality: see `schedulers/numa/README.md`) |
| **M2** Follow memory | memory locator (home node per process) and strict placement on the home node, physical core first | `on_mem_pct` >= 95 and within 3% of `local` at 8 and 16 threads; no regression vs `scx_simple` | implemented, being measured |
| **M3** Strict/flex | flex processes spread over the physical cores of the nearest nodes (per-thread node assignment), classes from rules or from LLC misses per kilo-instruction (PMU) | every cell >= best(`local`, `cfs`) - 3% at 16 and 32 threads, strict workloads not slower than M2 | implemented; classifier thresholds need calibration (`profile` stage) |
| **M4** Multi-process | node load balancing, memory capacity, interleaved and split memory, co-run matrix | co-run matrix | planned |
| **M5** Feedback | PMU classification and feedback on the spill quota; no hints at all | no class flapping; < 1% overhead | planned |
| **M6** Hardening | optional page migration, cpuset/cgroup/hotplug, soak test | soak test | planned |

### Roadmap

- [x] `numa_migr` eBPF `sched_ext` stressor and sysfs topology loader
- [x] Microbenchmarks (`membench` latency/bandwidth, McCalpin `stream` / `stream_omp`)
- [x] Standard workloads (GAPBS, XSBench, DuckDB TPC-H)
- [x] `bench.py` harness: selectable cases, per-run results folder (CSV, log, summary), `--sched` hook
- [x] Scheduler-regression benches (`sched_msg`, `sched_pipe`, `schbench`) and the gate tooling (`tools/compare.py`)
- [ ] Baseline NUMA sensitivity characterization on the 4-node machine (`local`/`cfs` measured; `remote` tiers pending)
- [ ] NUMA-aware `sched_ext` scheduler: M0, M1 done, M2 in measurement (see the table above)
- [ ] Phase 2 workloads (multi-process / client-server, e.g. Memcached + `memtier_benchmark`)

---

## Repository structure

```text
.
├── Makefile                  # build everything; `make test`
├── bench.py                  # benchmark harness (entry point)
├── benchmark/                # workloads under test (code only)
│   ├── Makefile, membench.c, stream.c, tpch.sql
│   └── ext/                  # GAPBS, XSBench, schbench, DuckDB CLI (created by `make fetch`)
├── schedulers/
│   ├── migr/                 # numa_migr stressor (+ demo.sh)
│   └── numa/                 # scx_numa, the NUMA-aware scheduler (see its README)
│       └── selftest/         # topology tests on fake sysfs trees
├── tools/                    # run_matrix.sh, detach.sh, compare.py, host_threads.py
│   └── selftest/             # unit tests of bench.py and the tools (no hardware needed)
└── results/<N>n/<stage>/     # outputs (git-ignored): 2n = 2-node host, 4n = 4-node host
```

## Requirements

- Kernel with `sched_ext` (`CONFIG_SCHED_CLASS_EXT=y`) and BTF (`CONFIG_DEBUG_INFO_BTF=y`, `/sys/kernel/btf/vmlinux` readable).
- A machine with **at least 2 NUMA nodes** for the `remote` and `migr` cases (single-node hosts can only run `local`/`cfs`).
- Build and runtime tools (Debian/Ubuntu):

```bash
sudo apt install clang llvm libbpf-dev libelf-dev zlib1g-dev \
                 gcc g++ make python3 numactl curl \
                 linux-tools-common linux-tools-$(uname -r)
```

## Building

```bash
git clone <repo-url>
cd numa_sched
make
```

`make` compiles `numa_migr`, `membench`, `stream` and `stream_omp`, builds GAPBS and XSBench, and downloads the DuckDB CLI with its `tpch` extension.

Offline servers: run `git clone` and `make fetch` on a connected machine, copy the directory to the target server, then run `make`.

### Results layout

`tools/run_matrix.sh` writes to `results/<N>n/<stage>/`, where `N` is the number of NUMA nodes of the host,
so a 2-node and a 4-node machine never mix. Each milestone `mN` adds its own stage folders next to the
previous ones, which is what makes milestones comparable:

```text
results/4n/
├── baseline_t8 ... baseline_t64, baseline_st     # local / remote / remote_far / cfs
├── m1_sched, m1_t8 ... m1_t64                    # milestone 1
├── m2_sched, m2_t8 ... m2_t64                    # milestone 2, same benches and thread counts
├── logs/                                         # one log per background stage
└── manifest.txt                                  # kernel, git revision, repeats per stage
```

`tools/compare.py` turns a folder into speedup ratios and a pass/fail gate; `PREV_BIN` adds the previous
milestone's binary as a paired case, so each run also reports improvement or degradation against it.

### Long runs

Stages started through `tools/run_matrix.sh` detach themselves (new session + `nohup`), so an ssh
disconnect does not kill them. Follow and control them with:

```bash
sudo tools/run_matrix.sh m1        # returns immediately, prints the log path
tools/run_matrix.sh status         # running/finished, log tail, current sched_ext scheduler
tools/run_matrix.sh stop           # stops every benchmark job
tools/run_matrix.sh report         # everything measured so far: verdicts, baselines, gates, profile
tools/run_matrix.sh m2 baseline    # several stages in one job, one after another
```

Starting a job stops every other benchmark job first (two runs at once would ruin both).

For an ad-hoc command: `tools/detach.sh results/adhoc.log sudo ./bench.py --bench gapbs_pr --outdir results/x`.

### Tests

`make test` runs the unit and functional tests (topology parsing on fake sysfs trees, `bench.py` parsers
and helpers, `compare.py`, `run_matrix.sh` against stubs). They need no root and no NUMA hardware;
performance measurements are what `benchmark/` and `bench.py` are for.

---

## Benchmarks

Select one with `--bench <key>`, several with `--bench a,b,c`, or everything with `--bench all`.

| `--bench` key | Workload | What it stresses | Metric (better) |
| :-- | :-- | :-- | :-- |
| `chase` | `membench` pointer chase, 1 thread, 1 GB buffer | Every load depends on the previous one in a random cycle, so it measures raw DRAM / interconnect **latency** | Macc/s (higher) |
| `stream` | `membench` streaming, 1 thread | Single-core memory **bandwidth** | GB/s (higher) |
| `stream_st` | McCalpin STREAM, 1 thread (40M-element arrays, 80 iterations) | Single-core memory bandwidth, reports Triad | GB/s (higher) |
| `stream_omp` | McCalpin STREAM, OpenMP | **Aggregate** bandwidth of all threads; threads wait at a barrier after each kernel, so the slowest thread sets the pace | GB/s (higher) |
| `gapbs_pr` | GAPBS PageRank (`-g 22 -n 15`) | Iterative sweeps over a graph; mostly streaming reads plus irregular gathers | sec (lower) |
| `gapbs_bfs` | GAPBS BFS (`-g 22 -n 30`) | Irregular, latency-sensitive traversal; very short trials (about 20 ms) | sec (lower) |
| `gapbs_cc` | GAPBS Connected Components (`-g 22 -n 15`) | Irregular access plus cross-thread atomic updates | sec (lower) |
| `gapbs_sssp` | GAPBS Shortest Paths (`-g 22 -n 15`) | Irregular access with dynamic OpenMP work distribution | sec (lower) |
| `xsbench` | XSBench, OpenMP (`-s large`) | Monte Carlo neutron-transport proxy: random lookups into large tables | MLookup/s (higher) |
| `duckdb_tpch` | DuckDB, in-memory TPC-H SF=3, Q1/3/5/9/18 run twice | Vectorized OLAP scans, joins and hash aggregation; reports the sum of query times | sec (lower) |

GAPBS uses a synthetic Kronecker graph with 2^22 vertices (`-g 22`). `chase` and the two single-thread STREAM variants ignore `--threads`.

### Command used for the full run

```bash
sudo ./bench.py --bench all --threads 16 --repeat 3
```

This runs every benchmark above with 16 threads and 3 repetitions per case. On our 2-node test machine it took about 1 h 10 min. For long runs, detach it; all output goes to the results folder anyway:

```bash
sudo nohup ./bench.py --bench all --threads 16 --repeat 3 > /dev/null 2>&1 < /dev/null &
```

---

## Cases

`bench.py` discovers NUMA nodes from `/sys/devices/system/node` and keeps memory bound to node 0 (`numactl --membind=0`) in every case:

| Case | Setup | Role |
| :-- | :-- | :-- |
| `local` | `--cpunodebind=0 --membind=0` | All threads on the memory node. Best-case **locality**, but see the note below: it is not always the fastest possible result |
| `remote` | `--cpunodebind=1 --membind=0` | All threads on the other node. Worst-case locality |
| `cfs` | `--membind=0`, no CPU pinning | **Stock Linux scheduler: the baseline a NUMA-aware scheduler has to beat.** (On kernels ≥ 6.6 the fair class is EEVDF; the label `cfs` is historical) |
| `migr` | `--membind=0` under `numa_migr`, swept over `-i` intervals (ms) | Stressor: forced cross-node hopping every *N* ms. Expected to be slower than `cfs` |
| `custom_<name>` | `--membind=0` under each `--sched` command (repeatable) | Schedulers under test, e.g. your own, `scx_simple`, `scx_rusty` |

`migr` and `custom` use `--membind=0` without `--cpunodebind`, so memory stays on node 0 while the CPU affinity mask stays open for the eBPF scheduler to place threads on any node.

`--sched` commands containing `{PID}` (like `numa_migr -p {PID}`) are attached to the running benchmark. Commands **without** `{PID}` are treated as **system-wide** schedulers (`scx_simple`, `scx_rusty`, ...): `bench.py` starts them first, waits until `/sys/kernel/sched_ext/state` reads `enabled`, then starts the benchmark, and stops the scheduler afterwards. Case names are `custom_<binary name>`.

### Reading the results

- **`vs Local`** is relative to the `local` median (for time-based metrics it is inverted, so higher is always better). Values above 100% are possible: `local` confines all threads to one node's CPUs, while `cfs` can also use the other node's cores and cache.
- **`migr_0ms`** (interval 0) does *not* mean "CFS without forced migration". `numa_migr` keeps each target thread on the CPU it already had and never rebalances, so this case mostly measures where threads happened to be placed. Treat it as a "sched_ext with no load balancing" control.
- **`OnMem%`** is the share of time the benchmark's runnable threads were on the memory node's CPUs (sampled every 100 ms from `/proc/<pid>/task/*/stat`). It shows *why* a result is what it is: `local` should be about 100%, `remote` about 0%, and `cfs` reveals where the default scheduler really put the threads. For benchmarks without a startup "ready" marker the sample includes the initialization phase.
- **`hint_faults`, `pages_migrated`, `pte_updates`** (in the CSVs) are deltas of the system-wide `/proc/vmstat` counters `numa_hint_faults`, `numa_pages_migrated` and `numa_pte_updates` (pages the NUMA scanner marked for hinting faults) during each run. If they stay near zero, kernel NUMA balancing did nothing for that workload. They are system-wide, so run on an otherwise idle machine.
- **Medians can hide bimodal results.** For single-threaded benchmarks the default scheduler sometimes lands on the remote node; check `Min..Max` or `runs.csv`.

---

## Running benchmarks

`bench.py` creates **one folder per invocation**: `--outdir`, or `results/run_YYYYmmdd_HHMMSS` by default. It refuses to reuse a folder that already contains files.

| File | Content |
| :-- | :-- |
| `summary.txt` | Run info, **environment** (kernel, CPU model, SMT, `numa_balancing`, THP, governor, per-node CPUs/memory/distances), **time taken per benchmark**, and the result tables |
| `results.csv` | One row per case: median, min, max, `vs Local`, migration stats, time, plus metadata (`run_id`, `bench`, `threads`, `kernel`, ...) |
| `runs.csv` | One row per repetition (raw value, migration stats, time). Use this for mean/min/max/std |
| `full_run.log` | Everything printed to the console plus the raw output of every benchmark and scheduler run |

The CSV and summary are updated after each benchmark, so an interrupted run still leaves usable files (the summary is marked `INCOMPLETE`). A benchmark that fails is marked `FAILED` and the run continues. When started with `sudo`, the folder is handed back to the invoking user.

Mean/min/max over repetitions:

```python
import pandas as pd

r = pd.read_csv("results/run_YYYYmmdd_HHMMSS/runs.csv")
print(r.groupby(["bench", "case"])["value"].agg(["mean", "min", "max", "std"]))
```

### Examples

```bash
# Full suite (local, remote, cfs, numa_migr sweep) on GAPBS PageRank
sudo ./bench.py --bench gapbs_pr

# Several benchmarks into a named folder
sudo ./bench.py --bench chase,stream_omp --repeat 3 --outdir results/quick

# Baselines only, without sudo
./bench.py --bench xsbench -c local,remote,cfs

# Sweep specific migration intervals on pointer-chasing latency
sudo ./bench.py --bench chase -s 1024 -t 15 -c local,remote,migr -i 0,100,20,5,1

# Test a custom NUMA-aware scheduler against local and cfs
sudo ./bench.py --bench duckdb_tpch -c local,cfs,custom --sched "./my_sched -p {PID}"

# Compare against existing sched_ext schedulers (system-wide, started automatically)
sudo ./bench.py --bench all --threads 16 --repeat 3 -c local,cfs,custom \
  --sched scx_simple --sched scx_rusty --outdir results/scx_baselines

# Arbitrary external benchmark command
sudo ./bench.py --cmd "./benchmark/ext/XSBench/openmp-threading/XSBench -s XL -p 5000000" \
  --regex "Lookups/s:\s+([\d,]+)" --unit "Lookup/s" -c local,cfs,custom --sched "./my_sched -p {PID}"
```