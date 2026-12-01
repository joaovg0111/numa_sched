#!/usr/bin/env python3
"""Compare scheduler cases inside bench.py result folders and apply a pass/fail gate.

Every cell is one (folder, bench, threads). Comparisons are paired: both cases come from the
same bench.py run, so machine drift between runs does not leak into the ratio.

Ratio = speedup of SUBJECT over a reference case: > 1.0 means SUBJECT is faster, whatever the
unit's direction (time units are lower-is-better, everything else higher-is-better).

Gate: the reference is the best of the --gate cases; a cell FAILS when ratio < 1 - tol.
Exit code: 0 all gated cells pass (or no gate given), 1 a gated cell failed, 2 no usable data.

Examples:
  # M1: our overhead vs scx_simple must stay within 5%
  scripts/compare.py results/4n/m1_sched --subject custom_numa --vs cfs --vs custom_simple \\
      --gate custom_simple --tol 0.05
  # M3 style: never below best(local, cfs) - 3%
  scripts/compare.py results/4n/m3_t* --subject custom_numa --vs local --vs cfs \\
      --gate local,cfs --tol 0.03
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


def load(folder):
    path = os.path.join(folder, "results.csv")
    if not os.path.exists(path):
        raise SystemExit(f"error: {path} not found")
    cells = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            try:
                value = float(r["value"])
            except (KeyError, ValueError):
                continue
            raw = [float(x) for x in r.get("raw", "").split(";") if x]
            key = (folder, r["bench"], r["threads"])
            cells.setdefault(key, {})[r["case"]] = dict(value=value, unit=r["unit"], raw=raw)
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


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folders", nargs="+")
    ap.add_argument("--subject", required=True, help="case under test, e.g. custom_numa")
    ap.add_argument("--vs", action="append", default=[], help="reference case (repeatable)")
    ap.add_argument("--gate", default=None, help="comma-separated cases; reference = best of them")
    ap.add_argument("--tol", type=float, default=0.05, help="allowed slowdown vs the gate reference")
    ap.add_argument("--noise", type=float, default=0.10,
                    help="mark a cell '*' when (max-min)/median of either side exceeds this")
    a = ap.parse_args(argv)

    cells = {}
    for f in a.folders:
        cells.update(load(f))

    gate_names = [g.strip() for g in a.gate.split(",")] if a.gate else []
    vs = list(a.vs)
    cols = vs + (["gate"] if gate_names else [])
    head = f"{'folder':<22} {'bench':<12} {'thr':>4} {'subject':>11} " + \
           " ".join(f"{('vs ' + c)[:15]:>15}" for c in vs) + (f" {'gate':>10}" if gate_names else "")
    print(head)
    print("-" * len(head))

    logs = {c: [] for c in vs}
    evaluated = failed = 0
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
        if gate_names:
            ref = best(cs, gate_names)
            r = ratio(s["value"], ref["value"], unit) if ref else None
            if r is None:
                row += f" {'n/a':>10}"
            else:
                evaluated += 1
                ok = r >= 1.0 - a.tol
                failed += 0 if ok else 1
                noisy = max(spread(s), spread(ref)) > a.noise
                row += f" {('PASS' if ok else 'FAIL') + ('*' if noisy else ''):>10}"
        print(row.rstrip())

    print("\n* = repetition spread above {:.0%}: treat that cell as noisy".format(a.noise))
    for c in vs:
        if logs[c]:
            gm = math.exp(statistics.fmean(math.log(x) for x in logs[c]))
            print(f"geomean speedup vs {c}: {gm:.3f}  (cells: {len(logs[c])}, "
                  f"min {min(logs[c]):.3f}, max {max(logs[c]):.3f})")
    if gate_names:
        print(f"gate: {evaluated - failed}/{evaluated} cells within {a.tol:.0%} of best({', '.join(gate_names)})")
        if evaluated == 0:
            print("error: no cell had both the subject and a gate reference", file=sys.stderr)
            return 2
        return 1 if failed else 0
    return 0 if any(logs.values()) or not vs else 2


if __name__ == "__main__":
    sys.exit(main())
