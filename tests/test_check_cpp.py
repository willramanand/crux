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
from unittest import mock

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

    def test_generates_missing_configurations(self):
        build = WORK / "build"
        (build / "CMakeCache.txt").write_text(
            "CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release;RelWithDebInfo\n", encoding="utf-8")
        existing = build / "generated/Debug/build_id.hpp"
        existing.parent.mkdir(parents=True)
        existing.touch()

        def generate(command, cwd):
            self.assertEqual(command, ["cmake", "--build", str(build), "--target",
                                       "generated/Release/build_id.hpp", "generated/RelWithDebInfo/build_id.hpp"])
            for name in command[4:]:
                (build / name).parent.mkdir(parents=True)
                (build / name).touch()
            return check_cpp.subprocess.CompletedProcess(command, 0)

        with mock.patch.object(check_cpp.shutil, "which", return_value="cmake"), \
                mock.patch.object(check_cpp.subprocess, "run", side_effect=generate) as run:
            check_cpp.ensure_generated(build)
            # The CMake tidy and quality targets prepare every header. A nested
            # invocation would run a second build inside the first one.
            check_cpp.ensure_generated(build)
            run.assert_called_once()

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


class ChangedScope(unittest.TestCase):
    """changed_scope (step / pre-push tidy scope): a build-flag change anywhere (nested CMakeLists.txt,
    any *.cmake) widens the scope to every source; a plain source change keeps it to that source."""

    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        for name in ("src/a.cpp", "src/b.cpp", "scripts/flags.cmake", "tools/x/CMakeLists.txt", "docs/x.md"):
            (WORK / name).parent.mkdir(parents=True, exist_ok=True)
            (WORK / name).write_text("// v1\n", encoding="utf-8")
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "base")
        self.base = self.git("rev-parse", "HEAD").strip()
        self.sources = [WORK / "src" / "a.cpp", WORK / "src" / "b.cpp"]

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)

    def git(self, *args):
        return check_cpp.subprocess.check_output(["git", *args], cwd=WORK, text=True)

    def scope_after(self, name):
        (WORK / name).write_text("// v2\n", encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            return check_cpp.changed_scope(self.sources, self.base, root=WORK)

    def test_cmake_module_is_global(self):
        self.assertEqual(self.scope_after("scripts/flags.cmake"), self.sources)

    def test_nested_cmakelists_is_global(self):
        self.assertEqual(self.scope_after("tools/x/CMakeLists.txt"), self.sources)

    def test_source_change_stays_scoped(self):
        self.assertEqual(self.scope_after("src/a.cpp"), [WORK / "src" / "a.cpp"])

    def test_unrelated_change_selects_nothing(self):
        self.assertEqual(self.scope_after("docs/x.md"), [])


if __name__ == "__main__":
    unittest.main()
