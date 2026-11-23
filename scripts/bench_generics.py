"""G9 generics shape (R4c c8, D739): `gen_project.py --generics` vs its hand-monomorphized twin
(`--generics mono`), paired + interleaved cold and noop builds per (size, opt), CPU and wall medians,
the median of the per-pair generic / mono ratios, and the exe bytes of each side. Every build's exe
must exit with the generator's `expected_exit`. Timing rules: docs/PERFORMANCE.md (CPU ratio holds
under steady load; wall does not).

Usage: python -I scripts/bench_generics.py --crux build-release/crux.exe --work DIR [--samples 5]
       [--rows 10k:O0,10k:O2,100k:O0] [--out results.json]
"""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as bench  # noqa: E402

KEYS = ("cold_wall", "cold_cpu", "noop_wall", "noop_cpu")


def timed(tool, key_prefix, samples):
    run = bench.execute(tool.command(), tool.cwd(), tool.env(), 1800)
    if run.returncode != 0:
        raise SystemExit(f"build failed: {run.stdout}{run.stderr}")
    samples[f"{key_prefix}_wall"].append(run.wall_ms)
    samples[f"{key_prefix}_cpu"].append(run.cpu_ms)


def summary(generic, mono):
    out = {}
    for key in KEYS:
        g = [x for x in generic[key] if x is not None]
        m = [x for x in mono[key] if x is not None]
        pairs = [a / b for a, b in zip(generic[key], mono[key]) if a and b]
        out[key] = {"generic": round(statistics.median(g), 1) if g else None,
                    "mono": round(statistics.median(m), 1) if m else None,
                    "ratio": round(statistics.median(pairs), 3) if pairs else None}
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--rows", default="10k:O0,10k:O2,100k:O0")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    rows = []
    for spec in args.rows.split(","):
        size, opt = spec.split(":")
        tools, expected = {}, None
        for mode in ("generic", "mono"):
            project = args.work / f"{size}-{mode}"
            subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "gen_project.py"), "--size", size, "--seed",
                            "1", "--out", str(project), "--generics", mode], check=True, capture_output=True)
            expected = json.loads((project / "project.json").read_text())["expected_exit"]
            tool = bench.Crux("crux", args.crux.resolve())
            tool.setup(project, args.work / "build" / f"{size}-{mode}-{opt}", opt)
            tools[mode] = tool
        samples = {mode: {key: [] for key in KEYS} for mode in tools}
        exe_bytes = {}
        for i in range(args.samples):
            for mode in ("generic", "mono") if i % 2 == 0 else ("mono", "generic"):
                tool = tools[mode]
                tool.clean()
                timed(tool, "cold", samples[mode])
                timed(tool, "noop", samples[mode])
                exe = Path(tool.exe())
                code = subprocess.run([str(exe)], timeout=60).returncode
                if code != expected:
                    raise SystemExit(f"{size} {opt} {mode}: exit {code}, expected {expected}")
                exe_bytes[mode] = exe.stat().st_size
        row = {"size": size, "opt": opt, "samples": args.samples, "exe_bytes": exe_bytes}
        row |= summary(samples["generic"], samples["mono"])
        rows.append(row)
        print(json.dumps(row), flush=True)
    out = args.out or args.work / "bench_generics.json"
    out.write_text(json.dumps({"schema": "crux-generics-bench/1", "rows": rows}, indent=1) + "\n")


if __name__ == "__main__":
    main()
