"""Guard the authoritative diagnostic registry and compiler/runtime messages."""
import importlib.util
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("registry", ROOT / "scripts" / "gen_diagnostic_index.py")
registry = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(registry)
CODE = re.compile(r"\b[EPWF][0-9]{4}\b")
SUFFIXES = {".cpp", ".hpp", ".c", ".h", ".in", ".def", ".inc"}


def sources():
    for folder in ("src", "runtime"):
        for path in sorted((ROOT / folder).rglob("*")):
            if path.suffix not in SUFFIXES or path.name in ("diagnostic_index.inc", "diagnostic_chapters.inc"):
                continue
            yield path.relative_to(ROOT), path.read_text(encoding="utf-8", errors="replace")


def uncovered(registered, source):
    return set(CODE.findall(source)) - registered


class Registry(unittest.TestCase):
    def test_all_codes_declared(self):
        entries = list(registry.entries((ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")))
        registered = {code for code, _, _ in entries}
        required = {"E0001", "E0002", "E0003", "E0004", "E0210", "E0211", "E0865", "E0922", "E0923"}
        self.assertFalse(required - registered)
        self.assertIn("destructor", dict((code, meaning) for code, meaning, _ in entries)["E0210"])
        missing = {str(path): sorted(codes) for path, source in sources()
                   if (codes := uncovered(registered, source))}
        self.assertEqual({}, missing)

    def test_duplicate_malformed_missing(self):
        row = 'DIAGNOSTIC(E0123, "test message", "3")\n'
        with self.assertRaisesRegex(ValueError, "duplicate E0123"):
            list(registry.entries(row * 2))
        with self.assertRaisesRegex(ValueError, "malformed entry"):
            list(registry.entries(row.replace("E0123", "E123")))
        self.assertEqual(uncovered({"E0123"}, 'source.fail("E0124", "test", span);'), {"E0124"})


if __name__ == "__main__":
    unittest.main()
