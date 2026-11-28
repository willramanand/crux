"""scripts/check_cpp.py tidy_files: every failing source is reported, not just the first, and the
gate still fails (h2-6c review row), serially and with a parallel pool (T2, D-T2.1). A fake
clang-tidy fails on sources named `bad*` and leaves one marker file per source it saw.
Usage: test_check_cpp.py WORK [unittest args]"""
import contextlib
import io
from pathlib import Path
import shutil
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
WORK = Path(sys.argv[1]).resolve()
sys.argv[1:] = sys.argv[2:]
sys.path.insert(0, str(ROOT / "scripts"))
import check_cpp  # noqa: E402

FAKE_TIDY = ("import pathlib, sys\n"
             "source = pathlib.Path(sys.argv[1])\n"
             "pathlib.Path(sys.argv[3]).joinpath('seen-' + source.name).write_text('x')\n"
             "print('diag for ' + source.name)\n"
             "sys.exit(1 if source.name.startswith('bad') else 0)\n")


class TidyFiles(unittest.TestCase):
    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        (WORK / "src").mkdir(parents=True)
        (WORK / "build").mkdir()
        self.fake = WORK / "fake_tidy.py"
        self.fake.write_text(FAKE_TIDY, encoding="utf-8")

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)

    def sources(self, names, sizes=None):
        paths = [WORK / "src" / name for name in names]
        for index, path in enumerate(paths):
            path.write_text("int x;\n" * (sizes[index] if sizes else 1), encoding="utf-8")
        return paths

    def tidy(self, names, jobs=1, sizes=None):
        """Runs tidy_files; returns its stdout (the Checking lines + each file's buffered output)."""
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                check_cpp.tidy_files([sys.executable, "-I", str(self.fake)], self.sources(names, sizes),
                                     WORK / "build", None, root=WORK, jobs=jobs)
        finally:
            self.output = out.getvalue()
        return self.output

    def seen(self):
        return sorted(path.name[len("seen-"):] for path in (WORK / "build").glob("seen-*"))

    def checking(self):
        return [line[len("Checking src/"):].replace("\\", "/") for line in self.output.splitlines()
                if line.startswith("Checking ")]

    def test_reports_every_failing_file(self):
        names = ["a.cpp", "bad_one.cpp", "b.cpp", "bad_two.cpp", "c.cpp"]
        with self.assertRaises(RuntimeError) as raised:
            self.tidy(names)
        message = str(raised.exception)
        self.assertIn("clang-tidy failed in 2 file(s)", message)
        self.assertIn("src/bad_one.cpp", message)
        self.assertIn("src/bad_two.cpp", message)
        self.assertNotIn("src/a.cpp", message)
        # The run continued past the first failure; equal sizes keep the given order.
        self.assertEqual(self.seen(), sorted(names))
        self.assertEqual(self.checking(), names)

    def test_clean_run_passes(self):
        self.tidy(["a.cpp", "b.cpp"])
        self.assertEqual(self.seen(), ["a.cpp", "b.cpp"])

    def test_parallel_failure_still_fails_naming_every_file(self):
        names = [f"ok{i}.cpp" for i in range(6)] + ["bad_one.cpp", "bad_two.cpp", "bad_three.cpp"]
        with self.assertRaises(RuntimeError) as raised:
            self.tidy(names, jobs=4)
        message = str(raised.exception)
        self.assertIn("clang-tidy failed in 3 file(s)", message)
        for name in ("bad_one.cpp", "bad_two.cpp", "bad_three.cpp"):
            self.assertIn(f"src/{name}", message)
        self.assertNotIn("ok0.cpp", message)
        self.assertEqual(self.seen(), sorted(names))
        self.assertEqual(sorted(self.checking()), sorted(names))

    def test_parallel_largest_first_output_whole_per_file(self):
        names = ["small.cpp", "huge.cpp", "mid.cpp"]
        self.tidy(names, jobs=3, sizes=[1, 50, 10])
        self.assertEqual(self.checking(), ["huge.cpp", "mid.cpp", "small.cpp"])
        # Each file's own output follows its Checking line (buffered, never interleaved).
        lines = self.output.splitlines()
        for name in names:
            at = lines.index(f"Checking {Path('src') / name}")
            self.assertEqual(lines[at + 1], f"diag for {name}")

    def test_default_jobs_env(self):
        old = check_cpp.os.environ.get("CRUX_TIDY_JOBS")
        try:
            check_cpp.os.environ["CRUX_TIDY_JOBS"] = "3"
            self.assertEqual(check_cpp.default_tidy_jobs(), 3)
            check_cpp.os.environ["CRUX_TIDY_JOBS"] = "0"
            with self.assertRaises(RuntimeError):
                check_cpp.default_tidy_jobs()
            del check_cpp.os.environ["CRUX_TIDY_JOBS"]
            self.assertGreaterEqual(check_cpp.default_tidy_jobs(), 1)
        finally:
            if old is None:
                check_cpp.os.environ.pop("CRUX_TIDY_JOBS", None)
            else:
                check_cpp.os.environ["CRUX_TIDY_JOBS"] = old


if __name__ == "__main__":
    unittest.main()
