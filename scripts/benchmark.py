"""Measure real local-module builds; link-only samples need the host linker environment."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import time


def captured_link(config, objects, output):
    """The direct linker argv cruxc runs (src/main.cpp link_command), from the generated config."""
    text = config.read_text()
    define = lambda name: re.search(r"#define " + name + r" (.*)", text).group(1)
    linker = re.fullmatch(r'R"\((.*)\)"', define("CRUX_LINKER_PATH")).group(1)
    captured = re.findall(r'R"crux\((.*?)\)crux"', define("CRUX_LINK_ARGUMENTS"))
    placeholder_in = re.fullmatch(r'"(.*)"', define("CRUX_LINK_INPUT_PLACEHOLDER")).group(1)
    placeholder_out = re.fullmatch(r'"(.*)"', define("CRUX_LINK_OUTPUT_PLACEHOLDER")).group(1)
    if not captured: raise RuntimeError(f"{config}: no captured link command (check-only compiler?)")
    arguments = [linker]
    for argument in captured:
        if argument == placeholder_in: arguments += objects
        elif placeholder_out and argument.endswith(placeholder_out): arguments.append(argument[:-len(placeholder_out)] + output)
        else: arguments.append(argument)
    return arguments

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--work", type=Path, default=Path("build/benchmark"))
    parser.add_argument("--samples", type=int, default=7)
    parser.add_argument("--compiler-build", default="unknown; supply --compiler-build")
    parser.add_argument("--release", action="store_true", help="measure Crux release optimization separately")
    parser.add_argument("--legacy-link",action="store_true",help="control experiment: link-only through the clang driver (pre-step-5 path)")
    args = parser.parse_args()
    if args.samples<1: parser.error("--samples must be positive")
    compiler, work = args.compiler.resolve(), args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    cache_values={}
    for line in (compiler.parent/"CMakeCache.txt").read_text().splitlines():
        if line and not line.startswith(("#","//")) and ":" in line and "=" in line:
            cache_values[line.split(":",1)[0]]=line.split("=",1)[1]
    environment=dict(os.environ)
    if "CLYNX_STD_CACHE" not in environment and "CRUX_STD_CACHE" not in environment:
        environment["CLYNX_STD_CACHE"] = "off"
    if "CLYNX_DAEMON" not in environment and "CRUX_DAEMON" not in environment:
        environment["CLYNX_DAEMON"] = "off"
    for variable in ("INCLUDE","LIB"):
        if cache_values.get("CRUX_HOST_"+variable):environment[variable]=cache_values["CRUX_HOST_"+variable]
    capabilities=json.loads(subprocess.check_output([str(compiler),"capabilities","--format","json"],text=True))
    target=capabilities["targets"][0]["triple"]
    measurements = {key: [] for key in ("cold", "no_op", "private_body_edit", "public_signature_edit", "link_only")}
    stages = {key: [] for key in measurements}
    chain = "\n".join(f"fn step_{i}(x:i32):i32{{return " + (f"step_{i+1}(x)+1;}}" if i<31 else "x+1;}") for i in range(32))
    core_text="module bench::core;\n"+chain.replace("fn step_0(","pub fn step_0(")
    api_text="module bench::api; import bench::core; pub fn value(x:i32):i32{return core::step_0(x);}\n"
    base="module bench::main; import bench::api; fn main():i32{return api::value(1) as i32;}\n"
    for sample in range(args.samples):
        folder = work / f"sample-{time.time_ns()}-{sample}"
        folder.mkdir()
        source, output, timing = folder/"main.cx", folder/("app.exe" if os.name=="nt" else "app"), folder/"timings.json"
        source.write_text(base)
        (folder/"bench").mkdir()
        core=folder/"bench/core.cx"; api=folder/"bench/api.cx"
        core.write_text(core_text); api.write_text(api_text)
        def build(kind):
            start = time.perf_counter()
            run = subprocess.run([str(compiler), "build", str(source), "-o", str(output), "--timings", str(timing), "--format", "json",*(["--release"] if args.release else [])], cwd=work, env=environment,capture_output=True, text=True, timeout=30)
            wall = (time.perf_counter()-start)*1000
            if run.returncode: raise RuntimeError(run.stdout+run.stderr)
            data = json.loads(timing.read_text())
            measurements[kind].append(wall)
            stages[kind].append(data)
            expected=34 if kind=="private_body_edit" else 33
            observed=subprocess.run([str(output)],env=environment,capture_output=True,timeout=10)
            if observed.returncode!=expected:raise RuntimeError(f"{kind}: expected {expected}, got {observed.returncode}")
        build("cold")
        build("no_op")
        core.write_text(core_text.replace("x+1;}","x+2;}"))
        build("private_body_edit")
        core.write_text(core_text)
        api.write_text(api_text.replace("value(x:i32):i32","value(x:i32):i64"))
        build("public_signature_edit")
        metadata_path = next(p for p in (work/".crux/compiler/cache").glob("*/metadata.json") if json.loads(p.read_text())["output"] == str(output))
        cache = metadata_path.parent
        # Use the configured pinned backend, without assuming clang is on PATH.
        config_text = (compiler.parent/"generated"/"config.hpp").read_text()
        clang = re.search(r'#define CRUX_CLANG_PATH R"\((.*)\)"', config_text).group(1)
        # One object per CGU (P1c D33), in CGU order, from the shared store (P1c 14b, D40).
        store = cache.parent.parent/"objects"
        cgu_objects = [store/(cgu["key"]+".o") for cgu in json.loads(metadata_path.read_text())["cgus"]]
        objects = [*map(str, cgu_objects), str(cache/"panic.o")]
        link_output = str(folder/("link-only.exe" if os.name=="nt" else "link-only"))
        if args.legacy_link:
            # Control: the clang driver link cruxc used before fast-builds step 5.
            linker_options=["-fuse-ld=lld"] if os.name=="nt" else []
            link_args=[clang, "-target", target, *objects, "-o", link_output, *linker_options]
        else:
            # cruxc's own link: the lld argv captured at configure time (scripts/link_command.cmake).
            link_args=captured_link(compiler.parent/"generated"/"config.hpp", objects, link_output)
            linker_options=link_args[1:]
        start = time.perf_counter()
        run = subprocess.run(link_args,env=environment,capture_output=True, text=True, timeout=30)
        if run.returncode: raise RuntimeError(run.stderr)
        measurements["link_only"].append((time.perf_counter()-start)*1000)
    summary = {}
    for name, samples in measurements.items():
        ordered = sorted(samples)
        summary[name] = {"samples_ms": samples, "median_ms": statistics.median(samples), "p95_nearest_rank_ms": ordered[max(0, int(len(samples)*.95+.999999)-1)]}
    result = {"schema_version": "0.1", "host": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(), "compiler": str(compiler), "compiler_build": args.compiler_build, "language_optimization": "-O2" if args.release else "-O0", "llvm_version": capabilities["llvm_version"], "target":target, "workload": "3 local modules: main, public API and 32 chained integer helpers; edits change an imported private body or public return type", "measurements": summary, "stage_samples": stages, "unsupported": {"generic_addition": "generics unsupported", "selective_dependency_rebuild": "all loaded modules currently share one object"}, "notes": "Cold means compiler artifact cache miss, not cold OS filesystem cache. Small sample count; p95 is a rough observed tail. No C/Rust comparison."}
    result["compiler_version"]=capabilities["compiler_version"]
    result["harness_sha256"]=hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    result["selected_lld"]=cache_values.get("CRUX_SELECTED_LLD") or ("bundled lld-link" if os.name=="nt" else "system default")
    result["compiler_sha256"]=hashlib.sha256(compiler.read_bytes()).hexdigest()
    result["toolchain_environment"]={key:environment.get(key) for key in ("INCLUDE","LIB")}
    result["output_validation"]="every timed build executed and checked after the timing interval"
    result["link_only_flags"]=linker_options
    result["link_only_path"]="clang driver (legacy control)" if args.legacy_link else "captured lld argv (cruxc link)"
    (work/"results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps({name: {key: value for key,value in stats.items() if key != "samples_ms"} for name,stats in summary.items()}, indent=2))


if __name__ == "__main__":
    main()
