"""scripts/std_callsite_fix.py rewrites (SO.2 fix 2 / fix 5)."""
import contextlib
import io
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "scripts"))
import std_callsite_fix  # noqa: E402


class CallsiteFixTests(unittest.TestCase):
    def test_byte_index(self):
        text = "let c = src.bytes()[i + a[0]]; let r = src.bytes()[0..2]; src.bytes()[k] = 1;"
        new, count = std_callsite_fix.fix_byte(text)
        self.assertEqual(count, 1)
        self.assertEqual(new, "let c = src.byte(i + a[0]); let r = src.bytes()[0..2]; "
                              "src.bytes()[k] = 1;")

    def test_unbalanced_byte_index_is_skipped_with_a_warning(self):
        # old: IndexError past the end of text
        text = "let a = s.bytes()[1];\nlet b = s.bytes()[i + 1;\n"
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            new, count = std_callsite_fix.fix_byte(text)
        self.assertEqual(count, 1)
        self.assertEqual(new, "let a = s.byte(1);\nlet b = s.bytes()[i + 1;\n")
        self.assertIn("unbalanced '.bytes()[' at line 2", err.getvalue())

    def test_char_literal(self):
        self.assertEqual(std_callsite_fix.fix_char("x == '-' as u8"), ("x == b'-'", 1))


if __name__ == "__main__":
    unittest.main()
