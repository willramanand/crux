"""SO.2 call-site cleanups (docs/architecture/std-organization.md `## Call-site friction audit`).

Rewrites that need no type information and keep behavior:
- `char`: `'c' as u8` -> `b'c'` (fix 5; an ASCII char literal cast is the byte literal).
- `byte`: `x.bytes()[i]` -> `x.byte(i)` (fix 2, D936; bracket-balanced; an assignment target is
  left alone). Run it only on files whose receivers are `StringView`: the build checks the rest.

Re-runnable (a rewritten site no longer matches).

  python scripts/std_callsite_fix.py {char|byte} FILE...
"""
import pathlib
import re
import sys

CHAR = re.compile(r"'(\\.|[^'\\])' as u8\b")
BYTES_INDEX = re.compile(r"\.bytes\(\)\[")


def fix_char(text):
    return CHAR.subn(lambda m: "b'" + m.group(1) + "'", text)


def fix_byte(text):
    out, pos, count = [], 0, 0
    while True:
        m = BYTES_INDEX.search(text, pos)
        if not m:
            out.append(text[pos:])
            return "".join(out), count
        line_start = text.rfind("\n", 0, m.start()) + 1
        if "//" in text[line_start:m.start()]:  # a comment (`src.bytes()[a, b)`): leave it
            out.append(text[pos:m.end()])
            pos = m.end()
            continue
        depth, j = 1, m.end()
        while depth and j < len(text):
            depth += text[j] == "["
            depth -= text[j] == "]"
            j += 1
        if depth:  # unbalanced `.bytes()[` up to end of text: leave the rest as it is
            line = text.count("\n", 0, m.start()) + 1
            print(f"std_callsite_fix: warning: unbalanced '.bytes()[' at line {line}; skipped",
                  file=sys.stderr)
            out.append(text[pos:])
            return "".join(out), count
        # A range (`[a..b]`, a sub-slice) or an assignment target is no byte read: leave it.
        if ".." in text[m.end():j - 1] or re.match(r"\s*=[^=]", text[j:j + 3]):
            out.append(text[pos:j])
        else:
            out.append(text[pos:m.start()] + ".byte(" + text[m.end():j - 1] + ")")
            count += 1
        pos = j


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("char", "byte"):
        raise SystemExit(__doc__)
    fix = fix_char if sys.argv[1] == "char" else fix_byte
    total = 0
    for arg in sys.argv[2:]:
        path = pathlib.Path(arg)
        text = path.read_text(encoding="utf-8")
        new, count = fix(text)
        if count:
            path.write_bytes(new.encode("utf-8"))
            print(f"{arg}: {count}")
            total += count
    print(f"std_callsite_fix {sys.argv[1]}: {total} sites")


if __name__ == "__main__":
    main()
