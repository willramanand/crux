"""S1 slices 1-2 (docs/architecture/crux-fmt-s1.md): the Crux formatter lexer
(tools/fmt-cx/lex.cx) must produce the C++ lexer's piece stream (tokens + trivia, kind + byte
span each, End included) on every .cx file in the repo, and fail where the C++ lexer fails with
the same code + span (corpus files C++ rejects + the SNIPPETS below).

Usage: test_fmt_cx.py <cruxc> <crux-lex-probe> <workdir> [file.cx ...]

Today Crux has no file / stdin I/O (R6a), so each file is embedded: the harness writes one
program per input holding the source bytes and the C++ triples (from crux-lex-probe) as array
literals; it walks `lex::piece` from 0 and exits 0 on a match, 10 + piece index (capped) at the
first mismatch, 1 / 2 on a length mismatch. A rejected input (probe prints
`error <code> <start> <end>`) must yield `.invalid` with that code + span (exit 3 when the Crux
stream ends without one, 4 on a different code / span).
"""

import concurrent.futures
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
LEXER = ROOT / "tools" / "fmt-cx" / "lex.cx"
SKIP_DIRS = {".git", ".claude", "third_party"}


def corpus():
    # Git-tracked files only: untracked / ignored .cx (scratch, user work in progress) never count.
    listed = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--", "*.cx"],
                            capture_output=True, check=True).stdout.decode("utf-8")
    files = []
    for name in filter(None, listed.split("\0")):
        parts = pathlib.PurePosixPath(name).parts
        if SKIP_DIRS & set(parts) or parts[0].startswith("build"):
            continue
        files.append(ROOT / name)
    return sorted(files)


# Small inputs (name -> bytes). `ok-*` the C++ lexer accepts, `err-*` it rejects; either way the
# Crux stream / error must equal the C++ one.
SNIPPETS = {
    "ok-nested-interp": b'let a = $"x{$"in{b:x2}"}y{c, 4}";\n',
    "ok-interp-hole-literals": b"let a = $\"{f(\"s}\", 'c', [1])}{{}}\";\n",
    "ok-interp-raw": b'let a = $"""q{"x"}"""; let b = $"""\n  {c}\n  """;\n',
    "ok-raw-multiline": b'let a = """\n    one\n\n    two\n    """;\n',
    "ok-raw-crlf": b'let a = """\r\n  x\r\n  """;\r\n',
    "ok-escapes": b"let a = \"\\n\\t\\u{1F600}\\\"\"; let b = '\\u{41}'; let c = b'\\n';\n",
    "ok-bom-comments": b"\xef\xbb\xbf// c\n/* b */ x\n",
    "err-utf8": b"let a = 1;\xff\n",
    "err-block-comment": b"x  /* abc",
    "err-hole-block-comment": b'let a = $"{ /* x";\n',
    "err-plain-unterminated": b'let a = "abc',
    "err-plain-newline": b'let a = "ab\ncd";\n',
    "err-plain-escape-newline": b'let a = "ab\\\ncd";\n',
    "err-plain-unknown-escape": b'let a = "a\\qb";\n',
    "err-plain-unicode-brace": b'let a = "\\u41";\n',
    "err-plain-unicode-digit": b'let a = "\\u{zz}";\n',
    "err-plain-unicode-scalar": b'let a = "\\u{D800}";\n',
    "err-raw-unterminated": b'let a = """abc',
    "err-raw-long-close": b'let a = """a"""";\n',
    "err-raw-open-line": b'let a = """x\n  a\n  """;\n',
    "err-raw-indent": b'let a = """\n  a\n b\n  """;\n',
    "err-raw-close-line": b'let a = """\n  a\n  x""";\n',
    "err-raw-no-content": b'let a = """\n  """;\n',
    "err-raw-lone-cr": b'let a = """\n  a\rb\n  """;\n',
    "err-interp-escape-newline": b'let a = $"a\\\n";\n',
    "err-interp-newline": b'let a = $"a\nb";\n',
    "err-interp-lone-close": b'let a = $"a}b";\n',
    "err-interp-unterminated": b'let a = $"abc',
    "err-interp-hole": b'let a = $"{a',
    "err-interp-hole-text": b'let a = $"{"a}";\n',
    "err-interp-format": b'let a = $"{a:x"};\n',
    "err-interp-nested": b'let a = $"{$"{b"}"};\n',
    "err-interp-raw-long-close": b'let a = $"""a"""";\n',
    "err-char-empty": b"let a = '';\n",
    "err-char-two": b"let a = 'ab';\n",
    "err-char-newline": b"let a = '\n';\n",
    "err-char-escape": b"let a = '\\q';\n",
    "err-char-unicode": b"let a = '\\u{110000}';\n",
    "err-char-unicode-digits": b"let a = '\\u{1234567}';\n",
    "err-char-unterminated": b"let a = 'a",
    "err-byte-unicode": b"let a = b'\\u{41}';\n",
    "err-byte-non-ascii": b"let a = b'\xc3\xa9';\n",
    "err-hole-char": b"let a = $\"{''}\";\n",
    "err-unexpected": b"let a = 1 # 2;\n",
    # Hostile `$"` nesting: both lexers must stop at their depth cap (E0002), not overflow the stack.
    "err-interp-deep": b"let a = " + b'$"{' * 20000 + b"\n",
}

PROGRAM = """module fmt_cx_check;
import lex;
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var want: u32[{m}] = [{want}];
    if (lex::code(lex::check_utf8(&src).kind) != 4) {{
        return 3;
    }}
    var at: usize = 0;
    var i: usize = 0;
    while (true) {{
        let t = lex::piece(&src, at);
        if (i + 2 >= want.len()) {{
            return 1;
        }}
        if (lex::code(t.kind) != want[i] || t.start != want[i + 1] as usize ||
            t.end != want[i + 2] as usize) {{
            let index = i / 3;
            if (index > 200) {{
                return 210;
            }}
            return (10 + index) as i32;
        }}
        i += 3;
        if (lex::code(t.kind) == 4) {{
            break;
        }}
        at = t.end;
    }}
    if (i != want.len()) {{
        return 2;
    }}
    return 0;
}}
"""

ERROR_PROGRAM = """module fmt_cx_check;
import lex;
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var t = lex::check_utf8(&src);
    var at: usize = 0;
    while (lex::code(t.kind) != 7) {{
        t = lex::piece(&src, at);
        if (lex::code(t.kind) == 4) {{
            return 3;
        }}
        at = t.end;
    }}
    if ({mismatch}) {{
        return 4;
    }}
    return 0;
}}
"""


def build_and_run(cruxc, folder, program):
    shutil.copy(LEXER, folder / "lex.cx")
    main = folder / "main.cx"
    main.write_text(program, encoding="utf-8")
    exe = folder / ("check.exe" if os.name == "nt" else "check")
    build = subprocess.run([cruxc, "build", str(main), "-o", str(exe)], capture_output=True,
                           text=True)
    if build.returncode != 0:
        return None, f"build\n{build.stdout}{build.stderr}"
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return run.returncode, ""


def check(cruxc, probe, work, index, path):
    probe_run = subprocess.run([probe, str(path)], capture_output=True, text=True)
    data = path.read_bytes()
    folder = work / f"{index:03d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    src = ", ".join(str(b) for b in data)
    expect = path.stem.split("-")[0] + "-" if path.parent.name == "snippets" else ""
    if probe_run.returncode != 0:
        fields = probe_run.stdout.split()
        if len(fields) != 4 or fields[0] != "error":
            return f"FAIL {path.name}: probe {probe_run.returncode} {probe_run.stderr.strip()}", False, 0
        if expect == "ok-":
            return f"FAIL {path.name}: C++ rejects an ok- snippet ({fields})", False, 0
        code, start, end = (int(x) for x in fields[1:])
        # E0002 (`$"` nesting): the C++ limit is stack-derived per host, the Crux one a fixed cap
        # (D-C48), so only the code must match, not the span.
        mismatch = (f"t.error != {code}" if code == 2 else
                    f"t.error != {code} || t.start != {start} || t.end != {end}")
        status, detail = build_and_run(
            cruxc, folder, ERROR_PROGRAM.format(n=len(data), src=src, mismatch=mismatch))
        if status is None:
            return f"FAIL {path.name}: {detail}", False, 0
        if status != 0:
            return f"FAIL {path.name}: exit {status} (C++ E{code:04d} {start}..{end})", False, 0
        return f"ok {path.name}: E{code:04d} {start}..{end}", True, 0
    if expect == "err-":
        return f"FAIL {path.name}: C++ accepts an err- snippet", False, 0
    want = [int(x) for x in probe_run.stdout.split()]
    status, detail = build_and_run(cruxc, folder,
                                   PROGRAM.format(n=len(data), src=src, m=len(want),
                                                  want=", ".join(str(v) for v in want)))
    if status is None:
        return f"FAIL {path.name}: {detail}", False, 0
    if status != 0:
        if status >= 10:
            piece = status - 10
            detail = f" at piece {piece} (C++ {want[piece * 3:piece * 3 + 3]})"
        return f"FAIL {path.name}: exit {status}{detail}", False, 0
    return f"ok {path.name}: {len(want) // 3} pieces", True, len(want) // 3


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    cruxc, probe, work = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
    work.mkdir(parents=True, exist_ok=True)
    files = [pathlib.Path(p) for p in sys.argv[4:]]
    if not files:
        files = corpus()
        snippets = work / "snippets"
        snippets.mkdir(exist_ok=True)
        for name, data in SNIPPETS.items():
            case = snippets / f"{name}.cx"
            case.write_bytes(data)
            files.append(case)
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        results = list(pool.map(lambda job: check(cruxc, probe, work, *job), enumerate(files)))
    failed = 0
    for line, passed, _ in results:
        print(line)
        failed += not passed
    checked = sum(1 for line, _, _ in results if line.startswith("ok"))
    pieces = sum(count for _, _, count in results)
    print(f"fmt-cx lexer: {checked} files match ({pieces} pieces), {failed} failed")
    if failed == 0:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failed or checked == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
