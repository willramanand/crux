"""scripts/check_cpp.py tidy_files: every failing source is reported, not just the first, and the
gate still fails (h2-6c review row). A fake clang-tidy fails on sources named `bad*`.
Usage: test_check_cpp.py WORK [unittest args]"""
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
             "pathlib.Path(sys.argv[3]).joinpath('seen.txt').open('a').write(sys.argv[1] + '\\n')\n"
             "sys.exit(1 if pathlib.Path(sys.argv[1]).name.startswith('bad') else 0)\n")


class TidyFiles(unittest.TestCase):
    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        (WORK / "src").mkdir(parents=True)
        (WORK / "build").mkdir()
        self.fake = WORK / "fake_tidy.py"
        self.fake.write_text(FAKE_TIDY, encoding="utf-8")

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)

    def sources(self, names):
        paths = [WORK / "src" / name for name in names]
        for path in paths:
            path.write_text("int x;\n", encoding="utf-8")
        return paths

    def tidy(self, names):
        check_cpp.tidy_files([sys.executable, "-I", str(self.fake)], self.sources(names),
                             WORK / "build", None, root=WORK)

    def seen(self):
        return [Path(line).name for line in
                (WORK / "build" / "seen.txt").read_text(encoding="utf-8").splitlines()]

    def test_reports_every_failing_file(self):
        names = ["a.cpp", "bad_one.cpp", "b.cpp", "bad_two.cpp", "c.cpp"]
        with self.assertRaises(RuntimeError) as raised:
            self.tidy(names)
        message = str(raised.exception)
        self.assertIn("clang-tidy failed in 2 file(s)", message)
        self.assertIn("src/bad_one.cpp", message)
        self.assertIn("src/bad_two.cpp", message)
        self.assertNotIn("src/a.cpp", message)
        # The run continued past the first failure.
        self.assertEqual(self.seen(), names)

    def test_clean_run_passes(self):
        self.tidy(["a.cpp", "b.cpp"])
        self.assertEqual(self.seen(), ["a.cpp", "b.cpp"])


if __name__ == "__main__":
    unittest.main()
