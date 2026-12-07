"""Borrow work budget calibration (borrow-stopgap.md D52 / D87, borrow-sparse.md D441).

    python -I scripts/borrow_calibrate.py --cruxc <build>/cruxc.exe --work <dir> [--gen 10k,100k]
                                          [--mix 100000,1000000] [--no-refusals] [--repeat R]
                                          [--floor F --per-byte K] [--json out.json]

Legit corpus (budget lifted, `--borrow-work-scale 0`): examples/*.cx, `lowering_mix` (scripts/benchmark_compile.py)
at the --mix sizes, `gen_project.py` projects at the --gen sizes (`crux check` with crux beside cruxc). Each row:
source bytes, total units, u/B, the largest body's units (CRUX_INTERNAL_BORROW_LOG lines) and its headroom
F / max body units (a lower bound: a body's budget is max(F, k x its bytes) >= F). D52: k = 16 x max u/B over
the corpus; every legit body should fit with >= 2x headroom.

Adversarial refusals (tests/borrow_shapes.py budget_cases at the default budget): verdict (E0002 expected), units
at refusal, CPU seconds (user + kernel, minimum over --repeat). D87: every refusal <= 10 s Debug CPU. CPU is
only meaningful on a quiet host (memory `shared-bench-host`: check Windows CPU first, compare paired runs).

Large adversarial bodies (--large, byte sizes): live borrowers scaled to each size, so the refusal works through
the whole per-byte budget (D449: the ceiling bounds it). Same columns as the refusals.

--floor / --per-byte only change the printed budget columns; they default to the compiler's constants, read from
src/borrowing.cpp `borrow_work_floor` / `borrow_work_per_byte` (D449 `borrow_work_ceiling` caps the column).
Legit rows that errored are counted at the end and make the exit code 1.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "scripts"))

import borrow_shapes  # noqa: E402
from borrow_bench import cpu_seconds  # noqa: E402

TIMEOUT_S = 1800
D87_CPU_S = 10.0


def compiler_constant(name):
    """-> the integer value of `constexpr uint64_t <name> = <v>;` in src/borrowing.cpp (fails loudly)."""
    import re
    text = (ROOT / "src" / "borrowing.cpp").read_text(encoding="utf-8")
    match = re.search(r"constexpr uint64_t " + name + r" = ([0-9']+);", text)
    if not match:
        raise SystemExit(f"borrow_calibrate: {name} not found in src/borrowing.cpp")
    return int(match.group(1).replace("'", ""))


def clean_env(log=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_")}
    if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
        env["CLYNX_STD_CACHE"] = "off"
    if "CLYNX_DAEMON" not in env and "CRUX_DAEMON" not in env:
        env["CLYNX_DAEMON"] = "off"
    if log is not None:
        env["CRUX_INTERNAL_BORROW_LOG"] = str(log)
    return env


def run(command, cwd, env):
    """-> (returncode, stdout, cpu seconds) of one child."""
    with subprocess.Popen([str(c) for c in command], cwd=str(cwd), env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace") as process:
        before = 0.0
        if os.name != "nt":
            import resource
            usage = resource.getrusage(resource.RUSAGE_CHILDREN)
            before = usage.ru_utime + usage.ru_stime
        try:
            stdout, stderr = process.communicate(timeout=TIMEOUT_S)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            raise SystemExit(f"timeout after {TIMEOUT_S} s: {command}")
        return process.returncode, stdout + stderr, cpu_seconds(process) - before


def log_lines(folder):
    lines = []
    for path in sorted(Path(folder).glob("*.jsonl")):
        lines += [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]
    return lines


def legit_row(name, command, cwd, folder, nbytes):
    log = folder / "log"
    shutil.rmtree(log, ignore_errors=True)
    rc, out, cpu = run(command, cwd, clean_env(log))
    lines = log_lines(log)
    if rc != 0 or not lines:
        return {"name": name, "bytes": nbytes, "error": f"exit {rc}: {out[:300]}"}
    units = sum(line["units"] for line in lines)
    top = max(lines, key=lambda line: line["units"])
    return {"name": name, "bytes": nbytes, "units": units, "bodies": len(lines), "max_body": top["units"],
            "max_body_fn": top.get("function"), "cpu": cpu}


def legit_corpus(cruxc, work, gens, mixes):
    import benchmark_compile
    rows = []
    for source in sorted((ROOT / "examples").glob("*.cx")):
        folder = work / "examples" / source.stem
        folder.mkdir(parents=True, exist_ok=True)
        copy = folder / source.name
        shutil.copyfile(source, copy)
        row = legit_row(f"examples/{source.name}", [cruxc, "check", copy, "--borrow-work-scale", "0"], folder,
                        folder, copy.stat().st_size)
        if "error" not in row:
            rows.append(row)
    for size in mixes:
        folder = work / f"mix-{size}"
        folder.mkdir(parents=True, exist_ok=True)
        text, _, _ = benchmark_compile.mix_program(size)
        source = folder / "main.cx"
        source.write_bytes(text.encode())
        rows.append(legit_row(f"lowering_mix {size}", [cruxc, "check", source, "--borrow-work-scale", "0"], folder,
                              folder, source.stat().st_size))
    crux = Path(cruxc).with_name("crux" + Path(cruxc).suffix)
    for size in gens:
        folder = work / f"gen-{size}"
        if not (folder / "project.json").exists():
            subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "gen_project.py"), "--size", size,
                            "--out", str(folder)], check=True, capture_output=True)
        meta = json.loads((folder / "project.json").read_text(encoding="utf-8"))["crux"]
        app = folder / Path(meta["manifest"]).parent
        # `crux check` needs prepared (path) dependencies: PKG0007 otherwise.
        subprocess.run([str(crux), "fetch"], cwd=str(app), env=clean_env(), check=True, capture_output=True)
        rows.append(legit_row(f"gen {size}", [crux, "check", "--borrow-work-scale", "0"], app, folder,
                              meta["bytes"]))
    return rows


def large_cases(sizes):
    """-> {name: (function, text)}: live borrowers grown until its body reaches each byte size."""
    cases = {}
    for size in sizes:
        n = 100
        while len(borrow_shapes.live_borrowers(n)) < size:
            n = n * 5 // 4
        cases[f"live borrowers {size} B"] = ("g", borrow_shapes.live_borrowers(n))
    return cases


def refusals(cruxc, work, repeat, cases=None):
    rows = []
    cases = borrow_shapes.budget_cases() if cases is None else cases
    for name, (function, text) in cases.items():
        folder = work / "refuse" / name.replace(" ", "_")
        folder.mkdir(parents=True, exist_ok=True)
        source = folder / "main.cx"
        source.write_bytes(("module budget; " + text + " fn main() {}").encode())
        best, verdict, units = None, None, None
        for _ in range(max(1, repeat)):
            log = folder / "log"
            shutil.rmtree(log, ignore_errors=True)
            rc, out, cpu = run([cruxc, "check", source, "--format", "json"], folder, clean_env(log))
            line = next((l for l in log_lines(log) if l.get("function") == function), {})
            verdict = line.get("code") or ("accept" if rc == 0 else f"exit {rc}")
            units = line.get("units")
            best = cpu if best is None else min(best, cpu)
        rows.append({"name": name, "bytes": source.stat().st_size, "verdict": verdict, "units": units,
                     "cpu": best})
    return rows


def report(legit, refused, floor, per_byte, ceiling):
    out = ["| legit | bytes | units | u/B | bodies | max body units | F / max body | budget(file) / units |",
           "|---|---|---|---|---|---|---|---|"]
    worst = 0.0
    for row in legit:
        if "error" in row:
            out.append(f"| {row['name']} | {row['bytes']} | {row['error']} | | | | | |")
            continue
        ub = row["units"] / row["bytes"]
        worst = max(worst, ub)
        budget = min(ceiling, max(floor, per_byte * row["bytes"]))
        out.append(f"| {row['name']} | {row['bytes']} | {row['units']} | {ub:.3f} | {row['bodies']} | "
                   f"{row['max_body']} ({row['max_body_fn']}) | {floor / max(1, row['max_body']):.1f} | "
                   f"{budget / max(1, row['units']):.2f} |")
    out.append("")
    out.append(f"max legit u/B {worst:.3f} -> D52 k = 16 x {worst:.3f} = {16 * worst:.2f} "
               f"(ceil {math.ceil(16 * worst)}); printed with F = {floor}, k = {per_byte}, ceiling = {ceiling}")
    if refused:
        out += ["", "| refusal | bytes | verdict | units | budget | CPU s (D87 <= 10) |", "|---|---|---|---|---|---|"]
        for row in refused:
            flag = "" if row["cpu"] <= D87_CPU_S else " OVER"
            out.append(f"| {row['name']} | {row['bytes']} | {row['verdict']} | {row['units']} | "
                       f"{min(ceiling, max(floor, per_byte * row['bytes']))} | {row['cpu']:.2f}{flag} |")
    return "\n".join(out)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cruxc", required=True, type=Path)
    ap.add_argument("--work", required=True, type=Path, help="scratch directory (C:\\repos\\tmp\\<short>)")
    ap.add_argument("--gen", default="10k,100k", help="gen_project sizes, comma-separated ('' = none)")
    ap.add_argument("--mix", default="100000,1000000", help="lowering_mix byte sizes ('' = none)")
    ap.add_argument("--no-refusals", action="store_true")
    ap.add_argument("--repeat", type=int, default=1, help="refusal runs; CPU = the minimum")
    ap.add_argument("--floor", type=int, default=None, help="F for the printed budget columns (default: compiler)")
    ap.add_argument("--per-byte", type=int, default=None, help="k for the printed budget columns (default: compiler)")
    ap.add_argument("--large", default="", help="large adversarial body byte sizes, comma-separated ('' = none)")
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)
    floor = compiler_constant("borrow_work_floor") if args.floor is None else args.floor
    per_byte = compiler_constant("borrow_work_per_byte") if args.per_byte is None else args.per_byte
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    gens = [s for s in args.gen.split(",") if s]
    mixes = [int(s) for s in args.mix.split(",") if s]
    large = [int(s) for s in args.large.split(",") if s]
    legit = legit_corpus(args.cruxc.resolve(), work, gens, mixes)
    refused = [] if args.no_refusals else refusals(args.cruxc.resolve(), work, args.repeat)
    if large:
        refused += refusals(args.cruxc.resolve(), work, args.repeat, large_cases(large))
    print(report(legit, refused, floor, per_byte, compiler_constant("borrow_work_ceiling")))
    if args.json:
        args.json.write_text(json.dumps({"legit": legit, "refusals": refused}, indent=1), encoding="utf-8")
    errored = [row["name"] for row in legit if "error" in row]
    if errored:
        print(f"{len(errored)} legit row(s) errored: {', '.join(errored)}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
