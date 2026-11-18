"""scripts/benchmark_builds.py pure functions: --update merge, A/B ratios, contention, per-sample
flags, /proc/stat busy %, build-tool process matching. Usage: test_bench_units.py [unittest args]"""
import contextlib
import io
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as bench  # noqa: E402


def row(tool, scenario="cold", status="ok", samples=(100.0, 110.0, 120.0), cpu=None, contended=False, size="10k",
        opt="O0"):
    return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": status,
            "samples_ms": list(samples), "cpu_ms": list(cpu) if cpu else [None] * len(samples),
            "median_ms": sorted(samples)[len(samples) // 2] if samples else None, "contended": contended}


def document(results, ab=(), seed=1, format_version=2, tools=None, harness="h1"):
    return {"settings": {"seed": seed}, "generator": {"format_version": format_version},
            "results": list(results), "ab": list(ab), "tools": tools or {r["tool"]: {"version": "1"} for r in results},
            "harness_sha256": harness, "invocation": ["x"], "started_utc": "s", "finished_utc": "f", "load": [],
            "lease_events": []}


def ab_row(scenario="cold", ratio=1.0):
    return {"size": "10k", "opt": "O0", "scenario": scenario, "a": "crux", "b": "crux-baseline", "pairs": 3,
            "ratio_median": ratio}


def merged(old, new, **kwargs):
    with contextlib.redirect_stdout(io.StringIO()):
        return bench.merge(old, new, **kwargs)


class MergeTests(unittest.TestCase):
    def test_new_rows_replace_old_and_contended_is_recomputed(self):
        old = document([row("crux", contended=True), row("c")])
        new = document([row("crux", samples=(1.0, 2.0, 3.0))], harness="h2")
        out = merged(old, new)
        crux = [r for r in out["results"] if r["tool"] == "crux"]
        self.assertEqual(len(crux), 1)
        self.assertEqual(crux[0]["samples_ms"], [1.0, 2.0, 3.0])
        self.assertEqual(out["contended"], [])
        self.assertEqual(out["reruns"][-1]["replaced"], [["10k", "O0", "cold", "crux"]])

    def test_run_without_crux_keeps_ab_pairs(self):
        """Regression (92cc51f): a rust-only --update used to erase every A/B pair of the scenario."""
        old = document([row("crux"), row("crux-baseline"), row("rust")], ab=[ab_row()])
        new = document([row("rust", samples=(5.0, 6.0, 7.0))])
        out = merged(old, new)
        self.assertEqual(out["ab"], [ab_row()])

    def test_new_pairs_replace_old_pairs(self):
        old = document([row("crux"), row("crux-baseline")], ab=[ab_row(ratio=1.0)])
        new = document([row("crux"), row("crux-baseline")], ab=[ab_row(ratio=0.5)])
        self.assertEqual(merged(old, new)["ab"], [ab_row(ratio=0.5)])

    def test_crux_retimed_without_baseline_marks_pairs_stale(self):
        old = document([row("crux"), row("crux-baseline")], ab=[ab_row()])
        new = document([row("crux", samples=(9.0, 9.0, 9.0))])
        out = merged(old, new)
        self.assertEqual(len(out["ab"]), 1)
        self.assertIn("stale", out["ab"][0])

    def test_refuses_other_seed_or_format(self):
        old = document([row("crux")])
        with self.assertRaises(bench.MergeError):
            merged(old, document([row("crux")], seed=2))
        with self.assertRaises(bench.MergeError):
            merged(old, document([row("crux")], format_version=3))

    def test_ok_row_not_replaced_by_unavailable_or_skipped(self):
        old = document([row("rust"), row("go")], tools={"rust": {"version": "1.99"}, "go": {"version": "1.26"}})
        new = document([row("rust", status="unavailable", samples=()), row("go", status="skipped", samples=())],
                       tools={"rust": {"version": None}, "go": {"version": "1.26"}})
        out = merged(old, new)
        self.assertEqual({r["tool"]: r["status"] for r in out["results"]}, {"rust": "ok", "go": "ok"})
        self.assertEqual(out["tools"]["rust"], {"version": "1.99"}, "tool record follows the kept row")
        self.assertEqual(len(out["reruns"][-1]["kept_old"]), 2)
        forced = merged(old, new, allow_downgrade=True)
        self.assertEqual({r["tool"]: r["status"] for r in forced["results"]}, {"rust": "unavailable", "go": "skipped"})

    def test_rerun_records_its_tools(self):
        old = document([row("crux")], tools={"crux": {"version": "a"}})
        new = document([row("crux")], tools={"crux": {"version": "b"}})
        out = merged(old, new)
        self.assertEqual(out["reruns"][-1]["tools"], {"crux": {"version": "b"}})
        self.assertEqual(out["tools"]["crux"], {"version": "b"})


class RatioTests(unittest.TestCase):
    def test_paired_wall_and_cpu_ratios(self):
        results = [row("crux", samples=(100.0, 200.0, 300.0), cpu=(50.0, 60.0, 70.0)),
                   row("crux-baseline", samples=(200.0, 200.0, 200.0), cpu=(100.0, None, 70.0))]
        (pair,) = bench.pair_ratios(results, "crux", "crux-baseline")
        self.assertEqual(pair["pairs"], 3)
        self.assertEqual(pair["ratio_median"], 1.0)  # 0.5, 1.0, 1.5
        self.assertEqual(pair["cpu_ratio_median"], 0.75)  # 0.5, 1.0 (None dropped)

    def test_failed_side_gives_no_pair(self):
        results = [row("crux"), row("crux-baseline", status="failed")]
        self.assertEqual(bench.pair_ratios(results, "crux", "crux-baseline"), [])


class ContentionTests(unittest.TestCase):
    def test_build_tool_or_busy_cpu_is_contended(self):
        self.assertTrue(bench.contended({"busy_processes": {"cl": 3}, "cpu_percent": 0.0}, 25))
        self.assertTrue(bench.contended({"busy_processes": {}, "cpu_percent": 30.0}, 25))
        self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": 25.0}, 25))
        self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": None}, 25))

    def test_loadavg_alone_is_not_contention(self):
        """Regression (9a26cc5): the 1-min loadavg still carries our own previous build."""
        self.assertFalse(bench.contended({"busy_processes": {}, "loadavg": [10.6, 3.3, 1.2]}, 25))
        self.assertFalse(bench.contended({"busy_processes": {}, "loadavg": [10.6, 3.3, 1.2], "cpu_percent": 0.2}, 25))

    def test_sample_flags_use_reading_before_and_after_and_lapses(self):
        loads = [{"contended": c} for c in (False, False, True, False)]
        self.assertEqual(bench.sample_contention(loads), [False, True, True])
        self.assertEqual(bench.sample_contention(loads, [True, False, False]), [True, True, True])
        quiet = [{"contended": False}] * 3
        self.assertEqual(bench.sample_contention(quiet, [False, True]), [False, True])

    def test_stat_busy(self):
        before = "cpu  100 0 100 800 0 0 0 0 50 0\ncpu0 1 2 3 4\n"
        after = "cpu  200 0 200 1400 200 0 0 0 150 0\ncpu0 1 2 3 4\n"
        # busy +200 of total +1000 (idle +600, iowait +200); guest (+100) is inside user, not added
        self.assertEqual(bench.stat_busy(before, after), 20.0)
        self.assertIsNone(bench.stat_busy(before, before))

    def test_proc_stat_busy_reads_or_gives_none(self):
        value = bench.proc_stat_busy(interval=0.01)
        if Path("/proc/stat").exists():
            self.assertTrue(value is None or 0.0 <= value <= 100.0, value)
        else:
            self.assertIsNone(value)

    def test_heavy_names(self):
        for name, tool in (("clang-23", "clang"), ("clang++-23", "clang++"), ("Clang++.exe", "clang++"),
                           ("cc", "cc"), ("c++", "c++"), ("gcc-14", "gcc"), ("cl.exe", "cl"), ("python3", None),
                           ("clang-tidy", None)):
            with self.subTest(name=name):
                self.assertEqual(bench.heavy_name(name), tool)

    def test_own_ancestors_are_not_contention(self):
        table = [(1, 0, "init"), (10, 1, "ctest"), (11, 10, "python3"), (20, 1, "ctest"), (21, 20, "ninja"),
                 (22, 21, "clang-23")]
        self.assertEqual(bench.busy_processes(table, 11), {"ctest": 1, "ninja": 1, "clang": 1})
        self.assertEqual(bench.busy_processes([(5, 5, "make")], 5), {}, "self-parent loop ends")


if __name__ == "__main__":
    unittest.main()
