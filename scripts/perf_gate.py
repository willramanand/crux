"""Perf regression gate (fast-builds P1 step 3, docs/architecture/fast-builds.md "Measure + gate").

Two checks on the scripts/gen_project.py 10k project (seed 1):

Counter gate (default; .githooks/pre-push via the `perf-gate` ctest):
  Builds the Crux project with `crux build --timings` in four fixed states and compares every
  `counters` value of the timings JSON (schema 0.2) exactly with benchmarks/perf-gate/expected.json
  for this platform:
    cold      no .crux state (fresh compiler + runtime cache)
    noop      nothing changed since cold
    one-body  gen_project `--edit body --salt 1` (runtime cache warm)
    public    gen_project `--edit public --salt 1` from the restored base (P2 b5: `cgus_built` =
              the hub + its direct importers only, early cutoff)
  This gate bypasses the age-sensitive stat index. The timed gate uses normal cache behavior.
  Each built program must exit with the evaluator's expected exit. Counters are deterministic (same
  inputs + cache state -> same values on every run, checkout directory and cruxc build type), so any
  difference is a real change in work done: fail, or re-record with a reason.

  Re-record (intended change; same commit as the change):
    python -I scripts/perf_gate.py --crux PATH/crux --work DIR --record --reason "why"
  replaces this platform's entry only (others are kept) and appends to `history`.

Timed gate (`--timed`; phase ends and by hand, not pre-push):
  Paired interleaved A/B of `--crux` vs `--baseline-crux` through scripts/benchmark_builds.py (crux
  only, 10k, O0, scenarios noop / one-body / cold by default, 15 samples). No quiet host needed
  (D194): `--lease` is optional. Fails when a scenario's paired median CPU-time ratio
  (`cpu_ratio_median`: exact child-tree CPU, Windows cycle time / Linux rusage, robust to host
  contention unlike wall) exceeds `--max-ratio` (default 1.05 = 1 + the documented A/A noise) while
  the CPU medians differ by >= `--cpu-floor-ms` (default 5), or when a scenario has no ratio (failed
  build, any pair without a CPU sample on both sides). Contended samples are reported, not failed.
  The 1.05 limit is validated on Windows under load and on a quiet Linux host only (docs/PERFORMANCE.md).
  Each side with parallel_codegen builds with `-j 1` (D38: CPU gate is serial; -jN is judged on wall).
  `--crux-env NAME=VALUE` (test hook) sets a variable for the candidate's builds only, e.g.
  CRUX_INTERNAL_SLOW_LLVM_IR_MS (busy-waits in llvm_ir; tests/test_perf_gate.py).

expected.json (schema "crux-perf-gate/1"):
  {schema, project: {generator, size, seed}, scenarios: [...],
   platforms: {<os>-<machine>: {project: {format_version, crux_digest}, counters: {<scenario>:
     {<counter>: int}}, recorded_utc, reason, crux_version}},
   history: [{platform, recorded_utc, reason}]}

Exit: 0 pass, 1 gate failure, 2 usage / setup error.
"""
import argparse
import datetime
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds  # noqa: E402
import gen_project  # noqa: E402

SCHEMA = "crux-perf-gate/1"
TIMINGS_SCHEMA = "0.2"
SIZE, SEED = "10k", 1
SCENARIOS = ("cold", "noop", "one-body", "public")
TIMED_SCENARIOS = "noop,one-body,cold"
# D194: exact CPU time (Windows cycle time, Linux rusage) + 15 interleaved pairs keep the A/A median ratio within
# benchmark_builds.CPU_NOISE (0.05) even under full-core or bursty load, so the limit sits at 1 + that noise and a
# 10% slowdown fails under load (docs/PERFORMANCE.md "CPU-time gates").
MAX_RATIO = round(1 + benchmark_builds.CPU_NOISE, 2)
SAMPLES = 15
COUNTERS = ("functions_lowered", "ir_instructions", "cgus_built", "cgus_reused", "processes_spawned",
            "bytes_hashed", "borrow_work", "instances", "modules_checked", "object_bytes_reused",
            "object_digest_hits", "object_bytes_streamed",
            "link_input_bytes", "units_summarized", "units_tainted", "fns_tainted", "bodies_unparsed",
            "instances_placed", "fast_cgus", "llvm_cgus", "std_snapshot_hit")
DEFAULT_EXPECTED = ROOT / "benchmarks" / "perf-gate" / "expected.json"
EXE = benchmark_builds.EXE


class GateError(Exception):
    """Setup failure (exit 2): missing binary, failed build, wrong exit, bad timings JSON."""


def platform_key():
    system = {"win32": "windows", "linux": "linux", "darwin": "macos"}.get(sys.platform, sys.platform)
    return f"{system}-{platform.machine().lower()}"


def crux_digest(files):
    return gen_project.tree_digest({p: d for p, d in files.items() if p.startswith("crux/")})


def project_identity(files):
    return {"format_version": gen_project.FORMAT_VERSION, "crux_digest": crux_digest(files)}


def build(crux, app, timings):
    # Counters were recorded debug off; dev defaults to full since H1.4 (D298, D506).
    command = [str(crux), "build", "--manifest-path", str(app / "crux.toml"), "--offline", "--timings",
               str(timings), "--debug=none"]
    timings.unlink(missing_ok=True)  # a stale report from an earlier state must never be read back
    env = dict(os.environ)
    # Only the exact-work gate forces a full read. Otherwise crossing the two-second stat
    # guard between samples can turn a stream into an index hit without any source change.
    env["CRUX_INTERNAL_NO_STAT_CACHE"] = "1"
    if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
        env["CLYNX_STD_CACHE"] = "off"
    if "CLYNX_DAEMON" not in env and "CRUX_DAEMON" not in env:
        env["CLYNX_DAEMON"] = "off"
    run = subprocess.run(command, capture_output=True, text=True, timeout=600, env=env)
    if run.returncode:
        raise GateError(f"build failed (exit {run.returncode}): {' '.join(command)}\n{run.stdout}{run.stderr}")
    data = json.loads(timings.read_text())
    if data.get("schema_version") != TIMINGS_SCHEMA:
        raise GateError(f"timings schema {data.get('schema_version')!r}, gate needs {TIMINGS_SCHEMA}")
    counters = data.get("counters")
    if not isinstance(counters, dict) or sorted(counters) != sorted(COUNTERS):
        raise GateError(f"timings counters {counters!r} do not match {COUNTERS}")
    return counters


def check_exit(app, expected, label):
    exe = app / ".crux" / "build" / "dev" / ("app" + EXE)
    code = subprocess.run([str(exe)], capture_output=True, timeout=120).returncode
    if code != expected:
        raise GateError(f"{label}: program exit {code}, evaluator expects {expected}")


def measure(crux, work):
    """Builds the four gate states and returns ({scenario: counters}, project identity)."""
    crux = Path(crux).resolve()
    if not crux.is_file() or not crux.with_name("cruxc" + EXE).is_file():
        raise GateError(f"missing {crux} or its sibling cruxc")
    work = Path(work).resolve()
    project = work / "project"
    base, info = gen_project.generate(SEED, SIZE)
    benchmark_builds.write_files(project, base, "crux")
    app = project / "crux" / "app"
    benchmark_builds.remove(app / ".crux")
    benchmark_builds.remove(app / "crux.lock")  # a reused work dir may hold a lock from an older lock format
    timings = work / "timings.json"
    results = {}
    results["cold"] = build(crux, app, timings)
    check_exit(app, info["expected_exit"], "cold")
    results["noop"] = build(crux, app, timings)
    check_exit(app, info["expected_exit"], "noop")
    for scenario, op in (("one-body", "body"), ("public", "public")):
        edited, edit_info = gen_project.generate(SEED, SIZE, edit=op, salt=1)
        changed = {p: d for p, d in edited.items() if base.get(p) != d}
        try:
            benchmark_builds.write_files(project, changed, "crux")
            results[scenario] = build(crux, app, timings)
            check_exit(app, edit_info["expected_exit"], scenario)
        finally:  # leave the base tree, so the next run starts from the same bytes
            benchmark_builds.write_files(project, {p: base[p] for p in changed if p in base}, "crux")
    return results, project_identity(base)


def compare(expected, actual):
    """Exact counter comparison; returns failure lines (empty = pass)."""
    problems = []
    for scenario in sorted(set(expected) | set(actual)):
        want, got = expected.get(scenario), actual.get(scenario)
        if want is None or got is None:
            problems.append(f"{scenario}: scenario {'missing from expected.json' if want is None else 'not measured'}")
            continue
        for name in sorted(set(want) | set(got)):
            if want.get(name) != got.get(name):
                delta = ""
                if isinstance(want.get(name), int) and isinstance(got.get(name), int):
                    delta = f" ({got[name] - want[name]:+d})"
                problems.append(f"{scenario}.{name}: expected {want.get(name)}, got {got.get(name)}{delta}")
    return problems


def load_expected(path):
    try:
        data = json.loads(Path(path).read_text())
    except FileNotFoundError:
        return None
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        schema = data.get("schema") if isinstance(data, dict) else type(data).__name__
        raise GateError(f"{path}: schema {schema!r}, expected {SCHEMA}")
    platforms = data.get("platforms")
    if not isinstance(platforms, dict) or not isinstance(data.get("history"), list) or not all(
            isinstance(entry, dict) and isinstance(entry.get("counters"), dict) for entry in platforms.values()):
        raise GateError(f"{path}: malformed platforms / history")
    return data


def counter_gate(args):
    expected = load_expected(args.expected)
    key = platform_key()
    entry = (expected or {}).get("platforms", {}).get(key)
    actual, identity = measure(args.crux, args.work)
    if args.record:
        record(args, expected, key, actual, identity)
        return 0
    if entry is None:
        print(f"FAIL perf gate: no expected counters for {key} in {args.expected}; record them with "
              f"--record --reason \"...\"")
        print(json.dumps(actual, indent=1))
        return 1
    problems = []
    if entry.get("project") != identity:
        problems.append(f"generated project changed: expected {entry.get('project')}, got {identity}")
    problems += compare(entry["counters"], actual)
    if problems:
        print(f"FAIL perf gate ({key}, {args.expected}):")
        for line in problems:
            print(f"  {line}")
        print("intended change -> re-record in the same commit: python -I scripts/perf_gate.py --crux PATH "
              "--work DIR --record --reason \"...\"")
        return 1
    print(f"perf gate: counters match {key} ({', '.join(SCENARIOS)})")
    return 0


def record(args, expected, key, actual, identity):
    version = subprocess.run([str(Path(args.crux).resolve()), "--version"], capture_output=True,
                             text=True).stdout.strip()
    stamp = datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")
    data = expected or {"schema": SCHEMA, "project": {"generator": "scripts/gen_project.py", "size": SIZE,
                                                      "seed": SEED},
                        "scenarios": list(SCENARIOS), "platforms": {}, "history": []}
    data["platforms"][key] = {"project": identity, "counters": actual, "recorded_utc": stamp,
                              "reason": args.reason, "crux_version": version}
    data["platforms"] = dict(sorted(data["platforms"].items()))
    data["history"].append({"platform": key, "recorded_utc": stamp, "reason": args.reason})
    path = Path(args.expected)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=1) + "\n")
    print(f"recorded {key} counters in {path}: {args.reason}")


def cpu_delta(pair):
    return (pair.get("a_cpu_median_ms") or 0.0) - (pair.get("b_cpu_median_ms") or 0.0)


def timed_verdict(document, max_ratio, scenarios, floor_ms=benchmark_builds.CPU_FLOOR_MS):
    """Failure lines for the A/B document of benchmark_builds (empty = pass) + notes. A ratio over `max_ratio`
    whose CPU medians differ by less than `floor_ms` is a note (D194: a 10k noop is ~15 ms of process start)."""
    problems, notes = [], []
    rows = {(r["tool"], r["scenario"]): r for r in document.get("results", [])}
    pairs = {r["scenario"]: r for r in document.get("ab", [])}
    for scenario in scenarios:
        for tool in ("crux", "crux-baseline"):
            row = rows.get((tool, scenario))
            if row is None or row.get("status") != "ok":
                problems.append(f"{scenario}: {tool} {'missing' if row is None else row.get('status')} "
                                f"{(row or {}).get('errors', '')}")
            elif row.get("contended"):
                notes.append(f"{scenario}: {tool} ran on a contended host (CPU ratio still gates)")
        pair = pairs.get(scenario)
        ratio = pair.get("cpu_ratio_median") if pair else None
        if ratio is None:
            problems.append(f"{scenario}: no paired CPU-time ratio")
        elif benchmark_builds.cpu_pair_problem(pair):
            problems.append(f"{scenario}: {benchmark_builds.cpu_pair_problem(pair)}")
        elif ratio > max_ratio and cpu_delta(pair) >= floor_ms:
            problems.append(f"{scenario}: CPU-time ratio {ratio} > {max_ratio} (wall {pair.get('ratio_median')}, "
                            f"{pair.get('a_median_ms')} vs {pair.get('b_median_ms')} ms)")
        else:
            notes.append(f"{scenario}: CPU-time ratio {ratio} (wall {pair.get('ratio_median')})" +
                         (f" under the {floor_ms:g} ms floor" if ratio > max_ratio else ""))
    return problems, notes


def serial_args(crux):
    """`-j 1` for a crux whose cruxc has parallel_codegen, else nothing (D38: the CPU-time gate is serial;
    worker threads add contention CPU that would drown the ratio, and a pre-13 cruxc has no -j)."""
    cruxc = Path(crux).resolve().with_name("cruxc" + EXE)
    try:
        run = subprocess.run([str(cruxc), "capabilities"], capture_output=True, text=True, timeout=60)
        features = json.loads(run.stdout).get("features", []) if run.returncode == 0 else []
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise GateError(f"{cruxc} capabilities: {error}") from error
    return ["-j", "1"] if "parallel_codegen" in features else []


def timed_gate(args):
    if not args.baseline_crux:
        raise GateError("--timed needs --baseline-crux")
    work = Path(args.work).resolve()
    out = work / "timed.json"
    argv = ["--crux", str(args.crux), "--baseline-crux", str(args.baseline_crux), "--tools", "crux",
            "--work", str(work / "timed"), "--out", str(out), "--label", "perf-gate", "--sizes", SIZE,
            "--seed", str(SEED), "--opts", "O0", "--scenarios", args.scenarios, "--samples", str(args.samples),
            "--timeout", "600"]
    if args.lease:  # optional since D194: exact CPU time, paired + interleaved, needs no quiet host
        argv += ["--lease", str(args.lease)]
    if args.lease_owner:
        argv += ["--lease-owner", args.lease_owner]
    for item in args.crux_env:
        argv += ["--crux-env", item]
    argv += [f"--crux-arg={item}" for item in serial_args(args.crux)]
    argv += [f"--baseline-crux-arg={item}" for item in serial_args(args.baseline_crux)]
    if out.exists():
        out.unlink()
    code = benchmark_builds.main(argv)
    if code or not out.is_file():
        raise GateError(f"benchmark_builds exited {code}")
    problems, notes = timed_verdict(json.loads(out.read_text()), args.max_ratio, args.scenarios.split(","),
                                    args.cpu_floor_ms)
    for line in notes:
        print(f"  {line}")
    if problems:
        print(f"FAIL timed perf gate (max CPU-time ratio {args.max_ratio}):")
        for line in problems:
            print(f"  {line}")
        return 1
    print(f"timed perf gate: every CPU-time ratio <= {args.max_ratio}")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", type=Path, required=True, help="crux executable (cruxc beside it)")
    parser.add_argument("--work", type=Path, help="scratch directory (default: a temporary one, removed)")
    parser.add_argument("--expected", type=Path, default=DEFAULT_EXPECTED)
    parser.add_argument("--record", action="store_true", help="re-record this platform's counters")
    parser.add_argument("--reason", help="why the counters changed (required with --record)")
    parser.add_argument("--timed", action="store_true", help="paired A/B CPU-time ratio check instead")
    parser.add_argument("--baseline-crux", type=Path, help="--timed: baseline crux (cruxc beside it)")
    parser.add_argument("--lease", type=Path, help="--timed: shared host lease file (optional, D194)")
    parser.add_argument("--lease-owner", help="--timed: lease owner (default: benchmark_builds')")
    parser.add_argument("--max-ratio", type=float, default=MAX_RATIO)
    parser.add_argument("--cpu-floor-ms", type=float, default=benchmark_builds.CPU_FLOOR_MS)
    parser.add_argument("--samples", type=int, default=SAMPLES)
    parser.add_argument("--scenarios", default=TIMED_SCENARIOS)
    parser.add_argument("--crux-env", action="append", default=[], metavar="NAME=VALUE",
                        help="--timed: environment for the candidate's builds only (test hook)")
    args = parser.parse_args(argv)
    if args.record and (args.timed or not (args.reason or "").strip()):
        parser.error("--record needs a non-empty --reason and is not combined with --timed")
    scratch = None
    if args.work is None:
        scratch = args.work = Path(tempfile.mkdtemp(prefix="crux-perf-gate-"))
    try:
        try:
            return timed_gate(args) if args.timed else counter_gate(args)
        except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as error:
            # unreadable / corrupt expected.json or timings JSON, hung build: setup error, not a verdict
            raise GateError(f"{type(error).__name__}: {error}") from error
    except GateError as error:
        print(f"perf gate error: {error}")
        return 2
    finally:
        if scratch is not None:
            shutil.rmtree(scratch, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
