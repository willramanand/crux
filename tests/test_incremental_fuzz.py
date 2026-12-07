"""scripts/incremental_fuzz.py replay (P1c 16): a regression entry replays its own sequence.
The build and the comparison are stubbed (no crux runs): a fault is injected at the 4th op of every
sequence, so a sequence fails exactly when its drawn op count is >= 4. Sequences are found under
--max-ops 6, saved, then replayed under --max-ops 4: the replay must use the recorded max_ops, show
the same op list, and fail again; an entry whose recorded ops are tampered must fail as diverged.
Usage: test_incremental_fuzz.py WORK [unittest args]"""
import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest

if "CLYNX_STD_CACHE" not in os.environ and "CRUX_STD_CACHE" not in os.environ:
    os.environ["CLYNX_STD_CACHE"] = "off"

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import incremental_fuzz  # noqa: E402

WORK = None
FAIL_AT = 5  # compare() call 1 = the cold build, call k = op k - 1: the 4th op fails
calls = 0


def stub_build(crux, app, timings):
    (app / ".crux").mkdir(exist_ok=True)  # the sequence moves it aside for the clean build
    return {"crux_exit": 0}


def stub_compare(incremental, clean, expected, failing=False):
    global calls
    calls += 1
    return ["injected fault"] if calls == FAIL_AT else []


real_build = incremental_fuzz.build
real_compare = incremental_fuzz.compare
real_run_sequence = incremental_fuzz.run_sequence


def counting_run_sequence(*args):
    global calls
    calls = 0
    return real_run_sequence(*args)


def fuzz(work, *argv):
    out, err = io.StringIO(), io.StringIO()
    incremental_fuzz.build, incremental_fuzz.compare = stub_build, stub_compare
    incremental_fuzz.run_sequence = counting_run_sequence
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = incremental_fuzz.main(["--crux", __file__, "--work", str(work), "--size", "10k", "--lines", "1500",
                                        "--modules", "5", *argv])
    finally:
        incremental_fuzz.build, incremental_fuzz.compare = real_build, real_compare
        incremental_fuzz.run_sequence = real_run_sequence
    return rc, err.getvalue()


class Replay(unittest.TestCase):
    def test_replay_uses_recorded_max_ops(self):
        work = Path(WORK) if WORK else Path(tempfile.mkdtemp(prefix="fuzz-replay-"))
        saved = work / "regressions.json"
        saved.unlink(missing_ok=True)
        rc, _ = fuzz(work, "--sequences", "24", "--max-ops", "6", "--regressions", str(saved))
        self.assertEqual(rc, 1)
        entries = json.loads(saved.read_text())
        self.assertGreater(len(entries), 1)
        for entry in entries:
            self.assertEqual(entry["max_ops"], 6)
            self.assertEqual(len(entry["ops"]), 4)  # stopped by the fault at the 4th op

        rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
        self.assertEqual(rc, 1)
        self.assertEqual(err.count("FAILED after"), len(entries))  # every entry reproduces its failure
        for entry in entries:
            self.assertIn(f"seed {entry['seed']} sequence {entry['sequence']} FAILED after {entry['ops']}", err)
        self.assertNotIn("diverged", err)

        # Old behaviour (the replay's own --max-ops, 4): the op count differs for some entry. Shown by
        # drawing the count the way run_sequence does.
        redrawn = [1 + incremental_fuzz.Rng(entry["seed"] * 1_000_003 + entry["sequence"]).below(4)
                   for entry in entries]
        self.assertTrue(any(count != len(entry["ops"]) or count < 4 for count, entry in zip(redrawn, entries)))

        entries[0]["ops"] = entries[0]["ops"][:-1] + ["touch nothing.cx"]
        saved.write_text(json.dumps(entries))
        rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
        self.assertEqual(rc, 1)
        self.assertEqual(err.count("replay diverged"), 1)

    def test_annotations_overlay_runs_all_ops(self):
        work = Path(WORK) if WORK else Path(tempfile.mkdtemp(prefix="fuzz-ann-"))
        saved = work / "ann-regressions.json"
        saved.unlink(missing_ok=True)
        rc, _ = fuzz(work, "--sequences", "8", "--max-ops", "6", "--annotations", "--regressions", str(saved))
        self.assertEqual(rc, 1)
        entries = json.loads(saved.read_text())
        self.assertTrue(any(entry.get("annotations") for entry in entries))
        self.assertTrue(any(op.startswith("annotations ") for entry in entries for op in entry["ops"]))
        rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
        self.assertEqual(rc, 1)
        self.assertNotIn("diverged", err)
        run_dir = work / "run"
        provider_texts = [p.read_text() for p in (run_dir / "app" / "src").glob("*.cx")]
        self.assertTrue(any("pub struct ATag" in t and "pub struct AnnRec" in t for t in provider_texts))
        main_text = (run_dir / "app" / "src" / "main.cx").read_text()
        self.assertIn("fn ann_check<T: meta::Record>(): u64", main_text)

    def test_daemon_mode_live_parity(self):
        # Phase 4A M3: live differential fuzzing comparing --daemon incremental builds against
        # clean --no-daemon builds across gen/keep/touch/import/drop/generic/flag/conform ops.
        exe = ".exe" if os.name == "nt" else ""
        candidates = []
        if WORK:
            candidates.append(Path(WORK).resolve().parent / ("crux" + exe))
        candidates.append(ROOT / "build-release" / ("crux" + exe))
        candidates.append(ROOT / "build" / ("crux" + exe))
        crux = next((p for p in candidates if p.is_file()), None)
        if crux is None:
            self.skipTest("crux binary not found beside WORK or build-release")
        work = (Path(WORK) / "daemon-fuzz") if WORK else Path(tempfile.mkdtemp(prefix="fuzz-daemon-"))
        work.mkdir(parents=True, exist_ok=True)
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = incremental_fuzz.main([
                "--crux", str(crux),
                "--work", str(work),
                "--seed", "7",
                "--sequences", "2",
                "--max-ops", "4",
                "--size", "10k",
                "--lines", "400",
                "--modules", "5",
                "--generic",
                "--flags",
                "--conform",
                "--daemon",
            ])
        self.assertEqual(rc, 0, out.getvalue() + "\n" + err.getvalue())
        self.assertIn("0 failed", out.getvalue())


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        WORK = sys.argv.pop(1)
    unittest.main()
