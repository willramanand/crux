#!/usr/bin/env python3
"""Check docs/hardening-debt.md for unresolved lines (HX1.1, docs/architecture/hx1-hardening.md).

Line format: `- [ ] <area> | <what> | <file:line or doc section> | <step that deferred it>`.
- Area = first field, minus a leading `( .. )` note (e.g. `(done r4c-c2e: ..) docs` -> `docs`).
- Resolved = `[x]`, or the last field ends `-> <allowed>` (an open ROADMAP row the line was moved to).

Usage:
  python scripts/debt_check.py [--area a,b] [--allow X,Y] [--file path] [--list] [--self-test]

No --area = every area. `--area all` means the literal area `all` (the cross-cutting tag), not every area.
Output: one line per unresolved item (`L<n> <area> | <what, cut>`) unless --summary, then counts per area.
Exit 0 = nothing unresolved in the chosen areas, 1 = unresolved lines, 2 = usage / file error, a requested
--area with no lines at all (a typo must not pass as "nothing open"), or an --area list that names no area
(`--area ","`, blanks).
"""

import argparse
import re
import sys
from pathlib import Path

# Allowed destinations (hx1-hardening.md section 2). A `*` entry also takes a sub-row id (H9 -> H9.2, R5d -> R5d.3).
ALLOWED = ["HX2", "HX3", "P2", "R6b*", "H9*", "H4.2c", "H4.4", "R8.8", "GE.3", "R5d*", "R5e*", "PK*", "N", "user call"]

ITEM = re.compile(r"^- \[( |x|X)\] (.*)$")


def StripLeadingNote(text):
    """Drop one balanced `( .. )` at the start of the text (the note may hold `|`, backticks, nested parens)."""
    text = text.lstrip()
    if not text.startswith("("):
        return text
    depth = 0
    for i, ch in enumerate(text):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return text[i + 1:].lstrip()
    return text  # unbalanced: keep as is


def AllowedRegex(allowed):
    parts = []
    for name in allowed:
        name = name.strip()
        if not name:
            continue
        if name.endswith("*"):
            parts.append(re.escape(name[:-1]) + r"(?:[.\w-]*)")
        else:
            parts.append(re.escape(name))
    # Optional backticks / trailing punctuation around the destination.
    return re.compile(r"->\s*`?(?:" + "|".join(parts) + r")`?\s*[.)]?\s*$")


def ParseLine(line):
    """-> (done, area, fields) for a debt item line, or None."""
    m = ITEM.match(line.rstrip("\n"))
    if not m:
        return None
    done = m.group(1) in ("x", "X")
    body = StripLeadingNote(m.group(2))
    fields = [f.strip() for f in body.split("|")]
    area = fields[0].split()[0] if fields[0].split() else ""
    return done, area, fields


def Resolved(done, fields, allowed_re):
    return done or bool(allowed_re.search(fields[-1]))


def Check(lines, areas, allowed_re):
    """-> list of (line number, area, what) unresolved, plus per-area counts {area: [open, total]}."""
    open_items = []
    counts = {}
    in_fence = False
    for n, line in enumerate(lines, 1):
        if line.lstrip().startswith("```"):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        parsed = ParseLine(line)
        if not parsed:
            continue
        done, area, fields = parsed
        if areas is not None and area not in areas:
            continue
        c = counts.setdefault(area, [0, 0])
        c[1] += 1
        if not Resolved(done, fields, allowed_re):
            c[0] += 1
            what = fields[1] if len(fields) > 1 else fields[0]
            open_items.append((n, area, what))
    return open_items, counts


def MissingAreas(areas, counts):
    """Requested areas that matched no line (sorted)."""
    return sorted(a for a in (areas or ()) if a not in counts)


def ParseAreas(arg):
    """`--area` value -> set of areas, None when the flag is absent, or "" for an empty list (`,` / blanks)."""
    if arg is None:
        return None
    areas = {a.strip() for a in arg.split(",") if a.strip()}
    return areas if areas else ""


def SelfTest():
    allowed_re = AllowedRegex(ALLOWED)
    sample = [
        "# Hardening debt",
        "`- [ ] <area> | <what> | <file:line> | <step>`.",  # format line, not an item
        "- [ ] borrow | open line | src/borrowing.cpp | HX",  # 3: open
        "- [x] borrow | done line | src/borrowing.cpp | HX",
        "- [ ] perf | moved | x.cpp | R8.5 -> P2",
        "- [ ] perf | moved with sub-row | x.cpp | R8.5 -> H9.2",
        "- [ ] perf | moved backticked | x.cpp | R8.5 -> `user call`",
        "- [ ] all | moved to HX1 is still open | gates.ps1 | H1.7 -> HX1",  # 8: open (HX1 not a destination)
        "- [ ] (fixed s1-fmt-7: a | b) fmt-cx | note with pipe | tools/fmt | S1",  # 9: open, area fmt-cx
        "- [x] (done: `a (nested) b`) docs | ticked with note | d.md | D3",
        "```",
        "- [ ] fenced | example inside a code fence | x | y",
        "```",
        "- [ ] tests | arrow mid-field -> P2 then more | t.py | HX",  # 14: open (arrow not at end)
        "- [ ] tests | prefix trap | t.py | -> P2x",  # 15: open (P2x is not P2)
    ]
    open_items, counts = Check(sample, None, allowed_re)
    got = [(n, a) for n, a, _ in open_items]
    want = [(3, "borrow"), (8, "all"), (9, "fmt-cx"), (14, "tests"), (15, "tests")]
    assert got == want, f"open items {got} != {want}"
    assert counts["perf"] == [0, 3], counts["perf"]
    assert counts["docs"] == [0, 1], counts["docs"]
    assert "fenced" not in counts, counts
    only, _ = Check(sample, {"all", "tests"}, allowed_re)
    assert [n for n, _, _ in only] == [8, 14, 15], only
    none, counts2 = Check(sample, {"nosuch"}, allowed_re)
    assert none == [] and counts2 == {}, (none, counts2)
    assert MissingAreas({"all", "nosuch"}, counts) == ["nosuch"]
    assert MissingAreas({"all", "tests"}, counts) == []
    assert MissingAreas(None, counts) == []
    extra = AllowedRegex(ALLOWED + ["HX1"])
    only2, _ = Check(sample, {"all"}, extra)
    assert only2 == [], only2
    assert StripLeadingNote("(unbalanced x") == "(unbalanced x"
    # An empty --area list must be a usage error, not a 0/0 pass.
    assert ParseAreas(None) is None
    assert ParseAreas(",") == "" and ParseAreas("") == "" and ParseAreas(" , ") == ""
    assert ParseAreas("borrow, tests") == {"borrow", "tests"}
    print("debt_check self-test: PASS")
    return 0


def Main(argv):
    ap = argparse.ArgumentParser(description="Unresolved lines in docs/hardening-debt.md")
    ap.add_argument("--area", help="comma list of areas (exact first-field tags); default every area")
    ap.add_argument("--allow", help="comma list of extra allowed `-> <dest>` ids (a trailing * takes sub-rows)")
    ap.add_argument("--file", help="debt file (default <repo>/docs/hardening-debt.md)")
    ap.add_argument("--summary", action="store_true", help="per-area open / total counts instead of the line list")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)
    if args.self_test:
        return SelfTest()
    path = Path(args.file) if args.file else Path(__file__).resolve().parent.parent / "docs" / "hardening-debt.md"
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as e:
        print(f"debt_check: cannot read {path}: {e}", file=sys.stderr)
        return 2
    areas = ParseAreas(args.area)
    if areas == "":
        print("debt_check: --area names no area (empty list)", file=sys.stderr)
        return 2
    allowed = ALLOWED + ([a for a in args.allow.split(",")] if args.allow else [])
    open_items, counts = Check(lines, areas, AllowedRegex(allowed))
    missing = MissingAreas(areas, counts)
    if missing:
        print(f"debt_check: no lines for area {','.join(missing)} (typo?)", file=sys.stderr)
        return 2
    if args.summary:
        for area in sorted(counts, key=lambda a: (-counts[a][0], a)):
            o, t = counts[area]
            print(f"{area}: {o} open / {t}")
    else:
        for n, area, what in open_items:
            print(f"L{n} {area} | {what[:120]}")
    total = sum(t for _, t in counts.values())
    print(f"debt_check: {len(open_items)} open of {total} lines" + (f" in {','.join(sorted(areas))}" if areas else ""))
    return 1 if open_items else 0


if __name__ == "__main__":
    sys.exit(Main(sys.argv[1:]))
