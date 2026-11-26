"""SO.2 slice 3: drop exit-code `as i32` casts in runnable ```crux fences (D-B4: `main` may
return any integer type).

Usage: python -I scripts/main_result_type.py <cruxc> FILE.md...
For a fence whose `main` is its last function, declared `fn main(): i32`, with at least one
`return E as i32;`, tries each integer type T: `fn main(): T` and those returns without the cast.
The first T that checks clean and runs to the same exit code (and output) as the original is
written back; fences with no such T are left alone.
"""
import pathlib, re, subprocess, sys, tempfile

FENCE = re.compile(r"^```crux(?P<info>[^\n]*)\n(?P<body>.*?)^```\s*$", re.M | re.S)
RETURN = re.compile(r"^(?P<lead>\s*)return (?P<operand>.+) as i32;$", re.M)
# Narrowest first: an operand checks only against its own type or a wider one, so the first
# hit is its own type.
TYPES = ["u8", "i8", "u16", "i16", "u32", "u64", "i64", "usize", "isize"]


def strip_parens(text):
    if not (text.startswith("(") and text.endswith(")")):
        return text
    depth = 0
    for i, ch in enumerate(text):
        depth += ch == "("
        depth -= ch == ")"
        if depth == 0:
            return text[1:-1] if i == len(text) - 1 else text
    return text


def run(cruxc, path):
    r = subprocess.run([cruxc, "run", str(path)], capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=120)
    return r.returncode, r.stdout


def rewrite(cruxc, body, scratch):
    main_at = body.rfind("fn main(): i32 {")
    if main_at < 0 or "\nfn " in body[main_at + 1:]:
        return None
    tail = body[main_at:]
    if not RETURN.search(tail):
        return None
    original = scratch / "a" / "main.cx"
    original.parent.mkdir(parents=True, exist_ok=True)
    original.write_text(body, encoding="utf-8")
    want = run(cruxc, original)
    for t in TYPES:
        new_tail = RETURN.sub(lambda m: f"{m['lead']}return {strip_parens(m['operand'])};", tail)
        new_tail = new_tail.replace("fn main(): i32 {", f"fn main(): {t} {{", 1)
        candidate = body[:main_at] + new_tail
        path = scratch / t / "main.cx"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(candidate, encoding="utf-8")
        check = subprocess.run([cruxc, "check", str(path), "--format", "json"],
                               capture_output=True, text=True, encoding="utf-8")
        if check.returncode != 0:
            continue
        if run(cruxc, path) == want:
            return candidate
    return None


def main():
    cruxc = sys.argv[1]
    total = 0
    for f in (pathlib.Path(p) for p in sys.argv[2:]):
        text = f.read_text(encoding="utf-8")
        pieces, last, changed = [], 0, 0
        for k, m in enumerate(FENCE.finditer(text)):
            if "run" not in m["info"]:
                continue
            new = rewrite(cruxc, m["body"], pathlib.Path(tempfile.mkdtemp(prefix=f"main{k}-")))
            if new is None:
                continue
            pieces += [text[last:m.start("body")], new]
            last = m.end("body")
            changed += 1
        if changed:
            pieces.append(text[last:])
            f.write_bytes("".join(pieces).encode("utf-8"))
            print(f"{f}: {changed}")
            total += changed
    print("total", total)


if __name__ == "__main__":
    main()
