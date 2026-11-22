"""GE.0 game-dev ergonomics corpus runner (docs/architecture/game-ergonomics.md).

Usage: test_ergonomics.py CRUXC WORK_DIR [CLANG]

For every pattern directory under tests/ergonomics/:
  - crux.cx must build and its program must exit 0 (each one checks its own result);
  - natural.cx, when present, must still fail `cruxc check` with the first diagnostic code
    recorded on the `natural-fails: EXXXX` line of NOTES.md. A GE.1-3 fix that makes the
    natural version build flips this to a failure on purpose: promote natural.cx to crux.cx,
    re-score the pattern in the doc, and drop the line;
  - c.c is syntax-checked with CLANG when given (rust.rs is reference text only, no rustc in CI).
"""

import json
import pathlib
import re
import shutil
import subprocess
import sys

CORPUS = pathlib.Path(__file__).resolve().parent / "ergonomics"
NATURAL_LINE = re.compile(r"^natural-fails: (E\d{4})\s*$", re.MULTILINE)


def check_pattern(cruxc, work, clang, pattern):
    problems = []
    notes_path = pattern / "NOTES.md"
    notes = notes_path.read_text(encoding="utf-8") if notes_path.exists() else ""
    if not notes:
        problems.append("missing NOTES.md")
    for twin in ("crux.cx", "rust.rs", "c.c"):
        if not (pattern / twin).exists():
            problems.append(f"missing {twin}")
    if problems:
        return problems

    exe = work / f"{pattern.name}.exe"
    built = subprocess.run([cruxc, "build", str(pattern / "crux.cx"), "-o", str(exe)],
                           capture_output=True, text=True, cwd=work)
    if built.returncode != 0:
        problems.append(f"crux.cx does not build:\n{built.stdout}{built.stderr}")
    else:
        ran = subprocess.run([str(exe)], capture_output=True, text=True, cwd=work)
        if ran.returncode != 0:
            problems.append(f"crux.cx program exited {ran.returncode}")

    expected = NATURAL_LINE.findall(notes)
    natural = pattern / "natural.cx"
    if natural.exists() != bool(expected):
        problems.append("natural.cx and the NOTES.md `natural-fails:` line must come together")
    elif natural.exists():
        checked = subprocess.run([cruxc, "check", str(natural), "--format", "json"],
                                 capture_output=True, text=True, cwd=work)
        try:
            codes = [d.get("code") for d in json.loads(checked.stdout).get("diagnostics", [])]
        except json.JSONDecodeError:
            codes = []
        if checked.returncode == 0 and not codes:
            problems.append(f"natural.cx now passes check (expected {expected[0]}): promote it, re-score")
        elif not codes or codes[0] != expected[0]:
            problems.append(f"natural.cx first diagnostic {codes[:1]} != recorded {expected[0]}")

    if clang:
        syntax = subprocess.run([clang, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                                 str(pattern / "c.c")], capture_output=True, text=True)
        if syntax.returncode != 0:
            problems.append(f"c.c: {syntax.stderr.strip()}")
    return problems


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cruxc = sys.argv[1]
    work = pathlib.Path(sys.argv[2])
    clang = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else shutil.which("clang")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    patterns = sorted(p for p in CORPUS.iterdir() if p.is_dir())
    failed = 0
    naturals = 0
    for pattern in patterns:
        problems = check_pattern(cruxc, work, clang, pattern)
        naturals += (pattern / "natural.cx").exists()
        for problem in problems:
            print(f"FAIL {pattern.name}: {problem}")
        failed += bool(problems)
    print(f"ergonomics: {len(patterns) - failed}/{len(patterns)} patterns ok, "
          f"{naturals} natural versions still failing as recorded, c twins "
          f"{'checked' if clang else 'skipped (no clang)'}")
    return 1 if failed or not patterns else 0


if __name__ == "__main__":
    sys.exit(main())
