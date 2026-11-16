"""Measure real whole-source builds; requires Cairn's host linker environment."""
import argparse
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--work", type=Path, default=Path("build/benchmark"))
    parser.add_argument("--samples", type=int, default=7)
    parser.add_argument("--compiler-build", default="unknown; supply --compiler-build")
    args = parser.parse_args()
    compiler, work = args.compiler.resolve(), args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    measurements = {key: [] for key in ("cold", "no_op", "private_body_edit", "public_signature_edit", "link_only")}
    stages = {key: [] for key in measurements}
    chain = "\n".join(f"fn step_{i}(x:i32):i32{{return " + (f"step_{i+1}(x)+1;}}" if i<31 else "x+1;}") for i in range(32))
    base = "module bench;\npublic fn api(x:i32):i32{return helper(x);}\nfn helper(x:i32):i32{return step_0(x);}\n" + chain + "\nfn main():i32{return api(1) as i32;}\n"
    for sample in range(args.samples):
        folder = work / f"sample-{time.time_ns()}-{sample}"
        folder.mkdir()
        source, output, timing = folder/"main.crn", folder/("app.exe" if os.name=="nt" else "app"), folder/"timings.json"
        source.write_text(base)
        def build(kind):
            start = time.perf_counter()
            run = subprocess.run([str(compiler), "build", str(source), "-o", str(output), "--timings", str(timing), "--format", "json"], cwd=work, capture_output=True, text=True, timeout=30)
            wall = (time.perf_counter()-start)*1000
            if run.returncode: raise RuntimeError(run.stdout+run.stderr)
            data = json.loads(timing.read_text())
            measurements[kind].append(wall)
            stages[kind].append(data)
        build("cold")
        build("no_op")
        source.write_text(base.replace("return step_0(x);", "return step_0(x)+1;"))
        build("private_body_edit")
        source.write_text(base.replace("public fn api(x:i32):i32", "public fn api(x:i32):i64"))
        build("public_signature_edit")
        metadata_path = next(p for p in (work/".cairn/cache").glob("*/metadata.json") if json.loads(p.read_text())["output"] == str(output))
        cache = metadata_path.parent
        # Use the configured pinned backend, without assuming clang is on PATH.
        toolchain = (cache/"inputs").read_text().splitlines()
        clang = toolchain[2]
        start = time.perf_counter()
        run = subprocess.run([clang, "-target", "x86_64-pc-windows-msvc" if os.name=="nt" else "x86_64-unknown-linux-gnu", str(cache/"module.o"), str(cache/"panic.o"), "-o", str(folder/("link-only.exe" if os.name=="nt" else "link-only"))], capture_output=True, text=True, timeout=30)
        if run.returncode: raise RuntimeError(run.stderr)
        measurements["link_only"].append((time.perf_counter()-start)*1000)
    summary = {}
    for name, samples in measurements.items():
        ordered = sorted(samples)
        summary[name] = {"samples_ms": samples, "median_ms": statistics.median(samples), "p95_nearest_rank_ms": ordered[max(0, int(len(samples)*.95+.999999)-1)]}
    result = {"schema_version": "0.1", "host": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(), "compiler": str(compiler), "compiler_build": args.compiler_build, "language_optimization": "-O0", "llvm_version": "23.1.1", "workload": "single module with 32 chained helpers, public api, helper and main; no package dependency graph", "measurements": summary, "stage_samples": stages, "unsupported": {"generic_addition": "generics unsupported", "dependency_invalidation": "imports/package graph unsupported"}, "notes": "Cold means compiler artifact cache miss, not cold OS filesystem cache. Small sample count; p95 is a rough observed tail. No C/Rust comparison."}
    (work/"results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps({name: {key: value for key,value in stats.items() if key != "samples_ms"} for name,stats in summary.items()}, indent=2))


if __name__ == "__main__":
    main()
