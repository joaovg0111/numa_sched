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
    with open(os.path.join(folder, "results.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["bench", "threads", "case", "value", "unit", "raw"])
        w.writeheader()
        for bench, thr, case, value, unit in rows:
            w.writerow(dict(bench=bench, threads=thr, case=case, value=value, unit=unit,
                            raw=f"{value};{value}"))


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
            self.assertIn("1/2 cells", out)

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

    def test_no_data_is_error(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, [("bw", "8", "cfs", 60, "GB/s")])
            code, _ = run(d, "--subject", "sub", "--gate", "cfs")
            self.assertEqual(code, 2)


if __name__ == "__main__":
    unittest.main()
