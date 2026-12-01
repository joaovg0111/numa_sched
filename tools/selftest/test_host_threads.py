import importlib.util
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "schedulers", "numa", "selftest"))
import mkfake  # noqa: E402

spec = importlib.util.spec_from_file_location("host_threads", os.path.join(ROOT, "tools", "host_threads.py"))
host_threads = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host_threads)


def sweep(fixture):
    with tempfile.TemporaryDirectory() as d:
        mkfake.build(d, *mkfake.FIXTURES[fixture]())
        return host_threads.host_threads(d)


class HostThreads(unittest.TestCase):
    def test_four_node_ring(self):
        self.assertEqual(sweep("ring4"), [8, 16, 32, 64])

    def test_two_node_haswell(self):
        self.assertEqual(sweep("haswell2"), [8, 16, 32])

    def test_no_smt_dedupes(self):
        self.assertEqual(sweep("nosmt"), [4, 8])

    def test_memory_only_node_is_ignored(self):
        self.assertEqual(sweep("memonly"), [2, 4])


if __name__ == "__main__":
    unittest.main()
