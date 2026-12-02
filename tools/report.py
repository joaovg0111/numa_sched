#!/usr/bin/env python3
"""Print everything measured so far in one results folder (results/<N>n).

  tools/report.py [RESULTS_DIR] [--brief] [--profile-only]
  tools/run_matrix.sh report [--brief]        # same, RESULTS_DIR chosen like the runs do

Sections (whatever exists is shown, the rest is listed as pending):
  verdicts   one line per milestone stage: PASS / FAIL / INCONCLUSIVE / NO DATA
  baselines  local / remote / remote_far / cfs per bench and thread count, as % of local
             (the remote columns are the cost of leaving the memory node, per distance tier)
  milestones the gate tables of tools/compare.py with the default gates of tools/run_matrix.sh
  profile    LLC misses per kilo-instruction per process (stage `profile`), and a suggested
             spill-classifier threshold pair (-m) for scx_numa -A

--brief prints only the verdicts. Exit code is 0 unless a gate FAILED (1).
"""
import argparse
import contextlib
import csv
import glob
import io
import os
import re
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare  # noqa: E402

VERDICT = {0: "PASS", 1: "FAIL", 2: "NO DATA", 3: "INCONCLUSIVE"}


def run_compare(argv):
    """Run compare.main quietly: (exit code, text)."""
    buf, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(err):
        try:
            rc = compare.main(argv)
        except SystemExit as e:
            rc = 2
            print(e, file=buf)
    return rc, buf.getvalue()


def cases_in(folders):
    seen = set()
    for f in folders:
        for cs in compare.load(f).values():
            seen.update(cs)
    return seen


def pick_results_dir(arg):
    if arg:
        return arg
    found = sorted(glob.glob("results/[0-9]*n"))
    if len(found) == 1:
        return found[0]
    sys.exit("pass the results folder (found: %s)" % (", ".join(found) or "none"))


def stages(root):
    """{'baseline': [...], 'baseline_st': [...], 'm2': {'sched': [...], 'tp': [...]}}"""
    out = {"baseline": [], "baseline_st": [], "ms": {}}
    for d in sorted(os.listdir(root)):
        p = os.path.join(root, d)
        if not os.path.exists(os.path.join(p, "results.csv")):
            continue
        m = re.fullmatch(r"m(\d+)_(sched|t\d+)", d)
        if d == "baseline_st":
            out["baseline_st"].append(p)
        elif re.fullmatch(r"baseline_t\d+", d):
            out["baseline"].append(p)
        elif m:
            ent = out["ms"].setdefault(int(m.group(1)), {"sched": [], "tp": []})
            ent["sched" if m.group(2) == "sched" else "tp"].append(p)
    return out


def gate_lines(text):
    keep = ("gate (", "placement:", "geomean speedup vs")
    return [ln for ln in text.splitlines() if ln.startswith(keep)]


def milestone_compare(n, kind, folders):
    """(verdict rc, full text) for milestone @n, 'sched' or 'tp', with run_matrix.sh's default gates."""
    have = cases_in(folders)
    if kind == "sched":
        vs = [c for c in ("cfs", "custom_simple", "custom_prev") if c in have]
        argv = folders + ["--subject", "custom_numa"] + [x for c in vs for x in ("--vs", c)] + \
            ["--gate", "custom_simple", "--tol", "0.05"] + (["--two-sided"] if n == 1 else [])
    else:
        vs = [c for c in ("local", "cfs", "custom_simple", "custom_prev") if c in have]
        argv = folders + ["--subject", "custom_numa"] + [x for c in vs for x in ("--vs", c)]
        if n == 2:
            argv += ["--gate", "local", "--tol", "0.03", "--min-onmem", "95"]
        elif n >= 3:
            argv += ["--gate", "local,cfs", "--tol", "0.03"]
    return run_compare(argv)


def print_baselines(folders, title):
    if not folders:
        print(f"{title}: pending")
        return
    print(f"{title} (value per case; % = speed relative to local, < 100 means slower than local)")
    head = f"{'folder':<14} {'bench':<12} {'thr':>4}  {'local':>10} {'remote':>10} {'remote_far':>10} {'cfs':>10}   " \
           f"{'remote%':>8} {'far%':>6} {'cfs%':>6}"
    print(head)
    print("-" * len(head))
    pen = {}
    for f in folders:
        cells = compare.load(f)
        for key in sorted(cells):
            _, bench, thr = key
            cs = cells[key]
            if "local" not in cs:
                continue
            unit = cs["local"]["unit"]

            def val(c):
                return f"{cs[c]['value']:.4g}" if c in cs else "-"

            def pct(c):
                r = compare.ratio(cs[c]["value"], cs["local"]["value"], unit) if c in cs else None
                if r is not None and c != "cfs":
                    pen.setdefault((bench, c), []).append(r)
                return f"{r * 100:.0f}" if r is not None else "-"

            print(f"{os.path.basename(f):<14} {bench:<12} {thr:>4}  {val('local'):>10} {val('remote'):>10} "
                  f"{val('remote_far'):>10} {val('cfs'):>10}   {pct('remote'):>8} {pct('remote_far'):>6} {pct('cfs'):>6}")
    if pen:
        print("\nremote cost per bench (median % of local; the lower, the more it must stay on its memory node):")
        for bench in sorted({b for b, _ in pen}):
            parts = []
            for c in ("remote", "remote_far"):
                if (bench, c) in pen:
                    parts.append(f"{c} {statistics.median(pen[(bench, c)]) * 100:.0f}%")
            print(f"  {bench:<12} " + ", ".join(parts))


def profile_medians(path):
    """{comm: median MPKI over valid windows} and {comm: max threads}"""
    by = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            try:
                comm, mpki, thr = r["comm"], float(r["mpki"]), int(r["threads"])
            except (KeyError, ValueError):
                continue
            d = by.setdefault(comm, {"m": [], "thr": 0})
            if mpki >= 0:
                d["m"].append(mpki)
            d["thr"] = max(d["thr"], thr)
    return by


def suggest_band(by):
    """(flex_below, strict_above) if pr's MPKI is below every other process's, else None."""
    med = {k: statistics.median(v["m"]) for k, v in by.items() if v["m"]}
    others = sorted(v for k, v in med.items() if k != "pr")
    if "pr" in med and others and med["pr"] < others[0]:
        return (med["pr"] * others[0]) ** 0.5, others[0]
    return None


def profile_summary(path):
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            try:
                rows.append((r["comm"], float(r["mpki"]), int(r["threads"])))
            except (KeyError, ValueError):
                continue
    by = {}
    for comm, mpki, thr in rows:
        d = by.setdefault(comm, {"m": [], "thr": 0})
        if mpki >= 0:
            d["m"].append(mpki)
        d["thr"] = max(d["thr"], thr)
    print(f"{'process':<14} {'windows':>8} {'threads':>8} {'mpki p10':>9} {'median':>8} {'p90':>8}")
    med = {}
    for comm in sorted(by):
        m = sorted(by[comm]["m"])
        if not m:
            print(f"{comm:<14} {0:>8} {by[comm]['thr']:>8}   (no valid window: PMU missing or too little work)")
            continue
        med[comm] = statistics.median(m)
        p10, p90 = m[int(0.1 * (len(m) - 1))], m[int(0.9 * (len(m) - 1))]
        print(f"{comm:<14} {len(m):>8} {by[comm]['thr']:>8} {p10:>9.2f} {med[comm]:>8.2f} {p90:>8.2f}")
    if "pr" in med:
        others = sorted(v for k, v in med.items() if k != "pr")
        if others and med["pr"] < others[0]:
            lo = (med["pr"] * others[0]) ** 0.5
            print(f"\nsuggestion (assumes pr is the workload that profits from spreading, as the M1 data "
                  f"suggest): -A -m {lo:.2f},{others[0]:.2f}   (pr {med['pr']:.2f} < band < next lowest {others[0]:.2f})")
        else:
            print("\nno clean separation: pr's MPKI is not below every other process; MPKI alone cannot "
                  "classify these workloads (use -C pr=flex or add another signal)")
    else:
        print("\n(no 'pr' in the profile: cannot suggest thresholds)")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("results", nargs="?", default=None)
    ap.add_argument("--brief", action="store_true", help="only the verdict lines")
    ap.add_argument("--profile-only", action="store_true", help="only the profile section")
    ap.add_argument("--suggest-m", action="store_true",
                    help="print only 'flex_below,strict_above' for scx_numa -m (exit 2 if the profile has none)")
    a = ap.parse_args(argv)
    root = pick_results_dir(a.results)
    prof = os.path.join(root, "profile", "mpki.csv")

    if a.suggest_m:
        if not os.path.exists(prof):
            print(f"no profile at {prof} (run: sudo tools/run_matrix.sh profile)", file=sys.stderr)
            return 2
        band = suggest_band(profile_medians(prof))
        if not band:
            print("the profile has no clean MPKI separation between pr and the other workloads", file=sys.stderr)
            return 2
        print(f"{band[0]:.2f},{band[1]:.2f}")
        return 0

    if a.profile_only:
        if os.path.exists(prof):
            profile_summary(prof)
            return 0
        print(f"no profile at {prof}")
        return 2

    st = stages(root)
    results, failed = [], False
    for n in sorted(st["ms"]):
        for kind, label in (("sched", "sched"), ("tp", "throughput")):
            folders = st["ms"][n][kind]
            if not folders:
                continue
            rc, text = milestone_compare(n, kind, folders)
            failed |= rc == 1
            results.append((n, label, rc, text))

    print(f"=== {root} ===")
    man = os.path.join(root, "manifest.txt")
    if os.path.exists(man):
        with open(man) as f:
            tail = f.read().strip().splitlines()[-6:]
        print("last manifest entry:\n  " + "\n  ".join(tail))
    print("\n=== verdicts ===")
    if not results:
        print("no milestone stage measured yet")
    for n, label, rc, text in results:
        lines = gate_lines(text)
        print(f"M{n} {label:<11} {VERDICT.get(rc, rc):<13} " + ("; ".join(
            l for l in lines if l.startswith(("gate", "placement"))) or ""))
    if a.brief:
        return 1 if failed else 0

    print("\n=== baselines ===")
    print_baselines(st["baseline"], "thread sweep")
    print()
    print_baselines(st["baseline_st"], "single thread")
    for n, label, rc, text in results:
        print(f"\n=== M{n} {label}: {VERDICT.get(rc, rc)} ===")
        print(text.rstrip())
    print("\n=== profile (LLC misses per kilo-instruction) ===")
    if os.path.exists(prof):
        profile_summary(prof)
    else:
        print("pending (run: sudo tools/run_matrix.sh profile)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
