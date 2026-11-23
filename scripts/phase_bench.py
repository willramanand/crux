"""Phase-end build-speed record (measure only, user 2026-11-23).

Runs the Crux-only 10k + 100k O0 build bench (all five scenarios, 3 samples, ~2 min) with a Release
`crux.exe`, writes benchmarks/performance/<date>/windows-phase-record.json, and compares each
scenario median against the previous phase record. A scenario at >= 2x the previous median is
flagged (exit 1) for a closer look; nothing is tuned here (perf work waits for real workloads:
Rhift + crux fmt, then P2).

Usage: python scripts/phase_bench.py --crux <Release crux.exe> [--work DIR]
"""

import argparse
import datetime
import json
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PERF = ROOT / "benchmarks" / "performance"
NAME = "windows-phase-record.json"
FLAG_RATIO = 2.0


def medians(path):
    data = json.loads(path.read_text(encoding="utf-8"))
    return {(r["size"], r["opt"], r["scenario"]): r["median_ms"]
            for r in data["results"] if r.get("tool") == "crux" and r.get("status") == "ok"}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--crux", required=True)
    ap.add_argument("--work", default="C:/repos/tmp/phase-bench")
    args = ap.parse_args()

    # A second phase end on the same day gets <date>b, <date>c, ... (sorts after <date>), so it
    # never overwrites the committed record it compares against.
    day = datetime.date.today().isoformat()
    out_dir = PERF / day
    for suffix in "bcdefghijklmnopqrstuvwxyz":
        if not (out_dir / NAME).exists():
            break
        out_dir = PERF / (day + suffix)
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / NAME
    previous = sorted(p for p in PERF.glob("*/" + NAME) if p != out)

    cmd = [sys.executable, str(ROOT / "scripts" / "benchmark_builds.py"), "--crux", args.crux,
           "--work", args.work, "--out", str(out), "--sizes", "10k,100k", "--opts", "O0",
           "--tools", "crux", "--samples", "3", "--allow-no-windows-load"]
    try:
        result = subprocess.run(cmd)
    finally:
        shutil.rmtree(args.work, ignore_errors=True)
    if result.returncode != 0:
        return result.returncode

    now = medians(out)
    if not previous:
        print("phase_bench: first record, nothing to compare")
        return 0
    before = medians(previous[-1])
    flagged = 0
    print(f"phase_bench: vs {previous[-1].parent.name}")
    for key in sorted(now):
        if key not in before or before[key] <= 0:
            continue
        ratio = now[key] / before[key]
        mark = "  FLAG >= 2x" if ratio >= FLAG_RATIO else ""
        flagged += bool(mark)
        print(f"  {' '.join(key):<22} {before[key]:>9.1f} -> {now[key]:>9.1f} ms  x{ratio:.2f}{mark}")
    return 1 if flagged else 0


if __name__ == "__main__":
    sys.exit(main())
