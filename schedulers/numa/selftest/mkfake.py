#!/usr/bin/env python3
"""Build a fake sysfs tree (for SCX_NUMA_SYSROOT) describing a NUMA machine.

usage: mkfake.py <fixture> <dir>
fixtures: ring4 (the 4-socket E5-4620 box), haswell2 (the 2-socket box), memonly, nosmt, sparse
"""
import os
import sys


def cpulist(cpus):
    return ",".join(str(c) for c in cpus)


def put(path, text):
    with open(path, "w") as f:
        f.write(text)


def build(root, nodes, dist, siblings):
    """nodes: {id: [cpus]} (empty list = memory-only node); dist: {id: [row]}; siblings: {cpu: [cpus]}"""
    for n, cpus in nodes.items():
        d = f"{root}/sys/devices/system/node/node{n}"
        os.makedirs(d)
        put(d + "/cpulist", cpulist(cpus) + "\n")
        put(d + "/distance", " ".join(map(str, dist[n])) + "\n")
    for cpus in nodes.values():
        for c in cpus:
            d = f"{root}/sys/devices/system/cpu/cpu{c}/topology"
            os.makedirs(d)
            put(d + "/thread_siblings_list", cpulist(siblings[c]) + "\n")


def smt_pairs(ncpu, half):
    return {c: sorted({c % half, c % half + half}) for c in range(ncpu)}


FIXTURES = {
    "ring4": lambda: (
        {n: [c for c in range(64) if c % 4 == n] for n in range(4)},
        {0: [10, 20, 30, 20], 1: [20, 10, 20, 30], 2: [30, 20, 10, 20], 3: [20, 30, 20, 10]},
        smt_pairs(64, 32)),
    "haswell2": lambda: (
        {0: list(range(0, 8)) + list(range(16, 24)), 1: list(range(8, 16)) + list(range(24, 32))},
        {0: [10, 21], 1: [21, 10]},
        smt_pairs(32, 16)),
    "memonly": lambda: (
        {0: [0, 1], 1: [2, 3], 2: []},
        {0: [10, 20, 30], 1: [20, 10, 30], 2: [30, 30, 10]},
        {c: [c] for c in range(4)}),
    "nosmt": lambda: (
        {0: [0, 1, 2, 3], 1: [4, 5, 6, 7]},
        {0: [10, 20], 1: [20, 10]},
        {c: [c] for c in range(8)}),
    "sparse": lambda: (      # node 1 offline: ids 0 and 2, distance rows are indexed by node id
        {0: [0, 1], 2: [2, 3]},
        {0: [10, 99, 30], 2: [30, 99, 10]},
        {c: [c] for c in range(4)}),
}

if __name__ == "__main__":
    name, root = sys.argv[1], sys.argv[2]
    build(root, *FIXTURES[name]())
