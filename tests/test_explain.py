"""`crux explain` (D263) + the generated diagnostic index in sync with manual chapter 13.
Usage: test_explain.py CRUX [unittest args]"""
from pathlib import Path
import importlib.util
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

    def test_unsafe_codes_point_at_chapter_14(self):
        # c-unsafe-ed (H2.5 ch. 14): every unsafe code cites ch. 14. D776: a raw view carries its
        # bytes' loans, so its escape is the generic E0204 (no ch. 14 E0902 any more).
        for code, anchor in [("E0830", "unsafe-blocks-and-functions"),
                             ("E0836", "raw-pointers"), ("P0008", "unsafe-checks")]:
            out = explain(code).stdout
            self.assertIn("14-unsafe-raw-memory.md#" + anchor, out, code)

    def test_formatter_refusal(self):
        result = explain("f0001")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("F0001: formatter", result.stdout)
        self.assertIn("02-toolchain.md#crux-fmt", result.stdout)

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

    def test_long_argument_is_unknown_and_echo_is_bounded(self):
        # R3d phase end security review: caller input, echoed at most 16 characters.
        long = explain("E0202" + "x" * 20000)
        self.assertEqual(long.returncode, 1)
        self.assertIn("unknown code 'E0202xxxxxxxxxxx...'", long.stderr)
        self.assertLess(len(long.stderr), 300)

    def test_every_manual_code_explains(self):
        table = (ROOT / "docs" / "manual" / "13-diagnostics.md").read_text(encoding="utf-8")
        codes = re.findall(r"^\| `([EWPF]\d{4})` \|", table, re.M)
        self.assertGreater(len(codes), 40)
        for code in codes:
            with self.subTest(code=code):
                self.assertEqual(explain(code).returncode, 0)

    def test_generator_picks_section_anchor_and_slug(self):
        spec = importlib.util.spec_from_file_location("gen_diagnostic_index",
                                                      ROOT / "scripts" / "gen_diagnostic_index.py")
        gen = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gen)
        manual = ROOT / "docs" / "manual"
        self.assertEqual(gen.slug("`--target` and `capabilities`"), "--target-and-capabilities")
        self.assertEqual(gen.slug("Destructors: `drop fn`"), "destructors-drop-fn")
        self.assertEqual(gen.chapter_info(manual, "06-borrowing.md", "E0202"),
                         ("Borrowing and `from`", "Loans end at the last use", "loans-end-at-the-last-use"))
        self.assertEqual(gen.chapter_info(manual, "03-types.md", "E0004"),
                         ("Types and numeric checks", "`bool` and comparisons", "bool-and-comparisons"))
        # Linked from the index but not shown under a `##` section: no section, no anchor.
        self.assertEqual(gen.chapter_info(manual, "02-toolchain.md", "E0005"), ("The toolchain", "", ""))

    def test_generated_index_is_in_sync(self):
        result = subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "gen_diagnostic_index.py"),
                                 "--check"], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    CRUX = sys.argv.pop(1)
    unittest.main()
