#!/usr/bin/env python3
"""Generate stdlib/std/string/unicode_tables.cx (Unicode normalization data) from the UCD.

The UCD sources are not committed. Download them (untrusted data: own directory, run this with `python -I`):

    https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt
    https://www.unicode.org/Public/16.0.0/ucd/CompositionExclusions.txt
    https://www.unicode.org/Public/16.0.0/ucd/DerivedNormalizationProps.txt
    https://www.unicode.org/Public/16.0.0/ucd/NormalizationTest.txt   (only for --test-fixture)

Usage: python -I scripts/gen_unicode_tables.py --ucd DIR [--check] [--test-fixture]
  (default) write stdlib/std/string/unicode_tables.cx; --check exits 1 when the committed file differs;
  --test-fixture also writes tests/fixtures/unicode/NormalizationTest-16.0.0.txt.gz (deterministic gzip).

Layout (std::string::unicode reads it). Each table is a fn returning one `b"..."` literal of little-endian
elements: one token per table keeps compile time flat (array literals cost ~4 s per 86K elements).
  prop_*    two-stage table code point -> property id (u8 / u8); prop_ccc / prop_flags per id (canonical combining
            class, quick-check bits FLAG_*). Code points >= PROP_LIMIT have id 0 (ccc 0, every quick check Yes).
  decomp_*  two-stage table code point -> u16 offset into decomp_pool (0 = no decomposition). The pool holds
            UTF-16: pool[off] = canonical length | compat length << 4 (code units), then the full canonical
            decomposition, then the full compatibility decomposition when it differs (length 0 = same as
            canonical). Both are fully recursive. Hangul syllables are algorithmic and not in the tables.
  compose_* sorted u64 keys (first << 21 | second) -> u32 primary composite, Hangul excluded.
"""
import argparse
import gzip
import io
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "stdlib" / "std" / "string" / "unicode_tables.cx"
FIXTURE = ROOT / "tests" / "fixtures" / "unicode" / "NormalizationTest-16.0.0.txt.gz"
VERSION = "16.0.0"

FLAG_NFD_NO = 1
FLAG_NFKD_NO = 2
FLAG_NFC_NO = 4
FLAG_NFC_MAYBE = 8
FLAG_NFKC_NO = 16
FLAG_NFKC_MAYBE = 32

S_BASE, S_COUNT = 0xAC00, 11172


def read(ucd: Path, name: str) -> str:
    text = (ucd / name).read_text(encoding="utf-8")
    first = text.splitlines()[0]
    if VERSION not in first:
        sys.exit(f"{name}: expected UCD {VERSION}, header is {first!r}")
    return text


def ranges(text: str):
    """(first, last, fields) per data line of a UCD property file."""
    for line in text.splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        fields = [f.strip() for f in line.split(";")]
        span = fields[0].split("..")
        first = int(span[0], 16)
        last = int(span[-1], 16)
        if not (0 <= first <= last <= 0x10FFFF):
            sys.exit(f"bad range {fields[0]!r}")
        yield first, last, fields[1:]


def load(ucd: Path):
    ccc: dict[int, int] = {}
    raw: dict[int, tuple[bool, list[int]]] = {}
    # UnicodeData.txt has no version header; the other files' headers pin the UCD version.
    for line in (ucd / "UnicodeData.txt").read_text(encoding="utf-8").splitlines():
        f = line.split(";")
        if len(f) != 15:
            sys.exit(f"UnicodeData.txt: bad line {line!r}")
        cp = int(f[0], 16)
        if not 0 <= cp <= 0x10FFFF:
            sys.exit(f"UnicodeData.txt: bad code point {f[0]!r}")
        value = int(f[3])
        if not 0 <= value <= 254:
            sys.exit(f"UnicodeData.txt: bad ccc {f[3]!r}")
        if value:
            ccc[cp] = value
        if f[5]:
            parts = f[5].split()
            compat = parts[0].startswith("<")
            if compat:
                parts = parts[1:]
            raw[cp] = (compat, [int(p, 16) for p in parts])

    qc: dict[str, dict[int, str]] = {"NFD_QC": {}, "NFKD_QC": {}, "NFC_QC": {}, "NFKC_QC": {}}
    excluded: set[int] = set()
    for first, last, fields in ranges(read(ucd, "DerivedNormalizationProps.txt")):
        prop = fields[0]
        if prop in qc:
            for cp in range(first, last + 1):
                qc[prop][cp] = fields[1]
        elif prop == "Full_Composition_Exclusion":
            excluded.update(range(first, last + 1))

    # Cross-check Full_Composition_Exclusion = CompositionExclusions.txt + singletons + non-starter decompositions.
    derived = set()
    for first, last, _ in ranges(read(ucd, "CompositionExclusions.txt")):
        derived.update(range(first, last + 1))
    for cp, (compat, parts) in raw.items():
        if compat:
            continue
        if len(parts) == 1 or ccc.get(cp, 0) != 0 or ccc.get(parts[0], 0) != 0:
            derived.add(cp)
    if derived != excluded:
        sys.exit(f"Full_Composition_Exclusion mismatch: {sorted(derived ^ excluded)[:10]}")
    return ccc, raw, qc, excluded


def full(raw, cp: int, compat: bool) -> list[int]:
    entry = raw.get(cp)
    if entry is None or (entry[0] and not compat):
        return [cp]
    out: list[int] = []
    for part in entry[1]:
        out += full(raw, part, compat)
    return out


def utf16(cps: list[int]) -> list[int]:
    out = []
    for cp in cps:
        if cp > 0xFFFF:
            cp -= 0x10000
            out += [0xD800 | (cp >> 10), 0xDC00 | (cp & 0x3FF)]
        else:
            out.append(cp)
    return out


def two_stage(values: list[int], limit: int):
    """Best (shift, index, blocks) for values[0:limit] by total bytes."""
    best = None
    for shift in range(3, 10):
        size = 1 << shift
        top = (limit + size - 1) // size * size
        padded = values[:top] + [0] * (top - len(values[:top]))
        seen: dict[tuple, int] = {}
        index, blocks = [], []
        for start in range(0, top, size):
            block = tuple(padded[start:start + size])
            if block not in seen:
                seen[block] = len(seen)
                blocks += block
            index.append(seen[block])
        elem = 1 if max(blocks) < 256 else 2
        cost = len(index) * (1 if len(seen) <= 256 else 2) + len(blocks) * elem
        if best is None or cost < best[0]:
            best = (cost, shift, index, blocks)
    return best[1], best[2], best[3]


def blob(name: str, values: list[int], width: int, doc: str) -> str:
    """A fn returning `values` as little-endian `width`-byte elements in one `b"..."` literal.

    One byte-string token per table instead of an array literal with one expression per element: the compiler
    lexes it in microseconds (an 86K-element array literal costs seconds of compile time).
    """
    data = bytearray()
    for v in values:
        if not 0 <= v < 1 << (8 * width):
            sys.exit(f"{name}: value {v:#x} does not fit {width} bytes")
        data += v.to_bytes(width, "little")
    text = "".join(f"\\x{b:02X}" for b in data)
    return (f"/// {doc}\n/// {len(values)} x {8 * width}-bit little-endian ({len(data)} bytes).\n"
            f"pub(std) fn {name}(): Slice<u8> {{\n    return b\"{text}\";\n}}\n")


def generate(ucd: Path) -> str:
    ccc, raw, qc, excluded = load(ucd)

    flag_of = {
        ("NFD_QC", "N"): FLAG_NFD_NO, ("NFKD_QC", "N"): FLAG_NFKD_NO,
        ("NFC_QC", "N"): FLAG_NFC_NO, ("NFC_QC", "M"): FLAG_NFC_MAYBE,
        ("NFKC_QC", "N"): FLAG_NFKC_NO, ("NFKC_QC", "M"): FLAG_NFKC_MAYBE,
    }
    flags: dict[int, int] = {}
    for prop, table in qc.items():
        for cp, value in table.items():
            if (prop, value) not in flag_of:
                sys.exit(f"unexpected {prop}={value} at {cp:04X}")
            flags[cp] = flags.get(cp, 0) | flag_of[(prop, value)]

    # Consistency the runtime relies on: NFD_QC = N iff a canonical decomposition (or Hangul syllable);
    # NFKD_QC = N iff any decomposition (or Hangul).
    for cp in range(0x110000):
        hangul = S_BASE <= cp < S_BASE + S_COUNT
        canon = hangul or (cp in raw and not raw[cp][0])
        anyd = hangul or cp in raw
        if bool(flags.get(cp, 0) & FLAG_NFD_NO) != canon or bool(flags.get(cp, 0) & FLAG_NFKD_NO) != anyd:
            sys.exit(f"QC / decomposition mismatch at {cp:04X}")

    # Property ids.
    combos: dict[tuple[int, int], int] = {(0, 0): 0}
    prop_values = [0] * 0x110000
    for cp in set(ccc) | set(flags):
        key = (ccc.get(cp, 0), flags.get(cp, 0))
        prop_values[cp] = combos.setdefault(key, len(combos))
    if len(combos) > 255:
        sys.exit("too many property combinations for u8 ids")
    prop_limit = max(cp for cp in range(0x110000) if prop_values[cp]) + 1

    # Decomposition pool.
    pool = [0]
    decomp_values = [0] * 0x110000
    for cp in sorted(raw):
        canon = full(raw, cp, False) if not raw[cp][0] else []
        compat = full(raw, cp, True)
        c16 = utf16(canon)
        k16 = [] if canon == compat else utf16(compat)
        if len(c16) > 15 or len(k16) > 0xFFF:
            sys.exit(f"decomposition too long at {cp:04X}")
        decomp_values[cp] = len(pool)
        pool.append(len(c16) | len(k16) << 4)
        pool += c16 + k16
        if any(S_BASE <= c < S_BASE + S_COUNT for c in canon + compat if c != cp):
            sys.exit(f"decomposition of {cp:04X} holds a Hangul syllable (runtime does not recurse)")
    if len(pool) > 0xFFFF:
        sys.exit("decomposition pool exceeds u16 offsets")
    decomp_limit = max(raw) + 1

    # Primary composites.
    pairs = []
    for cp, (compat, parts) in raw.items():
        if compat or cp in excluded:
            continue
        if len(parts) != 2:
            sys.exit(f"non-excluded canonical decomposition of length {len(parts)} at {cp:04X}")
        pairs.append((parts[0] << 21 | parts[1], cp))
    pairs.sort()

    p_shift, p_index, p_blocks = two_stage(prop_values, prop_limit)
    d_shift, d_index, d_blocks = two_stage(decomp_values, decomp_limit)
    ids = sorted(combos.items(), key=lambda kv: kv[1])

    out = [
        f"/// Unicode {VERSION} normalization data for `std::string::unicode` (UAX #15): canonical combining",
        "/// classes, quick-check properties, full decompositions and primary composites.",
        "///",
        "/// Generated by scripts/gen_unicode_tables.py from the UCD; do not edit by hand.",
        "/// Layer: core.",
        "module std::string::unicode_tables;",
        "",
        f"/// `NFD_QC = No`.",
        f"pub(std) const FLAG_NFD_NO: u8 = {FLAG_NFD_NO};",
        f"/// `NFKD_QC = No`.",
        f"pub(std) const FLAG_NFKD_NO: u8 = {FLAG_NFKD_NO};",
        f"/// `NFC_QC = No`.",
        f"pub(std) const FLAG_NFC_NO: u8 = {FLAG_NFC_NO};",
        f"/// `NFC_QC = Maybe`.",
        f"pub(std) const FLAG_NFC_MAYBE: u8 = {FLAG_NFC_MAYBE};",
        f"/// `NFKC_QC = No`.",
        f"pub(std) const FLAG_NFKC_NO: u8 = {FLAG_NFKC_NO};",
        f"/// `NFKC_QC = Maybe`.",
        f"pub(std) const FLAG_NFKC_MAYBE: u8 = {FLAG_NFKC_MAYBE};",
        "",
        "/// Code points at or above this have property id 0.",
        f"pub(std) const PROP_LIMIT: u32 = 0x{prop_limit:X};",
        "/// Block size of the property table, as a shift.",
        f"pub(std) const PROP_SHIFT: u32 = {p_shift};",
        "",
        "/// Code points at or above this have no decomposition (Hangul aside).",
        f"pub(std) const DECOMP_LIMIT: u32 = 0x{decomp_limit:X};",
        "/// Block size of the decomposition table, as a shift.",
        f"pub(std) const DECOMP_SHIFT: u32 = {d_shift};",
        "",
        "/// Number of primary composites in `compose_keys` / `compose_values`.",
        f"pub(std) const COMPOSE_COUNT: usize = {len(pairs)};",
        "",
    ]
    if max(p_index) > 255 or max(d_index) > 255:
        sys.exit("stage 1 block numbers exceed u8")
    out.append(blob("prop_index", p_index, 1, "Property table stage 1: block number per block of code points."))
    out.append(blob("prop_blocks", p_blocks, 1, "Property table stage 2: property id per code point."))
    out.append(blob("prop_ccc", [k[0] for k, _ in ids], 1, "Canonical combining class per property id."))
    out.append(blob("prop_flags", [k[1] for k, _ in ids], 1, "Quick-check bits (`FLAG_*`) per property id."))
    out.append(blob("decomp_index", d_index, 1, "Decomposition table stage 1: block number per block."))
    out.append(blob("decomp_blocks", d_blocks, 2,
                    "Decomposition table stage 2: offset into `decomp_pool` per code point (0 = none)."))
    out.append(blob("decomp_pool", pool, 2,
                    "Per entry: canonical length | compat length << 4 (UTF-16 units), then both decompositions."))
    out.append(blob("compose_keys", [k for k, _ in pairs], 8,
                    "Sorted `first << 21 | second` of every primary composite (Hangul excluded)."))
    out.append(blob("compose_values", [v for _, v in pairs], 4, "The composite per `compose_keys` entry."))
    text = "\n".join(out)
    text = re.sub(r"\n{3,}", "\n\n", text)
    sizes = {
        "prop": len(p_index) + len(p_blocks) + 2 * len(ids),
        "decomp": len(d_index) + len(d_blocks) * 2 + len(pool) * 2,
        "compose": len(pairs) * 12,
    }
    print(f"table bytes: {sizes} total {sum(sizes.values())}; prop ids {len(ids)}, "
          f"shifts {p_shift}/{d_shift}, pool {len(pool)}, pairs {len(pairs)}", file=sys.stderr)
    return text


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ucd", type=Path, required=True)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--test-fixture", action="store_true")
    args = parser.parse_args()
    text = generate(args.ucd)
    if args.check:
        if OUT.read_text(encoding="utf-8") != text:
            print(f"{OUT} is out of date", file=sys.stderr)
            return 1
        return 0
    OUT.write_text(text, encoding="utf-8", newline="\n")
    if args.test_fixture:
        data = read(args.ucd, "NormalizationTest.txt").encode("utf-8")
        buffer = io.BytesIO()
        with gzip.GzipFile(filename="", mode="wb", fileobj=buffer, mtime=0, compresslevel=9) as stream:
            stream.write(data)
        FIXTURE.parent.mkdir(parents=True, exist_ok=True)
        FIXTURE.write_bytes(buffer.getvalue())
    return 0


if __name__ == "__main__":
    sys.exit(main())
