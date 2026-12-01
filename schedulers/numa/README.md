# scx_numa

A NUMA-aware sched_ext scheduler that needs no hints and no changes to the programs it
schedules. Each milestone builds on the previous one and ends with a measurable gate.

## Status

| Milestone | Scope | Gate | State |
|---|---|---|---|
| M0 | Topology discovery (nodes, SMT siblings, distances, spill tiers) | `make test` passes on the 4-node ring fixture | done |
| M1 | Per-node vtime queues, nearest-first stealing, stats line, no policy | within 5% of `scx_simple` on `sched_msg`, `sched_pipe`, `schbench` | loads and runs; gate not measured yet |
| M2 | Follow memory (home node per process, physical-core-first) | placement >= 95% on-home; single-thread runs not bimodal | |
| M3 | Strict/flex classes, spill quota, tiered stealing | every cell >= max(local, cfs) - 3% | |
| M4 | Multi-process balancing, interleaved/split memory | co-run matrix | |
| M5 | PMU classification and feedback on the spill quota | no hints; no class flapping; < 1% overhead | |

Final goal: beat the stock (CFS/EEVDF) scheduler on NUMA-sensitive workloads without
regressing general workloads. M1 only proves the framework is free.

## Layout

    scx_numa.bpf.c   scheduler (BPF)          scx_numa.h   types shared by BPF and userspace
    scx_numa.c       loader and stats         topo.c/.h    sysfs topology (testable without BPF)
    topo_tool.c      prints the topology      selftest/    fake-sysfs fixtures and tests

## Everyday commands

    make -C schedulers/numa topo && ./schedulers/numa/topo_tool     # topology only, no BPF toolchain
    make -C schedulers/numa check-kfuncs                  # kfuncs present in this kernel?
    make -C schedulers/numa                    # build schedulers/numa/scx_numa
    make test                                  # unit/functional tests, no root needed
    sudo ./schedulers/numa/scx_numa -a -v -i 1            # run with live stats
    sudo tools/run_matrix.sh m1                # M1 gate + throughput comparison (runs in the background)
    tools/compare.py results/4n/m1_sched --subject custom_numa --vs cfs --vs custom_simple \
        --gate custom_simple --tol 0.05

## Working rules

- `make test` must pass before a milestone is committed; one commit (and tag, e.g. `m1`) per milestone.
- Gate numbers come from `scripts/compare.py` on a bench.py results folder; paired within one run.
- Results go to `results/<N>n/<stage>/` (N = NUMA nodes of the host), are not committed, and come with `manifest.txt`.
- Before starting milestone N+1: `make -C schedulers/numa snapshot TAG=mN`, then run the new stages with `PREV_BIN=schedulers/numa/bin/scx_numa-mN` so every run is paired with the previous milestone.
- New policy goes behind a rodata switch where practical so a milestone can be compared with its predecessor.
