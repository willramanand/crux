"""S1 slice 1 (docs/architecture/crux-fmt-s1.md): the Crux formatter lexer (tools/fmt-cx/lex.cx)
must produce the C++ lexer's token stream (kind + byte span per token, End included) on corpus
files.

Usage: test_fmt_cx.py <cruxc> <crux-lex-probe> <workdir> [file.cx ...]

Today Crux has no file / stdin I/O (R6a), so each file is embedded: the harness writes one
program per corpus file holding the source bytes and the C++ triples (from crux-lex-probe) as
array literals; it lexes with `lex::next` and exits 0 on a match, 10 + token index (capped) at
the first mismatch, 1 when the C++ stream is longer.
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


def check(cruxc, probe, work, index, path):
    probe_run = subprocess.run([probe, str(path)], capture_output=True, text=True)
    if probe_run.returncode != 0:
        return f"SKIP {path.name}: C++ lexer rejects it ({probe_run.stderr.strip()})", True
    want = [int(x) for x in probe_run.stdout.split()]
    data = path.read_bytes()
    folder = work / f"{index:02d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    shutil.copy(LEXER, folder / "lex.cx")
    main = folder / "main.cx"
    main.write_text(PROGRAM.format(n=len(data), src=", ".join(str(b) for b in data),
                                   m=len(want), want=", ".join(str(v) for v in want)),
                    encoding="utf-8")
    exe = folder / ("check.exe" if os.name == "nt" else "check")
    build = subprocess.run([cruxc, "build", str(main), "-o", str(exe)], capture_output=True,
                           text=True)
    if build.returncode != 0:
        return f"FAIL {path.name}: build\n{build.stdout}{build.stderr}", False
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    if run.returncode != 0:
        detail = ""
        if run.returncode >= 10:
            token = run.returncode - 10
            detail = f" at token {token} (C++ {want[token * 3:token * 3 + 3]})"
        return f"FAIL {path.name}: exit {run.returncode}{detail}", False
    return f"ok {path.name}: {len(want) // 3} tokens", True


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    cruxc, probe, work = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
    files = [pathlib.Path(p) for p in sys.argv[4:]] or CORPUS
    work.mkdir(parents=True, exist_ok=True)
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
