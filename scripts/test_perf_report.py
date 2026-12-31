"""Regression tests for comparisons in the performance job."""

from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import tempfile
import unittest

import perf_report


class PerformanceReportTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.base, self.current = (Path(scratch.name) / name for name in ("base", "current"))
        for folder in (self.base, self.current):
            folder.mkdir()
            (folder / "revision.txt").write_text(folder.name)
            self.set_identity(folder)
            self.set_bench(folder)
            self.set_latency(folder)

    def set_identity(self, folder, cpu="EPYC 7763", compiler="g++ 13", flags="-O3"):
        data = {"cpu": cpu, "arch": "x86_64", "targets": {"compiler": compiler, "flags": flags}}
        (folder / "identity.json").write_text(json.dumps(data))

    def set_bench(self, folder, depths=(10, 100, 1000, 10000), mean=10):
        rows = []
        for depth in depths:
            name = f"BM_BookDepthScaling<OrderBook>/{depth}"
            for agg, value in (("mean", mean), ("stddev", 1)):
                rows.append({"name": f"{name}_{agg}", "run_name": name, "run_type": "aggregate",
                             "aggregate_name": agg, "real_time": value, "time_unit": "ns", "repetitions": 5})
        (folder / "bench.json").write_text(json.dumps({"benchmarks": rows}))

    def set_latency(self, folder, p999=(200,) * 5, peak=500, p50=100):
        (folder / "rdtsc.txt").write_text("".join(
            f"churn (adds on fragmented pool) n=10000 p50= {p50} p90=150 p99= 170 p99.9= {v} max= {peak}\n"
            for v in p999
        ))

    def report(self):
        output = StringIO()
        with redirect_stdout(output):
            perf_report.compare(self.base, self.current)
        return output.getvalue()

    def test_keeps_all_arguments_and_pairs_mean_with_stddev(self):
        output = self.report()
        self.assertEqual(output.count("BM_BookDepthScaling<OrderBook>/"), 4)
        self.assertEqual(output.count("±1.24 ns"), 4)
        self.assertNotIn("::warning::", output)

    def test_incompatible_cpu_compiler_or_flags_suppresses_warnings(self):
        self.set_bench(self.current, mean=20)
        for change in ({"cpu": "EPYC 9V74"}, {"compiler": "clang"}, {"flags": "-O2"}):
            with self.subTest(change=change):
                self.set_identity(self.base, **change)
                output = self.report()
                self.assertIn("Incompatible baseline", output)
                self.assertNotIn("::warning::", output)

    def test_missing_or_legacy_baseline_is_skipped(self):
        (self.base / "identity.json").unlink()
        self.assertIn("No usable baseline", self.report())

    def test_missing_variant_is_reported(self):
        self.set_bench(self.base, depths=(10,))
        self.assertIn("Different benchmark variants", self.report())

    def test_single_spike_and_max_never_warn(self):
        self.set_latency(self.current, p999=(1102, 220, 221, 219, 221), peak=3748)
        output = self.report()
        self.assertIn("221.000", output)
        self.assertIn("3748.000", output)
        self.assertNotIn("::warning::", output)

    def test_persistent_regressions_still_warn(self):
        self.set_latency(self.current, p999=(260, 210, 260, 210, 260), p50=120)
        self.set_bench(self.current, mean=12)
        self.assertEqual(self.report().count("::warning::"), 6)

    def test_truncated_measurement_does_not_replace_a_valid_baseline(self):
        self.set_latency(self.current, p999=(200,))
        with self.assertRaisesRegex(ValueError, "five RDTSC samples"):
            self.report()


if __name__ == "__main__":
    unittest.main()
