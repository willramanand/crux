"""Mutation fuzz of the compiler frontend through `cruxc check` (crash / ICE finder).

  frontend_fuzz.py CRUXC [--runs N] [--seed S] [--jobs N] [--scratch DIR]
                   [--max-bytes N] [--seeds DIR ...]

The libFuzzer harnesses (tests/fuzz/fuzz_frontend.cpp) drive the parser in process; this driver
covers the whole `cruxc check` pipeline (lex, parse, resolve, check, borrow) on mutated seed
sources. Each input = a seed with 1..4 seeded mutations (span delete / duplicate, a token from
the dictionary inserted, two lines swapped, a span spliced in from another seed), at most
--max-bytes (16 KiB, the libFuzzer frontend cap D151). A finding = a run that crashed (exit not
0 / 1, or a timeout) or reported an internal compiler error (E9000). Run COUNT, not time (D96):
the same --seed and --runs replay the same inputs.

Seeds (default): tests/fuzz/regressions, tests/fuzz/text, tests/fuzz/fmt, tests/fuzz/r4,
tests/syntax_fixtures and examples/ (*.cx), plus every *.cx under each --seeds DIR. Findings are
written to <scratch>/findings/<n>.cx with a <n>.txt note; exit 0 = no finding, 1 = findings,
2 = usage.
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

SEED_DIRS = ["tests/fuzz/regressions", "tests/fuzz/text", "tests/fuzz/fmt", "tests/fuzz/r4",
             "tests/syntax_fixtures", "examples"]
# Fragments the parser branches on, then plain punctuation.
DICTIONARY = [
    b"fn", b"let", b"var", b"return", b"match", b"if", b"else", b"while", b"for", b"in",
    b"struct", b"enum", b"type", b"interface", b"impl", b"pub", b"extern C", b"export C",
    b"static", b"thread_local", b"unsafe", b"move", b"new", b"try", b"await", b"as",
    b"$\"a{x}b\"", b"$\"{x,4:x}\"", b"$\"\"\"\n    q{x}\n    \"\"\"", b"\"\"\"\n  r\n  \"\"\"",
    b"@build::embed(\"x.bin\")", b"@build::embed_text(\"y\")", b"@target::os(\"linux\")",
    b"@link::name(\"n\")", b"@layout::packed", b"@layout::align(16)", b"@layout::bits(3)",
    b"@codegen::target_feature(\"avx2\")", b"@runtime::builtin",
    b"fn(x: i32): i32 => x", b"fn [move k](x: i32) { }", b"new fn() { }",
    b"<T: Copy>", b"<linear T>", b"H<u8>.G<i32>", b"Self", b".0", b"(a, b)", b"(i32, bool)",
    b".{a}", b"&mut self.{a, b}", b"&mut self", b"&self",
    b"{", b"}", b"(", b")", b"[", b"]", b"<", b">", b",", b";", b":", b"::", b".", b"..",
    b"=>", b"=", b"&", b"&mut", b"*", b"?", b"!", b"|", b"+", b"-", b"0x1_0", b"'a'", b"\"s\"",
]


def seeds_of(dirs, max_bytes):
    found = []
    for d in dirs:
        for p in sorted(Path(d).rglob("*.cx")):
            if ".crux" in p.parts:
                continue
            data = p.read_bytes()
            if 0 < len(data) <= max_bytes:
                found.append(data)
    return found


def mutate(rng, data, seeds, max_bytes):
    out = bytearray(data)
    for _ in range(rng.randint(1, 4)):
        op = rng.randrange(5)
        n = len(out)
        if op == 0 and n:  # delete a span
            at = rng.randrange(n)
            del out[at:at + rng.randint(1, 16)]
        elif op == 1 and n:  # duplicate a span
            at = rng.randrange(n)
            out[at:at] = out[at:at + rng.randint(1, 32)]
        elif op == 2:  # insert a dictionary token
            at = rng.randrange(n + 1)
            out[at:at] = b" " + rng.choice(DICTIONARY) + b" "
        elif op == 3:  # swap two lines
            lines = bytes(out).split(b"\n")
            if len(lines) > 2:
                i, j = rng.randrange(len(lines)), rng.randrange(len(lines))
                lines[i], lines[j] = lines[j], lines[i]
                out = bytearray(b"\n".join(lines))
        else:  # splice a span of another seed
            other = rng.choice(seeds)
            at = rng.randrange(len(other))
            piece = other[at:at + rng.randint(1, 64)]
            where = rng.randrange(n + 1)
            out[where:where] = piece
    return bytes(out[:max_bytes])


def run(cruxc, path, work):
    try:
        r = subprocess.run([cruxc, "check", str(path), "--format", "json",
                            "--cache-root", str(work / "cache")],
                           cwd=path.parent, capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return None, b"", b"timeout"
    return r.returncode, r.stdout, r.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("cruxc")
    parser.add_argument("--runs", type=int, default=200)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    parser.add_argument("--scratch")
    parser.add_argument("--max-bytes", type=int, default=16384)
    parser.add_argument("--seeds", action="append", default=[])
    args = parser.parse_args()
    if args.runs < 1 or args.jobs < 1 or args.max_bytes < 1:
        print("frontend_fuzz: --runs / --jobs / --max-bytes must be positive", file=sys.stderr)
        return 2
    for d in args.seeds:
        if not Path(d).is_dir():
            print(f"frontend_fuzz: seed directory {d} not found", file=sys.stderr)
            return 2
    seeds = seeds_of([ROOT / d for d in SEED_DIRS] + [Path(d) for d in args.seeds], args.max_bytes)
    if not seeds:
        print("frontend_fuzz: no seeds", file=sys.stderr)
        return 2
    own = args.scratch is None
    scratch = Path(args.scratch or tempfile.mkdtemp(prefix="frontend-fuzz-"))
    findings = scratch / "findings"
    findings.mkdir(parents=True, exist_ok=True)

    def one(n):
        rng = random.Random(args.seed * 1_000_003 + n)
        data = mutate(rng, rng.choice(seeds), seeds, args.max_bytes)
        work = scratch / "runs" / str(n)
        work.mkdir(parents=True, exist_ok=True)
        src = work / "main.cx"
        src.write_bytes(data)
        code, out, err = run(args.cruxc, src, work)
        note = ""
        if code not in (0, 1):
            tail = err.decode("utf-8", "replace").strip().splitlines()[-1:]
            note = f"crashed: exit {code} {' '.join(tail)}\n"
        elif b"E9000" in out or b"E9000" in err:
            note = "internal compiler error (E9000)\n"
        if note:
            (findings / f"{n}.cx").write_bytes(data)
            (findings / f"{n}.txt").write_text(note, encoding="utf-8")
        shutil.rmtree(work, ignore_errors=True)
        return n, note

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(one, range(args.runs)))
    found = [(n, note) for n, note in results if note]
    for n, note in found[:20]:
        print(f"FINDING {n}: {note.strip()}")
    print(f"frontend_fuzz: {args.runs} runs (seed {args.seed}, {len(seeds)} seeds), "
          f"{len(found)} findings" + (f" in {findings}" if found else ""))
    if own and not found:
        shutil.rmtree(scratch, ignore_errors=True)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
