import contextlib
import csv
import io
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import report  # noqa: E402


def write(folder, rows):
    """rows: (bench, threads, case, value, unit, raw list, on_mem_pct)"""
    os.makedirs(folder)
    with open(os.path.join(folder, "results.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["bench", "threads", "case", "value", "unit", "raw", "on_mem_pct"])
        w.writeheader()
        for bench, thr, case, value, unit, raw, om in rows:
            w.writerow(dict(bench=bench, threads=thr, case=case, value=value, unit=unit,
                            raw=";".join(map(str, raw)), on_mem_pct=om))


def r(case, value, unit="GB/s", om=""):
    return ("stream_omp", "8", case, value, unit, [value * 0.99, value, value * 1.01], om)


def run(*args):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = report.main(list(args))
    return code, out.getvalue()


def build(root):
    write(f"{root}/baseline_t8", [r("local", 20), r("remote", 7), r("remote_far", 5), r("cfs", 12)])
    write(f"{root}/m1_t8", [r("local", 20), r("cfs", 12), r("custom_numa", 8), r("custom_simple", 8.2)])
    write(f"{root}/m2_t8", [r("local", 20, om=100), r("custom_numa", 19.8, om=99), r("custom_prev", 8)])
    write(f"{root}/m2_sched", [("schbench", "auto", c, v, "usec", [v, v, v], "")
                               for c, v in (("custom_numa", 40), ("custom_simple", 40), ("custom_prev", 41))])
    os.makedirs(f"{root}/profile")
    with open(f"{root}/profile/mpki.csv", "w") as f:
        f.write("time_s,pid,comm,threads,home,mpki,class\n")
        for comm, m in (("pr", 0.6), ("bfs", 9.0), ("XSBench", 20.0), ("stream_omp", 12.0)):
            for _ in range(5):
                f.write(f"1.0,1,{comm},16,0,{m},strict\n")


class Report(unittest.TestCase):
    def test_full_report(self):
        with tempfile.TemporaryDirectory() as d:
            build(d)
            code, out = run(d)
            self.assertEqual(code, 0, out)
            self.assertIn("=== verdicts ===", out)
            self.assertRegex(out, r"M2 throughput\s+PASS")
            self.assertRegex(out, r"M2 sched\s+PASS")
            self.assertIn("remote cost per bench", out)
            self.assertIn("remote 35%", out)                      # 7 / 20
            self.assertIn("remote_far 25%", out)                  # 5 / 20
            self.assertIn("-A -m 2.32,9.00", out)                 # sqrt(0.6 * 9), next lowest

    def test_brief_prints_only_verdicts(self):
        with tempfile.TemporaryDirectory() as d:
            build(d)
            code, out = run(d, "--brief")
            self.assertEqual(code, 0)
            self.assertIn("M2 throughput", out)
            self.assertNotIn("=== baselines ===", out)

    def test_failed_gate_sets_exit_code(self):
        with tempfile.TemporaryDirectory() as d:
            build(d)
            import shutil
            shutil.rmtree(f"{d}/m2_t8")
            write(f"{d}/m2_t8", [r("local", 20, om=100), r("custom_numa", 8, om=30), r("custom_prev", 8)])
            code, out = run(d, "--brief")
            self.assertEqual(code, 1)
            self.assertRegex(out, r"M2 throughput\s+FAIL")

    def test_pending_sections(self):
        with tempfile.TemporaryDirectory() as d:
            write(f"{d}/baseline_t8", [r("local", 20), r("remote", 7)])
            code, out = run(d)
            self.assertEqual(code, 0)
            self.assertIn("no milestone stage measured yet", out)
            self.assertIn("single thread: pending", out)
            self.assertIn("pending (run: sudo tools/run_matrix.sh profile)", out)

    def test_suggest_m_prints_only_the_pair(self):
        with tempfile.TemporaryDirectory() as d:
            build(d)
            code, out = run(d, "--suggest-m")
            self.assertEqual(code, 0)
            self.assertEqual(out.strip(), "2.32,9.00")

    def test_suggest_m_fails_without_a_clean_profile(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(run(d, "--suggest-m")[0], 2)            # no profile at all
            os.makedirs(f"{d}/profile")
            with open(f"{d}/profile/mpki.csv", "w") as f:
                f.write("time_s,pid,comm,threads,home,mpki,class\n1,1,pr,16,0,5.0,strict\n1,2,bfs,16,0,2.0,strict\n")
            self.assertEqual(run(d, "--suggest-m")[0], 2)            # pr is not the lowest

    def test_profile_only_and_no_separation(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(f"{d}/profile")
            with open(f"{d}/profile/mpki.csv", "w") as f:
                f.write("time_s,pid,comm,threads,home,mpki,class\n")
                f.write("1,1,pr,16,0,5.0,strict\n1,2,bfs,16,0,2.0,strict\n1,3,cc,16,0,-1.000,strict\n")
            code, out = run(d, "--profile-only")
            self.assertEqual(code, 0)
            self.assertIn("no clean separation", out)
            self.assertIn("no valid window", out)


if __name__ == "__main__":
    unittest.main()
