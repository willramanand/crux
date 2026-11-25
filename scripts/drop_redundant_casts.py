"""Apply W0921 (redundant `as`) fixes to .cx files (SO.2 slice 2, D-B9).

Usage: python scripts/drop_redundant_casts.py <cruxc> FILE.cx...
Runs `cruxc check --lint --format json` per file and replaces each flagged cast with its operand.
"""
import json, pathlib, re, subprocess, sys

cruxc = sys.argv[1]
files = [pathlib.Path(p) for p in sys.argv[2:]]
TAIL = re.compile(r"\s+as\s+[A-Za-z_][\w:]*\s*$")
total = 0
for f in files:
    r = subprocess.run([cruxc, "check", str(f), "--lint", "--format", "json"],
                       capture_output=True, text=True, encoding="utf-8")
    try:
        data = json.loads(r.stdout)
    except ValueError:
        print(f"skip {f}: no json", file=sys.stderr)
        continue
    raw = f.read_bytes()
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
    for a, b, new in sorted(edits, reverse=True):
        raw = raw[:a] + new + raw[b:]
    if edits:
        f.write_bytes(raw)
        print(f"{f}: {len(edits)}")
        total += len(edits)
print("total", total)
