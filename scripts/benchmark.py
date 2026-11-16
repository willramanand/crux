"""Measure real local-module builds; link-only samples need the host linker environment."""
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
    if args.samples<1: parser.error("--samples must be positive")
    compiler, work = args.compiler.resolve(), args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    capabilities=json.loads(subprocess.check_output([str(compiler),"capabilities","--format","json"],text=True))
    target=capabilities["targets"][0]["triple"]
    measurements = {key: [] for key in ("cold", "no_op", "private_body_edit", "public_signature_edit", "link_only")}
    stages = {key: [] for key in measurements}
    chain = "\n".join(f"fn step_{i}(x:i32):i32{{return " + (f"step_{i+1}(x)+1;}}" if i<31 else "x+1;}") for i in range(32))
    core_text="module bench.core;\n"+chain.replace("fn step_0(","public fn step_0(")
    api_text="module bench.api; import bench.core; public fn value(x:i32):i32{return core.step_0(x);}\n"
    base="module bench.main; import bench.api; fn main():i32{return api.value(1) as i32;}\n"
    for sample in range(args.samples):
        folder = work / f"sample-{time.time_ns()}-{sample}"
        folder.mkdir()
        source, output, timing = folder/"main.crn", folder/("app.exe" if os.name=="nt" else "app"), folder/"timings.json"
        source.write_text(base)
        (folder/"bench").mkdir()
        core=folder/"bench/core.crn"; api=folder/"bench/api.crn"
        core.write_text(core_text); api.write_text(api_text)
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
        core.write_text(core_text.replace("x+1;}","x+2;}"))
        build("private_body_edit")
        core.write_text(core_text)
        api.write_text(api_text.replace("value(x:i32):i32","value(x:i32):i64"))
        build("public_signature_edit")
        metadata_path = next(p for p in (work/".cairn/cache").glob("*/metadata.json") if json.loads(p.read_text())["output"] == str(output))
        cache = metadata_path.parent
        # Use the configured pinned backend, without assuming clang is on PATH.
        toolchain = (cache/"inputs").read_text().splitlines()
        clang = toolchain[2]
        start = time.perf_counter()
        run = subprocess.run([clang, "-target", target, str(cache/"module.o"), str(cache/"panic.o"), "-o", str(folder/("link-only.exe" if os.name=="nt" else "link-only"))], capture_output=True, text=True, timeout=30)
        if run.returncode: raise RuntimeError(run.stderr)
        measurements["link_only"].append((time.perf_counter()-start)*1000)
    summary = {}
    for name, samples in measurements.items():
        ordered = sorted(samples)
        summary[name] = {"samples_ms": samples, "median_ms": statistics.median(samples), "p95_nearest_rank_ms": ordered[max(0, int(len(samples)*.95+.999999)-1)]}
    result = {"schema_version": "0.1", "host": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(), "compiler": str(compiler), "compiler_build": args.compiler_build, "language_optimization": "-O0", "llvm_version": capabilities["llvm_version"], "target":target, "workload": "3 local modules: main, public API and 32 chained integer helpers; edits change an imported private body or public return type", "measurements": summary, "stage_samples": stages, "unsupported": {"generic_addition": "generics unsupported", "selective_dependency_rebuild": "all loaded modules currently share one object"}, "notes": "Cold means compiler artifact cache miss, not cold OS filesystem cache. Small sample count; p95 is a rough observed tail. No C/Rust comparison."}
    (work/"results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps({name: {key: value for key,value in stats.items() if key != "samples_ms"} for name,stats in summary.items()}, indent=2))


if __name__ == "__main__":
    main()
