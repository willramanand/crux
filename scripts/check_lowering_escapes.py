"""Count the IR builder escape hatches in src/lowering and fail when a file exceeds its maximum.

  check_lowering_escapes.py [SRC_LOWERING] [--report]

Escapes (docs/architecture/typed-ir-builder.md):
  assume    Addr::assume(...): a pointer whose pointee the IR erases by design
  constant  .constant(...): constant text the builder cannot check
  bridge    bridge(pointer, type): an Addr claimed for a pointer an unmigrated caller passes as
            text (its checks are only as good as the caller's type; gone at step 9)
  raw       untyped emission not yet migrated: line( / instruction( / frame_line( / frame_slot( /
            frame_flag( calls and direct writes to the module text streams

The maxima only ever go down: each migration step lowers them, step 9 seals raw at 0.
--report prints the counts without checking them.
"""
import argparse
import re
import sys
from pathlib import Path

PATTERNS = {
    "assume": re.compile(r"\bAddr::assume\("),
    "constant": re.compile(r"\.constant\("),
    "bridge": re.compile(r"(?<![\w.>:])bridge\("),
    "raw": re.compile(r"(?<![\w.>])(?:fn\.)?(?:line|instruction|frame_line|frame_slot|frame_flag)\(|"
                      r"\b(?:code|globals|declarations)\s*<<"),
}

# Per file: the most escapes of each kind allowed. Temporary values until the migration ends.
MAXIMUM = {
    "abi.cpp": {"assume": 0, "constant": 0, "bridge": 4, "raw": 14},
    "expressions.cpp": {"assume": 0, "constant": 1, "bridge": 1, "raw": 42},
    "ir.cpp": {"assume": 0, "constant": 0, "bridge": 6, "raw": 4},
    "module.cpp": {"assume": 1, "constant": 0, "raw": 1},
    "statements.cpp": {"assume": 0, "constant": 0, "bridge": 2, "raw": 0},
    "types.cpp": {"assume": 0, "constant": 0, "raw": 0},
}
# The builder itself prints IR; it is the one place raw text is allowed.
EXEMPT = {"builder.cpp"}


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def count(path):
    text = strip_comments(path.read_text(encoding="utf-8"))
    return {kind: len(pattern.findall(text)) for kind, pattern in PATTERNS.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("lowering", nargs="?", default=str(Path(__file__).resolve().parent.parent / "src" / "lowering"))
    parser.add_argument("--report", action="store_true")
    args = parser.parse_args()
    failures = []
    # Headers only declare; every escape is a call in a .cpp file.
    for path in sorted(Path(args.lowering).glob("*.cpp")):
        if path.name in EXEMPT:
            continue
        counts = count(path)
        print(f"{path.name}: " + ", ".join(f"{kind} {n}" for kind, n in counts.items()))
        if args.report:
            continue
        limits = MAXIMUM.get(path.name)
        if limits is None:
            if any(counts.values()):
                failures.append(f"{path.name}: escapes in a file without a recorded maximum")
            continue
        for kind, n in counts.items():
            if n > limits.get(kind, 0):
                failures.append(f"{path.name}: {kind} {n} exceeds the maximum {limits.get(kind, 0)}")
    for failure in failures:
        print("lowering-escapes: " + failure, file=sys.stderr)
    if failures:
        return 1
    print("lowering-escapes: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
