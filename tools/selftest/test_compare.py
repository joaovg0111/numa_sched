import csv
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from io import StringIO

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import compare  # noqa: E402


def write(folder, rows):
    """rows: (bench, threads, case, value, unit[, raw list[, on_mem_pct]])"""
    with open(os.path.join(folder, "results.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["bench", "threads", "case", "value", "unit", "raw", "on_mem_pct"])
        w.writeheader()
        for row in rows:
            bench, thr, case, value, unit = row[:5]
            raw = row[5] if len(row) > 5 else [value, value, value]
            onmem = row[6] if len(row) > 6 else ""
            w.writerow(dict(bench=bench, threads=thr, case=case, value=value, unit=unit,
                            raw=";".join(map(str, raw)), on_mem_pct=onmem))


def run(*args):
    out = StringIO()
    with redirect_stdout(out):
        code = compare.main(list(args))
    return code, out.getvalue()


class Compare(unittest.TestCase):
    def test_gate_pass_and_fail_directions(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("lat", "8", "ref", 100, "usec"), ("lat", "8", "sub", 103, "usec"),   # 3% slower: pass
                      ("bw", "8", "ref", 100, "GB/s"), ("bw", "8", "sub", 90, "GB/s")])     # 10% slower: fail
            code, out = run(d, "--subject", "sub", "--vs", "ref", "--gate", "ref", "--tol", "0.05")
            self.assertEqual(code, 1)
            self.assertIn("1/2 pass, 1 fail", out)

    def test_lower_is_better_ratio(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("t", "8", "ref", 2.0, "sec"), ("t", "8", "sub", 1.0, "sec")])
            code, out = run(d, "--subject", "sub", "--vs", "ref", "--gate", "ref")
            self.assertEqual(code, 0)
            self.assertIn("2.000", out)          # twice as fast

    def test_gate_uses_best_reference(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "local", 100, "GB/s"), ("bw", "8", "cfs", 60, "GB/s"),
                      ("bw", "8", "sub", 80, "GB/s")])
            code, _ = run(d, "--subject", "sub", "--gate", "local,cfs", "--tol", "0.03")
            self.assertEqual(code, 1)            # beats cfs but not best(local, cfs)

    def test_noisy_cell_is_inconclusive_not_pass(self):
        with tempfile.TemporaryDirectory() as d:
            # 3% slower on the median but the repetitions spread by 40%: cannot tell
            write(d, [("lat", "8", "ref", 100, "usec", [80, 100, 120]),
                      ("lat", "8", "sub", 103, "usec", [83, 103, 123])])
            code, out = run(d, "--subject", "sub", "--gate", "ref", "--tol", "0.05")
            self.assertEqual(code, 3)
            self.assertIn("INCONCL", out)

    def test_confident_fail_despite_noise(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "ref", 100, "GB/s", [99, 100, 101]),
                      ("bw", "8", "sub", 50, "GB/s", [45, 50, 55])])
            code, _ = run(d, "--subject", "sub", "--gate", "ref")
            self.assertEqual(code, 1)

    def test_too_few_repetitions_is_inconclusive(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "ref", 100, "GB/s", [100]), ("bw", "8", "sub", 100, "GB/s", [100])])
            code, _ = run(d, "--subject", "sub", "--gate", "ref")
            self.assertEqual(code, 3)

    def test_two_sided_flags_a_confident_speedup(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("lat", "8", "ref", 200, "usec"), ("lat", "8", "sub", 100, "usec")])   # 2x faster
            self.assertEqual(run(d, "--subject", "sub", "--gate", "ref")[0], 0)
            code, out = run(d, "--subject", "sub", "--gate", "ref", "--two-sided")
            self.assertEqual(code, 1)
            self.assertIn("DIFFERS", out)

    def test_onmem_gate(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "local", 100, "GB/s", [100, 100, 100], 100),
                      ("bw", "8", "sub", 100, "GB/s", [100, 100, 100], 40)])
            code, out = run(d, "--subject", "sub", "--gate", "local", "--min-onmem", "95")
            self.assertEqual(code, 1)
            self.assertIn("ONMEM", out)
            write(d, [("bw", "8", "local", 100, "GB/s", [100, 100, 100], 100),
                      ("bw", "8", "sub", 100, "GB/s", [100, 100, 100], 99)])
            self.assertEqual(run(d, "--subject", "sub", "--gate", "local", "--min-onmem", "95")[0], 0)

    def test_no_data_is_error(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "cfs", 60, "GB/s")])
            code, _ = run(d, "--subject", "sub", "--gate", "cfs")
            self.assertEqual(code, 2)


if __name__ == "__main__":
    unittest.main()
