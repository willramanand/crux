"""Collections throughput bench (collections-r5c.md "Perf + DX bar" P1, P6 small rows).

Builds the twins under benchmarks/collections/<structure>/ (crux/main.cx, rust/ Cargo project,
cpp/main.cpp), runs them interleaved (one sample of each per round, so host load hits all alike)
and prints the median ns / op per row with the Crux ratio to the best reference. Every twin prints
`<row> <n> <ns per op>` lines. Comparators missing on the host (no cargo, no clang++, absl not
fetched) are skipped with a note; nothing is installed.

Usage: python scripts/bench_collections.py --crux <cruxc.exe> [--structure map] [--rounds 5]
       [--work DIR] [--out results.json] [--lease C:/repos/tmp/host-lease.json]
"""
import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import host_lease  # noqa: E402
from vendor_c import msvc_environment  # noqa: E402


def build(args, twin_dir, work):
    """Returns {name: argv} for every twin that builds, and the notes for the ones that do not."""
    runs, notes = {}, []
    crux_exe = work / "crux_twin.exe"
    subprocess.run([str(args.crux), "build", str(twin_dir / "crux" / "main.cx"), "--release", "-o",
                    str(crux_exe), "--std-root", str(ROOT / "stdlib"), "--cache-root",
                    str(work / "cache")], check=True)
    runs["crux"] = [str(crux_exe)]
    cargo = shutil.which("cargo")
    if cargo and (twin_dir / "rust" / "Cargo.toml").is_file():
        target = work / "rust-target"
        built = subprocess.run([cargo, "build", "--release", "--offline", "--quiet", "--manifest-path",
                                str(twin_dir / "rust" / "Cargo.toml"), "--target-dir", str(target)])
        if built.returncode == 0:
            exe = next((target / "release").glob("*_twin.exe"), None) or \
                next((target / "release").glob("*_twin"))
            runs["rust-std"] = [str(exe), "std"]
            runs["rust-hashbrown"] = [str(exe), "hashbrown"]
        else:
            notes.append("rust twin: cargo build --offline failed (crates not cached?)")
    else:
        notes.append("rust twin: cargo not on PATH")
    clang = shutil.which("clang++") or r"C:\Program Files\LLVM\bin\clang++.exe"
    if Path(clang).is_file() and (twin_dir / "cpp" / "main.cpp").is_file():
        exe = work / "cpp_twin.exe"
        env = msvc_environment() if os.name == "nt" else dict(os.environ)
        built = subprocess.run([clang, "-O2", "-std=c++20", str(twin_dir / "cpp" / "main.cpp"), "-o",
                                str(exe)], env=env)
        if built.returncode == 0:
            runs["cpp-unordered"] = [str(exe)]
        else:
            notes.append("cpp twin: clang++ build failed")
    else:
        notes.append("cpp twin: clang++ not found")
    notes.append("absl flat_hash_map: not on host (bench-ref not fetched; never installed here)")
    return runs, notes


def sample(argv):
    out = subprocess.run(argv, capture_output=True, text=True, check=True).stdout
    rows = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0] != "checksum":
            rows[(parts[0], int(parts[1]))] = float(parts[2])
    return rows


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--crux", type=Path, required=True)
    parser.add_argument("--structure", default="map")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--work", type=Path, default=Path(r"C:\repos\tmp\bench-collections"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--lease", type=Path, help="host lease file (scripts/host_lease.py)")
    args = parser.parse_args(argv)
    twin_dir = ROOT / "benchmarks" / "collections" / args.structure
    args.work.mkdir(parents=True, exist_ok=True)
    runs, notes = build(args, twin_dir, args.work)
    lease = None
    if args.lease:
        lease = host_lease.acquire(args.lease, f"crux-bench-{os.getpid()}", 15,
                                   f"bench_collections {args.structure}")
    try:
        samples = {name: [] for name in runs}
        for _ in range(args.rounds):
            for name, cmd in runs.items():
                samples[name].append(sample(cmd))
    finally:
        if lease:
            host_lease.release(args.lease, f"crux-bench-{os.getpid()}")
    medians = {name: {row: statistics.median(s[row] for s in rows) for row in rows[0]}
               for name, rows in samples.items()}
    names = list(runs)
    print("row n " + " ".join(names) + " crux/best-ref")
    for row in medians["crux"]:
        refs = [medians[n][row] for n in names if n != "crux" and row in medians[n]]
        best = min(refs) if refs else None
        ratio = f"{medians['crux'][row] / best:.2f}x" if best else "-"
        cells = " ".join(f"{medians[n].get(row, float('nan')):.1f}" for n in names)
        print(f"{row[0]} {row[1]} {cells} {ratio}")
    for note in notes:
        print("note:", note)
    if args.out:
        args.out.write_text(json.dumps({"rounds": args.rounds, "notes": notes, "medians": {
            n: {f"{r[0]}/{r[1]}": v for r, v in m.items()} for n, m in medians.items()}}, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
