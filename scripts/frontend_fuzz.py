"""Differential mutation fuzz of the Crux frontend stages vs the C++ ones (P3,
docs/architecture/frontend-crux.md "Differential harness": fuzz stage per ported stage).

  frontend_fuzz.py CRUXC --stage parse [--runs N] [--seed S] [--jobs N] [--scratch DIR]
                   [--max-bytes N] [--seeds DIR ...]

The libFuzzer harnesses (tests/fuzz/fuzz_frontend.cpp) link the C++ frontend only; the Crux
stages live in cxfront inside cruxc, so this driver mutates seed sources and runs `cruxc check`
under both frontends, the way scripts/frontend_diff.py does for the fixed corpus.

Stage `parse` (P3.2b): each input = a seed with 1..4 seeded mutations (span delete / duplicate,
a token from the dictionary inserted, two lines swapped, a span spliced in from another seed),
at most --max-bytes (16 KiB, the libFuzzer frontend cap D151). Both sides run with
CRUX_INTERNAL_DUMP=ast; a finding = a side that crashed (exit not 0 / 1, or a timeout) or any
difference in exit status, stdout (the JSON diagnostics) or the sorted AST dump blocks. A
mutant the Crux parser does not take falls back to the C++ parse (D-P3.31), so it must match
too; the summary counts the mutants the Crux parser took whole (CRUX_INTERNAL_PARSE_STATS:
fallback 0). Run COUNT, not time (D96): the same --seed and --runs replay the same inputs.

Seeds (default): tests/fuzz/regressions, tests/fuzz/text, tests/fuzz/fmt, tests/fuzz/r4 and
examples/ (*.cx), plus every *.cx under each --seeds DIR. Findings are written to
<scratch>/findings/<n>.cx with a <n>.txt note; exit 0 = no finding, 1 = findings, 2 = usage.
"""
import argparse
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from frontend_diff import dump_blocks, first_difference  # noqa: E402

SEED_DIRS = ["tests/fuzz/regressions", "tests/fuzz/text", "tests/fuzz/fmt", "tests/fuzz/r4",
             "examples"]
STAGES = ("parse",)
FALLBACK = re.compile(r"parse fallback (\d+) of (\d+)")
# Fragments the parser branches on: the ported P3.2b forms first, then plain punctuation.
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


def run(cruxc, path, frontend, work, dump):
    dump.unlink(missing_ok=True)
    env = dict(os.environ, CRUX_INTERNAL_DUMP=f"ast:{dump}", CRUX_INTERNAL_PARSE_STATS="1")
    try:
        r = subprocess.run([cruxc, "check", str(path), "--format", "json",
                            f"--frontend={frontend}", "--cache-root", str(work / f"cache-{frontend}")],
                           cwd=path.parent, capture_output=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return None, b"", [], b"timeout"
    return r.returncode, r.stdout, dump_blocks(dump, frontend), r.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("cruxc")
    parser.add_argument("--stage", required=True, choices=STAGES)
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
        cxx = run(args.cruxc, src, "cxx", work, work / "ast.cxx")
        crux = run(args.cruxc, src, "crux", work, work / "ast.crux")
        note = ""
        for side, r in (("cxx", cxx), ("crux", crux)):
            if r[0] not in (0, 1):
                tail = r[3].decode("utf-8", "replace").strip().splitlines()[-1:]
                note += f"{side} crashed: exit {r[0]} {' '.join(tail)}\n"
        if not note and cxx[:3] != crux[:3]:
            note = f"differ: exit {cxx[0]} vs {crux[0]}, stdout same {cxx[1] == crux[1]}"
            for a, b in zip(cxx[2], crux[2]):
                if a != b:
                    note += ", block " + a.split(b"\n", 1)[0].decode("utf-8", "replace")
                    note += first_difference(a, b)
                    break
            else:
                note += f", blocks {len(cxx[2])} vs {len(crux[2])}"
            note += "\n"
        if note:
            (findings / f"{n}.cx").write_bytes(data)
            (findings / f"{n}.txt").write_text(note, encoding="utf-8")
        shutil.rmtree(work, ignore_errors=True)
        stats = FALLBACK.search(crux[3].decode("utf-8", "replace"))
        return n, note, bool(stats and stats.group(1) == "0")

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(one, range(args.runs)))
    found = [(n, note) for n, note, _ in results if note]
    taken = sum(1 for _, _, whole in results if whole)
    for n, note in found[:20]:
        print(f"FINDING {n}: {note.strip()}")
    print(f"frontend_fuzz: {args.stage} {args.runs} runs (seed {args.seed}, {len(seeds)} seeds), "
          f"{taken} parsed whole by the Crux parser, {len(found)} findings" + (f" in {findings}" if found else ""))
    if own and not found:
        shutil.rmtree(scratch, ignore_errors=True)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
