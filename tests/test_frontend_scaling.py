"""P2 a2 gate: one-body rebuild CPU scales ~linearly from 100k to 1M lines (slow label).

usage: python -I tests/test_frontend_scaling.py CRUX WORK [--max-ratio 11] [--samples N]

Generates the classic 100k and 1M projects (scripts/gen_project.py, seed 1), builds each once
(untimed), then times `--edit body --salt s` rebuilds (whole process tree CPU, as
scripts/benchmark_builds.py measures it) and fails when median CPU(1M) / median CPU(100k) is over
the ratio. 10x the lines; > 11x = a frontend phase grew superlinear (the 0.3.13 -> 0.4 creep was
resolve_and_typecheck bodies 3.6x at 1M, fast-builds-p2.md a2). Prints each sample's stage split.
"""
import json
import pathlib
import shutil
import statistics
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]  # -I leaves the script dir out
import benchmark_builds as bench  # noqa: E402
import job_guard  # noqa: E402


def generate(out, size, edit="none", salt=1):
    command = [sys.executable, "-I", str(ROOT / "scripts" / "gen_project.py"), "--size", size, "--seed", "1",
               "--out", str(out), "--edit", edit]
    if edit != "none":
        command += ["--salt", str(salt)]
    subprocess.run(command, check=True, capture_output=True)


def build(crux, project, timings=None):
    app = project / "crux" / "app"
    command = [str(crux), "build", "--manifest-path", str(app / "crux.toml"), "--offline", "--debug=none"]
    if timings:
        command += ["--timings", str(timings)]
    done = bench.execute(command, str(app), None, 3600)
    if done.returncode:
        raise SystemExit(f"build of {project.name} failed (rc {done.returncode}):\n{done.stderr[-3000:]}")
    if done.cpu_ms is None:
        raise SystemExit(f"build of {project.name}: no CPU sample")
    return done.cpu_ms


def one_body_cpu(crux, work, size, samples):
    project = work / size
    generate(project, size)
    build(crux, project)
    cpu = []
    for salt in range(1, samples + 1):
        generate(project, size, "body", salt)
        report = work / f"{size}-timings.json"
        cpu.append(build(crux, project, report))
        stages = json.loads(report.read_text())["milliseconds"]
        top = sorted(((ms, name) for name, ms in stages.items() if ms >= 50), reverse=True)[:6]
        print(f"{size} salt {salt}: cpu {cpu[-1]:.0f} ms; " + ", ".join(f"{n} {ms:.0f}" for ms, n in top),
              flush=True)
        generate(project, size)
        build(crux, project)
    return statistics.median(cpu)


def main():
    args = sys.argv[1:]
    max_ratio, samples = 11.0, 3
    if "--max-ratio" in args:
        at = args.index("--max-ratio")
        max_ratio = float(args[at + 1])
        del args[at:at + 2]
    if "--samples" in args:
        at = args.index("--samples")
        samples = int(args[at + 1])
        del args[at:at + 2]
    if len(args) != 2:
        print(__doc__)
        return 2
    job_guard.die_with_me()
    crux, work = pathlib.Path(args[0]).resolve(), pathlib.Path(args[1])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    small = one_body_cpu(crux, work, "100k", samples)
    large = one_body_cpu(crux, work, "1M", samples)
    ratio = large / small
    verdict = "PASS" if ratio <= max_ratio else "FAIL"
    print(f"frontend scaling: one-body CPU 100k {small:.0f} ms, 1M {large:.0f} ms, "
          f"ratio {ratio:.2f} (<= {max_ratio}) {verdict}")
    if verdict == "PASS":
        shutil.rmtree(work, ignore_errors=True)
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
