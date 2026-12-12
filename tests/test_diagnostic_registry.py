"""Guard the authoritative diagnostic registry and compiler/runtime messages."""
import importlib.util
import json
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

    def test_json_schema_accepts_registered_codes(self):
        schema = json.loads((ROOT / "docs" / "diagnostics.schema.json").read_text(encoding="utf-8"))
        pattern = schema["$defs"]["diagnostic"]["properties"]["code"]["pattern"]
        entries = registry.entries((ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8"))
        for code, _, _ in entries:
            self.assertRegex(code, pattern)
        self.assertNotRegex("F123", pattern)

    def test_duplicate_malformed_missing(self):
        row = 'DIAGNOSTIC(E0123, "test message", "3")\n'
        with self.assertRaisesRegex(ValueError, "duplicate E0123"):
            list(registry.entries(row * 2))
        with self.assertRaisesRegex(ValueError, "malformed entry"):
            list(registry.entries(row.replace("E0123", "E123")))
        self.assertEqual(uncovered({"E0123"}, 'source.fail("E0124", "test", span);'), {"E0124"})


# Ignore comments and character literals. Keep adjacent ordinary C++ strings together
# so wrapping a long message does not evade the check.
TOKEN = re.compile(
    r"""//[^\n]* | /\*.*?\*/ | '(?:\\.|[^'\\\n])'
        | R"(\w*)\((.*?)\)\1"
        | "((?:\\.|[^"\\\n])*)"
    """, re.S | re.X)
INTERNAL = re.compile(
    r"\b(?:D-?(?:[A-Z]+[.-]?)?\d+|(?:RF?|H|L|G|A|B|SA\.|PF|UA\.)\d+[a-z]?(?:[.-]\d+[a-z]?)*"
    r"|M\d{1,2}[a-z]?)\b")
MANGLED = re.compile(r"\$closure\d+|\$env\b|\$(?:op|gen)\b")


def leaks(source):
    pending = ""
    end = 0
    for token in TOKEN.finditer(source):
        if source[end:token.start()].strip():
            pending = ""
        end = token.end()
        piece = token[2] if token[2] is not None else token[3]
        if piece is None:
            continue
        pending += piece
        # Standalone pieces construct compiler identities. A sentence containing
        # one of those names would expose that identity to readers.
        if match := INTERNAL.search(pending) or (
                pending not in {"$env", "$env.", "$op", "$gen"} and MANGLED.search(pending)):
            yield source.count("\n", 0, token.start()) + 1, match[0]
            pending = ""


class MessageLint(unittest.TestCase):
    def test_internal_notes_stay_out_of_strings(self):
        found = []
        for path, source in sources():
            # The capabilities protocol has published checkpoint keys and a stage label.
            if path.as_posix() == "src/main.cpp":
                source = source.replace(r'\"stage\":\"M0/M1/M2 partial\"', "")
                source = re.sub(r'\\"M3[abc]\\":', "", source)
            for line, name in leaks(source):
                found.append(f"{path}:{line}: {name}")
        entries = (ROOT / "src" / "diagnostic_index.inc").read_text(encoding="utf-8")
        for code, meaning, _ in registry.entries(entries):
            if match := INTERNAL.search(meaning) or MANGLED.search(meaning):
                found.append(f"diagnostic_index.inc: {code}: {match[0]}")
        if found:
            self.fail(f"{len(found)} internal identifiers in literals:\n" + "\n".join(found))

    def test_message_controls(self):
        for name in ("$closure7$env", "fn$op", "gen$gen", "$env"):
            self.assertTrue(list(leaks(f'fail("unexpected {name}");')), name)
        for name in ("D1088", "D-C59", "D-H4.5", "D-GX.79", "R9", "R4d", "SA.7", "H3.4b", "M1"):
            self.assertTrue(list(leaks(f'fail("unsupported ({name})");')), name)
        self.assertTrue(list(leaks('fail("unsupported (D" /* note */ "1088)");')))
        self.assertTrue(list(leaks('fail(R"text(see D601)text");')))
        self.assertFalse(list(leaks('suffix = "$op"; env = "$env.";')))
        self.assertFalse(list(leaks('// D456\n/* "R9" */ fail("P0001");')))


if __name__ == "__main__":
    unittest.main()
