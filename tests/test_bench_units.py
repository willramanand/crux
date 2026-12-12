"""scripts/benchmark_builds.py units: --update merge, A/B ratios, contention, per-sample flags,
/proc/stat busy %, build-tool process matching, lease keeping (temp lease file), default owner,
T1 flags (--opts-1m, ninja -j, Windows load seen from WSL).
Usage: test_bench_units.py [unittest args]"""
import contextlib
import datetime
import io
import json
import os
from pathlib import Path
import random
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as bench  # noqa: E402
import host_lease  # noqa: E402


def row(tool, scenario="cold", status="ok", samples=(100.0, 110.0, 120.0), cpu=None, contended=False, size="10k",
        opt="O0", **extra):
    return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": status,
            "samples_ms": list(samples), "cpu_ms": list(cpu) if cpu else [None] * len(samples),
            "median_ms": sorted(samples)[len(samples) // 2] if samples else None, "contended": contended} | extra


def document(results, ab=(), seed=1, format_version=2, tools=None, harness="h1"):
    return {"settings": {"seed": seed}, "generator": {"format_version": format_version},
            "results": list(results), "ab": list(ab),
            "tools": tools or {r["tool"]: {"version": "1"} for r in results},
            "harness_sha256": harness, "invocation": ["x"], "started_utc": "s", "finished_utc": "f", "load": [],
            "lease_events": []}


def ab_row(scenario="cold", ratio=1.0):
    return {"size": "10k", "opt": "O0", "scenario": scenario, "a": "crux", "b": "crux-baseline", "pairs": 3,
            "ratio_median": ratio}


def merged(old, new, **kwargs):
    with contextlib.redirect_stdout(io.StringIO()):
        return bench.merge(old, new, **kwargs)


class CleanupTests(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "Windows keeps an open file from being deleted")
    def test_cold_cleanup_retries_a_locked_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "c3-O0"
            exe = build / "out" / "app.exe"
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b"held")
            with exe.open("rb") as held, mock.patch.object(bench.time, "sleep", side_effect=lambda _: held.close()):
                bench.remove(build)
            self.assertFalse(build.exists())

    def test_link_cleanup_retries_windows_access_denied(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "app.exe"
            exe.touch()
            error = PermissionError("busy executable")
            error.winerror = 5
            with mock.patch.object(bench, "os", types.SimpleNamespace(name="nt")), \
                    mock.patch.object(bench.time, "sleep"), \
                    mock.patch.object(Path, "unlink", autospec=True, side_effect=[error, None]) as unlink:
                bench.remove(exe)
            self.assertEqual(unlink.call_args_list, [mock.call(exe), mock.call(exe)])

    def test_cleanup_preserves_permanent_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            for platform, code, retry in (("nt", 32, True), ("nt", 33, True), ("nt", 87, False), ("posix", 5, False)):
                error = PermissionError("cannot remove")
                error.winerror = code
                with self.subTest(platform=platform, code=code), \
                        mock.patch.object(bench, "os", types.SimpleNamespace(name=platform)), \
                        mock.patch.object(bench.time, "sleep") as sleep, \
                        mock.patch.object(bench.shutil, "rmtree", side_effect=error):
                    with self.assertRaises(PermissionError) as raised:
                        bench.remove(tmp)
                    self.assertIs(raised.exception, error)
                    self.assertEqual(sleep.called, retry)
                    self.assertLessEqual(sum(call.args[0] for call in sleep.call_args_list), 1.0)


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
        """Regression (0d52ef9): a rust-only --update used to erase every A/B pair of the scenario."""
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
        self.assertEqual({r["tool"]: r["status"] for r in forced["results"]},
                         {"rust": "unavailable", "go": "skipped"})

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
        self.assertEqual(pair["cpu_pairs"], 2, "the dropped pair is visible in the JSON")
        # The CPU medians cover the two surviving pairs only: a 50, 70 vs b 100, 70 (not a's own 60).
        self.assertEqual((pair["a_cpu_median_ms"], pair["b_cpu_median_ms"]), (60.0, 85.0))

    def test_failed_side_gives_no_pair(self):
        results = [row("crux"), row("crux-baseline", status="failed")]
        self.assertEqual(bench.pair_ratios(results, "crux", "crux-baseline"), [])

    def test_pair_carries_cpu_medians(self):
        results = [row("crux", cpu=(50.0, 60.0, 70.0), cpu_median_ms=60.0),
                   row("crux-baseline", cpu=(40.0, 50.0, 60.0), cpu_median_ms=50.0)]
        (pair,) = bench.pair_ratios(results, "crux", "crux-baseline")
        self.assertEqual((pair["a_cpu_median_ms"], pair["b_cpu_median_ms"]), (60.0, 50.0))


def cpu_pair(scenario="one-body", ratio=1.0, a_cpu=110.0, b_cpu=100.0, size="10k", cpu_pairs=9):
    return {"size": size, "opt": "O0", "scenario": scenario, "a": "crux", "b": "crux-baseline", "pairs": 9,
            "cpu_pairs": cpu_pairs, "ratio_median": 1.0, "cpu_ratio_median": ratio, "a_cpu_median_ms": a_cpu,
            "b_cpu_median_ms": b_cpu}


class CpuClockTests(unittest.TestCase):
    """T1.6 (D194, D195): --clock cpu ratio verdict, the sanitizer factor, the exact Windows tree CPU."""

    def verdict(self, results, ab, **kwargs):
        return bench.cpu_verdict(document(results, ab), 1.10, **kwargs)

    def test_ratio_under_limit_passes(self):
        problems, notes = self.verdict([row("crux", scenario="one-body")], [cpu_pair(ratio=1.08)])
        self.assertEqual(problems, [])
        self.assertIn("CPU-time ratio 1.08", notes[0])

    def test_ratio_over_limit_fails(self):
        problems, _ = self.verdict([row("crux", scenario="one-body")], [cpu_pair(ratio=1.12, a_cpu=112.0)])
        self.assertEqual(len(problems), 1)
        self.assertIn("CPU-time ratio > 1.1: 1.12", problems[0])

    def test_ratio_over_limit_under_floor_is_a_note(self):
        problems, notes = self.verdict([row("crux", scenario="noop")],
                                       [cpu_pair("noop", ratio=1.2, a_cpu=18.0, b_cpu=15.0)])
        self.assertEqual(problems, [])
        self.assertIn("under the 5 ms floor", notes[0])
        problems, _ = self.verdict([row("crux", scenario="noop")],
                                   [cpu_pair("noop", ratio=1.2, a_cpu=18.0, b_cpu=15.0)], floor_ms=2)
        self.assertEqual(len(problems), 1, "a lower floor fails the same pair")

    def test_fails_closed(self):
        # no pair at all, a failed crux row, a pair without CPU samples
        for results, ab in (([row("crux", scenario="one-body")], []),
                            ([row("crux", scenario="one-body", status="failed")], [cpu_pair()]),
                            ([row("crux", scenario="one-body")], [cpu_pair() | {"cpu_ratio_median": None}])):
            problems, _ = self.verdict(results, ab)
            self.assertEqual(len(problems), 1, (results, ab))
            self.assertIn("no paired CPU-time ratio", problems[0])

    def test_a_lost_cpu_sample_fails_the_verdict(self):
        # One null cpu_ms sample drops its pair: the ratio would be a median over the survivors, outside the
        # sized noise. Fails even though the surviving ratio is clean; a row without cpu_pairs fails too.
        results = [row("crux", scenario="one-body", samples=(1.0, 2.0, 3.0), cpu=(50.0, None, 70.0)),
                   row("crux-baseline", scenario="one-body", samples=(1.0, 2.0, 3.0), cpu=(50.0, 60.0, 70.0))]
        (pair,) = bench.pair_ratios(results, "crux", "crux-baseline")
        self.assertEqual((pair["pairs"], pair["cpu_pairs"]), (3, 2))
        problems, _ = self.verdict([row("crux", scenario="one-body")], [pair])
        self.assertEqual(len(problems), 1)
        self.assertIn("only 2 of 3 pairs have CPU samples", problems[0])
        stale = cpu_pair()
        del stale["cpu_pairs"]
        self.assertEqual(len(self.verdict([row("crux", scenario="one-body")], [stale])[0]), 1)
        self.assertEqual(self.verdict([row("crux", scenario="one-body")], [cpu_pair()])[0], [])

    def test_other_tools_and_scenarios_ignored(self):
        results = [row("c", scenario="one-body"), row("crux", scenario="cold"), row("crux", scenario="one-body")]
        problems, notes = self.verdict(results, [cpu_pair()], scenarios={"one-body"})
        self.assertEqual((problems, len(notes)), ([], 1))

    def test_sanitizer_cpu_factor(self):
        self.assertEqual(bench.sanitizer_cpu_factor({}), 1.0)
        self.assertEqual(bench.sanitizer_cpu_factor({"CRUX_SANITIZER_CPU_FACTOR": "3"}), 3.0)
        for bad in ("0.5", "0", "x", "nan"):
            with self.assertRaises(ValueError, msg=bad):
                bench.sanitizer_cpu_factor({"CRUX_SANITIZER_CPU_FACTOR": bad})

    def test_clock_cpu_arguments_validated(self):
        base = ["--crux", "x", "--work", tempfile.gettempdir()]
        for extra, message in ((["--clock", "cpu"], "--clock cpu needs --baseline-crux or --baseline-version"),
                               (["--clock", "cpu", "--baseline-crux", "y", "--budgets"], "--budgets is a wall claim"),
                               (["--clock", "cpu", "--baseline-version", "0.3.13", "--baseline-cache"],
                                "--baseline-cache is a wall claim"),
                               (["--max-cpu-ratio", "1.1"], "--max-cpu-ratio needs --clock cpu"),
                               (["--clock", "cpu", "--baseline-crux", "y", "--max-cpu-ratio", "0.9"],
                                "--max-cpu-ratio must be >= 1")):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(base + extra)
            self.assertIn(message, err.getvalue(), extra)

    def test_tree_cpu_counts_every_process(self):
        # python -> python -> python: the grandchild spins ~250 ms of its own CPU time; the tree's cpu_ms holds it.
        spin = "import time\nstart = time.process_time()\nwhile time.process_time() - start < 0.25: pass\n"
        mid = f"import subprocess, sys\nsubprocess.run([sys.executable, '-I', '-c', {spin!r}], check=True)\n"
        top = f"import subprocess, sys\nsubprocess.run([sys.executable, '-I', '-c', {mid!r}], check=True)\n"
        done = bench.execute([sys.executable, "-I", "-c", top], None, None, 60)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIsNotNone(done.cpu_ms)
        self.assertGreaterEqual(done.cpu_ms, 200.0)
        self.assertLess(done.cpu_ms, 60_000.0)

    @unittest.skipUnless(os.name == "nt", "Windows job accounting only")
    def test_windows_tree_cpu_is_not_tick_charged(self):
        # The job's TotalUserTime + TotalKernelTime moves in 15.625 ms ticks (a 10k noop read 0 or 15.6 ms);
        # the cycle-time sum is exact, so it lands on a tick multiple only by chance (try 3 runs).
        self.assertEqual(bench.CPU_METHOD, "windows-process-cycle-time")
        values = []
        for _ in range(3):
            done = bench.execute([sys.executable, "-I", "-c", "pass"], None, None, 60)
            self.assertIsNotNone(done.cpu_ms)
            self.assertGreater(done.cpu_ms, 0.0, "a process start costs CPU")
            values.append(done.cpu_ms)
        off_tick = [v for v in values if abs(v / 15.625 - round(v / 15.625)) > 1e-3]
        self.assertTrue(off_tick, f"every reading a 15.625 ms tick multiple: {values}")


class ContentionTests(unittest.TestCase):
    def test_build_tool_or_busy_cpu_is_contended(self):
        self.assertTrue(bench.contended({"busy_processes": {"cl": 3}, "cpu_percent": 0.0}, 25))
        self.assertTrue(bench.contended({"busy_processes": {}, "cpu_percent": 30.0}, 25))
        self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": 25.0}, 25))
        self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": None}, 25))

    def test_loadavg_alone_is_not_contention(self):
        """Regression (fe0a9ea): the 1-min loadavg still carries our own previous build."""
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


class LeaseKeepingTests(unittest.TestCase):
    """Bench.keep_lease / check_lapse against a real lease file (scripts/host_lease.py)."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        work = Path(self.temp.name)
        self.args = types.SimpleNamespace(work=work, lease=work / "host-lease.json", lease_owner="crux-test",
                                          lease_minutes=30, lease_poll=0.05, lease_margin=10, timeout=60)
        self.bench = bench.Bench(self.args, {})
        self.out = contextlib.redirect_stdout(io.StringIO())
        self.out.__enter__()
        self.bench.take_lease("bench")

    def tearDown(self):
        self.bench.drop_lease()
        self.out.__exit__(None, None, None)
        self.temp.cleanup()

    def events(self):
        return [event["event"] for event in self.bench.lease_events]

    def vortex_holds(self, purpose):
        """Another party's active lease in the file (e.g. a takeover by a peer whose clock runs ahead)."""
        start = host_lease.now()
        until = start + datetime.timedelta(minutes=30)
        self.args.lease.write_text(json.dumps({"owner": "vortex", "purpose": purpose,
                                               "start": host_lease.stamp(start), "until": host_lease.stamp(until)}))

    def test_far_from_expiry_no_renew(self):
        self.bench.keep_lease(boundary=False)
        self.assertEqual(self.events(), ["acquired"])

    def test_renews_within_margin(self):
        self.args.lease_margin = 31  # 30 min lease: always within the margin
        old_until = self.bench.lease["until"]
        self.bench.keep_lease(boundary=False)
        self.assertEqual(self.events(), ["acquired", "renewed"])
        self.assertGreaterEqual(host_lease.parse(self.bench.lease["until"]), host_lease.parse(old_until))
        self.assertFalse(self.bench.lapsed)

    def test_lapse_is_recorded_once_and_flags(self):
        self.bench.lease = dict(self.bench.lease, until=host_lease.stamp(host_lease.now()))
        self.bench.keep_lease(boundary=False)  # lapsed -> recorded, then renewed
        self.bench.check_lapse()
        self.assertEqual(self.events(), ["acquired", "lapsed", "renewed"])
        self.assertTrue(self.bench.lapsed)

    def test_every_build_keeps_the_lease(self):
        calls = []
        self.bench.keep_lease = lambda boundary: calls.append(boundary)
        tool = types.SimpleNamespace(before=lambda: None, command=lambda: [sys.executable, "-c", "pass"],
                                     cwd=lambda: self.args.work, env=lambda: None, rebuilt=lambda marker, run: 0)
        self.bench.run(tool, "t")
        self.assertEqual(calls, [False], "renewal checked before the build; never a yield mid-sample")

    def start_waiter(self):
        """Another owner queues for the host, takes it when offered, holds it 0.2 s."""
        got = {}

        def waiter():
            got["record"] = host_lease.acquire(self.args.lease, "vortex", 5, "build", poll=0.05, max_wait=10,
                                               log=lambda _m: None)
            time.sleep(0.2)
            host_lease.release(self.args.lease, "vortex", log=lambda _m: None)
        thread = threading.Thread(target=waiter)
        thread.start()
        wait = host_lease.wait_path(self.args.lease)
        deadline = time.monotonic() + 5
        while not wait.exists() and time.monotonic() < deadline:
            time.sleep(0.01)
        return thread, got

    def test_yields_only_at_boundary(self):
        thread, got = self.start_waiter()
        self.args.lease_margin = 31
        self.bench.keep_lease(boundary=False)
        self.assertEqual(self.events(), ["acquired"], "mid-sample: refused renew, no yield")
        self.assertTrue(self.bench.keep_lease(boundary=True))
        thread.join()
        self.assertIsNotNone(got["record"], "the waiter got the host")
        self.assertEqual(self.events(), ["acquired", "yielded", "acquired"])
        self.assertEqual(self.bench.lease["owner"], "crux-test")

    def test_yields_when_the_projected_sample_outlasts_the_lease(self):
        """30 min left, margin 10 min: a sample + restore projected at 40 min must not start while
        another owner waits (it would run past the lease while the waiter times)."""
        thread, got = self.start_waiter()
        self.assertFalse(self.bench.keep_lease(boundary=True, needed_s=60), "fits: keep going")
        self.assertFalse(self.bench.keep_lease(boundary=False, needed_s=40 * 60), "mid-sample: never")
        self.assertEqual(self.events(), ["acquired"])
        self.assertTrue(self.bench.keep_lease(boundary=True, needed_s=40 * 60))
        thread.join()
        self.assertIsNotNone(got["record"])
        self.assertEqual(self.events(), ["acquired", "yielded", "acquired"])
        self.assertEqual(self.bench.lease_events[1]["needed_s"], 2400)

    def test_lease_taken_over_is_a_lapse(self):
        self.vortex_holds("skewed")
        self.bench.check_lapse()
        self.assertTrue(self.bench.lapsed)
        self.assertEqual(self.bench.lease_events[-1]["event"], "lapsed")
        self.assertEqual(self.bench.lease_events[-1]["reason"], "lost to vortex")
        self.args.lease.unlink()
        self.bench.lapsed = False
        self.bench.check_lapse()
        self.assertTrue(self.bench.lapsed, "lease file gone: lost too")

    def test_lease_taken_over_requeues_at_boundary(self):
        """The file says another owner holds the host: never start a sample on our stale in-memory lease."""
        self.vortex_holds("build")
        self.assertFalse(self.bench.keep_lease(boundary=False), "mid-sample: finish it")
        threading.Timer(0.2, host_lease.release, (self.args.lease, "vortex"), {"log": lambda _m: None}).start()
        self.assertTrue(self.bench.keep_lease(boundary=True))
        self.assertEqual(self.events(), ["acquired", "lapsed", "requeued", "acquired"])
        self.assertEqual(host_lease.read(self.args.lease, log=lambda _m: None)["owner"], "crux-test")

    def test_loss_seen_between_samples_flags_no_sample(self):
        """At a boundary no sample is running: a loss requeues, it is no "lapsed ... sample flagged"."""
        self.vortex_holds("build")
        threading.Timer(0.2, host_lease.release, (self.args.lease, "vortex"), {"log": lambda _m: None}).start()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertTrue(self.bench.keep_lease(boundary=True))
        self.assertEqual(self.events(), ["acquired", "requeued", "acquired"])
        self.assertFalse(self.bench.lapsed)
        self.assertNotIn("flagged", out.getvalue())

    def test_projected_sample_time(self):
        durations = {}
        key = ("10k", "O0", "one-body")
        self.assertEqual(bench.projected_s(durations, key, True, 10.0), 30.0, "before any sample: warm-up")
        self.assertEqual(bench.projected_s(durations, key, False, 10.0), 15.0, "no edit: no restore")
        bench.note_duration(durations, key, "sample", 4.0)
        bench.note_duration(durations, key, "sample", 2.0)
        bench.note_duration(durations, key, "restore", 6.0)
        self.assertEqual(bench.projected_s(durations, key, True, 10.0), 15.0, "1.5 x (max 4 + max 6)")


class RunBlockTests(unittest.TestCase):
    """run_block with stub builds: what it asks keep_lease for at each sample boundary."""

    def run_stub_block(self, keep_lease, samples):
        """run_block over one-body with stub builds (sample #0 takes 0.4 s); returns the call trace:
        ("gate",) and ("keep", needed_s) in order."""
        trace = []
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            args = types.SimpleNamespace(work=work, lease=None, scenarios=["one-body"], seed=1, timeout=60,
                                         wait_idle=None, quiet_cpu=25, max_wait=None, shape="classic",
                                         command="build")
            tool = types.SimpleNamespace(name="crux", status="ok", twin="crux", setup=lambda *a: None,
                                         clean=lambda: None, exe=lambda: work / "none")
            runner = bench.Bench(args, [tool])

            def keep(boundary, needed_s=0.0):
                trace.append(("keep", needed_s))
                return keep_lease(len([t for t in trace if t[0] == "keep"]))
            runner.keep_lease = keep

            def build(_tool, label):
                time.sleep(0.4 if label.endswith("#0") else 0.0)  # the first sample is the long one
                return bench.Completed(0, "", "", 1.0, None), 1
            runner.run = build
            runner.verify = lambda *a: 0
            saved = bench.gate, bench.gen_project

            def gate(_args):
                trace.append(("gate",))
                return {"contended": False}
            bench.gate = gate
            bench.gen_project = types.SimpleNamespace(generate=lambda *a, **k: ({}, {"expected_exit": 0}))
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    bench.run_block(runner, "10k", "O0", {}, {"expected_exit": 0}, {"crux": work},
                                    random.Random(1), [], samples)
            finally:
                bench.gate, bench.gen_project = saved
        return trace

    def test_projection_remembers_every_sample_of_the_scenario(self):
        trace = self.run_stub_block(lambda _call: False, 4)
        needed = [t[1] for t in trace if t[0] == "keep"]
        self.assertEqual(len(needed), 4)
        for later in needed[1:]:  # 0.4 s sleep, less a little timer slack
            self.assertGreaterEqual(later, 1.5 * 0.35, needed)

    def test_lease_rechecked_after_the_regate(self):
        """After a yield / requeue the load is read again (may wait a long time for a quiet host);
        the lease must be checked again after that wait, before the sample starts."""
        trace = self.run_stub_block(lambda call: call in (1, 2), 1)
        self.assertEqual([t[0] for t in trace], ["gate", "keep", "gate", "keep", "gate", "keep", "gate"])


class CruxEnvTests(unittest.TestCase):
    def test_sample_counters_require_a_fresh_report(self):
        with tempfile.TemporaryDirectory() as work:
            tool = bench.Crux("crux", "missing-crux", record_counters=True)
            tool.setup(Path(work), Path(work) / "build", "O0")
            cmd = tool.command()
            path = Path(cmd[cmd.index("--timings") + 1])
            counters = {"object_bytes_reused": 200, "object_digest_hits": 1, "object_bytes_streamed": 60}
            report = json.dumps({"counters": counters})
            path.write_text(report)
            marker = tool.before()
            run = bench.Completed(0, "", "", 0, None)
            with self.assertRaises(bench.Failure):
                tool.rebuilt(marker, run)
            path.write_text(json.dumps({"counters": {"bad": -1}}))
            with self.assertRaises(bench.Failure):
                tool.rebuilt(marker, run)
            path.write_text(report)
            self.assertEqual(tool.rebuilt(marker, run), 0)
            self.assertEqual(run.counters, counters)
            self.assertIsNone(run.summary)
            summary = {"user": {"lookup": {"local_hit": 3}}}
            path.write_text(json.dumps({"counters": counters, "summary": summary}))
            tool.rebuilt(marker, run)
            self.assertEqual(run.summary, summary)
            self.assertTrue(tool.describe()["record_counters"])

    def test_extra_env_reaches_the_candidate_only(self):
        candidate = bench.Crux("crux", "missing-crux", {"CRUX_INTERNAL_SLOW_LLVM_IR_MS": "5"})
        baseline = bench.Crux("crux-baseline", "missing-crux")
        env = candidate.env()
        self.assertEqual(env["CRUX_INTERNAL_SLOW_LLVM_IR_MS"], "5")
        self.assertEqual(env.get("PATH"), os.environ.get("PATH"), "the rest of the environment is inherited")
        # Both sides pin the std cache and the daemon off (5c2b61b69); the extra env stays out.
        plain = baseline.env()
        self.assertNotIn("CRUX_INTERNAL_SLOW_LLVM_IR_MS", plain, "the baseline gets no extra env")
        self.assertEqual(plain.get("PATH"), os.environ.get("PATH"), "the baseline inherits the environment")
        self.assertEqual({k: plain[k] for k in ("CLYNX_STD_CACHE", "CLYNX_DAEMON") if k in plain},
                         {k: env[k] for k in ("CLYNX_STD_CACHE", "CLYNX_DAEMON") if k in env},
                         "both sides pin the same build environment")
        self.assertEqual(candidate.describe()["extra_env"], {"CRUX_INTERNAL_SLOW_LLVM_IR_MS": "5"})
        self.assertNotIn("extra_env", baseline.describe())

    def test_pre_cgu_baseline_object_rewrite_counts_as_rebuilt(self):
        # A 0.3.12 baseline keeps one module.o in a metadata 0.1 entry; without it an edit read as
        # "rebuilt nothing" and the whole baseline column was skipped as a stale cache hit.
        with tempfile.TemporaryDirectory() as work:
            baseline = bench.Crux("crux-baseline", "missing-crux")
            baseline.project = Path(work)
            entry = baseline.app() / ".crux" / "compiler" / "cache" / "4fb2"
            entry.mkdir(parents=True)
            (entry / "metadata.json").write_text('{"schema_version": "0.1"}')
            (entry / "module.o").write_bytes(b"old")
            os.utime(entry / "module.o", ns=(1_000_000_000, 1_000_000_000))
            marker = baseline.before()
            self.assertIsNotNone(marker["4fb2"], "module.o stamps the entry")
            self.assertEqual(baseline.rebuilt(marker, None), 0, "untouched entry")
            (entry / "module.o").write_bytes(b"new")
            os.utime(entry / "module.o", ns=(2_000_000_000, 2_000_000_000))
            self.assertEqual(baseline.rebuilt(marker, None), 1, "rewritten module.o")

    def test_extra_args_reach_the_candidate_only(self):
        # P1c 13: `--crux-arg -j --crux-arg 1` (D38's -j1 row) goes to the candidate's command.
        candidate = bench.Crux("crux", "missing-crux", None, ["-j", "1"])
        baseline = bench.Crux("crux-baseline", "missing-crux")
        candidate.opt = baseline.opt = "O0"
        candidate.project = baseline.project = Path("p")
        self.assertEqual(candidate.command()[-2:], ["-j", "1"])
        self.assertNotIn("-j", baseline.command())
        self.assertEqual(candidate.describe()["extra_args"], ["-j", "1"])
        self.assertNotIn("extra_args", baseline.describe())

    def test_debug_ab_levels_validated(self):
        # H1.4: --debug BASE,CANDIDATE needs two known levels.
        for bad in ("full", "none,verbose", "none,full,lines", ""):
            with self.subTest(bad=bad), self.assertRaises(SystemExit), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(["--crux", "x", "--work", tempfile.gettempdir(), "--debug", bad])
            self.assertIn("--debug needs BASE,CANDIDATE", err.getvalue())

    def test_crux_env_needs_name_and_value(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            bench.main(["--crux", "x", "--work", tempfile.gettempdir(), "--crux-env", "NOVALUE"])

    def test_vortex_test_flags_validated(self):
        # P2 a1: tests exist only in the vortex shape, and test-body times only a `crux test` run.
        cases = ((["--command", "test"], "--command test needs --shape vortex"),
                 (["--shape", "vortex", "--command", "test", "--crux-counters"],
                  "--crux-counters requires --command build"),
                 (["--shape", "vortex", "--scenarios", "test-body"], "test-body needs --command test"),
                 (["--scenarios", "test-body"], "test-body needs --command test"))
        for extra, message in cases:
            with self.subTest(extra=extra), self.assertRaises(SystemExit), \
                    mock.patch.object(bench, "find_clang", side_effect=AssertionError("tool setup started")), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(["--crux", "x", "--work", tempfile.gettempdir(), *extra])
            self.assertIn(message, err.getvalue())


class BenchFlagTests(unittest.TestCase):
    """T1 step 1 (D88, D95, D97): --opts-1m, ninja -j, Windows load seen from WSL."""

    def test_opts_for_1m_is_o0_only_by_default(self):
        args = types.SimpleNamespace(opts=["O0", "O2"], opts_1m=["O0"])
        self.assertEqual(bench.opts_for("1M", args), ["O0"])
        self.assertEqual(bench.opts_for("100k", args), ["O0", "O2"])
        self.assertEqual(bench.opts_for("10k", args), ["O0", "O2"])
        args.opts_1m = ["O0", "O2"]
        self.assertEqual(bench.opts_for("1M", args), ["O0", "O2"], "O2 at 1M only on request")

    def test_opts_1m_flag_defaults_to_o0_and_is_validated(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
            bench.main(["--crux", "x", "--work", tempfile.gettempdir(), "--opts-1m", "O3"])
        self.assertIn("unknown opt: O3", err.getvalue())

    def test_ninja_argv_carries_jobs(self):
        ninja = bench.Ninja("c", "clang", "ninja", "c11", None, None, jobs=6)
        self.assertEqual(ninja.command(), ["ninja", "-j", "6"])
        self.assertEqual(ninja.describe()["jobs"], 6)
        default = bench.Ninja("cpp", "clang++", "ninja", "c++20", None, None)
        self.assertEqual(default.command(), ["ninja", "-j", str(bench.process_cpus())])

    def test_process_cpus_falls_back_in_order(self):
        from unittest import mock
        with mock.patch.object(bench.os, "process_cpu_count", lambda: 7, create=True):
            self.assertEqual(bench.process_cpus(), 7)
        with mock.patch.object(bench.os, "process_cpu_count", None, create=True), \
                mock.patch.object(bench.os, "sched_getaffinity", lambda _pid: {0, 1, 2}, create=True):
            self.assertEqual(bench.process_cpus(), 3)
        with mock.patch.object(bench.os, "process_cpu_count", None, create=True), \
                mock.patch.object(bench.os, "sched_getaffinity", None, create=True), \
                mock.patch.object(bench.os, "cpu_count", lambda: 5):
            self.assertEqual(bench.process_cpus(), 5)
        self.assertGreaterEqual(bench.process_cpus(), 1)

    def test_jobs_flag_must_be_positive(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
            bench.main(["--crux", "x", "--work", tempfile.gettempdir(), "--jobs", "0"])
        self.assertIn("--jobs must be >= 1", err.getvalue())

    def stub_powershell(self, text):
        from unittest import mock
        return mock.patch.object(bench, "powershell", lambda _script: text)

    def test_windows_load_reads_cpu_and_build_tools(self):
        with self.stub_powershell("CPU 80\n10 1 explorer.exe\n11 10 cl.exe\n12 10 CL.EXE\n13 1 python.exe\n"):
            load = bench.windows_load()
        self.assertEqual(load, {"windows_cpu_percent": 80.0, "windows_busy_processes": {"cl": 2}})
        self.assertTrue(bench.contended({"busy_processes": {}, "cpu_percent": 1.0} | load, 25))

    def test_windows_ancestors_of_wsl_exe_are_not_contention(self):
        # ctest (HEAVY) -> pwsh -> python -> wsl.exe is the chain that started this run; cl.exe beside it and a
        # ctest of another tree still count (D137).
        table = ("CPU 3\n1 0 explorer.exe\n20 1 ctest.exe\n21 20 pwsh.exe\n22 21 python.exe\n23 22 wsl.exe\n"
                 "30 1 cl.exe\n31 1 ctest.exe\n")
        with self.stub_powershell(table):
            load = bench.windows_load()
        self.assertEqual(load["windows_busy_processes"], {"cl": 1, "ctest": 1})
        self.assertEqual(bench.busy_processes(bench.parse_process_table(table.split("\n", 1)[1]), [23]),
                         {"cl": 1, "ctest": 1})
        self.assertEqual(bench.busy_processes([(1, 0, "ctest"), (2, 1, "wsl.exe")], 2), {}, "a single pid still works")
        self.assertEqual(bench.busy_processes([(1, 0, "ctest")], None), {"ctest": 1})

    def test_windows_build_tool_alone_or_windows_cpu_alone_is_contended(self):
        mine = {"busy_processes": {}, "cpu_percent": 1.0}
        self.assertTrue(bench.contended(mine | {"windows_cpu_percent": 5.0, "windows_busy_processes": {"cl": 1}}, 25))
        self.assertTrue(bench.contended(mine | {"windows_cpu_percent": 80.0, "windows_busy_processes": {}}, 25))
        self.assertFalse(bench.contended(mine | {"windows_cpu_percent": 25.0, "windows_busy_processes": {}}, 25))
        self.assertFalse(bench.contended(mine | {"windows_cpu_percent": None, "windows_busy_processes": None}, 25))

    def test_unreadable_windows_load_is_none(self):
        for text in ("", "CPU \n", "CPU 12\n"):  # nothing / no cpu value / cpu but no process table
            with self.subTest(text=text), self.stub_powershell(text):
                load = bench.windows_load()
                self.assertEqual(set(load), {"windows_cpu_percent", "windows_busy_processes"})
                self.assertTrue(bench.windows_unreadable(load))

    @unittest.skipIf(os.name == "nt", "WSL / Linux branch of host_load")
    def test_host_load_adds_windows_fields_under_wsl_only(self):
        from unittest import mock
        quiet = [mock.patch.object(bench, "proc_stat_busy", lambda: 1.0),
                 mock.patch.object(bench, "process_table", lambda: [])]
        with contextlib.ExitStack() as stack:
            for patch in quiet:
                stack.enter_context(patch)
            stack.enter_context(mock.patch.object(bench, "is_wsl", lambda: True))
            stack.enter_context(self.stub_powershell("CPU 80\n11 1 cl.exe\n"))
            load = bench.host_load()
            self.assertEqual(load["windows_cpu_percent"], 80.0)
            self.assertEqual(load["windows_busy_processes"], {"cl": 1})
            self.assertEqual(load["busy_processes"], {}, "the Linux table stays separate")
            stack.enter_context(mock.patch.object(bench, "is_wsl", lambda: False))
            self.assertNotIn("windows_cpu_percent", bench.host_load())

    def gate_args(self, wait_idle, allow=False):
        return types.SimpleNamespace(wait_idle=wait_idle, quiet_cpu=25, max_wait=None, allow_no_windows_load=allow)

    BLIND = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": None, "windows_busy_processes": None}
    SEEN = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": 3.0, "windows_busy_processes": {}}

    def test_unreadable_windows_load_with_wait_idle_exits_2_at_preflight(self):
        from unittest import mock
        bench._warned_windows_load.clear()
        with mock.patch.object(bench, "is_wsl", lambda: True), \
                mock.patch.object(bench, "windows_load", lambda: {"windows_cpu_percent": None,
                                                                  "windows_busy_processes": None}):
            with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
                bench.preflight_windows_load(self.gate_args(25.0))
            self.assertEqual(caught.exception.code, 2)
            with contextlib.redirect_stdout(io.StringIO()):  # D95: --allow-no-windows-load overrides
                bench.preflight_windows_load(self.gate_args(25.0, allow=True))
                bench.preflight_windows_load(self.gate_args(None))  # no --wait-idle: warn later, no exit

    def test_preflight_is_a_noop_off_wsl(self):
        from unittest import mock
        with mock.patch.object(bench, "is_wsl", lambda: False), mock.patch.object(
                bench, "windows_load", lambda: self.fail("no probe off WSL")):
            self.assertIsNone(bench.preflight_windows_load(self.gate_args(25.0)))

    def test_gate_never_exits_when_windows_load_goes_unreadable_mid_run(self):
        """A readable preflight then an unreadable gate with --wait-idle: contended, not SystemExit."""
        from unittest import mock
        reads = iter([dict(self.SEEN)] + [dict(self.BLIND)] * 50)
        sleeps = []
        with mock.patch.object(bench, "host_load", lambda: next(reads)), \
                mock.patch.object(bench.time, "sleep", sleeps.append), contextlib.redirect_stdout(io.StringIO()) as out:
            first = bench.gate(self.gate_args(25.0))
            second = bench.gate(self.gate_args(25.0))
        self.assertFalse(first["contended"])
        self.assertTrue(second["contended"])
        self.assertTrue(second["windows_unreadable"])
        self.assertEqual(len(sleeps), bench.WINDOWS_LOAD_RETRIES, "re-read before giving up, no endless wait")
        self.assertIn("flagged contended", out.getvalue())

    def test_mid_run_hiccup_that_clears_on_reread_is_not_contended(self):
        from unittest import mock
        reads = iter([dict(self.BLIND), dict(self.SEEN)])
        with mock.patch.object(bench, "host_load", lambda: next(reads)), \
                mock.patch.object(bench.time, "sleep", lambda _s: None), contextlib.redirect_stdout(io.StringIO()):
            load = bench.gate(self.gate_args(25.0))
        self.assertFalse(load["contended"])
        self.assertNotIn("windows_unreadable", load)

    def test_unreadable_windows_load_with_allow_flag_is_recorded_null(self):
        from unittest import mock
        bench._warned_windows_load.clear()
        with mock.patch.object(bench, "host_load", lambda: dict(self.BLIND)), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            load = bench.gate(self.gate_args(25.0, allow=True))
        self.assertIsNone(load["windows_cpu_percent"])
        self.assertFalse(load["contended"])
        self.assertIn("windows load unreadable", out.getvalue())

    def test_unreadable_windows_load_without_wait_idle_is_recorded_null(self):
        from unittest import mock
        blind = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": None,
                 "windows_busy_processes": None}
        bench._warned_windows_load.clear()
        with mock.patch.object(bench, "host_load", lambda: dict(blind)), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            load = bench.gate(self.gate_args(None))
        self.assertIsNone(load["windows_cpu_percent"])
        self.assertIn("WARNING", out.getvalue())

    def test_readable_windows_load_never_exits(self):
        from unittest import mock
        seen = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": 3.0, "windows_busy_processes": {}}
        with mock.patch.object(bench, "host_load", lambda: dict(seen)):
            self.assertFalse(bench.gate(self.gate_args(25.0))["contended"])

    def test_non_wsl_load_has_no_windows_fields_to_require(self):
        from unittest import mock
        plain = {"busy_processes": {}, "cpu_percent": 1.0}
        with mock.patch.object(bench, "host_load", lambda: dict(plain)):
            self.assertFalse(bench.gate(self.gate_args(25.0))["contended"])


import bench_baselines as cache  # noqa: E402
from unittest import mock  # noqa: E402

HOST = {"os": "windows", "platform": "Win-11", "machine": "AMD64", "logical_cpus": 32, "cpu_model": "Fast CPU",
        "memory_bytes": 64, "python": "3", "wsl": False}


def cached_row(tool, scenario="cold", size="100k", opt="O0", median=100.0, cpu=50.0, **extra):
    return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": "ok", "samples_ms": [median],
            "median_ms": median, "cpu_median_ms": cpu, "contended": False, "load": [{"big": "x"}]} | extra


class CacheFixture(unittest.TestCase):
    """A temp repo root with one source result JSON + an index entry for it."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="bench-cache-")
        self.root = Path(self.temp.name)
        (self.root / "src").mkdir()
        rows = [cached_row("crux", scenario=s) for s in ("noop", "cold")] + [cached_row("crux", "cold", "10k", "O2")]
        rows += [cached_row(tool, s) for tool in ("c", "cpp") for s in ("noop", "cold")]
        self.source = {"host": HOST, "settings": {"seed": 1}, "generator": {"format_version": 2}, "results": rows,
                       "tools": {"crux": {"version": "crux 0.3.13-prototype"}, "c": {"version": "clang 23; ninja 1.12"},
                                 "cpp": {"version": "clang++ 23; ninja 1.12"}}}
        (self.root / "src" / "x.json").write_text(json.dumps(self.source))
        self.key = cache.run_key(HOST, 1, 2)
        self.index = {"schema": cache.INDEX_SCHEMA, "entries": [
            cache.entry_from_document(self.source, "src/x.json", "crux", "a" * 40, version="0.3.13"),
            cache.entry_from_document(self.source, "src/x.json", "c", "a" * 40),
            cache.entry_from_document(self.source, "src/x.json", "cpp", "a" * 40)]}
        self.needed = [("100k", "O0", "cold"), ("100k", "O0", "noop")]
        patcher = mock.patch.object(cache, "ROOT", self.root)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(self.temp.cleanup)
        cache._sources.clear()

    def resolve(self, key=None, needed=None, **what):
        return cache.resolve(self.index, "crux", key or self.key, needed or self.needed,
                             **(what or {"version": "0.3.13"}))


class ReferenceCacheTests(CacheFixture):
    """T1.3 (D92): a hit injects cached rows, any key mismatch is a miss that names the field."""

    def test_hit_gives_the_rows_with_provenance_and_no_load(self):
        found = self.resolve()
        self.assertTrue(found.hit, found.why)
        rows = cache.cached_rows(found, "crux-baseline", self.needed)
        self.assertEqual([(r["scenario"], r["tool"]) for r in rows], [("cold", "crux-baseline"), ("noop", "crux-baseline")])
        self.assertEqual(rows[0]["cached_from"], {"source": "src/x.json", "commit": "a" * 40,
                                                  "identity": "crux 0.3.13-prototype", "source_tool": "crux"})
        self.assertNotIn("load", rows[0], "the source run's load stays in the source JSON")
        self.assertEqual(found.identity, "crux 0.3.13-prototype")

    def test_every_key_field_mismatch_is_a_miss_naming_that_field(self):
        mutants = {"os": {"os": "linux"}, "seed": {"seed": 2}, "format_version": {"format_version": 3},
                   "measure_version": {"measure_version": cache.MEASURE_VERSION + 1}}
        for field, change in mutants.items():
            with self.subTest(field=field):
                found = self.resolve(key=self.key | change)
                self.assertFalse(found.hit)
                self.assertIn(field, found.fields)
                self.assertIn(field, found.why)
        for field in cache.HOST_FIELDS:
            with self.subTest(field=f"host.{field}"):
                found = self.resolve(key=self.key | {"host": self.key["host"] | {field: "other"}})
                self.assertFalse(found.hit)
                self.assertEqual(found.fields, [f"host.{field}"])
                self.assertIn(f"host.{field}", found.why)

    def test_unknown_version_or_identity_and_missing_rows_are_misses(self):
        found = self.resolve(version="9.9.9")
        self.assertFalse(found.hit)
        self.assertEqual(found.fields, ["version"])
        found = cache.resolve(self.index, "c", self.key, self.needed, identity="clang 24; ninja 1.12")
        self.assertEqual((found.hit, found.fields), (False, ["identity"]))
        found = self.resolve(needed=self.needed + [("1M", "O0", "cold")])
        self.assertFalse(found.hit)
        self.assertEqual(found.fields, ["rows"])
        self.assertIn("1M O0 cold", found.why)

    def test_twin_hit_by_toolchain_identity(self):
        found = cache.resolve(self.index, "c", self.key, [("100k", "O0", "cold")], identity="clang 23; ninja 1.12")
        self.assertTrue(found.hit, found.why)
        (row,) = cache.cached_rows(found, "c", [("100k", "O0", "cold")])
        self.assertEqual(row["tool"], "c")

    def test_a_hit_leaves_ab_untouched_and_fills_cached_ab(self):
        found = self.resolve()
        live = [cached_row("crux", "cold", median=50.0, cpu=20.0), cached_row("crux", "noop", median=10.0)]
        results = live + cache.cached_rows(found, "crux-baseline", self.needed)
        self.assertEqual(bench.pair_ratios(results, "crux", "crux-baseline"), [], "no sample pairs across runs")
        rows = cache.cached_ab(results)
        by = {r["scenario"]: r for r in rows}
        self.assertEqual((by["cold"]["a"], by["cold"]["b"], by["cold"]["ratio_median"]), ("crux", "crux-baseline", 0.5))
        self.assertEqual(by["cold"]["cpu_ratio_median"], 0.4)
        self.assertEqual((by["noop"]["a_median_ms"], by["noop"]["b_median_ms"]), (10.0, 100.0))
        self.assertEqual(by["cold"]["cached_from"]["commit"], "a" * 40)

    def test_cached_ab_needs_a_live_candidate_and_an_ok_reference(self):
        found = self.resolve()
        ref = cache.cached_rows(found, "crux-baseline", self.needed)
        self.assertEqual(cache.cached_ab(ref), [], "no live candidate row")
        both_cached = cache.cached_rows(found, "crux", self.needed) + ref
        self.assertEqual(cache.cached_ab(both_cached), [], "a cached candidate is not a comparison")
        failed = [cached_row("crux", status="failed")]
        self.assertEqual(cache.cached_ab(failed + ref), [])

    def plan_args(self, **kw):
        args = types.SimpleNamespace(baseline_cache=self.root / "index.json", baseline_version="0.3.13",
                                     baseline_crux=None, seed=1, sizes=["100k"], opts=["O0"], opts_1m=["O0"],
                                     scenarios=["cold", "noop"])
        vars(args).update(kw)
        (self.root / "index.json").write_text(json.dumps(self.index))
        return args

    @staticmethod
    def tool(name, version="x", status="ok"):
        return types.SimpleNamespace(name=name, version=version, status=status)

    def test_plan_cache_hit_drops_the_cached_tools_from_the_live_run(self):
        args = self.plan_args()
        tools = [self.tool("crux"), self.tool("c", "clang 23; ninja 1.12"), self.tool("cpp", "other; ninja 1.12")]
        notes = []
        with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
            live, cached = bench.plan_cache(args, tools, HOST, log=notes.append)
        self.assertEqual(sorted(cached), ["c", "crux-baseline"])
        self.assertEqual([t.name for t in live], ["crux", "cpp"], "cpp: identity mismatch -> measured")
        self.assertTrue(any("cache miss cpp (identity)" in n for n in notes), notes)

    def test_plan_cache_baseline_miss_needs_baseline_crux_and_names_the_field(self):
        wrong_host = HOST | {"cpu_model": "Slow CPU"}
        with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
            with self.assertRaises(bench.CacheMiss) as raised:
                bench.plan_cache(self.plan_args(), [self.tool("crux")], wrong_host)
            self.assertIn("host.cpu_model", str(raised.exception))
            self.assertIn("--baseline-crux", str(raised.exception))
            notes = []
            tools = [self.tool("crux"), self.tool("crux-baseline", "crux 0.3.12")]
            live, cached = bench.plan_cache(self.plan_args(baseline_crux=Path("b")), tools, wrong_host, notes.append)
            self.assertEqual((cached, [t.name for t in live]), ({}, ["crux", "crux-baseline"]), "paired as before")
            self.assertTrue(any("host.cpu_model" in n for n in notes))

    def test_plan_cache_explicit_baseline_binary_must_be_the_cached_release(self):
        tools = [self.tool("crux"), self.tool("crux-baseline", "crux 0.3.12-prototype")]
        with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
            with self.assertRaises(bench.CacheMiss) as raised:
                bench.plan_cache(self.plan_args(baseline_crux=Path("b")), tools, HOST)
        self.assertIn("identity", str(raised.exception))

    def test_plan_cache_off_without_the_flag(self):
        tools = [self.tool("crux")]
        self.assertEqual(bench.plan_cache(self.plan_args(baseline_cache=None), tools, HOST), (tools, {}))

    def test_main_exits_2_on_a_baseline_miss_without_baseline_crux(self):
        self.index["entries"][0]["host"]["cpu_model"] = "Some Other CPU"
        index = self.root / "index.json"
        index.write_text(json.dumps(self.index))
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = bench.main(["--crux", str(self.root / "no-crux"), "--work", str(self.root / "w"), "--sizes", "10k",
                               "--tools", "crux", "--baseline-cache", str(index), "--baseline-version", "0.3.13"])
        self.assertEqual(code, 2)
        self.assertIn("host.cpu_model", err.getvalue())

    def test_budgets_flag_needs_a_baseline(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
            bench.main(["--crux", "x", "--work", str(self.root / "w"), "--budgets"])
        self.assertIn("--budgets needs --baseline-version or --baseline-crux", err.getvalue())

    def test_add_entry_from_a_result_json_and_replace(self):
        entry = cache.entry_from_document(self.source, "src/x.json", "crux", "b" * 40)
        self.assertEqual((entry["version"], entry["identity"], entry["os"], entry["seed"], entry["measure_version"]),
                         ("0.3.13", "crux 0.3.13-prototype", "windows", 1, cache.MEASURE_VERSION))
        self.assertEqual(entry["host"], {f: HOST[f] for f in cache.HOST_FIELDS})
        index = cache.add_entry(self.index, entry)
        self.assertEqual(len([e for e in index["entries"] if e["tool"] == "crux"]), 1, "same source: replaced")
        self.assertEqual([e["commit"] for e in index["entries"] if e["tool"] == "crux"], ["b" * 40])
        with self.assertRaises(cache.BaselineError):
            cache.entry_from_document(self.source, "src/x.json", "crux", "b" * 40, source_tool="rust")

    def test_baseline_binary_is_reused_and_a_different_commit_refused(self):
        entry = self.index["entries"][0] | {"commit": "c" * 40}
        dest = self.root / "bins" / "0.3.13"
        exe = ".exe" if os.name == "nt" else ""
        crux = cache.baseline_crux(dest)
        crux.parent.mkdir(parents=True)
        crux.write_text("x")
        crux.with_name("cruxc" + exe).write_text("x")
        (dest / "baseline.json").write_text(json.dumps({"version": "0.3.13", "commit": "c" * 40}))
        self.assertEqual(cache.ensure_baseline_binary(entry, self.root / "bins", log=lambda _m: None), crux)
        with self.assertRaises(cache.BaselineError) as raised:
            cache.ensure_baseline_binary(entry | {"commit": "d" * 40}, self.root / "bins", log=lambda _m: None)
        self.assertIn("move it aside", str(raised.exception))
        with self.assertRaises(cache.BaselineError):
            cache.ensure_baseline_binary(entry | {"version": "../escape"}, self.root / "bins")

    def test_baseline_git_dir_override_for_a_tree_without_git(self):
        """The WSL mirror has no .git: phase_end.ps1 points `git archive` at the main repo's git dir (D139)."""
        with mock.patch.dict(os.environ):
            os.environ.pop(cache.GITDIR_ENV, None)
            self.assertEqual(cache.git_command(), ["git", "-C", str(cache.ROOT)])
            os.environ[cache.GITDIR_ENV] = "/mnt/c/repos/cairn/.git"
            self.assertEqual(cache.git_command(), ["git", "--git-dir", "/mnt/c/repos/cairn/.git"])
        seen = []

        def fake_popen(argv, **_kwargs):
            seen.append(argv)
            raise OSError("stop")
        entry = self.index["entries"][0] | {"commit": "e" * 40}
        with mock.patch.dict(os.environ, {cache.GITDIR_ENV: "/g/.git"}), \
                mock.patch.object(cache.subprocess, "Popen", fake_popen), self.assertRaises(OSError):
            cache.ensure_baseline_binary(entry, self.root / "bins2", log=lambda _m: None)
        self.assertEqual(seen[0][:3], ["git", "--git-dir", "/g/.git"])
        self.assertEqual(seen[0][3:], ["archive", "--format=tar", "e" * 40])

    def test_baseline_built_end_to_end_from_the_git_dir_override(self):
        """The live path of the WSL mirror (T1.5 carry): a real `git archive` of a commit that exists ONLY in the
        override git dir (never in this tree), extracted to <root>/<version>/src, then that commit's build script
        runs and ensure_baseline_binary returns the binary it produced. Without the override the commit is unknown
        to this tree's git and the archive fails."""
        git = cache.shutil.which("git")
        if not git:
            self.skipTest("git not found")
        repo = self.root / "mirror-source"
        scripts = repo / "scripts"
        scripts.mkdir(parents=True)
        if os.name == "nt":
            (scripts / "build.ps1").write_text(
                "param([string]$Configuration, [switch]$SkipTests, [string]$BuildDirectory)\n"
                "New-Item -ItemType Directory -Force -Path $BuildDirectory | Out-Null\n"
                "Set-Content -LiteralPath (Join-Path $BuildDirectory 'crux.exe') -Value x\n"
                "Set-Content -LiteralPath (Join-Path $BuildDirectory 'cruxc.exe') -Value x\n", encoding="utf-8")
        else:
            (scripts / "build-linux.sh").write_text(
                '#!/usr/bin/env bash\nset -e\nroot="$(cd "$(dirname "$0")/.." && pwd)"\n'
                'mkdir -p "$root/build-linux-release"\n: > "$root/build-linux-release/crux"\n'
                ': > "$root/build-linux-release/cruxc"\n', encoding="utf-8", newline="\n")
        identity = ["-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false"]
        cache.subprocess.run([git, "-C", str(repo), "init", "-q"], check=True)
        cache.subprocess.run([git, "-C", str(repo), "add", "-A"], check=True)
        cache.subprocess.run([git, "-C", str(repo)] + identity + ["commit", "-q", "-m", "stub"], check=True)
        commit = cache.subprocess.run([git, "-C", str(repo), "rev-parse", "HEAD"], check=True,
                                      capture_output=True, text=True).stdout.strip()
        entry = self.index["entries"][0] | {"version": "0.3.99", "commit": commit}
        with mock.patch.dict(os.environ, {cache.GITDIR_ENV: str(repo / ".git")}):
            crux = cache.ensure_baseline_binary(entry, self.root / "bins3", log=lambda _m: None)
        self.assertTrue(crux.is_file())
        self.assertTrue(crux.with_name("cruxc" + crux.suffix).is_file())
        self.assertEqual(crux, cache.baseline_crux(self.root / "bins3" / "0.3.99"))
        marker = json.loads((self.root / "bins3" / "0.3.99" / "baseline.json").read_text(encoding="utf-8"))
        self.assertEqual(marker["commit"], commit)
        with mock.patch.dict(os.environ):   # no override: this tree does not know the commit
            os.environ.pop(cache.GITDIR_ENV, None)
            with self.assertRaises(cache.BaselineError) as raised:
                cache.ensure_baseline_binary(entry | {"version": "0.3.98"}, self.root / "bins4", log=lambda _m: None)
            self.assertIn("git archive", str(raised.exception))

    def test_committed_index_entries_match_their_sources(self):
        """The seeded index (0.3.13 = the four P1c JSONs): sources exist, rows ok, each entry hits its own host."""
        with mock.patch.object(cache, "ROOT", ROOT):
            cache._sources.clear()
            index = cache.load_index(cache.DEFAULT_INDEX)
            self.assertGreaterEqual(len(index["entries"]), 4)
            for entry in index["entries"]:
                doc = json.loads((ROOT / entry["source"]).read_text())
                key = cache.run_key(doc["host"], entry["seed"], entry["format_version"], entry["measure_version"])
                needed = sorted({(r["size"], r["opt"], r["scenario"]) for r in doc["results"]
                                 if r["tool"] == entry.get("source_tool", entry["tool"]) and r["status"] == "ok"})
                found = cache.resolve(index, entry["tool"], key, needed, version=entry.get("version"),
                                      identity=None if entry.get("version") else entry["identity"])
                self.assertTrue(found.hit, f"{entry['source']}: {found.why}")
                self.assertTrue(needed, entry["source"])
                self.assertRegex(entry["commit"], r"^[0-9a-f]{40}$")
            cache._sources.clear()


class NearBudgetTests(unittest.TestCase):
    """T1.3 (D93): rows at >= 95% of budget are re-run paired."""

    def test_threshold_at_0_949_0_95_and_1_2_times_budget(self):
        for budget in (20, 1000, 40000):
            with self.subTest(budget=budget):
                self.assertFalse(cache.near_budget(0.949 * budget, budget, 0.05))
                self.assertTrue(cache.near_budget(0.95 * budget, budget, 0.05))
                self.assertTrue(cache.near_budget(1.2 * budget, budget, 0.05), "over budget is near")
        self.assertTrue(cache.near_budget(900, 1000, 0.10))
        self.assertFalse(cache.near_budget(899, 1000, 0.10))

    def test_near_rows_pick_the_candidate_rows_without_a_live_pair(self):
        budgets = {("100k", "O0", "cold"): 1000, ("100k", "O0", "noop"): 40, ("100k", "O0", "public"): 400}
        results = [cached_row("crux", "cold", median=976.0),                 # 0.976: near
                   cached_row("crux", "noop", median=30.0),                  # 0.75: fine
                   cached_row("crux", "public", median=500.0),               # over, but paired live below
                   cached_row("crux-baseline", "public", median=900.0),
                   cached_row("crux", "one-body", median=9e9),               # no budget row
                   cached_row("c", "cold", median=9e9)]                      # not the candidate
        rows = cache.near_rows(results, budgets, 0.05)
        self.assertEqual([(r["scenario"], r["median_ms"], r["budget_ms"]) for r in rows], [("cold", 976.0, 1000)])
        cached_baseline = cached_row("crux-baseline", "public", median=900.0, cached_from={"source": "s"})
        results[3] = cached_baseline
        rows = cache.near_rows(results, budgets, 0.05)
        self.assertEqual([r["scenario"] for r in rows], ["cold", "public"], "a cached baseline row is no live pair")
        self.assertEqual(cache.near_rows([cached_row("crux", "cold", median=2000.0, status="failed")], budgets), [])

    def test_budgets_json_holds_the_fast_builds_table(self):
        # docs/architecture/fast-builds.md (the table's old twin) went in 76cfb9886: the JSON is
        # the only copy now, so its shape and the values the doc used to pin are checked here.
        table = cache.load_budgets(cache.DEFAULT_BUDGETS)
        self.assertEqual(len(table), 35, "3 sizes x O0 / O2 + 100k O1 (P2 a6), 5 scenarios each")
        self.assertEqual(table[("100k", "O1", "one-body")], table[("100k", "O2", "one-body")])
        self.assertEqual(table[("100k", "O0", "cold")], 1000)
        self.assertEqual(table[("100k", "O2", "one-body")], 400, "leading integer: `400 (was 600)`")
        self.assertEqual(table[("1M", "O2", "cold")], 40000, "leading integer: `40000 (was 60000) p`")

    def test_rerun_argv_is_a_paired_update_run_without_cache_or_budgets(self):
        args = types.SimpleNamespace(
            crux=Path("c.exe"), work=Path("w"), label="L", seed=1, order_seed=7, quiet_cpu=25.0, lease_minutes=60.0,
            lease_margin=10.0, lease_poll=60.0, timeout=None, wait_idle=25.0, max_wait=600.0, lease=Path("lease.json"),
            lease_owner="me", allow_no_windows_load=False, keep_work=False, crux_env=["A=1"], crux_arg=["-j", "1"],
            baseline_crux_arg=[], jobs=4, shape="vortex", command="test", crux_counters=True)
        argv = bench.rerun_argv(args, "1M", "O0", ["cold", "public"], Path("out.json"), Path("b.exe"))
        self.assertEqual(argv[argv.index("--baseline-crux") + 1], "b.exe")
        self.assertEqual((argv[argv.index("--sizes") + 1], argv[argv.index("--opts") + 1],
                          argv[argv.index("--opts-1m") + 1], argv[argv.index("--scenarios") + 1]),
                         ("1M", "O0", "O0", "cold,public"))
        self.assertEqual((argv[argv.index("--samples") + 1], argv[argv.index("--samples-1m") + 1]), ("7", "7"))
        self.assertEqual((argv[argv.index("--shape") + 1], argv[argv.index("--command") + 1]), ("vortex", "test"))
        for flag in ("--update", "--crux-env=A=1", "--crux-arg=-j", "--crux-arg=1", "--crux-counters"):
            self.assertIn(flag, argv)
        self.assertEqual(argv[argv.index("--lease-owner") + 1], "me")
        for flag in ("--baseline-cache", "--baseline-version", "--budgets", "--check"):
            self.assertNotIn(flag, argv)

    def test_reruns_go_one_block_at_a_time_and_stop_on_failure(self):
        args = types.SimpleNamespace(
            crux=Path("c"), work=Path("w"), label="L", seed=1, order_seed=7, quiet_cpu=25.0, lease_minutes=60.0,
            lease_margin=10.0, lease_poll=60.0, timeout=None, wait_idle=None, max_wait=None, lease=None,
            lease_owner="me", allow_no_windows_load=False, keep_work=False, crux_env=[], crux_arg=[],
            baseline_crux_arg=[], jobs=4, shape="classic", command="build", crux_counters=False)
        near = [{"size": "100k", "opt": "O0", "scenario": "cold"}, {"size": "100k", "opt": "O2", "scenario": "cold"},
                {"size": "100k", "opt": "O0", "scenario": "public"}]
        calls = []
        with mock.patch.object(bench, "main", lambda argv: calls.append(argv) or 0):
            self.assertEqual(bench.near_budget_reruns(args, near, Path("o.json"), Path("b"), log=lambda _m: None), 0)
        self.assertEqual([(a[a.index("--opts") + 1], a[a.index("--scenarios") + 1]) for a in calls],
                         [("O0", "cold,public"), ("O2", "cold")])
        with mock.patch.object(bench, "main", lambda argv: 2):
            self.assertEqual(bench.near_budget_reruns(args, near, Path("o.json"), Path("b"), log=lambda _m: None), 2)


class CachedMergeTests(unittest.TestCase):
    """T1.3: `merge` carries `cached_ab`, and a cached row never overwrites a measured one."""

    @staticmethod
    def cab(scenario="cold", ratio=0.5, **extra):
        return {"size": "10k", "opt": "O0", "scenario": scenario, "a": "crux", "b": "crux-baseline",
                "ratio_median": ratio, "cached_from": {"source": "s"}} | extra

    def doc(self, results, cab=(), ab=()):
        return document(results, ab=ab) | {"cached_ab": list(cab)}

    def test_merge_keeps_old_cached_ab_and_replaces_the_same_comparison(self):
        old = self.doc([row("crux"), row("crux-baseline", cached_from={"source": "s"})], cab=[self.cab(ratio=0.5)])
        new = document([row("rust", samples=(1.0, 2.0, 3.0))])
        self.assertEqual(merged(old, new)["cached_ab"], [self.cab(ratio=0.5)], "a rust-only run keeps it")
        new = self.doc([row("crux", samples=(9.0, 9.0, 9.0)), row("crux-baseline", cached_from={"source": "s"})],
                       cab=[self.cab(ratio=0.9)])
        self.assertEqual(merged(old, new)["cached_ab"], [self.cab(ratio=0.9)])

    def test_run_without_a_cache_marks_old_cached_ab_stale(self):
        old = self.doc([row("crux"), row("crux-baseline", cached_from={"source": "s"})], cab=[self.cab()])
        out = merged(old, document([row("crux", samples=(9.0, 9.0, 9.0))]))
        self.assertIn("stale", out["cached_ab"][0])

    def test_live_pair_supersedes_the_cached_comparison(self):
        old = self.doc([row("crux"), row("crux-baseline", cached_from={"source": "s"})], cab=[self.cab()])
        new = document([row("crux"), row("crux-baseline")], ab=[ab_row()])
        out = merged(old, new)
        self.assertEqual(out["cached_ab"], [])
        self.assertEqual(out["ab"], [ab_row()])
        self.assertNotIn("cached_from", [r for r in out["results"] if r["tool"] == "crux-baseline"][0])

    def test_cached_row_never_replaces_a_measured_row_and_never_counts_as_contended(self):
        old = document([row("crux"), row("crux-baseline", samples=(7.0, 8.0, 9.0))])
        new = document([row("crux-baseline", contended=True, cached_from={"source": "s"})])
        out = merged(old, new)
        (base,) = [r for r in out["results"] if r["tool"] == "crux-baseline"]
        self.assertEqual(base["samples_ms"], [7.0, 8.0, 9.0])
        self.assertEqual(out["reruns"][-1]["kept_old"], [["10k", "O0", "cold", "crux-baseline"]])
        only_cached = merged(document([row("crux")]), new)
        self.assertEqual(only_cached["contended"], [], "a cached reference's flag describes another run")


class MergeProvenanceTests(unittest.TestCase):
    """T1.4 carry (T1.3 review): per-row tool provenance, and no cached comparison over a refused cached row."""

    CACHED_TOOL = {"status": "cached", "version": "0.3.13", "cached_from": ["s.json"]}
    LIVE_TOOL = {"status": "ok", "version": "0.3.13", "path": "C:/baselines/0.3.13/crux.exe"}

    def test_live_rerun_keeps_provenance_of_the_cached_rows_that_stay(self):
        cached = {"source": "s.json", "commit": "a" * 40}
        old = document([row("crux", scenario="public"), row("crux-baseline", scenario="public", cached_from=cached),
                        row("crux", scenario="cold"), row("crux-baseline", scenario="cold", cached_from=cached)],
                       tools={"crux": {"version": "1"}, "crux-baseline": self.CACHED_TOOL})
        new = document([row("crux", scenario="cold"), row("crux-baseline", scenario="cold")],
                       tools={"crux": {"version": "1"}, "crux-baseline": self.LIVE_TOOL}, ab=[ab_row("cold")])
        out = merged(old, new)
        by = {(r["tool"], r["scenario"]): r for r in out["results"]}
        self.assertEqual(by[("crux-baseline", "public")]["cached_from"], cached, "the cached row still says where from")
        self.assertNotIn("tool_info", by[("crux-baseline", "public")])
        self.assertNotIn("cached_from", by[("crux-baseline", "cold")], "the live row replaced the cached one")
        self.assertEqual(out["tools"]["crux-baseline"], self.LIVE_TOOL)

    def test_changed_tool_record_is_stamped_on_the_live_rows_that_stay(self):
        old_tool = {"status": "ok", "version": "0.3.12"}
        old = document([row("crux-baseline", scenario="public"), row("crux-baseline", scenario="cold")],
                       tools={"crux-baseline": old_tool})
        new = document([row("crux-baseline", scenario="cold")], tools={"crux-baseline": self.LIVE_TOOL})
        out = merged(old, new)
        by = {r["scenario"]: r for r in out["results"]}
        self.assertEqual(by["public"]["tool_info"], old_tool, "kept row keeps the record it was measured with")
        self.assertNotIn("tool_info", by["cold"], "the new row is the file's tool record")
        self.assertEqual(out["tools"]["crux-baseline"], self.LIVE_TOOL)
        same = merged(old, document([row("crux-baseline", scenario="cold")], tools={"crux-baseline": old_tool}))
        self.assertTrue(all("tool_info" not in r for r in same["results"]), "equal records need no stamp")

    def test_cached_comparison_is_dropped_when_its_cached_row_was_not_kept(self):
        cab = {"size": "10k", "opt": "O0", "scenario": "cold", "a": "crux", "b": "crux-baseline",
               "ratio_median": 0.5, "cached_from": {"source": "s"}}
        old = document([row("crux"), row("crux-baseline", samples=(7.0, 8.0, 9.0))]) | {"cached_ab": []}
        new = document([row("crux"), row("crux-baseline", cached_from={"source": "s"})]) | {"cached_ab": [cab]}
        out = merged(old, new)
        (base,) = [r for r in out["results"] if r["tool"] == "crux-baseline"]
        self.assertEqual(base["samples_ms"], [7.0, 8.0, 9.0], "the measured row stays")
        self.assertEqual(out["cached_ab"], [], "no comparison against a cached row that is not in the file")
        kept = merged(document([row("crux")]) | {"cached_ab": []}, new)
        self.assertEqual(kept["cached_ab"], [cab], "a kept cached row keeps its comparison")


class OwnerTests(unittest.TestCase):
    def test_default_owner_is_unique_and_crux_side(self):
        owner = bench.default_owner()
        self.assertRegex(owner, r"^crux-[A-Za-z0-9_.]+-[A-Za-z0-9_.]+-\d+$")
        self.assertEqual(host_lease.side(owner), "crux")
        self.assertTrue(owner.endswith(f"-{os.getpid()}"))
        self.assertIn(f"-{sys.platform}-", owner, "a Windows run and a WSL run differ")


class DebugFlagTests(unittest.TestCase):
    """`--debug BASE,CANDIDATE` against a baseline that predates --debug (H1.3a): `none` is its
    default build and is dropped; another level makes the baseline unavailable, never a bad flag."""

    def crux(self, help_text, args):
        with tempfile.TemporaryDirectory() as tmp:
            for name in ("crux", "cruxc"):
                (Path(tmp) / (name + bench.EXE)).write_bytes(b"")
            old_help, old_first = bench.tool_help, bench.first_line
            bench.tool_help, bench.first_line = (lambda crux: help_text), (lambda command: "crux 0.3.12")
            try:
                return bench.Crux("crux-baseline", Path(tmp) / ("crux" + bench.EXE), extra_args=args)
            finally:
                bench.tool_help, bench.first_line = old_help, old_first

    def test_old_baseline_drops_none(self):
        tool = self.crux("usage: crux build", ["-j", "1", "--debug=none"])
        self.assertEqual(tool.extra_args, ["-j", "1"])
        self.assertNotEqual(tool.status, "unavailable")
        tool.project, tool.opt = Path("p"), "O0"
        self.assertNotIn("--debug=none", tool.command())

    def test_old_baseline_other_level_unavailable(self):
        tool = self.crux("usage: crux build", ["--debug=full"])
        self.assertEqual(tool.status, "unavailable")
        self.assertIn("predates --debug", tool.reason)

    def test_new_baseline_keeps_level(self):
        tool = self.crux("usage: crux build [--debug[=LEVEL]]", ["--debug=none"])
        self.assertEqual(tool.extra_args, ["--debug=none"])


if __name__ == "__main__":
    unittest.main()
