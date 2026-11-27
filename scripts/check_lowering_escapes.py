"""Count the IR builder escape hatches in src/lowering and fail when a file exceeds its maximum.

  check_lowering_escapes.py [SRC_LOWERING] [--report]

Escapes (docs/architecture/typed-ir-builder.md):
  assume    Addr::assume(...): a pointer whose pointee the IR erases by design
  constant  .constant(...): constant text the builder cannot check
  raw       untyped emission: line( / instruction( / frame_line( / frame_slot( / frame_flag(
            calls and direct writes to the module text streams. Sealed at 0: the builder keeps
            these private, so this count only guards against a new public path.
  value     a hand-built Value: Value{type, text}, `Value name{type, text}`, or a braced
            {type, "%name"} argument. Its type is asserted, not produced by an instruction.

The maxima only ever go down; a kind missing from a file's entry is 0.
--report prints the counts without checking them.
"""
import argparse
import re
import sys
from pathlib import Path

PATTERNS = {
    "assume": re.compile(r"\bAddr::assume\("),
    "constant": re.compile(r"\.constant\("),
    "raw": re.compile(r"(?<![\w.>])(?:fn\.)?(?:line|instruction|frame_line|frame_slot|frame_flag)\(|"
                      r"\b(?:code|globals|declarations)\s*<<"),
    # Value{} (no value) has no comma and is not counted. A braced argument counts when its
    # second element is an SSA name literal and its first is not a string (a parameter pair).
    "value": re.compile(r"\bValue\s*(?:\w+\s*)?\{[^{}]*,|\(\s*\{\s*[^\"{}\s][^{}]*,\s*\"%"),
}

# Per file: the most escapes of each kind allowed (`value` is 0 everywhere since fast-builds 9a).
MAXIMUM = {
    # Assume: an `&I` vtable pointer (R4d d1), the [N x ptr] table its {data, vtable} pair erases.
    "abi.cpp": {"assume": 1},
    # Assume: an async poll's `self` pointer as its operation frame (R9 step 4).
    "async.cpp": {"assume": 1},
    # Assume: referent() (dereference, borrowed match / if-let scrutinee), slice data,
    # crux_allocate result.
    "expressions.cpp": {"assume": 3},
    "ir.cpp": {},
    # Assume: an Owner's payload in its drop helper.
    "module.cpp": {"assume": 1},
    "statements.cpp": {},
    "types.cpp": {},
}
# The builder and the TextSink (which prints the IR) are the only places raw text is allowed.
EXEMPT = {"builder.cpp", "text_sink.cpp"}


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
