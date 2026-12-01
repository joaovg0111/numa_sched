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
    topo_tool.c      prints the topology      tests/       fake-sysfs fixtures and tests

## Everyday commands

    make -C numa topo && ./numa/topo_tool     # topology only, no BPF toolchain
    make -C numa check-kfuncs                  # kfuncs present in this kernel?
    make -C numa                               # build ./numa/scx_numa
    make test                                  # unit/functional tests, no root needed
    sudo ./numa/scx_numa -a -v -i 1            # run with live stats
    sudo scripts/run_matrix.sh m1              # M1 gate + throughput comparison
    scripts/compare.py results/4n/m1_sched --subject custom_numa --vs cfs --vs custom_simple \
        --gate custom_simple --tol 0.05

## Working rules

- `make test` must pass before a milestone is committed; one commit (and tag, e.g. `m1`) per milestone.
- Gate numbers come from `scripts/compare.py` on a bench.py results folder; paired within one run.
- Results folders are not committed (see `.gitignore`); keep `results/4n/manifest.txt` with them.
- New policy goes behind a rodata switch where practical so a milestone can be compared with its predecessor.
