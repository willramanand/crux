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

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as bench  # noqa: E402
import host_lease  # noqa: E402


def row(tool, scenario="cold", status="ok", samples=(100.0, 110.0, 120.0), cpu=None, contended=False, size="10k",
        opt="O0"):
    return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": status,
            "samples_ms": list(samples), "cpu_ms": list(cpu) if cpu else [None] * len(samples),
            "median_ms": sorted(samples)[len(samples) // 2] if samples else None, "contended": contended}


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
                                         wait_idle=None, quiet_cpu=25, max_wait=None)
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
    def test_extra_env_reaches_the_candidate_only(self):
        candidate = bench.Crux("crux", "missing-crux", {"CRUX_INTERNAL_SLOW_LLVM_IR_MS": "5"})
        baseline = bench.Crux("crux-baseline", "missing-crux")
        env = candidate.env()
        self.assertEqual(env["CRUX_INTERNAL_SLOW_LLVM_IR_MS"], "5")
        self.assertEqual(env.get("PATH"), os.environ.get("PATH"), "the rest of the environment is inherited")
        self.assertIsNone(baseline.env(), "the baseline inherits the plain environment")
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

    def test_crux_env_needs_name_and_value(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            bench.main(["--crux", "x", "--work", tempfile.gettempdir(), "--crux-env", "NOVALUE"])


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


class OwnerTests(unittest.TestCase):
    def test_default_owner_is_unique_and_crux_side(self):
        owner = bench.default_owner()
        self.assertRegex(owner, r"^crux-[A-Za-z0-9_.]+-[A-Za-z0-9_.]+-\d+$")
        self.assertEqual(host_lease.side(owner), "crux")
        self.assertTrue(owner.endswith(f"-{os.getpid()}"))
        self.assertIn(f"-{sys.platform}-", owner, "a Windows run and a WSL run differ")


if __name__ == "__main__":
    unittest.main()
