"""`crux explain` (D263) + the generated diagnostic index in sync with manual chapter 13.
Usage: test_explain.py CRUX [unittest args]"""
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
CRUX = ""


def explain(*args):
    return subprocess.run([CRUX, "explain", *args], capture_output=True, text=True, timeout=60)


class ExplainTests(unittest.TestCase):
    def test_index_row_and_chapter_section(self):
        result = explain("E0202")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("E0202: access conflicts with a live loan", result.stdout)
        self.assertIn("chapter 6, Borrowing and `from`", result.stdout)
        self.assertIn("docs/manual/06-borrowing.md#", result.stdout)
        self.assertIn("chapter 7", result.stdout)

    def test_code_is_case_insensitive_and_runtime_codes_work(self):
        self.assertEqual(explain("e0202").stdout, explain("E0202").stdout)
        self.assertIn("P0006: runtime: index out of bounds", explain("P0006").stdout)

    def test_code_without_a_chapter_points_at_the_index(self):
        result = explain("E0001")
        self.assertEqual(result.returncode, 0)
        self.assertIn("13-diagnostics.md#code-index", result.stdout)

    def test_unknown_code_and_usage(self):
        unknown = explain("E9999")
        self.assertEqual(unknown.returncode, 1)
        self.assertIn("unknown code 'E9999'", unknown.stderr)
        self.assertEqual(unknown.stdout, "")
        self.assertEqual(explain().returncode, 2)
        self.assertEqual(explain("E0202", "E0201").returncode, 2)

    def test_every_manual_code_explains(self):
        table = (ROOT / "docs" / "manual" / "13-diagnostics.md").read_text(encoding="utf-8")
        codes = re.findall(r"^\| `([EWP]\d{4})` \|", table, re.M)
        self.assertGreater(len(codes), 40)
        for code in codes:
            with self.subTest(code=code):
                self.assertEqual(explain(code).returncode, 0)

    def test_generated_index_is_in_sync(self):
        result = subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "gen_diagnostic_index.py"),
                                 "--check"], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    CRUX = sys.argv.pop(1)
    unittest.main()
