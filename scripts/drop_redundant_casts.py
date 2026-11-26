"""Apply W0921 (redundant `as`) fixes to .cx files (SO.2 slice 2, D-B9) and to the runnable
```crux fences of Markdown files (SO.2 slice 3: manual chapters).

Usage: python scripts/drop_redundant_casts.py <cruxc> FILE.cx|FILE.md...
Runs `cruxc check --lint --format json` per file (per fence: a scratch copy) and replaces each
flagged cast with its operand. Fences marked `expect-error=` are left alone (their errors stop the
check before the lint).
"""
import json, pathlib, re, subprocess, sys, tempfile

TAIL = re.compile(r"\s+as\s+[A-Za-z_][\w:]*\s*$")
FENCE = re.compile(rb"^```crux(?P<info>[^\n]*)\n(?P<body>.*?)^```\s*$", re.M | re.S)


def fixes(cruxc, f, raw):
    """(start, end, operand bytes) for each W0921 in file `f` whose text is `raw`."""
    r = subprocess.run([cruxc, "check", str(f), "--lint", "--format", "json"],
                       capture_output=True, text=True, encoding="utf-8")
    try:
        data = json.loads(r.stdout)
    except ValueError:
        print(f"skip {f}: no json", file=sys.stderr)
        return []
    edits = []
    for d in data.get("diagnostics", []):
        if d.get("code") != "W0921":
            continue
        span = d["primary_span"]
        if pathlib.Path(span["file"]).resolve() != f.resolve():
            continue
        a, b = span["start_byte"], span["end_byte"]
        whole = raw[a:b].decode("utf-8")
        operand = TAIL.sub("", whole)
        if operand == whole:
            print(f"skip {f}:{span['start_line']}: {whole!r}", file=sys.stderr)
            continue
        if operand.startswith("(") and operand.endswith(")"):
            depth = 0
            for i, ch in enumerate(operand):
                depth += ch == "("
                depth -= ch == ")"
                if depth == 0:
                    break
            if i == len(operand) - 1:
                operand = operand[1:-1]
        edits.append((a, b, operand.encode("utf-8")))
    return edits


def apply(raw, edits):
    for a, b, new in sorted(edits, reverse=True):
        raw = raw[:a] + new + raw[b:]
    return raw


def main():
    cruxc = sys.argv[1]
    total = 0
    scratch = pathlib.Path(tempfile.mkdtemp(prefix="casts-"))
    for f in (pathlib.Path(p) for p in sys.argv[2:]):
        raw = f.read_bytes()
        if f.suffix == ".md":
            edits = []
            for k, m in enumerate(FENCE.finditer(raw)):
                if b"expect-error" in m["info"]:
                    continue
                body = m["body"]
                copy = scratch / f"fence{k}" / "main.cx"
                copy.parent.mkdir(parents=True, exist_ok=True)
                copy.write_bytes(body)
                start = m.start("body")
                edits += [(start + a, start + b, new) for a, b, new in fixes(cruxc, copy, body)]
        else:
            edits = fixes(cruxc, f, raw)
        if edits:
            f.write_bytes(apply(raw, edits))
            print(f"{f}: {len(edits)}")
            total += len(edits)
    print("total", total)


if __name__ == "__main__":
    main()
