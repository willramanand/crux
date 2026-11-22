"""S1 slice 1 (docs/architecture/crux-fmt-s1.md): the Crux formatter lexer (tools/fmt-cx/lex.cx)
must produce the C++ lexer's token stream (kind + byte span per token, End included) on corpus
files, and report a lex error where the C++ lexer does (negative cases).

Usage: test_fmt_cx.py <cruxc> <crux-lex-probe> <workdir> [file.cx ...]

Today Crux has no file / stdin I/O (R6a), so each file is embedded: the harness writes one
program per corpus file holding the source bytes and the C++ triples (from crux-lex-probe) as
array literals; it lexes with `lex::next` and exits 0 on a match, 10 + token index (capped) at
the first mismatch, 1 when the C++ stream is longer. A file the C++ lexer rejects (probe prints
`error <code> <start> <end>`) must yield an `.invalid` token at the same start (exit 3 when the
Crux stream ends without one, 4 on a different start).
"""

import concurrent.futures
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
LEXER = ROOT / "tools" / "fmt-cx" / "lex.cx"
CORPUS = (sorted((ROOT / "tests" / "formatter").glob("*.cx")) +
          sorted((ROOT / "examples").glob("*.cx")) +
          [ROOT / "stdlib" / "std" / "string" / "utf8.cx", LEXER])

# Inputs the C++ lexer rejects (name -> bytes): the Crux lexer must fail at the same place.
NEGATIVE = {
    "block-comment-start": b"x  /* abc",
    "interp-escape-newline": b'let a = $"a\\\n";\n',
}

PROGRAM = """module fmt_cx_check;
import lex;
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var want: u32[{m}] = [{want}];
    var at = lex::first(&src);
    var i: usize = 0;
    while (true) {{
        let t = lex::next(&src, at);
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
    var at = lex::first(&src);
    while (true) {{
        let t = lex::next(&src, at);
        if (lex::code(t.kind) == 7) {{
            if (t.start != {start}) {{
                return 4;
            }}
            return 0;
        }}
        if (lex::code(t.kind) == 4) {{
            return 3;
        }}
        at = t.end;
    }}
    return 3;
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
    folder = work / f"{index:02d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    src = ", ".join(str(b) for b in data)
    if probe_run.returncode != 0:
        fields = probe_run.stdout.split()
        if len(fields) != 4 or fields[0] != "error":
            return f"FAIL {path.name}: probe {probe_run.returncode} {probe_run.stderr.strip()}", False
        code, start = int(fields[1]), int(fields[2])
        status, detail = build_and_run(cruxc, folder,
                                       ERROR_PROGRAM.format(n=len(data), src=src, start=start))
        if status is None:
            return f"FAIL {path.name}: {detail}", False
        if status != 0:
            return f"FAIL {path.name}: exit {status} (C++ E{code:04d} at {start})", False
        return f"ok {path.name}: E{code:04d} at {start}", True
    want = [int(x) for x in probe_run.stdout.split()]
    status, detail = build_and_run(cruxc, folder,
                                   PROGRAM.format(n=len(data), src=src, m=len(want),
                                                  want=", ".join(str(v) for v in want)))
    if status is None:
        return f"FAIL {path.name}: {detail}", False
    if status != 0:
        if status >= 10:
            token = status - 10
            detail = f" at token {token} (C++ {want[token * 3:token * 3 + 3]})"
        return f"FAIL {path.name}: exit {status}{detail}", False
    return f"ok {path.name}: {len(want) // 3} tokens", True


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    cruxc, probe, work = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
    work.mkdir(parents=True, exist_ok=True)
    files = [pathlib.Path(p) for p in sys.argv[4:]]
    if not files:
        files = list(CORPUS)
        negative = work / "negative"
        negative.mkdir(exist_ok=True)
        for name, data in NEGATIVE.items():
            case = negative / f"{name}.cx"
            case.write_bytes(data)
            files.append(case)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(lambda job: check(cruxc, probe, work, *job), enumerate(files)))
    failed = 0
    for line, passed in results:
        print(line)
        failed += not passed
    checked = sum(1 for line, _ in results if line.startswith("ok"))
    print(f"fmt-cx lexer: {checked} files match, {failed} failed")
    if failed == 0:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failed or checked == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
