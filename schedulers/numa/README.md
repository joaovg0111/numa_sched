# scx_numa

A NUMA-aware sched_ext scheduler that needs no hints and no changes to the programs it
schedules. Each milestone builds on the previous one and ends with a measurable gate.

## Status

| Milestone | Scope | Gate | State |
|---|---|---|---|
| M0 | Topology discovery (nodes, SMT siblings, distances, spill tiers) | `make test` passes on the 4-node ring fixture | done |
| M1 | Per-node vtime queues, nearest-first stealing, stats line, no policy | within 5% of `scx_simple` on `schbench`, `sched_msg`, `sched_pipe` | done, passed with caveats (below) |
| M2 | Follow memory: home node per process, strict placement, physical core first | `on_mem_pct` >= 95 and within 3% of `local` at 8 and 16 threads; sched stage within 5% of `scx_simple` | implemented, awaiting measurement |
| M3 | Strict/flex classes, per-process spill quota, tiered stealing | every cell >= max(local, cfs) - 3% | planned |
| M4 | Multi-process balancing, interleaved/split memory | co-run matrix | planned |
| M5 | PMU classification and feedback on the spill quota | no hints; no class flapping; < 1% overhead | planned |
| M6 | Page migration (optional), cpuset/cgroup/hotplug, soak test | soak test | planned |

Final goal: beat the stock (CFS/EEVDF) scheduler on NUMA-sensitive workloads without
regressing general workloads.

## M1 result and what it taught us

Gate (`m1_sched`): 3/3 cells within 5% of `scx_simple` (schbench 1.000, sched_pipe 1.011*,
sched_msg 2.017*; `*` = noisy). The gate passed but is weak evidence:

- two of three cells had > 10% spread between repetitions, above the 5% tolerance;
- `scx_numa` and `scx_numa -a` (same scheduler, stats on/off) differ by up to 15-18% on
  stream_omp and bfs at 16 threads, so those cells cannot resolve a 5% gate at all;
- the gate was one-sided: a 2x speedup over `scx_simple` is a finding to explain, not a pass;
- the cases ran sequentially under the `schedutil` governor (CPU at ~49% of max MHz).

Tooling fixes that came out of it: noise-aware verdicts (PASS / FAIL / INCONCLUSIVE),
`--two-sided`, an A/A noise-floor run (`AA=1`) and a pinned `performance` governor.

Placement finding: with `scx_simple` and M1, threads spent only 2-5% of their time on the
memory node for stream_omp (about 25%, i.e. chance, for xsbench) while `local` has 100% and
CFS about 33%. M2 exists to fix exactly that.

## M2: follow memory

Per process, the *home node* is the node that holds most of its pages.

- **Locator** (userspace, `locator.c`): every `-D` ms (default 100) it looks at processes with
  at least `-R` MiB resident (default 32). It samples up to 256 pages with `move_pages()` in
  query mode (nothing is moved) and takes the majority node as home if it holds at least `-c` %
  of the pages (default 60). The first home is accepted at once; a change or removal needs 3
  consecutive scans, so the home does not flap. Homes are published in the BPF map `proc_home`.
- **Placement** (BPF): a task with a home runs only on home-node CPUs. `select_cpu` picks an
  idle home CPU, fully idle core first, then an SMT sibling; if the node is busy the task waits
  in `strict[home]`, which other nodes never steal from. Tasks without a home (small, or memory
  spread over nodes) behave exactly as in M1 (`free[node]`, stealable nearest-first).
- **Moving running threads:** the scheduler sets `SCX_OPS_ENQ_LAST`, so even a lone busy
  thread re-enters `enqueue()` when its slice expires (default 5 ms) and is moved to its home
  node. Without that flag it would never be re-enqueued.
- **Safety:** pinned tasks stay on their CPU; a homed task whose affinity excludes the home
  node is treated as homeless; `dispatch` serves `strict`/`free` alternately (every 4th pass
  looks at `free` first) so neither can starve; `-N` switches homing off (M1 behavior).

Known and accepted in M2: workloads that profit from spreading (`gapbs_pr` at 16 threads, where
CFS is 1.4x faster than `local`) get strict placement and will land near `local`, i.e. slower than
M1 there. M3 (flex classes and spill quota) addresses that.

### M2 gates (`tools/run_matrix.sh m2`)

- **G1 placement:** `on_mem_pct` >= 95 at 8 and 16 threads (`--min-onmem 95`).
- **G2 performance:** within 3% of `local` at 8 and 16 threads (`stream_omp`, `gapbs_bfs`,
  `gapbs_sssp`, `xsbench`, `gapbs_pr`).
- **G3 regression:** `m2_sched` within 5% of `scx_simple`, with an INCONCLUSIVE verdict counting as
  "rerun", not as pass.
- **G4 stability:** at most one noisy (`*`) cell among the G2 cells: the placement lottery is gone.
- No `scheduler exited` line in the logs (watchdog or verifier problems).

## Layout

    scx_numa.bpf.c   scheduler (BPF)          scx_numa.h   types shared by BPF and userspace
    scx_numa.c       loader and stats         topo.c/.h    sysfs topology (testable without BPF)
    locator.c/.h     memory locator           topo_tool.c  prints the topology
    selftest/        fake-sysfs fixtures, locator tests

## Everyday commands

    make -C schedulers/numa topo && ./schedulers/numa/topo_tool   # topology only, no BPF toolchain
    make -C schedulers/numa check-kfuncs        # kfuncs and sched_ext constants match this kernel?
    make -C schedulers/numa                     # build schedulers/numa/scx_numa
    make test                                   # unit/functional tests, no root needed
    sudo ./schedulers/numa/scx_numa -a -v -i 1  # run with live stats (-N: M1 behavior)
    cp schedulers/numa/scx_numa schedulers/numa/bin/scx_numa-m1   # or: make snapshot TAG=m1
    QUICK=1 PREV_BIN=schedulers/numa/bin/scx_numa-m1 AA=1 sudo -E tools/run_matrix.sh m2

## Working rules

- `make test` must pass before a milestone is committed; one commit (and tag, e.g. `m2`) per milestone.
- Gate numbers come from `tools/compare.py` on a bench.py results folder; paired within one run.
- Results go to `results/<N>n/<stage>/` (N = NUMA nodes of the host), are not committed, and come with `manifest.txt`.
- Before starting milestone N+1: snapshot the binary of milestone N (`make snapshot TAG=mN` *before*
  changing the sources), then run the new stages with `PREV_BIN=schedulers/numa/bin/scx_numa-mN` so every
  run is paired with the previous milestone.
- New policy goes behind a rodata switch where practical so a milestone can be compared with its predecessor.
