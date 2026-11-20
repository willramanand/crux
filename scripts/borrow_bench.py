"""Borrow-pass scaling table (borrow-sparse.md sp1): probe shape x size (n, 2n, 4n, 8n) -> work units, source
bytes, units per byte, ratios and CPU time of `cruxc check`.

    python -I scripts/borrow_bench.py --cruxc <cruxc> --work <dir> [--tier fast|slow] [--shapes a,b]
                                      [--sizes name=n,...] [--repeat R] [--cpu] [--json out.json]
                                      [--lease PATH --lease-owner NAME]

Programs come from tests/borrow_shapes.py (`"module scaling; " + scaling_probes(n)[shape]`, exactly what
tests/test_compiler.py `scaling_units` checks), the budget lifted (`--borrow-work-scale 0`); units = the
`borrow_work` timings counter, bytes = the source file size, so a row equals the test's value for the same
(shape, n). Units are deterministic. CPU time (user + kernel seconds, minimum over --repeat runs) only with
--cpu: take it from a Release build, and under the shared host lease (--lease, scripts/host_lease.py;
memory `shared-bench-host`) - Debug CPU or a loaded host is not a scaling measurement.
Columns: x2 = units / the previous size's units (each step doubles n); x4 = units / the units two sizes back (the 4n row = units(4n) / units(n),
the D106 gate: <= 4.4, with u/B <= 7 at 4n); cpu x2 likewise (floored at 0.05 s).
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import platform
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "tests"))

import borrow_shapes  # noqa: E402

MULTIPLES = (1, 2, 4, 8)
TIMEOUT_S = 1800
LEASE_MINUTES = 30
# Base size n per shape: the sizes the fast / slow tiers of tests/test_compiler.py use (test_borrow_scaling /
# test_borrow_scaling_slow), and for the R4a+ shapes the sizes that cost about the same.
SIZES = {
    "fast": {"whiles": 2, "seqloops": 50, "discards": 3, "widematch": 200, "borrowers": 200, "partialmoves": 200,
             "nloops2": 15, "nloops3": 15, "chain": 15, "depth": 15, "breaks": 15, "indirect": 50,
             "reborrows": 50, "defers": 50},
    "slow": {"whiles": 40, "seqloops": 1000, "discards": 15, "widematch": 2000, "borrowers": 1000,
             "partialmoves": 1000, "nloops2": 30, "nloops3": 30, "chain": 30, "depth": 30, "breaks": 30,
             "indirect": 500, "reborrows": 200, "defers": 500},
}


def cpu_seconds(process):
    """User + kernel CPU seconds of a finished child (Windows: its handle is still open; POSIX: rusage delta)."""
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        times = [wintypes.FILETIME() for _ in range(4)]
        if not ctypes.windll.kernel32.GetProcessTimes(wintypes.HANDLE(int(process._handle)),
                                                      *map(ctypes.byref, times)):
            return float("inf")
        ticks = lambda t: (t.dwHighDateTime << 32) | t.dwLowDateTime
        return (ticks(times[2]) + ticks(times[3])) / 1e7
    import resource
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def measure(cruxc, work, shape, n, repeat=1, want_cpu=False):
    """-> {"n", "bytes", "units", "cpu"} for `shape` at size n (budget lifted)."""
    folder = work / f"{shape}-{n}"
    folder.mkdir(parents=True, exist_ok=True)
    source = folder / "main.cx"
    source.write_bytes(("module scaling; " + borrow_shapes.scaling_probes(n)[shape]).encode())
    timing = folder / "timings.json"
    best = None
    for _ in range(max(1, repeat)):
        before = 0.0
        if os.name != "nt" and want_cpu:
            import resource
            before = resource.getrusage(resource.RUSAGE_CHILDREN)
            before = before.ru_utime + before.ru_stime
        with subprocess.Popen([str(cruxc), "check", str(source), "--timings", str(timing), "--format", "json",
                               "--borrow-work-scale", "0"], cwd=str(folder), stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace") as process:
            try:
                stdout, stderr = process.communicate(timeout=TIMEOUT_S)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
                raise SystemExit(f"{shape} n={n}: timeout after {TIMEOUT_S} s")
            cpu = cpu_seconds(process) - before if want_cpu else None
        if process.returncode != 0:
            raise SystemExit(f"{shape} n={n}: cruxc exit {process.returncode}\n{stdout[:1500]}{stderr[:500]}")
        if want_cpu and (best is None or cpu < best):
            best = cpu
    units = json.loads(timing.read_text(encoding="utf-8"))["counters"]["borrow_work"]
    return {"n": n, "bytes": source.stat().st_size, "units": units, "cpu": best}


def table(rows):
    """Markdown table of {shape: [measure rows]} (the Notes format)."""
    lines = ["| shape | n | bytes | units | u/B | x2 | x4 | cpu s | cpu x2 |", "|---|---|---|---|---|---|---|---|---|"]
    for shape, series in rows.items():
        for i, row in enumerate(series):
            ratio = f"{row['units'] / series[i - 1]['units']:.2f}" if i else "-"
            four = f"{row['units'] / series[i - 2]['units']:.2f}" if i >= 2 else "-"
            cpu = f"{row['cpu']:.3f}" if row["cpu"] is not None else "-"
            cpu_ratio = (f"{row['cpu'] / max(series[i - 1]['cpu'], 0.05):.2f}"
                         if i and row["cpu"] is not None and series[i - 1]["cpu"] is not None else "-")
            lines.append(f"| {shape if i == 0 else ''} | {row['n']} | {row['bytes']} | {row['units']} | "
                         f"{row['units'] / row['bytes']:.2f} | {ratio} | {four} | {cpu} | {cpu_ratio} |")
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cruxc", required=True, type=Path)
    ap.add_argument("--work", required=True, type=Path, help="scratch directory (C:\\repos\\tmp\\<short>)")
    ap.add_argument("--tier", choices=["fast", "slow"], default="fast", help="base sizes (default fast)")
    ap.add_argument("--shapes", help="comma-separated shape names (default all)")
    ap.add_argument("--sizes", help="base size overrides: name=n,name=n")
    ap.add_argument("--repeat", type=int, default=1, help="runs per point; CPU = the minimum")
    ap.add_argument("--cpu", action="store_true", help="measure CPU time (Release build, under --lease)")
    ap.add_argument("--json", type=Path, help="write the rows as JSON")
    ap.add_argument("--lease", type=Path, help="shared host lease file (scripts/host_lease.py)")
    ap.add_argument("--lease-owner", default=f"crux-{sys.platform}-{platform.node()}-{os.getpid()}")
    args = ap.parse_args(argv)

    sizes = dict(SIZES[args.tier])
    for pair in (args.sizes.split(",") if args.sizes else []):
        name, _, value = pair.partition("=")
        if name not in sizes or not value.isdigit() or int(value) < 1:
            ap.error(f"bad --sizes entry {pair!r}")
        sizes[name] = int(value)
    shapes = args.shapes.split(",") if args.shapes else list(sizes)
    unknown = [s for s in shapes if s not in sizes or s not in borrow_shapes.scaling_probes(1)]
    if unknown:
        ap.error(f"unknown shape {unknown}; known: {', '.join(sizes)}")
    if args.lease and not args.cpu:
        ap.error("--lease only matters with --cpu")
    leased = contextlib.nullcontext()
    if args.lease:
        sys.path.insert(0, str(ROOT / "scripts"))
        import host_lease
        leased = host_lease.lease(str(args.lease), args.lease_owner, LEASE_MINUTES, "borrow_bench.py")
    args.work.mkdir(parents=True, exist_ok=True)
    rows = {}
    with leased:
        for shape in shapes:
            rows[shape] = [measure(args.cruxc, args.work, shape, sizes[shape] * m, args.repeat, args.cpu)
                           for m in MULTIPLES]
            print(f"{shape}: units {[r['units'] for r in rows[shape]]}", file=sys.stderr, flush=True)
    print(table(rows))
    if args.json:
        args.json.write_text(json.dumps({"tier": args.tier, "cpu": args.cpu, "rows": rows}, indent=1) + "\n",
                             encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
