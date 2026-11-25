#!/usr/bin/env python3
"""Call-site friction scan (SO.0, docs/architecture/std-organization.md).

Counts conversions a callee could absorb (`.bytes()`, `.view()`, `.as_bytes()`, `.to_path()`,
`.get()`, wrapper constructors around a literal, `as` casts, `&*` re-borrows, `.len() as ..`)
over every Crux call site: std, tools (fmt-cx), examples, manual / agent doc fences and the
Crux programs embedded in tests/*.py. Ranks patterns by count and, per pattern, the API that
receives the converted value (the innermost enclosing call), so SO.2 fixes land where they pay.

  python scripts/std_friction_scan.py [--root DIR] [--top N] [--json]

Re-run after SO.2: the counts in the design doc must drop.
"""
import argparse
import ast
import collections
import json
import pathlib
import re
import sys

INTS = r"(?:u8|u16|u32|u64|usize|i8|i16|i32|i64|isize|f32|f64|c_int|c_uint|c_long)"
PATTERNS = {
    "literal.bytes()": re.compile(r'"(?:[^"\\\n]|\\.)*"\.bytes\(\)'),
    "x.bytes()": re.compile(r'(?<!")\b\w[\w\]\)]*\.bytes\(\)'),
    ".as_bytes()": re.compile(r"\.as_bytes\(\)"),
    ".view()": re.compile(r"\.view\(\)"),
    ".to_path()": re.compile(r"\.to_path\(\)"),
    ".as_slice()": re.compile(r"\.as_slice\(\)"),
    ".get()": re.compile(r"\.get\(\)"),
    "Wrapper(literal)": re.compile(r'\b[A-Z]\w*\.(?:new|from|posix|windows|with_style|from_str)\(\s*"'),
    "'c' as u8": re.compile(r"'(?:[^'\\\n]|\\[^'\n]*)'\s+as\s+u8\b"),
    "as cast": re.compile(r"(?<!')\s+as\s+(" + INTS + r")\b"),
    ".len() as": re.compile(r"\.len\(\)\s+as\s+" + INTS + r"\b"),
    "&* re-borrow": re.compile(r"&(?:mut\s+)?\*"),
    "Some(..) wrap": re.compile(r"\bSome\("),
}
KEYWORDS = {"if", "while", "for", "match", "return", "ok", "err", "try", "discard"}
IDENT_CHAIN = re.compile(r"([A-Za-z_][\w]*(?:(?:\.|::)[A-Za-z_]\w*)*(?:<[^<>()]*>)?)\s*$")


def strip_comments(text):
    out = []
    for line in text.split("\n"):
        s = line.lstrip()
        out.append("" if s.startswith("//") else line)
    return "\n".join(out)


def callee(text, at):
    """Name of the innermost call whose argument list contains offset `at`, or ''."""
    depth = 0
    i = at - 1
    while i >= 0 and at - i < 400:
        c = text[i]
        if c == ")":
            depth += 1
        elif c == "(":
            if depth == 0:
                m = IDENT_CHAIN.search(text[max(0, i - 120):i])
                if not m or m.group(1) in KEYWORDS:
                    # a grouping / control paren: keep looking outward
                    i -= 1
                    continue
                name = m.group(1)
                name = re.sub(r"<[^<>()]*>$", "", name)
                parts = re.split(r"\.|::", name)
                # `x.method(` -> `.method`; `Type.ctor(` / `mod::fn(` keep the qualifier.
                if len(parts) > 1 and parts[-2][:1].islower() and "::" not in name:
                    return "." + parts[-1]
                return name if len(parts) <= 2 else ".".join(parts[-2:])
            depth -= 1
        elif c in ";{}":
            return ""
        i -= 1
    return ""


def crux_strings_from_python(path):
    try:
        tree = ast.parse(path.read_text(encoding="utf-8"))
    except (SyntaxError, UnicodeDecodeError):
        return []
    out = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            v = node.value
            if ("fn " in v and ("{" in v)) and ("module " in v or "fn main" in v):
                out.append(v)
    return out


def crux_fences(path):
    text = path.read_text(encoding="utf-8")
    return re.findall(r"```crux[^\n]*\n(.*?)```", text, re.S)


def sources(root):
    """(area, label, text) for every Crux call-site corpus."""
    for p in sorted((root / "stdlib").rglob("*.cx")):
        yield "std", p, p.read_text(encoding="utf-8")
    for p in sorted((root / "tools").rglob("*.cx")):
        yield "tools", p, p.read_text(encoding="utf-8")
    for p in sorted((root / "examples").rglob("*.cx")):
        if p.name == "overflow.cx":
            continue
        yield "examples", p, p.read_text(encoding="utf-8")
    for p in sorted((root / "docs" / "manual").glob("*.md")) + [root / "docs/agents/crux-for-agents.md"]:
        if p.exists():
            for block in crux_fences(p):
                yield "manual", p, block
    for p in sorted((root / "tests").rglob("*.py")):
        for block in crux_strings_from_python(p):
            yield "tests", p, block
    for p in sorted((root / "tests").rglob("*.cx")):
        yield "tests", p, p.read_text(encoding="utf-8", errors="replace")


def scan(root):
    counts = collections.Counter()
    per_area = collections.defaultdict(collections.Counter)
    per_api = collections.defaultdict(collections.Counter)
    lines = 0
    for area, _, text in sources(root):
        text = strip_comments(text)
        lines += text.count("\n") + 1
        for name, rx in PATTERNS.items():
            for m in rx.finditer(text):
                counts[name] += 1
                per_area[name][area] += 1
                if name == "as cast":
                    # where a cast goes matters less than what it converts to
                    per_api[name]["as " + m.group(1)] += 1
                    continue
                api = callee(text, m.start())
                per_api[name][api or "(no call: let / return / operand)"] += 1
    return counts, per_area, per_api, lines


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parent.parent))
    ap.add_argument("--top", type=int, default=6, help="APIs listed per pattern")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    counts, per_area, per_api, lines = scan(pathlib.Path(args.root))
    if args.json:
        json.dump({"lines": lines, "counts": counts, "areas": per_area,
                   "apis": {k: dict(v.most_common(args.top)) for k, v in per_api.items()}},
                  sys.stdout, indent=1)
        print()
        return 0
    areas = ["std", "tools", "examples", "manual", "tests"]
    print(f"Crux lines scanned: {lines}")
    print()
    print("| rank | pattern | total | " + " | ".join(areas) + " |")
    print("|---|---|---|" + "---|" * len(areas))
    for rank, (name, n) in enumerate(counts.most_common(), 1):
        row = " | ".join(str(per_area[name][a]) for a in areas)
        print(f"| {rank} | `{name}` | {n} | {row} |")
    for name, _ in counts.most_common():
        top = ", ".join(f"`{api}` {n}" for api, n in per_api[name].most_common(args.top))
        print(f"\n{name}: {top}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
