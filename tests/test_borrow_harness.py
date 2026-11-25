"""Borrow harness units (borrow-sparse.md sp1): the CRUX_INTERNAL_BORROW_LOG hook, tests/borrow_diff.py,
tests/borrow_shapes.py and scripts/borrow_bench.py.

Usage: test_borrow_harness.py <cruxc> <work dir> [unittest args]
"""
import contextlib
import io
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "scripts"))
import borrow_diff  # noqa: E402
import borrow_shapes  # noqa: E402
import borrow_bench  # noqa: E402
from work_dir import work_dir  # noqa: E402

COMPILER = Path(sys.argv[1]).resolve()
WORK = work_dir(sys.argv[2])
sys.argv[1:] = sys.argv[3:]

# sp6j: the sparse engine is the default; the dense oracle (D176) is asked for by name.
DENSE = {"CRUX_INTERNAL_BORROW_DENSE": "1"}
# D452: the sparse-engine pins below run every body sparse (cutoff off); SmallBodyTests runs the
# shipped default (small bodies dense).
os.environ.setdefault("CRUX_INTERNAL_BORROW_SMALL", "0")
REJECTED = "module hook; fn bad(): i32 { var x: i32 = 0; let r: &i32 = &x; x = 1; return *r; } fn good(): i32 { return 1; } fn main() {}"


# Two errors in `f`: dense reports E0202 (`n = 2` while `r` is live) first; the sparse phase 1 (region checks
# off, D161) meets the second `move x` (E0201) first (D182 replay).
TWO_ERRORS = ("module hook; struct Item { value: i32; } fn take(item: own Item): i32 { return item.value; } "
              "fn f(): i32 { var n: i32 = 1; let r = &n; n = 2; let x = new Item { value: 3 }; "
              "let c = take(move x); return c + take(move x) + *r; } fn main() {}")


def record(**fields):
    base = {"hash": "h", "function": "f", "start": 0, "verdict": "accept", "errors": 0, "units": 10}
    return base | fields


def key(r):
    return (r["hash"], r["function"], r["start"])


class HookTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="hook-", dir=WORK))

    def check(self, text, log="log", *extra, engine_env=None):
        source = self.root / "main.cx"
        source.write_text(text, encoding="utf-8")
        env = dict(os.environ)
        env.pop("CRUX_INTERNAL_BORROW_LOG", None)
        if engine_env is not None:
            for name in ("CRUX_INTERNAL_BORROW_DENSE", "CRUX_INTERNAL_BORROW_SPARSE_FAULT"):
                env.pop(name, None)
            env |= engine_env
        if log:
            env["CRUX_INTERNAL_BORROW_LOG"] = str(self.root / log)
        run = subprocess.run([str(COMPILER), "check", str(source), "--timings", str(self.root / "timings.json"),
                              "--format", "json", *extra], capture_output=True, text=True, encoding="utf-8", env=env,
                             cwd=self.root, timeout=120)
        return source, run

    def lines(self, log="log"):
        files = sorted((self.root / log).glob("*.jsonl"))
        self.assertEqual(len(files), 1, files)
        self.assertTrue(files[0].stem.isdigit(), files[0])
        return [json.loads(line) for line in files[0].read_text(encoding="utf-8").splitlines()]

    def test_one_line_per_body(self):
        source, run = self.check(REJECTED)
        self.assertEqual(run.returncode, 1, run.stdout[:1500])
        diagnostic = json.loads(run.stdout)["diagnostics"][0]
        lines = self.lines()
        self.assertEqual([l["function"] for l in lines], ["bad", "good", "main"])
        bad, good, main = lines
        self.assertEqual(bad["verdict"], "reject")
        self.assertEqual((bad["errors"], bad["code"]), (1, diagnostic["code"]))
        self.assertEqual(bad["span"], [diagnostic["primary_span"]["start_byte"], diagnostic["primary_span"]["end_byte"]])
        self.assertEqual(bad["message"], diagnostic["message"])
        self.assertEqual([good["verdict"], main["verdict"]], ["accept", "accept"])
        self.assertNotIn("code", good)
        self.assertEqual(len({l["hash"] for l in lines}), 1)
        self.assertEqual(len(lines[0]["hash"]), 64)
        self.assertTrue(all(isinstance(l["units"], int) and l["units"] > 0 for l in lines))
        self.assertEqual(bad["start"], source.read_text(encoding="utf-8").index("fn bad"))

    def test_units_are_the_counter(self):
        # The units are the work the timings counter sums over the bodies (D100).
        _, run = self.check("module hook; " + borrow_shapes.breaks(5) + " "
                            + borrow_shapes.defers(5).replace("fn g(", "fn g2(") + " fn main() {}")
        self.assertEqual(run.returncode, 0, run.stdout[:1500])
        counters = json.loads((self.root / "timings.json").read_text(encoding="utf-8"))["counters"]
        lines = self.lines()
        self.assertEqual(len(lines), 4)
        self.assertEqual(sum(l["units"] for l in lines), counters["borrow_work"])

    def test_refused_body_is_logged(self):
        # E0002 is raised past recover(): the hook must still see the body.
        _, run = self.check("module hook; " + borrow_shapes.live_borrowers(820) + " fn main() {}")
        self.assertEqual([d["code"] for d in json.loads(run.stdout)["diagnostics"]], ["E0002"])
        g = next(l for l in self.lines() if l["function"] == "g")
        self.assertEqual((g["verdict"], g["code"]), ("reject", "E0002"))

    def test_engine_switch(self):
        # sp6j: default sparse (the flip), DENSE=1 = the oracle; the fault hook only touches the sparse
        # engine.
        cases = (({}, "sparse"),
                 ({"CRUX_INTERNAL_BORROW_DENSE": "1"}, "dense"),
                 ({"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "1", "CRUX_INTERNAL_BORROW_DENSE": "1"}, "dense"))
        for i, (env, want) in enumerate(cases):
            _, run = self.check(REJECTED, f"log{i}", engine_env=env)
            self.assertEqual(run.returncode, 1, run.stdout[:1500])
            lines = self.lines(f"log{i}")
            self.assertEqual({l["engine"] for l in lines}, {want}, env)
            self.assertEqual([l["verdict"] for l in lines], ["reject", "accept", "accept"], env)
        _, run = self.check(REJECTED, "fault", engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "1"})
        # Accepted bodies flip to E9000; `bad` keeps its own first error.
        self.assertEqual([l["code"] for l in self.lines("fault")], [self.lines("log0")[0]["code"], "E9000", "E9000"])

    def test_dense_accepts_a_sparse_reject(self):
        # D182 / D183: FAULT=replay replays the fault dense; dense accepts, so the sparse diagnostic stays.
        _, run = self.check(REJECTED, "rep", engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "replay"})
        self.assertEqual(run.returncode, 1, run.stdout[:1500])
        codes = [d["code"] for d in json.loads(run.stdout)["diagnostics"]]
        self.assertEqual(codes.count("E9000"), 2, codes)
        faults = [d["message"] for d in json.loads(run.stdout)["diagnostics"] if d["code"] == "E9000"]
        self.assertTrue(all(m.endswith("(CRUX_INTERNAL_BORROW_SPARSE_FAULT=replay)") for m in faults), faults)
        bad, good, main = self.lines("rep")
        self.assertEqual([good["verdict"], good["code"], main["code"]], ["reject", "E9000", "E9000"])
        self.assertEqual(good["replay"]["code"], "E9000")
        self.assertGreater(good["units"], good["replay"]["units"])  # sparse run + dense replay
        self.assertNotEqual(bad["code"], "E9000")  # a real reject keeps its own (replayed) error

    def test_replay_bare_stop_keeps_sparse_diagnostics(self):
        # sp6d3 review carry: a dense replay that throws a Stop adding nothing (FAULT=replay_stop) leaves
        # every rejected body its sparse diagnostics (before: erased, the body rejected with none).
        _, run = self.check(REJECTED, "stop", engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "replay_stop"})
        self.assertEqual(run.returncode, 1, run.stdout[:1500])
        codes = [d["code"] for d in json.loads(run.stdout)["diagnostics"]]
        self.assertEqual(codes.count("E9000"), 2, codes)
        self.assertEqual(len(codes), 3, codes)
        bad, good, main = self.lines("stop")
        self.assertEqual([l["verdict"] for l in (bad, good, main)], ["reject"] * 3)
        self.assertNotEqual(bad["code"], "E9000")

    def test_addressed_miss_runs_dense(self):
        # sp6d3 (D188): FAULT=addressed runs the sparse engine with A = {}, so every body taking a loan on a
        # local misses the A guard and reruns dense; verdicts, codes and spans == the dense engine. Real A:
        # no misses.
        text = (TWO_ERRORS.replace(" fn main() {}", " ") + REJECTED.replace("module hook; ", "")
                .replace(" fn main() {}", " ") + borrow_shapes.breaks(3) + " fn main() {}")
        pick = lambda lines: [(l["function"], l["verdict"], l.get("code"), l.get("span")) for l in lines]
        _, dense = self.check(text, "dense", engine_env=DENSE)
        _, fault = self.check(text, "fault", engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "addressed",
                                                         "CRUX_INTERNAL_CLOSE_CHECK": "0"})  # (E9000 first)
        _, real = self.check(text, "real", engine_env={})
        self.assertEqual(fault.returncode, 1, fault.stdout[:1500])
        self.assertEqual(json.loads(fault.stdout)["diagnostics"], json.loads(dense.stdout)["diagnostics"])
        self.assertEqual(pick(self.lines("fault")), pick(self.lines("dense")))
        missed = [l["function"] for l in self.lines("fault") if l.get("miss")]
        self.assertEqual(missed, ["f", "bad", "g"])
        self.assertTrue(all(l["engine"] == "sparse" for l in self.lines("fault")))
        self.assertEqual([l for l in self.lines("real") if l.get("miss")], [])
        self.assertEqual(pick(self.lines("real")), pick(self.lines("dense")))
        info = borrow_diff.replay_info({key(l): [l] for l in self.lines("fault")})
        self.assertTrue(info.endswith("addressed misses 3"), info)

    def test_addressed_miss_full_budget(self):
        # sp6d4 review carry (D403): the D188 dense rerun gets the full per-body budget once. `g` = 580 loan-free
        # `defer`s across 580 joins (~3.4M dense units, budget 5.2M at scale 1), then its first loan: under
        # FAULT=addressed the sparse run spends ~3.4M before the miss. On the shared meter the rerun ran out
        # (spurious E0002); now verdict == DENSE and the logged units (both runs) stay <= 2 budgets.
        text = ("module hook; fn noop() {} fn g(c: bool) { " + "defer noop(); " * 580 + "if (c) { } " * 580
                + "var a: i32 = 0; let r: &i32 = &a; discard r; } fn main() {}")
        pick = lambda lines: [(l["function"], l["verdict"], l.get("code")) for l in lines]
        _, dense = self.check(text, "dense", "--borrow-work-scale", "1", engine_env=DENSE)
        _, fault = self.check(text, "fault", "--borrow-work-scale", "1",
                              engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "addressed",
                                          "CRUX_INTERNAL_CLOSE_CHECK": "0"})
        self.assertEqual(dense.returncode, 0, dense.stdout[:1500])
        self.assertEqual(fault.returncode, 0, fault.stdout[:1500])
        self.assertEqual(pick(self.lines("fault")), pick(self.lines("dense")))
        g = next(l for l in self.lines("fault") if l["function"] == "g")
        self.assertIs(g.get("miss"), True)
        self.assertGreater(g["units"], 5_200_000)
        self.assertLessEqual(g["units"], 2 * 5_200_000)

    def test_defer_joins_plain_default_verdict(self):
        # sp6j debt -> sp7g pin (D447): `g` above, plain shipped default (no CRUX_INTERNAL_* hook, scale 1).
        # Loan-free defers live across joins cost defers x joins (quadratic: 145 / 290 / 580 = 368416 /
        # 1451566 / 5762416 units lifted), so 580 x 580 passes the 5.2M floor (k x 14.6 KB is far below it):
        # E0002 at the default, accepted at scale 2. Dense accepted it (~3.4M, D169 class).
        text = ("module hook; fn noop() {} fn g(c: bool) { " + "defer noop(); " * 580 + "if (c) { } " * 580
                + "var a: i32 = 0; let r: &i32 = &a; discard r; } fn main() {}")
        source = self.root / "main.cx"
        source.write_text(text, encoding="utf-8")
        env = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_")}
        def codes(*extra):
            run = subprocess.run([str(COMPILER), "check", str(source), "--format", "json", *extra],
                                 capture_output=True, text=True, encoding="utf-8", env=env, cwd=self.root, timeout=120)
            return [d["code"] for d in json.loads(run.stdout)["diagnostics"]]
        self.assertEqual(codes(), ["E0002"])
        self.assertEqual(codes("--borrow-work-scale", "2"), [])

    def test_addressed_miss_reject_keeps_partial(self):
        # sp6d4 slice 2 review carry: a dense rerun that rejects (Stop) still adds the sparse partial to the
        # logged units. `ok` and `bad` share the prefix up to the first loan (the miss), so the sparse partial is
        # fault - dense on `ok`; `bad` must log about the same partial on top of its rejecting dense run (old: 0;
        # the per-body pre-pass differs by a few units with the extra statement). Exact: the log's `partial`
        # (the sparse run's units at the miss) == fault - dense per body (the dense rerun == the dense run).
        prefix = "defer noop(); " * 580 + "if (c) { } " * 580 + "var a: i32 = 0; let r: &i32 = &a; "
        text = ("module hook; fn noop() {} fn ok(c: bool) { " + prefix + "discard r; } fn bad(c: bool) { "
                + prefix + "a = 1; discard r; } fn main() {}")
        pick = lambda lines: [(l["function"], l["verdict"], l.get("code")) for l in lines]
        # Both sides pin the hooks that charge extra units (CLOSE_CHECK) or run a shadow, so units compare exactly.
        hooks = {"CRUX_INTERNAL_CLOSE_CHECK": "0", "CRUX_INTERNAL_SPARSE_CROSSCHECK": "0"}
        _, dense = self.check(text, "dense", "--borrow-work-scale", "1", engine_env=DENSE | hooks)
        _, fault = self.check(text, "fault", "--borrow-work-scale", "1",
                              engine_env={"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "addressed", **hooks})
        self.assertEqual(fault.returncode, 1, fault.stdout[:1500])
        self.assertEqual(json.loads(fault.stdout)["diagnostics"], json.loads(dense.stdout)["diagnostics"])
        self.assertEqual(pick(self.lines("fault")), pick(self.lines("dense")))
        units = lambda name, lines: next(l["units"] for l in lines if l["function"] == name)
        dense_lines, fault_lines = self.lines("dense"), self.lines("fault")
        bad = next(l for l in fault_lines if l["function"] == "bad")
        self.assertIs(bad.get("miss"), True)
        self.assertEqual(bad["verdict"], "reject")
        partial = units("ok", fault_lines) - units("ok", dense_lines)
        self.assertGreater(partial, 3_000_000)
        self.assertAlmostEqual(units("bad", fault_lines) - units("bad", dense_lines), partial, delta=100)
        for name in ("ok", "bad"):
            line = next(l for l in fault_lines if l["function"] == name)
            self.assertEqual(units(name, fault_lines) - units(name, dense_lines), line["partial"], name)

    def stale_shapes(self, shapes, expect):
        # sp6d4 (D186): the sparse engine drops a dead holder outside A from the index only (its references stay
        # stale). Verdicts / codes / spans == dense, CLOSE_CHECK on (index covers every holder but stale ones).
        pick = lambda lines: [(l["function"], l["verdict"], l.get("code"), l.get("span")) for l in lines]
        for name, body in shapes.items():
            text = "module hook; struct P { v: i32; } " + body + " fn main() {}"
            _, dense = self.check(text, f"{name}-d", engine_env=DENSE | {"CRUX_INTERNAL_CLOSE_CHECK": "1"})
            _, sparse = self.check(text, f"{name}-s", engine_env={
                                                                   "CRUX_INTERNAL_CLOSE_CHECK": "1"})
            self.assertEqual(sparse.returncode, dense.returncode, (name, sparse.stdout[:1500]))
            self.assertEqual(json.loads(sparse.stdout)["diagnostics"], json.loads(dense.stdout)["diagnostics"], name)
            self.assertEqual(pick(self.lines(f"{name}-s")), pick(self.lines(f"{name}-d")), name)
            self.assertEqual([l.get("code") for l in self.lines(f"{name}-s") if l["function"] == "g"],
                             [expect[name]], name)
            self.assertNotIn("E9000", sparse.stdout, name)
            self.assertNotIn("internal error", sparse.stderr + sparse.stdout, name)

    def test_dead_holder_field_write(self):
        # `r` (not in A) takes `&x` and dies at its last read: sparse keeps the reference stale outside the index
        # (dense cleared it), then a field write and a write to `x` follow before the inner Close: no spurious
        # E0202 / E0204, CLOSE_CHECK allows the stale holder. Plan shape `s.p = &x` is not expressible (struct
        # fields cannot hold references, E0204), so the revive path stays unreachable (Notes sp6d4).
        # `live`: r read after the write -> the real E0202 on both engines.
        inner = "var x: i32 = 0; var s = P { v: 1 }; let r: &i32 = &x; discard r; s.v = 2; x = 3; "
        self.stale_shapes({
            "dead": "fn g() { { " + inner + "discard s.v; } }",
            "loop": "fn g(c: bool) { while (c) { " + inner + "if (c) { break; } discard s.v; } }",
            "live": "fn g() { { " + inner + "discard s.v; discard r; } }",
        }, {"dead": None, "loop": None, "live": "E0202"})

    def test_masked_join(self):
        # The holder dies on one arm (stale `&x`) and is rewritten + read on the other (its leaf differs: `&y`);
        # the join meets an unindexed side (D186 unite mask). `live`: read after the join -> real E0202.
        pre = "var x: i32 = 0; var y: i32 = 0; var r: &i32 = &x; "
        arms = "if (c) { discard r; } else { r = &y; discard r; } "
        self.stale_shapes({
            "arms": "fn g(c: bool) { " + pre + arms + "x = 1; y = 2; }",
            "rejoin": "fn g(c: bool) { " + pre + "if (c) { discard r; r = &y; } else { discard r; } y = 1; }",
            "live": "fn g(c: bool) { " + pre + arms + "x = 1; discard r; }",
            "loop_join": "fn g(c: bool) { " + pre + "while (c) { r = &x; " + arms + "x = 1; y = 2; } }",
        }, {"arms": None, "rejoin": None, "live": "E0202", "loop_join": None})

    def test_two_phases(self):
        # sp6c (D161 D162): the sparse engine runs phase 1 with the region checks off, then one RPO
        # phase-2 pass over the fixpoint entries; eager sets never go stale (validations 0). The
        # access conflict in `bad` is a phase-2 error: same code + span as dense.
        text = REJECTED.replace("module hook; ", "module hook; fn spin(n: i32): i32 { var s: i32 = 0; var i: i32 = 0; "
                                "while (i < n) { let r: &i32 = &s; i = i + *r; } return i; } ")

        def work(env, log):
            _, run = self.check(text, log, engine_env=env | {"CRUX_INTERNAL_LIVENESS_WORK": "1"})
            self.assertEqual(run.returncode, 1, run.stdout[:1500])
            line = next(l for l in run.stderr.splitlines() if l.startswith("forward-work spin "))
            return {k: int(v) for k, v in (item.split("=") for item in line.split()[2:])}, self.lines(log)

        dense, dense_lines = work(DENSE, "dense")
        sparse, sparse_lines = work({}, "sparse")
        self.assertEqual((dense["phase2"], dense["validations"]), (0, 0))
        self.assertGreater(sparse["phase2"], 0)
        self.assertEqual(sparse["validations"], 0)
        self.assertEqual(sparse["runs"], dense["runs"])
        pick = lambda lines: [(l["function"], l["verdict"], l.get("code"), l.get("span")) for l in lines]
        self.assertEqual(pick(sparse_lines), pick(dense_lines))
        self.assertEqual(sparse_lines[1]["code"], "E0202")

    def test_replay_on_reject(self):
        # D182: the sparse engine decides; a rejected body is replayed dense for the diagnostic. In
        # `f` phase 1 (checks off) meets the second `move x` (E0201) before dense's E0202 on `n = 2`.
        _, dense = self.check(TWO_ERRORS, "dense", engine_env=DENSE)
        _, sparse = self.check(TWO_ERRORS, "sparse", engine_env={})
        self.assertEqual(sparse.returncode, 1, sparse.stdout[:1500])
        self.assertEqual(json.loads(sparse.stdout)["diagnostics"], json.loads(dense.stdout)["diagnostics"])
        f_dense = next(l for l in self.lines("dense") if l["function"] == "f")
        f_sparse = next(l for l in self.lines("sparse") if l["function"] == "f")
        self.assertNotIn("replay", f_dense)
        self.assertEqual((f_sparse["code"], f_sparse["span"]), (f_dense["code"], f_dense["span"]))
        self.assertEqual(f_sparse["code"], "E0202")
        self.assertEqual(f_sparse["replay"]["code"], "E0201")
        self.assertEqual(f_sparse["replay"]["span"][0], TWO_ERRORS.rindex("move x") + len("move "))
        self.assertGreater(f_sparse["replay"]["units"], 0)
        self.assertGreater(f_sparse["units"], f_sparse["replay"]["units"])  # sparse run + replay
        self.assertEqual(f_sparse["engine"], "sparse")
        # Only the rejected body is replayed; the oracle info line counts it.
        self.assertEqual([l["function"] for l in self.lines("sparse") if "replay" in l], ["f"])
        info = borrow_diff.replay_info({key(f_sparse): [f_sparse]})
        self.assertRegex(info, r"replays 1 \(.* ms, \d+ units\), sparse first error differs 1")

    def test_replay_shares_the_budget(self):
        # sp6d review carry: the dense replay continues the sparse run's meter (one budget per body).
        # `g` n = 600: sparse ~3.3M units, replay ~3.3M, budget 5.2M (scale 1): the replay runs out,
        # so the body keeps the sparse diagnostic (E0202, not E0002) and never spends two budgets.
        text = ("module hook; " + borrow_shapes.live_borrowers(600).replace("discard b0; ", "a = 1; discard b0; ")
                + " fn main() {}")
        _, run = self.check(text, "budget", "--borrow-work-scale", "1",
                            engine_env={})
        self.assertEqual(run.returncode, 1, run.stdout[:1500])
        self.assertEqual([d["code"] for d in json.loads(run.stdout)["diagnostics"]], ["E0202"])
        g = next(l for l in self.lines("budget") if l["function"] == "g")
        self.assertEqual((g["code"], g["replay"]["code"]), ("E0202", "E0202"))
        self.assertLessEqual(g["units"], 5_200_000 + 100_000)
        # sp6d2 carry: the budget cut is recorded, not silently swallowed.
        self.assertIs(g["replay"].get("out"), True)
        # A replay that does not run out records no cut.
        _, ok = self.check(TWO_ERRORS, "nocut", engine_env={})
        f = next(l for l in self.lines("nocut") if l["function"] == "f")
        self.assertNotIn("out", f["replay"])

    def test_exit_canon(self):
        # sp6d2 (D187): breaks(5) = 5 break blocks + the loop condition's exit edge -> 6 exit rows; every
        # break block is pure and funnels into the loop exit, so all 6 share one canonical point. A break
        # block that reads (`{ discard b0; break; }`) keeps its own point. CLOSE_CHECK runs Liveness::check
        # (canonical point answers live() as the record point; A split of the full lists).
        text = "module hook; " + borrow_shapes.breaks(5) + " fn main() {}"
        own = text.replace("if (c) { break; } ", "if (c) { discard b0; break; } ", 1)

        def rows(source, log):
            _, run = self.check(source, log, engine_env={"CRUX_INTERNAL_LIVENESS_WORK": "1",
                                                         "CRUX_INTERNAL_CLOSE_CHECK": "1"})
            self.assertEqual(run.returncode, 0, run.stdout[:1500])
            line = next(l for l in run.stderr.splitlines() if l.startswith("liveness-work g "))
            work = {k: int(v) for k, v in (item.split("=") for item in line.split()[2:])}
            return work["exit_rows"], work["exit_points"]

        self.assertEqual(rows(text, "shared"), (6, 1))
        self.assertEqual(rows(own, "own"), (6, 2))

    def test_exit_canon_shapes(self):
        # sp6d3 review carry: canonical_entry / canonical (D187) per shape, with and without CLOSE_CHECK
        # (Liveness::check: live at the canonical point == live at the record point). breaks(3) = 3 break
        # rows + the condition exit. Pure chain: a break under nested `if`s chases to the loop exit. Exit
        # successor stop: the loop exit block's only successor is the body exit, so the chase ends there
        # (one shared point, also when an impure or branching tail follows). Impure stop: a def (`let`)
        # or an own read in a break block keeps its own point. Nested loops: one point per loop.
        base = "module hook; " + borrow_shapes.breaks(3) + " fn main() {}"
        first = "if (c) { break; } "
        shapes = {
            "exit_stop": (base, 1),
            "chain": (base.replace(first, "if (c) { if (c) { if (c) { break; } } } ", 1), 1),
            "impure_tail": (base.replace("} } fn main", "} discard b0; } fn main"), 1),
            "branch_tail": (base.replace("} } fn main", "} if (c) { } a = 2; } fn main"), 1),
            "own_read": (base.replace(first, "if (c) { discard b0; break; } ", 1), 2),
            "impure_def": (base.replace(first, "if (c) { let t: &i32 = &a; discard t; break; } ", 1), 2),
            "nested": ("module hook; fn g(c: bool) { var a: i32 = 0; let b0: &i32 = &a; while (c) { discard b0; "
                       "while (c) { discard b0; if (c) { break; } } if (c) { break; } } } fn main() {}", 2),
        }
        for close in ("0", "1"):
            for name, (source, points) in shapes.items():
                _, run = self.check(source, f"{name}{close}", engine_env={"CRUX_INTERNAL_LIVENESS_WORK": "1",
                                                                          "CRUX_INTERNAL_CLOSE_CHECK": close})
                self.assertEqual(run.returncode, 0, (name, run.stdout[:1500]))
                line = next(l for l in run.stderr.splitlines() if l.startswith("liveness-work g "))
                work = {k: int(v) for k, v in (item.split("=") for item in line.split()[2:])}
                self.assertEqual((work["exit_rows"], work["exit_points"]), (4, points), (name, close))

    def test_off_by_default(self):
        _, run = self.check(REJECTED, log=None)
        self.assertEqual(run.returncode, 1)
        self.assertFalse((self.root / "log").exists())

    def test_two_sources_two_hashes(self):
        self.check("module hook; fn main() {}")
        self.check("module hook; fn main() { }", log="log2")
        self.assertNotEqual(self.lines()[0]["hash"], self.lines("log2")[0]["hash"])


class SmallBodyTests(unittest.TestCase):
    """D452: the shipped default checks bodies of <= CRUX_INTERNAL_BORROW_SMALL (2048) source bytes dense."""
    setUp, check, lines = HookTests.setUp, HookTests.check, HookTests.lines

    def shipped(self, text, log, **env):
        with unittest.mock.patch.dict(os.environ):
            os.environ.pop("CRUX_INTERNAL_BORROW_SMALL", None)
            os.environ.pop("CRUX_INTERNAL_SPARSE_CROSSCHECK", None)
            os.environ |= env
            return self.check(text, log, engine_env={})

    def test_small_bodies_dense_same_verdicts(self):
        _, run = self.shipped(REJECTED, "small")
        self.assertEqual(run.returncode, 1, run.stdout[:1500])
        small = self.lines("small")
        self.assertEqual({(l["engine"], l.get("small")) for l in small}, {("dense", True)})
        _, run = self.check(REJECTED, "sparse", engine_env={})  # cutoff off (module default)
        sparse = self.lines("sparse")
        self.assertEqual({l["engine"] for l in sparse}, {"sparse"})
        fields = ("function", "verdict", "errors", "code", "span", "message")
        self.assertEqual([[l.get(f) for f in fields] for l in small], [[l.get(f) for f in fields] for l in sparse])

    def test_large_body_stays_sparse(self):
        g = borrow_shapes.breaks(60)
        self.assertGreater(len(g), 2048)
        text = "module hook; " + g + " fn h(): i32 { return 1; } fn main() {}"
        _, run = self.shipped(text, "large")
        self.assertEqual(run.returncode, 0, run.stdout[:1500])
        engines = {l["function"]: (l["engine"], l.get("small")) for l in self.lines("large")}
        self.assertEqual(engines, {"g": ("sparse", None), "h": ("dense", True), "main": ("dense", True)})

    def test_cutoff_and_hooks_turn_it_off(self):
        for i, env in enumerate(({"CRUX_INTERNAL_BORROW_SMALL": "1"}, {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1"})):
            _, run = self.shipped(REJECTED, f"off{i}", **env)
            self.assertEqual(run.returncode, 1, run.stdout[:1500])
            self.assertEqual({l["engine"] for l in self.lines(f"off{i}")}, {"sparse"}, env)


class CompareTests(unittest.TestCase):
    def compare(self, a, b):
        return borrow_diff.compare({key(r): r for r in a}, {key(r): r for r in b})

    def hard(self, a, b):
        _, counts, diffs = self.compare(a, b)
        return sorted(kind for hard, kind, _, _ in diffs if hard), sorted(kind for hard, kind, _, _ in diffs if not hard)

    def reject(self, **fields):
        return record(verdict="reject", errors=1, code="E0202", span=[1, 2], message="m", related=[], **fields)

    def test_equal_and_units(self):
        self.assertEqual(self.hard([record(), self.reject(function="g")], [record(units=99), self.reject(function="g", units=1)]), ([], []))
        stats, _, _ = self.compare([record()], [record(units=99)])
        self.assertEqual(stats["units_differ"], 1)

    def test_verdict_and_missing_are_hard(self):
        self.assertEqual(self.hard([record()], [self.reject()]), (["verdict"], []))
        self.assertEqual(self.hard([record()], []), (["missing"], []))

    def test_reference_budget_refusal_is_expected(self):
        """D409: reference E0002 -> candidate accept (and the bodies after it in that file) = expected, not
        hard / soft; candidate E0002 -> reference accept stays hard."""
        refused = self.reject() | {"code": "E0002"}
        _, counts, diffs = self.compare([refused], [record(), record(function="main", start=9)])
        self.assertEqual(dict(counts), {("expected", "budget"): 2})
        self.assertEqual([hard for hard, _, _, _ in diffs], [None, None])
        self.assertEqual(self.hard([record()], [refused]), (["verdict"], []))
        # a body before the refusal (the reference checked it) missing stays hard
        later = refused | {"start": 5}
        _, counts, _ = self.compare([later], [record(start=5), record(function="early", start=1)])
        self.assertEqual(counts[("hard", "missing")], 1)
        # another file's missing body stays hard
        _, counts, _ = self.compare([refused], [record(), record(hash="other")])
        self.assertEqual(counts[("hard", "missing")], 1)

    def test_one_error_code_and_span_hard(self):
        changed = self.reject() | {"code": "E0204", "span": [3, 4]}
        self.assertEqual(self.hard([self.reject()], [changed]), (["code", "span"], []))

    def test_multi_error_code_and_span_soft(self):
        a = self.reject() | {"errors": 2}
        b = a | {"code": "E0204", "span": [3, 4], "message": "n", "related": [{"span": [1, 1], "message": "x"}]}
        self.assertEqual(self.hard([a], [b]), ([], ["code", "message", "related", "span"]))
        self.assertEqual(self.hard([self.reject()], [self.reject() | {"errors": 2}]), ([], ["errors"]))

    def test_read_logs(self):
        folder = Path(tempfile.mkdtemp(prefix="logs-", dir=WORK))
        (folder / "123.jsonl").write_text(json.dumps(record()) + "\nnot json\n", encoding="utf-8")
        records, files, bad = borrow_diff.read_logs(folder)
        self.assertEqual((len(records), bad, files[key(record())]), (1, 1, "123"))

    def test_conflicting_records_per_key_ignore_file_order(self):
        """One body checked under two flags (accept + E0002) on each side, files in opposite pid order -> 0 diffs."""
        accept, refused = record(), self.reject(function="f") | {"code": "E0002"}
        sides = []
        for first, second in ((accept, refused), (refused, accept)):
            folder = Path(tempfile.mkdtemp(prefix="logs-", dir=WORK))
            (folder / "100.jsonl").write_text(json.dumps(first) + "\n", encoding="utf-8")
            (folder / "200.jsonl").write_text(json.dumps(second) + "\n", encoding="utf-8")
            sides.append(borrow_diff.read_logs(folder)[0])
        self.assertEqual(len(sides[0][key(accept)]), 2)
        _, counts, diffs = borrow_diff.compare(*sides)
        self.assertEqual((counts, diffs), ({}, []))
        # a real difference in the hidden second record still shows: candidate lost the refusal
        _, _, diffs = borrow_diff.compare(sides[0], {key(accept): [accept, accept]})
        self.assertEqual(sorted(kind for hard, kind, _, _ in diffs if hard), ["missing"])
        # a repeat-count difference alone is soft
        _, _, diffs = borrow_diff.compare({key(accept): [accept]}, {key(accept): [accept, accept]})
        self.assertEqual([(hard, kind) for hard, kind, _, _ in diffs], [(False, "repeats")])


class ShapeTests(unittest.TestCase):
    NEW = ("breaks", "indirect", "reborrows", "defers")

    def test_all_shapes_present(self):
        probes = borrow_shapes.scaling_probes(3)
        self.assertEqual(len(probes), 14)
        self.assertTrue(set(self.NEW) <= set(probes))
        for tier in ("fast", "slow"):
            self.assertEqual(set(probes), set(borrow_bench.SIZES[tier]), tier)

    def test_every_shape_accepted_and_measured(self):
        # The bench's units are the timings counter the borrow_scaling tests read for the same (shape, n).
        work = Path(tempfile.mkdtemp(prefix="bench-", dir=WORK))
        for shape in borrow_shapes.scaling_probes(3):
            with self.subTest(shape=shape):
                row = borrow_bench.measure(COMPILER, work, shape, 3)
                self.assertGreater(row["units"], 0)
                text = "module scaling; " + borrow_shapes.scaling_probes(3)[shape]
                self.assertEqual(row["bytes"], len(text.encode()))

    def test_bench_table(self):
        work = Path(tempfile.mkdtemp(prefix="bench-", dir=WORK))
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(borrow_bench.main(["--cruxc", str(COMPILER), "--work", str(work), "--shapes", "defers,breaks",
                                                "--sizes", "defers=3,breaks=3"]), 0)
        text = out.getvalue()
        self.assertEqual(text.count("\n"), 2 + 2 * 4)
        self.assertIn("| defers | 3 |", text)
        self.assertIn("| breaks | 3 |", text)


class EndToEnd(unittest.TestCase):
    def test_same_compiler_zero_diffs(self):
        work = Path(tempfile.mkdtemp(prefix="diff-", dir=WORK))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = borrow_diff.main(["--reference", str(COMPILER), "--candidate", str(COMPILER), "--work", str(work),
                                     "--only", "seeds,shapes", "--jobs", "4"])
        self.assertEqual(code, 0, out.getvalue())
        self.assertIn("diffs: hard 0 (-); soft 0 (-)", out.getvalue())
        self.assertRegex(out.getvalue(), r"compared \d{3,}")

    def oracle(self, *extra):
        work = Path(tempfile.mkdtemp(prefix="oracle-", dir=WORK))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = borrow_diff.main(["--oracle", str(COMPILER), "--work", str(work), "--only", "seeds,budget",
                                     "--jobs", "4", *extra])
        return code, out.getvalue()

    def test_oracle_zero_diffs(self):
        # sp6b: dense engine vs the opt-in sparse engine, same binary; every record names its engine.
        code, text = self.oracle()
        self.assertEqual(code, 0, text)
        self.assertIn("diffs: hard 0 (-); soft 0 (-)", text)
        self.assertRegex(text, r"compared \d{3,}")

    def test_oracle_sees_a_forced_difference(self):
        code, text = self.oracle("--candidate-env", "CRUX_INTERNAL_BORROW_SPARSE_FAULT=1")
        self.assertEqual(code, 1, text)
        hard = int(re.search(r"diffs: hard (\d+)", text).group(1))
        self.assertGreater(hard, 0, text)
        self.assertIn("verdict", text)

    def test_oracle_sees_a_wrong_engine(self):
        # The candidate forced back to dense: verdicts agree, but the records prove the switch never took.
        code, text = self.oracle("--candidate-env", "CRUX_INTERNAL_BORROW_DENSE=1")
        self.assertEqual(code, 1, text)
        self.assertRegex(text, r"diffs: hard \d+ \(engine \d+\)")

    def test_logs_mode_sees_a_difference(self):
        # The same program with a different body: two log directories that disagree on a verdict.
        folder = Path(tempfile.mkdtemp(prefix="diff-", dir=WORK))
        for side, verdict in (("a", "accept"), ("b", "reject")):
            (folder / side).mkdir()
            line = record(verdict=verdict, errors=int(verdict == "reject"))
            if verdict == "reject":
                line |= {"code": "E0202", "span": [1, 2], "message": "m", "related": []}
            (folder / side / "1.jsonl").write_text(json.dumps(line) + "\n", encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = borrow_diff.main(["--logs", str(folder / "a"), str(folder / "b")])
        self.assertEqual(code, 1, out.getvalue())
        self.assertIn("hard 1 (verdict 1)", out.getvalue())


class CrosscheckTests(unittest.TestCase):
    """CRUX_INTERNAL_SPARSE_CROSSCHECK=1 on the sparse default: the D410 oracle pass + consistency hooks, no
    verdict change (the sp5 shadow itself died at sp6j)."""

    SAMPLES = {
        "straight": "fn g(): i32 { var x: i32 = 0; let r: &i32 = &x; let y: i32 = *r; x = y; return x; }",
        "branches": "fn g(c: bool): i32 { var x: i32 = 0; var y: i32 = 1; var r: &i32 = &x; "
                    "if (c) { r = &y; } else { x = 2; } return *r; }",
        "write_through": "fn g(): i32 { var o: i32? = null; let r = &mut o; *r = 1; return o ?? 0; }",
        "rejected": REJECTED.split(";", 1)[1].replace(" fn main() {}", ""),
        # slice 3 (D159): copies share regions through a branch and a loop, then a fixpoint read.
        "copies": "fn g(c: bool): i32 { var x: i32 = 0; var y: i32 = 1; var r: &i32 = &x; "
                  "var s: &i32 = &y; while (c) { if (c) { s = r; } else { r = s; } r = &y; } "
                  "return *s + *r; }",
        "parameter": "fn g(p: &i32): i32 { return *p; }",  # initial versions carry references
    }

    def run_check(self, text, crosscheck):
        root = Path(tempfile.mkdtemp(prefix="shadow-", dir=WORK))
        source = root / "main.cx"
        source.write_text(text, encoding="utf-8")
        env = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_")}
        if crosscheck:
            env |= {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1", "CRUX_INTERNAL_LIVENESS_WORK": "1"}
        return subprocess.run([str(COMPILER), "check", str(source)], capture_output=True, text=True,
                              encoding="utf-8", env=env, cwd=root, timeout=120)

    def test_crosscheck_agrees(self):
        cases = {name: "module shadow; " + body + " fn main() {}" for name, body in self.SAMPLES.items()}
        cases |= {shape: "module shadow; " + body for shape, body in borrow_shapes.scaling_probes(3).items()}
        for name, text in cases.items():
            with self.subTest(case=name):
                plain, checked = self.run_check(text, False), self.run_check(text, True)
                self.assertNotIn("E9000", checked.stdout + checked.stderr)
                self.assertEqual(plain.returncode, checked.returncode, checked.stdout + checked.stderr)
                # every case's sparse body ran the D410 dense oracle pass (not just printed a line)
                oracle = [int(n) for n in re.findall(r"^forward-work .* oracle_runs=(\d+)", checked.stderr, re.M)]
                self.assertTrue(oracle and sum(oracle) > 0, checked.stderr)
        self.assertNotEqual(self.run_check(cases["rejected"], True).returncode, 0)

    def test_static_defs(self):
        # sp6h (sp6 §7, D166): CROSSCHECK checks every step's writes (less deaths) against its
        # static-defs row, under the dense oracle and the sparse engine. One program per step
        # kind: Simple (binding / assign / indirect / defer / call through &mut), Close, ArmExpr,
        # Return, and the branches (if, if let, while, match). FAULT=static_m drops M (slot
        # class + call reach): the indirect write then misses -> E9000.
        cases = {
            "simple": "fn add(p: &mut i32, v: i32) { *p = *p + v; } fn g(): i32 { var x: i32 = 1; "
                      "x = 2; let y: i32 = x; discard y; var z: i32 = 0; defer add(&mut z, 1); return x; }",
            "indirect": "fn g(c: bool): i32 { var o: i32? = null; var q: i32? = 5; var r = &mut o; "
                        "if (c) { r = &mut q; } *r = null; return o ?? 0; }",
            "call": "fn add(p: &mut i32, v: i32) { *p = *p + v; } fn g(): i32 { var x: i32 = 1; "
                    "var r = &mut x; add(r, 2); return x; }",
            "close": "fn g(): i32 { var x: i32 = 1; { let a: i32 = 2; let r: &i32 = &x; x = a; } return x; }",
            "arms": "fn add(p: &mut i32, v: i32) { *p = *p + v; } enum E { a, b, } fn g(e: E): i32 { "
                    "var t: i32 = 0; match e { .a => add(&mut t, 1), .b => { t = 2; }, } return t; }",
            # sp6j slice 2: `*q` of a Result observes r's result obligation (a write through q).
            "deref_result": "enum E { bad, } fn g(): i32 { let r: Result<i32, E> = ok(42); let q = &r; "
                            "let s = *q; return match s { ok(n) => n, err(_) => 0, }; }",
            # sp6k: the same read through a field of a referenced struct, auto-deref and explicit.
            "field_result": "enum E { bad, } struct H { r: Result<i32, E>; } fn g(): i32 { "
                            "let h = H { r: ok(42) }; let q = &h; let s = q.r; "
                            "return match s { ok(n) => n, err(_) => 0, }; }",
            "deref_field_result": "enum E { bad, } struct H { r: Result<i32, E>; } fn g(): i32 { "
                                  "let h = H { r: ok(42) }; let q = &h; let s = (*q).r; "
                                  "return match s { ok(n) => n, err(_) => 0, }; }",
            # HX1.2: a write through a reborrow of a `&mut` parameter's referent writes the
            # parameter's root (its referent places are rooted at it); old binary E9000 on each.
            "param_reborrow": "fn g(e: &mut i32): i32 { let n = &mut *e; *n = 1; return 0; }",
            "param_field": "struct S { n: i32; } fn g(e: &mut S): i32 { let n = &mut e.n; *n += 1; return 0; }",
            "param_match": "enum E { none, data { n: i32 }, } fn g(e: &mut E): i32 { "
                           "match e { .none => {} .data { n } => { *n += 1; } } return 0; }",
            # HX1.2: a view (`&mut b[..]`, the `for (x in &mut b)` form) points into its base,
            # and a place through a raw pointer roots at the pointer; old binary E9000 on each.
            "view_for": "fn g(): i32 { var b: i32[2] = [1, 1]; for (x in &mut b) { *x = 2; } return b[0]; }",
            "raw_reborrow": "struct P { x: u32; } fn g(): i32 { var v = P { x: 1 }; let p = &raw mut v; "
                            "unsafe { let m = &mut *p; m.x = 40; } return 0; }",
            "branches": "fn g(c: bool): i32 { var o: i32? = 3; var t: i32 = 0; if let v = o { t = v; } "
                        "while (c) { t = t + 1; if (t > 3) { break; } } return t; }",
        }
        sparse = {}
        for name, body in cases.items():
            text = "module defs; " + body + " fn main() {}"
            for extra in (DENSE, sparse):
                with self.subTest(case=name, sparse=bool(extra)):
                    run = self.run_check_env(text, extra)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                    self.assertNotIn("E9000", run.stdout + run.stderr)
                    rows = re.findall(r"^forward-work g .* static_defs=(\d+)", run.stderr, re.M)
                    self.assertTrue(rows and int(rows[0]) > 0, run.stderr)
        text = "module defs; " + cases["indirect"] + " fn main() {}"
        for extra in (DENSE, sparse):
            with self.subTest(fault="static_m", sparse=bool(extra)):
                run = self.run_check_env(text, extra | {"CRUX_INTERNAL_BORROW_SPARSE_FAULT": "static_m"})
                self.assertIn("static defs miss", run.stdout + run.stderr)

    def run_check_env(self, text, extra):
        root = Path(tempfile.mkdtemp(prefix="defs-", dir=WORK))
        source = root / "main.cx"
        source.write_text(text, encoding="utf-8")
        env = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_")}
        env |= {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1", "CRUX_INTERNAL_LIVENESS_WORK": "1"} | extra
        return subprocess.run([str(COMPILER), "check", str(source)], capture_output=True, text=True,
                              encoding="utf-8", env=env, cwd=root, timeout=120)


class SeamTests(unittest.TestCase):
    """sp4 (D156): rule code reaches a flow state only through borrow_view.hpp's methods."""

    # State's members (pre-sp4 field names and the view's private ones); a method call `x.held()` is fine.
    MEMBER = re.compile(r"\.(?:storage|borrowers_?|pending_?|held_?|deferred_?|touched_?|held_results_?|reachable_?)"
                        r"\b(?!\()|\blocals\(\)")

    def test_borrow_seam(self):
        source = (ROOT / "src" / "borrowing.cpp").read_text(encoding="utf-8")
        self.assertIn("using State = borrow_view::Dense<StateTraits>;", source)
        self.assertNotRegex(source, r"\bstruct State\b|\bclass State\b")
        hits = [f"borrowing.cpp:{n}: {line.strip()}" for n, line in enumerate(source.splitlines(), 1)
                if self.MEMBER.search(line.split("//")[0])]
        self.assertEqual(hits, [], "State member use outside borrow_view.hpp")
        view = (ROOT / "src" / "borrow_view.hpp").read_text(encoding="utf-8")
        private = view[view.index("  private:"):]
        for member in ("Locals storage;", "Ids borrowers_;", "std::vector<Held> held_;", "bool reachable_"):
            self.assertIn(member, private)


class FactsTests(unittest.TestCase):
    """R3d.5 (D260): the borrow export seam. Every engine fills borrow_facts.hpp at its move / loan
    points; sp6 keeps these hooks (editor-r3d.md Notes `### R3d.5`)."""

    PROGRAM = ("module facts;\nstruct Item {\n    value: i32;\n}\nfn take(item: own Item): i32 {\n"
               "    return item.value;\n}\nfn main(): i32 {\n    var n: i32 = 1;\n    let r = &n;\n"
               "    let a = *r;\n    let w = &mut n;\n    *w = 2;\n    let x = new Item { value: 3 };\n"
               "    return a + take(move x);\n}\n")

    def check(self, text, env_extra=None):
        root = Path(tempfile.mkdtemp(prefix="facts-", dir=WORK))
        source = root / "main.cx"
        source.write_text(text, encoding="utf-8", newline="\n")
        env = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_")}
        env |= {"CRUX_INTERNAL_BORROW_FACTS": str(root / "facts.jsonl")} | (env_extra or {})
        run = subprocess.run([str(COMPILER), "check", str(source), "--format", "json"], capture_output=True,
                             text=True, encoding="utf-8", env=env, cwd=root, timeout=120)
        facts = [json.loads(line) for line in (root / "facts.jsonl").read_text(encoding="utf-8").splitlines()]
        return run, facts

    @staticmethod
    def spelled(text, facts, kind, field):
        return [(text[f[field][0]:f[field][1]], f.get("mut")) for f in facts if f["kind"] == kind]

    def test_move_and_loan_facts(self):
        text = self.PROGRAM
        run, facts = self.check(text)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(self.spelled(text, facts, "move", "site"), [("move x", None)])
        self.assertEqual(self.spelled(text, facts, "move", "value"), [("x", None)])
        loans = self.spelled(text, facts, "loan", "taken")
        self.assertIn(("&n", False), loans)
        self.assertIn(("&mut n", True), loans)
        # R3d.6 (D282): `live` = the reads of a holder carrying the loan (`*r` after `let r = &n`).
        live = {text[f["taken"][0]:f["taken"][1]]: f["live"] for f in facts if f["kind"] == "loan"}
        self.assertEqual(live["&n"], 1)

    def test_facts_same_under_sparse_crosscheck(self):
        # sp6 contract: the sparse engine (default since sp6j), with and without CROSSCHECK, reports
        # the same facts as the dense oracle.
        strip = lambda facts: [{k: v for k, v in f.items() if k != "file"} for f in facts]  # noqa: E731
        plain = strip(self.check(self.PROGRAM, {"CRUX_INTERNAL_BORROW_DENSE": "1"})[1])
        self.assertTrue(plain)
        # sp6e3 slice 3 carry: the D410 oracle pass restores returned_origins and leaves the exit
        # memo (it throws E9000 if the dense pass wrote it), so SPARSE + CROSSCHECK keeps the facts.
        for env in ({}, {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1"}):
            with self.subTest(env=env):
                self.assertEqual(plain, strip(self.check(self.PROGRAM, env)[1]))
        # D182: a sparse reject replayed dense drops the sparse run's facts; the replay's stay.
        dense = strip(self.check(TWO_ERRORS, {"CRUX_INTERNAL_BORROW_DENSE": "1"})[1])
        self.assertTrue(dense)
        self.assertEqual(dense, strip(self.check(TWO_ERRORS, {})[1]))

    def test_replay_drops_sparse_uses(self):
        # D182: the sparse run reads `*r` past dense's first error (`n = 2`); the replay drops that
        # holder read too, so `live` of `&n` matches dense (0, not 1).
        text = TWO_ERRORS.replace("n = 2; ", "n = 2; let d = *r; ")
        strip = lambda facts: [{k: v for k, v in f.items() if k != "file"} for f in facts]  # noqa: E731
        dense = strip(self.check(text, {"CRUX_INTERNAL_BORROW_DENSE": "1"})[1])
        live = [f["live"] for f in dense if f["kind"] == "loan" and text[f["taken"][0]:f["taken"][1]] == "&n"]
        self.assertEqual(live, [0])
        self.assertEqual(dense, strip(self.check(text, {})[1]))

    def test_moved_here_note(self):
        cases = {
            "E0201": "    let x = new Item { value: 3 };\n    let c = take(move x);\n    return c + take(move x);\n",
            "E0203": ("    let x = new Item { value: 3 };\n    var c: i32 = 0;\n    if (c == 0) {\n"
                      "        c = take(move x);\n    }\n    return c + take(move x);\n"),
        }
        head = "module facts;\nstruct Item {\n    value: i32;\n}\nfn take(item: own Item): i32 {\n" \
               "    return item.value;\n}\nfn main(): i32 {\n"
        for code, body in cases.items():
            with self.subTest(code=code):
                text = head + body + "}\n"
                run, facts = self.check(text)
                diagnostics = json.loads(run.stdout)["diagnostics"]
                self.assertEqual([d["code"] for d in diagnostics], [code], run.stdout)
                related = diagnostics[0]["related"]
                self.assertEqual([r["message"] for r in related], ["moved here"])
                first = text.index("move x")
                self.assertEqual(related[0]["span"]["start_byte"], first, related)
                # Facts stop at the error but keep the move that caused it.
                self.assertIn(first, [f["site"][0] for f in facts if f["kind"] == "move"])

    def test_hooks_stay_in_the_engine(self):
        # sp6 contract: the dense engine's hook points (the sparse engine must add the same).
        source = (ROOT / "src" / "borrowing.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "borrow_facts.hpp"', source)
        self.assertEqual(source.count("record_move(source, e.span, e.args[0]->span);"), 2)  # whole + field
        self.assertEqual(source.count("record_loan(source, loan.span, loan.mut);"), 1)      # add_loan
        self.assertIn("record_loan_use(source, loan.span, loan.mut, e.span);", source)    # holder read (D282)
        self.assertIn("fail_local_moved(", source)                                        # E0201 / E0203 note
        self.assertIn("BorrowFacts* facts) {", source)                                    # check_borrows sink


if __name__ == "__main__":
    unittest.main()
