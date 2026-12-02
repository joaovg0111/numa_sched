"""Unit tests for the pure helpers in bench.py (no root, no NUMA hardware needed)."""
import argparse
import importlib.util
import os
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location("bench", os.path.join(ROOT, "bench.py"))
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)

RING = {0: {0: 10, 1: 20, 2: 30, 3: 20}, 1: {0: 20, 1: 10, 2: 20, 3: 30},
        2: {0: 30, 1: 20, 2: 10, 3: 20}, 3: {0: 20, 1: 30, 2: 20, 3: 10}}


class Parsers(unittest.TestCase):
    def test_schbench_uses_last_block_wakeup_p99(self):
        with open(os.path.join(ROOT, "tools/selftest/fixtures/schbench.txt")) as f:
            v, u = bench.parse_schbench(f.read())
        self.assertEqual(u, "usec")
        self.assertEqual(v, 29408.0)

    def test_schbench_picks_wakeup_not_request(self):
        txt = ("Wakeup Latencies percentiles (usec) runtime 1 (s)\n"
               "\t  50.0th: 5 (1 samples)\n\t* 99.0th: 7 (1 samples)\n"
               "Request Latencies percentiles (usec) runtime 1 (s)\n"
               "\t* 99.0th: 999 (1 samples)\n")
        self.assertEqual(bench.parse_schbench(txt), (7.0, "usec"))

    def test_perf_messaging(self):
        txt = "# 10 groups == 400 processes run\n\n     Total time: 0.123 [sec]\n"
        self.assertEqual(bench.parse_perf_messaging(txt), (0.123, "sec"))

    def test_perf_pipe(self):
        txt = "     Total time: 4.2 [sec]\n\n       4.206130 usecs/op\n         237753 ops/sec\n"
        self.assertEqual(bench.parse_perf_pipe(txt), (237753.0, "ops/s"))

    def test_garbage_gives_none(self):
        for p in (bench.parse_schbench, bench.parse_perf_pipe, bench.parse_perf_messaging):
            self.assertEqual(p("nothing here"), (None, None))

    def test_migr_stats_final_line_wins(self):
        out = "runs=1 cpu_mig=2 node_mig=3 forced=4\nFINAL runs=10 cpu_mig=20 node_mig=30 forced=40\n"
        self.assertEqual(bench.parse_migr_stats(out),
                         {"runs": 10, "cpu_mig": 20, "node_mig": 30, "forced": 40})


class RemoteNodes(unittest.TestCase):
    def test_ring_four_nodes(self):
        self.assertEqual(bench.pick_remote_nodes([0, 1, 2, 3], 0, RING), (1, 2))
        self.assertEqual(bench.pick_remote_nodes([0, 1, 2, 3], 1, RING), (0, 3))

    def test_two_nodes_has_no_far(self):
        d = {0: {0: 10, 1: 21}, 1: {0: 21, 1: 10}}
        self.assertEqual(bench.pick_remote_nodes([0, 1], 0, d), (1, None))

    def test_fully_connected_has_no_far(self):
        d = {n: {m: (10 if n == m else 20) for m in range(4)} for n in range(4)}
        self.assertEqual(bench.pick_remote_nodes([0, 1, 2, 3], 2, d), (0, None))

    def test_single_node(self):
        self.assertEqual(bench.pick_remote_nodes([0], 0, {0: {0: 10}}), (0, None))

    def test_missing_distances_do_not_crash(self):
        near, _ = bench.pick_remote_nodes([0, 1, 2], 0, {})
        self.assertEqual(near, 1)


class DuckDb(unittest.TestCase):
    def test_missing_or_unrunnable_duckdb_is_a_clean_error(self):
        os.chdir(ROOT)
        exe = os.path.join(ROOT, "benchmark/ext/duckdb/duckdb")
        if os.path.exists(exe):
            self.skipTest("a duckdb binary exists here; probe result depends on the CPU")
        args = argparse.Namespace(threads=None)
        with self.assertRaises(RuntimeError) as cm:
            bench.build_bench(args, "duckdb_tpch", [])
        self.assertIn("duckdb_tpch skipped", str(cm.exception))


class Cases(unittest.TestCase):
    def args(self, **kw):
        base = dict(mem_policy="bind", sched=[], far_node=2, intervals="")
        base.update(kw)
        return argparse.Namespace(**base)

    def test_labels_and_remote_far(self):
        a = self.args(sched=["numa_stats=./schedulers/numa/scx_numa -a", "scx_simple", "./schedulers/numa/scx_numa"])
        cases = bench.build_cases(a, ["x"], ["remote", "remote_far", "cfs", "custom"], False, 0, 1)
        self.assertEqual([c[0] for c in cases],
                         ["remote", "remote_far", "cfs", "custom_numa_stats",
                          "custom_scx_simple", "custom_scx_numa"])
        self.assertEqual(cases[-3][2], ["./schedulers/numa/scx_numa", "-a"])

    def test_option_with_equals_is_not_a_label(self):
        a = self.args(sched=["./sched --opt=1"])
        cases = bench.build_cases(a, ["x"], ["custom"], False, 0, 1)
        self.assertEqual(cases[0][0], "custom_sched")
        self.assertEqual(cases[0][2], ["./sched", "--opt=1"])


if __name__ == "__main__":
    unittest.main()
