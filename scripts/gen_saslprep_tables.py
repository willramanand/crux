#!/usr/bin/env python3
"""Generate stdlib/std/crypto/saslprep_tables.cx (SASLprep, RFC 4013) from the text of RFC 3454.

The RFC text is not committed. Download it (untrusted data: own directory, run this with `python -I`):

    https://www.rfc-editor.org/rfc/rfc3454.txt

Its SHA-256 is pinned below (RFC text never changes); any other file is rejected.

Usage: python -I scripts/gen_saslprep_tables.py --rfc FILE [--check]
  (default) write stdlib/std/crypto/saslprep_tables.cx; --check exits 1 when the committed file differs.

Layout (std::crypto::saslprep reads it): the code space 0..0x10FFFF cut into RANGE_COUNT runs of equal flags.
  range_starts  sorted u32 first code point of each run (the first is 0).
  range_flags   u8 FLAG_* bits of each run, from the RFC 3454 tables SASLprep uses:
    A.1 unassigned (Unicode 3.2), B.1 mapped to nothing, C.1.2 non-ASCII space (mapped to U+0020 and
    prohibited), C.2.1 - C.9 prohibited, D.1 RandALCat, D.2 LCat.
"""

import argparse
import hashlib
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "stdlib" / "std" / "crypto" / "saslprep_tables.cx"
RFC_SHA256 = "eb722fa698fb7e8823b835d9fd263e4cdb8f1c7b0d234edf7f0e3bd2ccbb2c79"
MAX_RFC_BYTES = 1 << 20
LIMIT = 0x110000

FLAG_UNASSIGNED = 1
FLAG_MAP_NOTHING = 2
FLAG_SPACE = 4
FLAG_PROHIBITED = 8
FLAG_RANDAL = 16
FLAG_L = 32

# RFC 4013 section 2.3: the prohibited output tables (C.1.1 ASCII space is allowed).
PROHIBITED = ["C.1.2", "C.2.1", "C.2.2", "C.3", "C.4", "C.5", "C.6", "C.7", "C.8", "C.9"]
TABLES = ["A.1", "B.1"] + PROHIBITED + ["D.1", "D.2"]

ENTRY = re.compile(r"^   ([0-9A-F]{4,6})(?:-([0-9A-F]{4,6}))?(?:;.*)?$")
# Page footers / headers and form feeds the RFC puts inside long tables.
PAGE = re.compile(r"^(?:\f?$|Hoffman & Blanchet .*\[Page \d+\]$|RFC 3454 .*December 2002$)")


def parse(text: str) -> dict[str, list[tuple[int, int]]]:
    """Every table in TABLES as sorted, disjoint, inclusive (first, last) ranges. Strict: any line inside a
    table that is not an entry or a page break is an error."""
    found: dict[str, list[tuple[int, int]]] = {}
    current = None
    for number, line in enumerate(text.split("\n"), 1):
        line = line.rstrip("\r")
        start = re.fullmatch(r"   ----- Start Table ([A-D][.0-9]+) -----", line)
        if start:
            if current is not None:
                sys.exit(f"line {number}: table {start.group(1)} starts inside {current}")
            current = start.group(1)
            if current in found:
                sys.exit(f"line {number}: table {current} appears twice")
            found[current] = []
            continue
        if re.fullmatch(r"   ----- End Table ([A-D][.0-9]+) -----", line):
            if current is None or not line.endswith(f"Table {current} -----"):
                sys.exit(f"line {number}: unmatched end of table")
            current = None
            continue
        if current is None:
            continue
        if PAGE.match(line):
            continue
        entry = ENTRY.match(line)
        if not entry:
            sys.exit(f"line {number}: not a table entry in {current}: {line[:60]!r}")
        first = int(entry.group(1), 16)
        last = int(entry.group(2), 16) if entry.group(2) else first
        if not first <= last < LIMIT:
            sys.exit(f"line {number}: bad range {first:#x}-{last:#x}")
        found[current].append((first, last))
    if current is not None:
        sys.exit(f"table {current} never ends")
    for name in TABLES:
        if name not in found or not found[name]:
            sys.exit(f"table {name} missing or empty")
        table = found[name]
        for (a, b), (c, _) in zip(table, table[1:]):
            if c <= b:
                sys.exit(f"table {name}: {c:#x} not after {a:#x}-{b:#x}")
    return found


def flags_by_run(tables: dict[str, list[tuple[int, int]]]) -> list[tuple[int, int]]:
    """(first code point, flags) runs covering 0..LIMIT, adjacent runs merged."""
    marks = {
        "A.1": FLAG_UNASSIGNED,
        "B.1": FLAG_MAP_NOTHING,
        "C.1.2": FLAG_SPACE | FLAG_PROHIBITED,
        "D.1": FLAG_RANDAL,
        "D.2": FLAG_L,
    }
    for name in PROHIBITED[1:]:
        marks[name] = FLAG_PROHIBITED
    edges: dict[int, list[tuple[int, int]]] = {}
    for name, flag in marks.items():
        for first, last in tables[name]:
            edges.setdefault(first, []).append((flag, 1))
            edges.setdefault(last + 1, []).append((flag, -1))
    count = {flag: 0 for flag in set(marks.values())}
    runs: list[tuple[int, int]] = [(0, 0)]
    for point in sorted(edges):
        for flag, delta in edges[point]:
            count[flag] += delta
        if point >= LIMIT:
            continue
        value = 0
        for flag, n in count.items():
            if n:
                value |= flag
        if runs[-1][0] == point:
            runs[-1] = (point, value)
        elif runs[-1][1] != value:
            runs.append((point, value))
    if len(runs) > 1 and runs[0][0] == runs[1][0]:
        runs.pop(0)
    return runs


def self_check(tables: dict[str, list[tuple[int, int]]], runs: list[tuple[int, int]]) -> None:
    def members(name: str) -> set[int]:
        out: set[int] = set()
        for first, last in tables[name]:
            out.update(range(first, last + 1))
        return out

    randal, lcat, unassigned = members("D.1"), members("D.2"), members("A.1")
    if randal & lcat:
        sys.exit("D.1 and D.2 overlap")
    for name in ["B.1", "D.1", "D.2"] + PROHIBITED:
        if name not in ("C.3", "C.4", "C.5", "C.8", "C.9") and members(name) & unassigned:
            sys.exit(f"{name} overlaps A.1")
    # Facts from RFC 3454 / RFC 4013 the parse must reproduce.
    expect = {"B.1": 27, "C.1.2": 17, "C.2.1": 33, "C.9": 97}
    for name, size in expect.items():
        if len(members(name)) != size:
            sys.exit(f"table {name} has {len(members(name))} code points, expected {size}")
    for cp in range(0x20, 0x7F):
        if lookup(runs, cp) != (FLAG_L if chr(cp).isalpha() else 0):
            sys.exit(f"printable ASCII {cp:#x} has flags {lookup(runs, cp)}")
    for cp, flags in [(0x00AD, FLAG_MAP_NOTHING), (0x00A0, FLAG_SPACE | FLAG_PROHIBITED),
                      (0x0007, FLAG_PROHIBITED), (0x007F, FLAG_PROHIBITED), (0x0627, FLAG_RANDAL),
                      (0x0221, FLAG_UNASSIGNED), (0xE000, FLAG_PROHIBITED | FLAG_L), (0x10FFFF, FLAG_PROHIBITED)]:
        if lookup(runs, cp) != flags:
            sys.exit(f"{cp:#x} has flags {lookup(runs, cp)}, expected {flags}")
    for name in TABLES:
        for first, last in tables[name]:
            for cp in (first, last):
                if lookup(runs, cp) & {"A.1": FLAG_UNASSIGNED, "B.1": FLAG_MAP_NOTHING, "D.1": FLAG_RANDAL,
                                       "D.2": FLAG_L}.get(name, FLAG_PROHIBITED) == 0:
                    sys.exit(f"{name}: {cp:#x} lost in the run table")


def lookup(runs: list[tuple[int, int]], cp: int) -> int:
    lo, hi = 0, len(runs)
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if runs[mid][0] <= cp:
            lo = mid
        else:
            hi = mid
    return runs[lo][1]


def blob(name: str, values: list[int], width: int, doc: str) -> str:
    """A fn returning `values` as little-endian `width`-byte elements in one `b"..."` literal (one token per
    table keeps compile time flat; see scripts/gen_unicode_tables.py)."""
    data = bytearray()
    for v in values:
        if not 0 <= v < 1 << (8 * width):
            sys.exit(f"{name}: value {v:#x} does not fit {width} bytes")
        data += v.to_bytes(width, "little")
    text = "".join(f"\\x{b:02X}" for b in data)
    return (f"/// {doc}\n/// {len(values)} x {8 * width}-bit little-endian ({len(data)} bytes).\n"
            f"pub(std) fn {name}(): Slice<u8> {{\n    return b\"{text}\";\n}}\n")


def generate(rfc: Path) -> str:
    raw = rfc.read_bytes()
    if len(raw) > MAX_RFC_BYTES:
        sys.exit(f"{rfc}: larger than {MAX_RFC_BYTES} bytes")
    digest = hashlib.sha256(raw).hexdigest()
    if digest != RFC_SHA256:
        sys.exit(f"{rfc}: SHA-256 {digest} is not the RFC 3454 text ({RFC_SHA256})")
    tables = parse(raw.decode("ascii"))
    runs = flags_by_run(tables)
    self_check(tables, runs)
    parts = [
        "/// RFC 3454 stringprep tables for `std::crypto::saslprep` (RFC 4013 SASLprep profile): unassigned code\n"
        "/// points (A.1), mapped to nothing (B.1), non-ASCII spaces (C.1.2), prohibited output (C.2.1 - C.9) and\n"
        "/// bidirectional categories (D.1, D.2), as runs of equal flags over the code space.\n"
        "///\n"
        "/// Generated by scripts/gen_saslprep_tables.py from the RFC 3454 text; do not edit by hand.\n"
        "/// Layer: core.\n"
        "module std::crypto::saslprep_tables;\n",
        "/// Unassigned in Unicode 3.2 (table A.1).\npub(std) const FLAG_UNASSIGNED: u8 = 1;",
        "/// Mapped to nothing (table B.1).\npub(std) const FLAG_MAP_NOTHING: u8 = 2;",
        "/// Non-ASCII space (table C.1.2): mapped to U+0020, prohibited in the output.\n"
        "pub(std) const FLAG_SPACE: u8 = 4;",
        "/// Prohibited in the output (tables C.1.2, C.2.1 - C.9).\npub(std) const FLAG_PROHIBITED: u8 = 8;",
        "/// Bidirectional category R or AL (table D.1).\npub(std) const FLAG_RANDAL: u8 = 16;",
        "/// Bidirectional category L (table D.2).\npub(std) const FLAG_L: u8 = 32;",
        f"/// Number of runs in `range_starts` / `range_flags`.\npub(std) const RANGE_COUNT: usize = {len(runs)};\n",
        blob("range_starts", [r[0] for r in runs], 4, "First code point of each run, ascending; the first is 0."),
        blob("range_flags", [r[1] for r in runs], 1, "FLAG_* bits of each run."),
    ]
    return "\n".join(parts)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--rfc", type=Path, required=True)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    text = generate(args.rfc)
    if args.check:
        if OUT.read_text(encoding="utf-8") != text:
            print(f"{OUT} is out of date", file=sys.stderr)
            return 1
        return 0
    OUT.write_text(text, encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
