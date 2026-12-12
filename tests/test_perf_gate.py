"""scripts/perf_gate.py (fast-builds P1 step 3): verdict units, then end to end on the 10k project:
counter gate passes clean and fails on a counter-drift fixture; timed gate fails on a deliberately
slowed candidate (CRUX_INTERNAL_SLOW_LLVM_IR_MS busy-wait in llvm_ir) and passes on equal binaries
while a seeded 10% slowdown fails (opt-in: CRUX_TIMED_TESTS=1, ~5 min, no host lease since D194 unless
CRUX_HOST_LEASE names one, as the phase-end Linux part does (D198); ctest -L perf-timed).
Usage: test_perf_gate.py CRUX WORK [unittest args]"""
import copy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
if "CLYNX_STD_CACHE" not in os.environ and "CRUX_STD_CACHE" not in os.environ:
    os.environ["CLYNX_STD_CACHE"] = "off"
if "CLYNX_DAEMON" not in os.environ and "CRUX_DAEMON" not in os.environ:
    os.environ["CLYNX_DAEMON"] = "off"
sys.path.insert(0, str(ROOT / "scripts"))
import perf_gate  # noqa: E402

CRUX = WORK = None
COUNTERS = {"functions_lowered": 10, "ir_instructions": 100, "cgus_built": 1, "cgus_reused": 0,
            "processes_spawned": 3, "bytes_hashed": 1000, "borrow_work": 500, "instances": 0,
            "modules_checked": 2, "object_bytes_reused": 0, "object_digest_hits": 0,
            "object_bytes_streamed": 0, "link_input_bytes": 4000,
            "units_summarized": 0, "units_tainted": 0, "fns_tainted": 0, "bodies_unparsed": 0,
            "instances_placed": 0,
            "fast_cgus": 1, "llvm_cgus": 0, "std_snapshot_hit": 0}
# Absolute time bounds scale with a sanitizer build's CPU factor (D152 env var, D197); the ratio verdicts do not.
FACTOR = perf_gate.benchmark_builds.sanitizer_cpu_factor()


def gate(*args):
    run = subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "perf_gate.py"), *map(str, args)],
                         capture_output=True, text=True, timeout=1800 * FACTOR)
    return run.returncode, run.stdout + run.stderr


def ab_document(ratio=1.0, status="ok", contended=False, cpu=True, base_cpu=100.0, cpu_pairs=15):
    results = [{"tool": t, "scenario": "one-body", "status": status, "contended": contended, "errors": []}
               for t in ("crux", "crux-baseline")]
    ab = [{"scenario": "one-body", "pairs": 15, "cpu_pairs": cpu_pairs,
           "cpu_ratio_median": ratio if cpu else None, "ratio_median": ratio,
           "a_median_ms": 100, "b_median_ms": 100, "a_cpu_median_ms": round(ratio * base_cpu, 3),
           "b_cpu_median_ms": base_cpu}] if status == "ok" else []
    return {"results": results, "ab": ab}


class Verdict(unittest.TestCase):
    def test_compare_exact(self):
        expected = {"cold": dict(COUNTERS)}
        self.assertEqual(perf_gate.compare(expected, copy.deepcopy(expected)), [])
        drift = copy.deepcopy(expected)
        drift["cold"]["ir_instructions"] += 1
        self.assertEqual(perf_gate.compare(expected, drift), ["cold.ir_instructions: expected 100, got 101 (+1)"])
        drift["cold"]["ir_instructions"] -= 2  # a drop is drift too: the gate is exact, not a ceiling
        self.assertEqual(perf_gate.compare(expected, drift), ["cold.ir_instructions: expected 100, got 99 (-1)"])
        extra = copy.deepcopy(expected)
        extra["cold"]["new_counter"] = 5
        self.assertEqual(len(perf_gate.compare(expected, extra)), 1)
        self.assertEqual(len(perf_gate.compare(expected, expected | {"noop": dict(COUNTERS)})), 1)

    def test_timed_verdict(self):
        scenarios = ["one-body"]
        self.assertEqual(perf_gate.timed_verdict(ab_document(1.10), 1.10, scenarios)[0], [])
        problems, _ = perf_gate.timed_verdict(ab_document(1.11), 1.10, scenarios)
        self.assertEqual(len(problems), 1)
        self.assertIn("CPU-time ratio 1.11 > 1.1", problems[0])
        # Fails closed: no CPU ratio, a failed build or a missing scenario never passes.
        self.assertTrue(perf_gate.timed_verdict(ab_document(cpu=False), 1.10, scenarios)[0])
        # One lost CPU sample (14 of 15 pairs) fails even with a clean surviving ratio.
        problems, _ = perf_gate.timed_verdict(ab_document(1.0, cpu_pairs=14), 1.10, scenarios)
        self.assertEqual(len(problems), 1)
        self.assertIn("only 14 of 15 pairs have CPU samples", problems[0])
        self.assertTrue(perf_gate.timed_verdict(ab_document(status="failed"), 1.10, scenarios)[0])
        self.assertTrue(perf_gate.timed_verdict(ab_document(), 1.10, ["cold"])[0])
        # Contention is reported; the CPU-time ratio still decides.
        problems, notes = perf_gate.timed_verdict(ab_document(1.0, contended=True), 1.10, scenarios)
        self.assertEqual(problems, [])
        self.assertTrue(any("contended" in n for n in notes))

    def test_timed_verdict_floor_and_defaults(self):
        # D194: a ratio over the limit fails only when the CPU medians differ by >= the floor (5 ms): a 10k
        # noop is ~15 ms of process start, where 1 ms is 7%.
        scenarios = ["one-body"]
        problems, notes = perf_gate.timed_verdict(ab_document(1.3, base_cpu=15.0), 1.05, scenarios)  # +4.5 ms
        self.assertEqual(problems, [])
        self.assertTrue(any("under the 5 ms floor" in n for n in notes), notes)
        self.assertTrue(perf_gate.timed_verdict(ab_document(1.34, base_cpu=15.0), 1.05, scenarios)[0])  # +5.1 ms
        self.assertTrue(perf_gate.timed_verdict(ab_document(1.06), 1.05, scenarios)[0])
        # Defaults: limit 1 + documented noise, 15 samples, 5 ms floor.
        self.assertEqual((perf_gate.MAX_RATIO, perf_gate.SAMPLES), (1.05, 15))
        self.assertEqual(perf_gate.benchmark_builds.CPU_FLOOR_MS, 5.0)

    def test_record_needs_reason(self):
        for extra in ([], ["--reason", "  "], ["--reason", "x", "--timed"]):
            code, output = gate("--crux", "missing", "--record", *extra)
            self.assertEqual(code, 2, output)
            self.assertIn("--record needs a non-empty --reason", output)

    def test_build_never_reads_a_stale_report(self):
        # A build that exits 0 without writing --timings must not pick up the previous state's file.
        work = Path(WORK).resolve() / "stale"
        work.mkdir(parents=True, exist_ok=True)
        timings = work / "timings.json"
        timings.write_text(json.dumps({"schema_version": perf_gate.TIMINGS_SCHEMA, "counters": dict(COUNTERS)}))
        silent = lambda *a, **k: subprocess.CompletedProcess(a, 0, "", "")  # noqa: E731
        original, perf_gate.subprocess.run = perf_gate.subprocess.run, silent
        try:
            with self.assertRaises(OSError):
                perf_gate.build("crux", work, timings)
        finally:
            perf_gate.subprocess.run = original

    def test_timed_needs_baseline_not_lease(self):
        code, output = gate("--crux", "missing", "--timed", "--lease", "lease.json")
        self.assertEqual(code, 2, output)
        self.assertIn("--timed needs --baseline-crux", output)
        # D194: no lease needed; the run gets past the argument checks to probing the (missing) binaries.
        missing = Path(WORK).resolve() / "no-such-dir"
        code, output = gate("--crux", missing / "crux", "--timed", "--baseline-crux", missing / "base",
                            "--work", Path(WORK) / "nolease")
        self.assertEqual(code, 2, output)
        self.assertIn("capabilities", output)
        self.assertNotIn("--lease", output)


class EndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = Path(WORK).resolve()
        shutil.rmtree(cls.work, ignore_errors=True)
        cls.work.mkdir(parents=True)
        cls.expected = cls.work / "expected.json"
        code, output = gate("--crux", CRUX, "--work", cls.work / "gate", "--expected", cls.expected, "--record",
                            "--reason", "test fixture")
        assert code == 0, output

    def test_counter_gate_passes_clean(self):
        code, output = gate("--crux", CRUX, "--work", self.work / "gate", "--expected", self.expected)
        self.assertEqual(code, 0, output)
        self.assertIn("counters match", output)
        data = json.loads(self.expected.read_text())
        entry = data["platforms"][perf_gate.platform_key()]
        self.assertEqual(sorted(entry["counters"]), sorted(perf_gate.SCENARIOS))
        self.assertEqual(entry["reason"], "test fixture")
        self.assertEqual(data["history"][-1]["reason"], "test fixture")
        cold, noop, edit = (entry["counters"][s] for s in ("cold", "noop", "one-body"))
        # One CGU per module at O0 (P1c D33): the 10k project has 20 units + main.
        self.assertEqual((cold["cgus_built"], cold["cgus_reused"], noop["cgus_built"], noop["cgus_reused"]),
                         (21, 0, 0, 21))
        # P2 b5 early cutoff: the public edit rebuilds the hub + its one direct importer (deep hash: 7).
        public = entry["counters"]["public"]
        self.assertEqual((public["cgus_built"], public["cgus_reused"]), (2, 19))
        for state in (cold, noop, edit, public):
            self.assertEqual(state["object_digest_hits"], 0)
            self.assertEqual(state["object_bytes_streamed"], state["object_bytes_reused"])
        self.assertEqual(noop["object_bytes_reused"], 0)
        self.assertGreater(edit["object_bytes_reused"], public["object_bytes_reused"])
        self.assertGreater(public["object_bytes_reused"], 0)
        self.assertEqual((cold["processes_spawned"], noop["processes_spawned"], edit["processes_spawned"]),
                         (1, 0, 1))  # link (in-process codegen, runtime embedded); nothing; link
        self.assertGreater(cold["functions_lowered"], 0)
        self.assertGreater(cold["ir_instructions"], cold["functions_lowered"])
        self.assertEqual(noop["ir_instructions"], 0)

    def test_counter_gate_fails_on_drift_fixture(self):
        data = json.loads(self.expected.read_text())
        entry = data["platforms"][perf_gate.platform_key()]
        drifts = {
            "counter": lambda e: e["counters"]["one-body"].__setitem__(
                "ir_instructions", e["counters"]["one-body"]["ir_instructions"] + 1),
            "spawn": lambda e: e["counters"]["cold"].__setitem__("processes_spawned", 3),
            "project": lambda e: e["project"].__setitem__("crux_digest", "0" * 64),
        }
        for name, drift in drifts.items():
            fixture = copy.deepcopy(data)
            drift(fixture["platforms"][perf_gate.platform_key()])
            path = self.work / f"drift-{name}.json"
            path.write_text(json.dumps(fixture))
            code, output = gate("--crux", CRUX, "--work", self.work / "gate", "--expected", path)
            self.assertEqual(code, 1, f"{name}: {output}")
            self.assertIn("FAIL perf gate", output)
            if name == "counter":
                self.assertIn("one-body.ir_instructions: expected", output)
        other = copy.deepcopy(data)
        other["platforms"] = {"other-os": entry}
        path = self.work / "drift-platform.json"
        path.write_text(json.dumps(other))
        code, output = gate("--crux", CRUX, "--work", self.work / "gate", "--expected", path)
        self.assertEqual(code, 1, output)
        self.assertIn("no expected counters", output)

    def test_corrupt_expected_is_a_setup_error(self):
        # Unreadable / corrupt expected.json -> exit 2 with a message, never a traceback or a verdict.
        data = json.loads(self.expected.read_text())
        no_counters = copy.deepcopy(data)
        del no_counters["platforms"][perf_gate.platform_key()]["counters"]
        fixtures = {"not-json": "{not json", "list": "[1, 2]", "no-counters": json.dumps(no_counters),
                    "platforms-list": json.dumps(data | {"platforms": []})}
        paths = []
        for name, text in fixtures.items():
            path = self.work / f"corrupt-{name}.json"
            path.write_text(text)
            paths.append(path)
        directory = self.work / "corrupt-directory.json"
        directory.mkdir(exist_ok=True)
        for path in [*paths, directory]:
            code, output = gate("--crux", CRUX, "--work", self.work / "gate", "--expected", path)
            self.assertEqual(code, 2, f"{path.name}: {output}")
            self.assertIn("perf gate error", output)
            self.assertNotIn("Traceback", output)

    def test_slow_hook_fires_only_on_valid_values(self):
        # Deterministic check of the hook itself (no ratio): llvm_ir time of a tiny program with a
        # fresh cache. A valid value spins at least that long; a malformed or out-of-range one
        # (above 600000, or 7+ digits) must not spin at all - those would take minutes, so the
        # 120 s timeout (x FACTOR; a 600001 ms spin still outlasts 3 x 120 s) fails them.
        cruxc = Path(CRUX).resolve().with_name("cruxc" + perf_gate.EXE)
        source = self.work / "hook" / "main.cx"
        source.parent.mkdir(exist_ok=True)
        source.write_text("module main; fn main():i32{return 0;}\n")

        def llvm_ir_ms(value):
            case = self.work / "hook" / f"case-{len(list(source.parent.iterdir()))}"
            env = dict(os.environ, CRUX_INTERNAL_SLOW_LLVM_IR_MS=value)
            run = subprocess.run([str(cruxc), "build", str(source), "-o", str(case / ("app" + perf_gate.EXE)),
                                  "--timings", str(case / "t.json"), "--cache-root", str(case / "cache")],
                                 env=env, capture_output=True, text=True, timeout=120 * FACTOR)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            return json.loads((case / "t.json").read_text())["milliseconds"]["llvm_ir"]

        self.assertGreaterEqual(llvm_ir_ms("1500"), 1500)
        for value in ("3000ms", "600001", "999999", "1000000", "0600000", "-1", " 1500", "1e3", ""):
            self.assertLess(llvm_ir_ms(value), 1500, repr(value))

    def baseline(self):
        """A copy of the same crux + cruxc: the A/B baseline."""
        base = self.work / "baseline"
        if not base.is_dir():
            base.mkdir()
            crux = Path(CRUX).resolve()
            for exe in (crux, crux.with_name("cruxc" + perf_gate.EXE)):
                shutil.copy2(exe, base / exe.name)
        return base / Path(CRUX).name

    def timed(self, *extra, samples=1, scenarios="one-body"):
        # No host lease by default (D194: exact CPU time, paired + interleaved). CRUX_HOST_LEASE opts in: the
        # phase-end Linux part sets it (D198: the Linux CPU verdict is not stable under load, `### 6`).
        lease = os.environ.get("CRUX_HOST_LEASE")
        if lease:
            extra = ("--lease", lease, "--lease-owner", "ctest", *extra)
        return gate("--crux", CRUX, "--timed", "--baseline-crux", self.baseline(), "--work", self.work / "timed",
                    "--scenarios", scenarios, "--samples", samples, *extra)

    def test_timed_gate_fails_on_slowed_build(self):
        # 3 s of CPU spin in the candidate's llvm_ir: far above 1.05 x a 10k one-body build, so host
        # load cannot hide it. Both sides build serially (D38): worker threads' contention CPU would hide the spin.
        code, output = self.timed("--crux-env", "CRUX_INTERNAL_SLOW_LLVM_IR_MS=3000")
        self.assertEqual(code, 1, output)
        self.assertIn("one-body: CPU-time ratio", output)
        self.assertIn("FAIL timed perf gate", output)
        tools = json.loads((self.work / "timed" / "timed.json").read_text())["tools"]
        self.assertEqual(tools["crux"].get("extra_args"), ["-j", "1"])
        self.assertEqual(tools["crux-baseline"].get("extra_args"), ["-j", "1"])

    @unittest.skipUnless(os.environ.get("CRUX_TIMED_TESTS") == "1",
                         "CRUX_TIMED_TESTS=1 not set (host-load sensitive; phase ends, ctest -L perf-timed)")
    def test_timed_gate_passes_clean(self):
        # D194, both directions on whatever load the host has (no lease): identical binaries pass at the default
        # limit (1.05, 15 pairs, every default scenario), and a seeded 10% slowdown of one-body fails. The spin is
        # sized from this run's own baseline one-body CPU median, so it is 10% under the same load.
        code, output = self.timed(samples=perf_gate.SAMPLES, scenarios=perf_gate.TIMED_SCENARIOS)
        self.assertEqual(code, 0, output)
        self.assertIn(f"every CPU-time ratio <= {perf_gate.MAX_RATIO}", output)
        document = json.loads((self.work / "timed" / "timed.json").read_text())
        base_cpu = next(r["b_cpu_median_ms"] for r in document["ab"] if r["scenario"] == "one-body")
        spin = max(1, round(0.10 * base_cpu))
        code, output = self.timed("--crux-env", f"CRUX_INTERNAL_SLOW_LLVM_IR_MS={spin}", samples=perf_gate.SAMPLES)
        self.assertEqual(code, 1, f"10% slowdown ({spin} ms of {base_cpu} ms) passed:\n{output}")
        self.assertIn("FAIL timed perf gate", output)


if __name__ == "__main__":
    CRUX, WORK = sys.argv[1], sys.argv[2]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
