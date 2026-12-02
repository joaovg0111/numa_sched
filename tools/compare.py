#!/usr/bin/env python3
"""Compare scheduler cases inside bench.py result folders and apply a pass/fail gate.

Every cell is one (folder, bench, threads). Comparisons are paired: both cases come from the
same bench.py run, so machine drift between runs does not leak into the ratio.

Ratio = speedup of SUBJECT over a reference case: > 1.0 means SUBJECT is faster, whatever the
unit's direction (time units are lower-is-better, everything else higher-is-better).

Gate: the reference is the best of the --gate cases. Each cell gets a noise-aware verdict:
  u = half of the larger repetition spread, (max-min)/median, of subject and reference
  PASS          ratio - u >= 1 - tol     (passes even in the pessimistic case)
  FAIL          ratio + u <  1 - tol     (fails even in the optimistic case)
  INCONCLUSIVE  otherwise, or fewer than 3 repetitions: the gate cannot tell; rerun with more
                repetitions (or fix the noise) before believing either answer
  DIFFERS       only with --two-sided: ratio - u > 1 + tol, i.e. confidently *different* the
                other way; use it for "must behave like X" gates, where a 2x speedup is a
                finding to explain, not a pass.
--min-onmem PCT adds a placement gate: the subject's on_mem_pct (share of thread time spent on
the memory node) must be >= PCT in every cell that reports it.

Exit code: 0 all gated cells pass, 1 a cell FAILs/DIFFERS, 3 no failure but some cell is
INCONCLUSIVE, 2 no usable data. Without a gate the exit code is 0 (2 if there was nothing to compare).

Examples:
  # M1: our overhead vs scx_simple must stay within 5% (and not differ the other way)
  tools/compare.py results/4n/m1_sched --subject custom_numa --vs cfs --vs custom_simple \\
      --gate custom_simple --tol 0.05 --two-sided
  # M2: within 3% of local, and threads really on the memory node
  tools/compare.py results/4n/m2_t8 results/4n/m2_t16 --subject custom_numa --vs local \\
      --vs custom_prev --gate local --tol 0.03 --min-onmem 95
  # noise floor: the same scheduler against itself (run_matrix.sh AA=1)
  tools/compare.py results/4n/m2_sched --subject custom_simple --vs custom_simple_aa
"""
import argparse
import csv
import math
import os
import statistics
import sys

LOWER_UNITS = {"sec", "s", "usec", "us", "ms", "ns"}


def lower_is_better(unit):
    return unit.strip().lower() in LOWER_UNITS


def _float(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


def load(folder):
    path = os.path.join(folder, "results.csv")
    if not os.path.exists(path):
        raise SystemExit(f"error: {path} not found")
    cells = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            value = _float(r.get("value"))
            if value is None:
                continue
            raw = [float(x) for x in (r.get("raw") or "").split(";") if _float(x) is not None]
            key = (folder, r["bench"], r["threads"])
            cells.setdefault(key, {})[r["case"]] = dict(
                value=value, unit=r.get("unit", ""), raw=raw, onmem=_float(r.get("on_mem_pct")))
    return cells


def spread(c):
    if len(c["raw"]) < 2 or c["value"] == 0:
        return 0.0
    return (max(c["raw"]) - min(c["raw"])) / abs(c["value"])


def ratio(subj, ref, unit):
    if subj <= 0 or ref <= 0:
        return None
    return ref / subj if lower_is_better(unit) else subj / ref


def best(cases, names):
    have = [cases[n] for n in names if n in cases]
    if not have:
        return None
    pick = min if lower_is_better(have[0]["unit"]) else max
    return pick(have, key=lambda c: c["value"])


def verdict(r, subj, ref, tol, two_sided):
    """PASS / FAIL / INCONCLUSIVE / DIFFERS for ratio @r (see module docstring)."""
    if min(len(subj["raw"]), len(ref["raw"])) < 3:
        return "INCONCLUSIVE"
    u = max(spread(subj), spread(ref)) / 2
    if two_sided and r - u > 1.0 + tol:
        return "DIFFERS"
    if r - u >= 1.0 - tol:
        return "PASS"
    if r + u < 1.0 - tol:
        return "FAIL"
    return "INCONCLUSIVE"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folders", nargs="+")
    ap.add_argument("--subject", required=True, help="case under test, e.g. custom_numa")
    ap.add_argument("--vs", action="append", default=[], help="reference case (repeatable)")
    ap.add_argument("--gate", default=None, help="comma-separated cases; reference = best of them")
    ap.add_argument("--tol", type=float, default=0.05, help="allowed slowdown vs the gate reference")
    ap.add_argument("--two-sided", action="store_true",
                    help="also flag a confident speedup beyond the tolerance as DIFFERS")
    ap.add_argument("--min-onmem", type=float, default=None, metavar="PCT",
                    help="placement gate on the subject's on_mem_pct")
    ap.add_argument("--noise", type=float, default=0.10,
                    help="mark a cell '*' when (max-min)/median of either side exceeds this")
    a = ap.parse_args(argv)

    cells = {}
    for f in a.folders:
        cells.update(load(f))

    gate_names = [g.strip() for g in a.gate.split(",")] if a.gate else []
    vs = list(a.vs)
    head = f"{'folder':<22} {'bench':<12} {'thr':>4} {'subject':>11} " + \
           " ".join(f"{('vs ' + c)[:15]:>15}" for c in vs)
    if a.min_onmem is not None:
        head += f" {'onmem%':>7}"
    if gate_names:
        head += f" {'gate':>13}"
    print(head)
    print("-" * len(head))

    logs = {c: [] for c in vs}
    counts = {"PASS": 0, "FAIL": 0, "INCONCLUSIVE": 0, "DIFFERS": 0}
    onmem_bad = evaluated = 0
    for key in sorted(cells):
        folder, bench, thr = key
        cs = cells[key]
        if a.subject not in cs:
            continue
        s = cs[a.subject]
        unit = s["unit"]
        row = f"{os.path.basename(folder.rstrip('/'))[:22]:<22} {bench:<12} {thr:>4} {s['value']:>11.4g} "
        for c in vs:
            r = ratio(s["value"], cs[c]["value"], unit) if c in cs else None
            if r is None:
                row += f"{'n/a':>15} "
            else:
                logs[c].append(r)
                mark = "*" if max(spread(s), spread(cs[c])) > a.noise else " "
                row += f"{r:>14.3f}{mark}"
        flags = []
        if a.min_onmem is not None:
            om = s["onmem"]
            row += f" {'n/a' if om is None else format(om, '.1f'):>7}"
            if om is not None and om < a.min_onmem:
                onmem_bad += 1
                flags.append("ONMEM")
        if gate_names:
            ref = best(cs, gate_names)
            r = ratio(s["value"], ref["value"], unit) if ref else None
            if r is None:
                row += f" {'n/a':>13}"
            else:
                evaluated += 1
                v = verdict(r, s, ref, a.tol, a.two_sided)
                counts[v] += 1
                row += f" {v[:12] + ('+' + flags[0] if flags else ''):>13}"
        elif flags:
            row += f" {'+'.join(flags):>13}"
        print(row.rstrip())

    print("\n* = repetition spread above {:.0%}: treat that cell as noisy".format(a.noise))
    for c in vs:
        if logs[c]:
            gm = math.exp(statistics.fmean(math.log(x) for x in logs[c]))
            print(f"geomean speedup vs {c}: {gm:.3f}  (cells: {len(logs[c])}, "
                  f"min {min(logs[c]):.3f}, max {max(logs[c]):.3f})")
    if a.min_onmem is not None:
        print(f"placement: {onmem_bad} cell(s) below {a.min_onmem:g}% on the memory node")
    if gate_names:
        print(f"gate (within {a.tol:.0%} of best({', '.join(gate_names)})): {counts['PASS']}/{evaluated} pass, "
              f"{counts['FAIL']} fail, {counts['INCONCLUSIVE']} inconclusive"
              + (f", {counts['DIFFERS']} differs" if a.two_sided else ""))
        if evaluated == 0:
            print("error: no cell had both the subject and a gate reference", file=sys.stderr)
            return 2
        if counts["FAIL"] or counts["DIFFERS"] or onmem_bad:
            return 1
        return 3 if counts["INCONCLUSIVE"] else 0
    if onmem_bad:
        return 1
    return 0 if any(logs.values()) or not vs else 2


if __name__ == "__main__":
    sys.exit(main())
