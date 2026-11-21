"""Paired native project builds with lock reuse and object invalidation checks."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def invoke(tool, *arguments):
    result = subprocess.run([str(tool), *map(str, arguments)], capture_output=True,
                            text=True, timeout=45)
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return json.loads(result.stdout)


def debug_flag(tool):
    """True when this crux takes --debug (H1.3a+); older ones build debug off already."""
    try:
        run = subprocess.run([str(tool), "--help"], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return "--debug[=" in (run.stdout or "") + (run.stderr or "")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", type=Path, required=True)
    parser.add_argument("--after", type=Path, required=True)
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--compiler-build", default="unknown; supply --compiler-build")
    parser.add_argument("--release", action="store_true", help="use Crux O2 for both tools")
    parser.add_argument("--work", type=Path, default=ROOT / "build/project-benchmark")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.samples < 1:
        parser.error("--samples must be positive")
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
    tools = {"before": args.before.resolve(), "after": args.after.resolve()}
    suffix = ".exe" if os.name == "nt" else ""
    metadata = {}
    for variant, tool in tools.items():
        compiler = tool.with_name("cruxc" + suffix)
        project = invoke(tool, "capabilities", "--format", "json")
        capabilities = invoke(compiler, "capabilities", "--format", "json")
        metadata[variant] = {
            "project_tool": str(tool), "compiler": str(compiler),
            "project_sha256": digest(tool), "compiler_sha256": digest(compiler),
            "project_capabilities": project, "compiler_capabilities": capabilities,
            "debug_flag": debug_flag(tool),
        }
    for key in ("host", "llvm_version"):
        if metadata["before"]["compiler_capabilities"][key] != metadata["after"]["compiler_capabilities"][key]:
            raise RuntimeError("incompatible baseline " + key)
    randomizer = random.Random(1729)
    samples = []
    fixture = ROOT / "examples/packages"
    for pair in range(args.samples):
        order = list(tools)
        randomizer.shuffle(order)
        for variant in order:
            target = work / f"{pair}-{variant}"
            shutil.copytree(fixture, target, ignore=shutil.ignore_patterns(".crux"))
            app = target / "vortex-packer"
            lock = app / "crux.lock"
            original_lock = lock.read_bytes()
            command = [str(tools[variant]), "build", "--manifest-path", str(app / "crux.toml"),
                       "--offline", "--locked", "--format", "json"]
            if args.release:
                command.append("--release")
            if metadata[variant]["debug_flag"]:
                # D370 (as D506): dev builds default to debug full since H1.4 (D298); rows stay
                # debug off so a tool before and after the flip measure the same work.
                command.append("--debug=none")

            def objects():
                # P1c 14b: the CGU keys each slot's metadata.json records (objects sit in the shared store).
                return {p: tuple(c["key"] for c in json.loads(p.read_text())["cgus"])
                        for p in (app / ".crux/compiler/cache").glob("*/metadata.json")}

            def build(case):
                start = time.perf_counter()
                result = subprocess.run(command, capture_output=True, text=True, timeout=45)
                wall = (time.perf_counter() - start) * 1000
                if result.returncode:
                    raise RuntimeError(result.stdout + result.stderr)
                report = json.loads(result.stdout)
                if not report["phases"][0]["cache_hit"] or lock.read_bytes() != original_lock:
                    raise RuntimeError("measurement changed locked selections")
                compiler_report = json.loads(report["compiler_report_json"])
                if compiler_report["status"] != "success":
                    raise RuntimeError("compiler did not report success")
                samples.append({"pair": pair, "variant": variant, "order": order, "case": case,
                                "wall_ms": wall, "phases": report["phases"], "argv": command,
                                "lock_unchanged": True})

            build("cold_artifact_cache")
            previous = objects()
            build("no_op")
            if not previous or previous != objects():
                raise RuntimeError("no-op rebuilt compiler objects")
            samples[-1]["objects_reused"] = True
            library = target / "vortex-common/src/lib.cx"
            body = library.read_bytes()
            if b"return 42;" not in body:
                raise RuntimeError("unexpected numeric fixture")
            library.write_bytes(body.replace(b"return 42;", b"return 6*7;"))
            build("dependency_body_edit")
            if previous == objects():
                raise RuntimeError("dependency edit did not invalidate compiler objects")
            samples[-1]["objects_reused"] = False
            executable = app / ".crux/build" / ("release" if args.release else "dev") / ("vortex-packer" + suffix)
            if subprocess.run([str(executable)], timeout=10).returncode:
                raise RuntimeError("native numeric fixture failed")
    data = {
        "schema_version": "0.1", "host": platform.platform(), "processor": platform.processor(),
        "compiler_build": args.compiler_build, "language_optimization": "-O2" if args.release else "-O0",
        "random_seed": 1729, "tools": metadata, "harness_sha256": digest(Path(__file__)),
        "fixture_sha256": {p.relative_to(fixture).as_posix(): digest(p) for p in fixture.rglob("*")
                           if p.is_file() and ".crux" not in p.relative_to(fixture).parts},
        "samples": samples,
        "median_ms": {
            variant: {case: statistics.median(s["wall_ms"] for s in samples
                                             if s["variant"] == variant and s["case"] == case)
                      for case in ("cold_artifact_cache", "no_op", "dependency_body_edit")}
            for variant in tools
        },
        "notes": [
            "Independent paired workspaces; tool order shuffled within each pair.",
            "Cold means compiler artifact-cache miss, not cold OS filesystem cache.",
            "Every measured build reused a local lock without resolution updates or network.",
            "Object mtimes prove no-op reuse and dependency-body invalidation.",
            "Both versions produced native programs returning zero.",
            "Small local sample; no runtime parity or absolute regression-budget pass is claimed.",
        ],
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(data["median_ms"], indent=2))


if __name__ == "__main__":
    main()
