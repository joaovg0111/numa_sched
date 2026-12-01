#!/usr/bin/env python3
"""Print the thread counts a benchmark sweep should use on this host (space separated).

P = physical cores of a node, C = hardware threads of a node, T = all CPUs. The sweep is
P (node cores), C (node CPUs), 2C (two nodes, if there are two) and T (everything):
    4 x (8 cores, SMT2) -> 8 16 32 64        2 x (8 cores, SMT2) -> 8 16 32
$SCX_NUMA_SYSROOT is prepended to /sys (used by the self-tests).
"""
import glob
import os
import re


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return ""


def _cpulist(text):
    cpus = []
    for tok in filter(None, text.split(",")):
        lo, _, hi = tok.partition("-")
        cpus += range(int(lo), int(hi or lo) + 1)
    return cpus


def host_threads(root=""):
    nodes = []
    for d in sorted(glob.glob(f"{root}/sys/devices/system/node/node[0-9]*"),
                    key=lambda p: int(re.search(r"node(\d+)$", p).group(1))):
        cpus = _cpulist(_read(d + "/cpulist"))
        if cpus:
            nodes.append(cpus)
    if not nodes:
        nodes = [list(range(os.cpu_count() or 1))]
    first = nodes[0]
    smt = max([len(_cpulist(_read(f"{root}/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list")))
               for c in first] + [1])
    c = len(first)
    p = max(1, c // smt)
    t = sum(len(n) for n in nodes)
    cand = {p, c, t}
    if len(nodes) > 1:
        cand.add(2 * c)
    return sorted(x for x in cand if 1 <= x <= t)


if __name__ == "__main__":
    print(" ".join(map(str, host_threads(os.environ.get("SCX_NUMA_SYSROOT", "")))))
