"""Lexer / parser fixtures with recorded diagnostics (L0.4).

    python -I tests/test_syntax_fixtures.py <cruxc> [--record]

Each .cx under tests/syntax_fixtures/{lex,parse}/ is checked (`cruxc check <file> --format json`);
its status and every diagnostic's code and primary byte span must equal the line recorded in
tests/syntax_fixtures/expected.txt:

    <rel path> <status> [<code>@<start>..<end> ...]

The fixtures came from the retired two-frontend differential harness (scripts/frontend_diff.py),
where the C++ and the Clynx lexer / parser had to agree on them; the record is that agreed result.
--record rewrites expected.txt (the commit says why).
"""
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent / "syntax_fixtures"
EXPECTED = HERE / "expected.txt"


def verdict(cruxc, path):
    result = subprocess.run([cruxc, "check", str(path), "--format", "json"], capture_output=True,
                            text=True, encoding="utf-8", timeout=120)
    if not 0 <= result.returncode < 0x80000000 or not result.stdout.strip():
        return f"crash exit {result.returncode}: {result.stderr.strip()[:200]}"
    data = json.loads(result.stdout)
    parts = [data["status"]]
    for diagnostic in data["diagnostics"]:
        span = diagnostic["primary_span"]
        parts.append(f'{diagnostic["code"]}@{span["start_byte"]}..{span["end_byte"]}')
    return " ".join(parts)


def main():
    if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "--record"):
        print(__doc__, file=sys.stderr)
        return 2
    cruxc = sys.argv[1]
    files = sorted(p for p in HERE.rglob("*.cx"))
    got = {p.relative_to(HERE).as_posix(): verdict(cruxc, p) for p in files}
    if len(sys.argv) == 3:
        EXPECTED.write_text("".join(f"{rel} {v}\n" for rel, v in got.items()), encoding="utf-8",
                            newline="\n")
        print(f"syntax fixtures: recorded {len(got)}")
        return 0
    want = {}
    for line in EXPECTED.read_text(encoding="utf-8").splitlines():
        rel, _, rest = line.partition(" ")
        want[rel] = rest
    failures = 0
    for rel in sorted(set(want) | set(got)):
        if want.get(rel) != got.get(rel):
            failures += 1
            print(f"FAIL {rel}: want {want.get(rel)!r}, got {got.get(rel)!r}")
    print(f"syntax fixtures: {len(got)} checked, {failures} failures")
    return 1 if failures or not got else 0


if __name__ == "__main__":
    sys.exit(main())
