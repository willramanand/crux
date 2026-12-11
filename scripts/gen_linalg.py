"""Generate the f64 / i32 / u32 twins of std::math::linalg (H7.9 slice 2, D-H7.12, D-C396).

The hand-written f32 types (Vec2, Vec3, Vec4, Quat, Mat4) above the marker line of
stdlib/std/math/linalg.cx are the source; this script rewrites everything below the marker:
  DVec2 DVec3 DVec4 DQuat DMat4  every item, f32 -> f64 (f32xN -> f64xN)
  IVec2 IVec3 IVec4              integer subset (INT_METHODS), f32 -> i32
  UVec2 UVec3 UVec4              the same without negation, f32 -> u32
Vec3A / Mat3 stay f32 only (glam has no DVec3A; DMat3 = debt).

Usage: python scripts/gen_linalg.py [--check] [--crux PATH]
  --check: fail when the file is stale; the output always goes through `crux fmt`.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

PATH = os.path.join(os.path.dirname(__file__), "..", "stdlib", "std", "math", "linalg.cx")
MARKER = "// ---- Generated below by scripts/gen_linalg.py from the f32 types above: do not edit. ----"
FLOAT_TYPES = ["Vec2", "Vec3", "Vec4", "Quat", "Mat4"]
INT_TYPES = ["Vec2", "Vec3", "Vec4"]
HELPERS = ["cofactors"]
INT_METHODS = {"new", "splat", "zero", "from_simd", "to_simd", "from_array", "to_array", "x", "y",
               "z", "w", "unit_x", "unit_y", "unit_z", "extend", "truncate", "add", "sub", "mul",
               "div", "neg", "eq", "dot", "cross", "length_squared", "min", "max"}
DECL = re.compile(r"^(?:pub )?(?:c struct (\w+)|type (\w+)\.|fn (\w+)\.(?:ops::\w+(?:<\w+>)?\.)?"
                  r"(\w+)\(|fn (\w+)\()")


def items(text):
    """(owner, method, text) per top-level item: doc lines + declaration (a `type` line, or
    through the closing `}` at column 0). Owner None = header / comment block."""
    lines = text.split("\n")
    out, i, pending = [], 0, []
    while i < len(lines):
        line = lines[i]
        if line.startswith("///") or line.startswith("// "):
            pending.append(line)
            i += 1
            continue
        m = DECL.match(line)
        if not m:
            if line.strip() == "" and pending:
                out.append((None, None, "\n".join(pending)))
                pending = []
            i += 1
            continue
        owner = m.group(1) or m.group(2) or m.group(3) or m.group(5)
        method = m.group(4)
        body = [line]
        if not line.startswith("type "):
            while not lines[i].startswith("}"):
                i += 1
                body.append(lines[i])
        out.append((owner, method, "\n".join(pending + body)))
        pending = []
        i += 1
    return out


def rename(text, names, prefix):
    return re.sub(r"\b(%s)\b" % "|".join(names), lambda m: prefix + m.group(1), text)


def twin(text, scalar, prefix, names):
    text = re.sub(r"\bf32x(\d)\b", scalar + r"x\1", text)
    text = re.sub(r"\bf32\b", scalar, text)
    return rename(text, names, prefix)


def integer(text, scalar, prefix, unsigned):
    text = twin(text, scalar, prefix, INT_TYPES)
    text = re.sub(r"(?<![\w.])(\d+)\.0\b", r"\1", text)
    if unsigned:
        text = text.replace(", ops::Neg", "")
    return text


def generate(source):
    head = source.split(MARKER)[0].rstrip("\n")
    parts = items(head)
    out = [head, "", MARKER, ""]
    out.append("// f64 twins (glam DVec2 / DVec3 / DVec4 / DQuat / DMat4).")
    for owner, method, text in parts:
        if owner in FLOAT_TYPES or owner in HELPERS:
            out.append(twin(text, "f64", "D", FLOAT_TYPES + HELPERS) + "\n")
    for scalar, prefix in (("i32", "I"), ("u32", "U")):
        out.append("// %s twins (glam %sVec2 / %sVec3 / %sVec4): the integer subset, checked "
                   "arithmetic." % (scalar, prefix, prefix, prefix))
        for owner, method, text in parts:
            if owner not in INT_TYPES or (method and method not in INT_METHODS):
                continue
            if prefix == "U" and (method == "neg" or ".ops::Neg." in text):
                continue
            out.append(integer(text, scalar, prefix, prefix == "U") + "\n")
    return "\n".join(out).rstrip("\n") + "\n"


def formatted(text, crux):
    """`crux fmt` of the generated file: the f64 twins have longer names than their f32
    source, so a few signatures and calls pass the line limit and wrap."""
    run = subprocess.run([crux, "fmt", "--stdin", "--stdin-filepath", PATH], input=text.encode("utf-8"),
                         capture_output=True)
    if run.returncode != 0:
        sys.exit("gen_linalg: crux fmt failed: " + run.stderr.decode("utf-8", "replace"))
    return run.stdout.decode("utf-8")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--crux", help="crux executable for `crux fmt` (default: crux on PATH)")
    args = parser.parse_args()
    crux = args.crux or shutil.which("crux")
    if not crux:
        sys.exit("gen_linalg: no crux to format the output (pass --crux PATH)")
    with open(PATH, encoding="utf-8", newline="") as f:
        source = f.read()
    text = formatted(generate(source), crux)
    if args.check:
        if text != source:
            sys.exit("gen_linalg: %s is stale (run scripts/gen_linalg.py)" % PATH)
        return
    with open(PATH, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


if __name__ == "__main__":
    main()
