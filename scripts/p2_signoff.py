"""P2 b8 sign-off numbers in one go (fast-builds-p2.md b8, ROADMAP P2 b8 checklist).

Runs scripts/benchmark_builds.py over the rows P2 signs off on, with a Release crux, then prints
one verdict table (wall + CPU medians, ratio vs the C++ twin, target, PASS / MISS, CONTENDED):

  classic-100k  100k O0 noop / link-only / one-body / public / cold     targets: benchmarks/budgets.json
                (100k one-body <= 150 ms wall = the b8 headline)
  classic-1m    1M O0 noop / link-only / one-body / public / cold       targets: budgets.json 1M O0
  vortex-build  Vortex `crux build` every row (incl. test-body)          target: crux <= C++ twin per row
  vortex-test   Vortex `crux test` noop / test-body / cold                target: crux <= C++ twin per row
  vortex-debug  Vortex one-body `--debug=full`                           target: crux <= C++ twin

Every block runs crux + the C++ twin interleaved (benchmark_builds pairs them per sample), records wall
AND CPU per sample, and waits for an idle host (--wait-idle; Windows CPU, never WSL loadavg). A row whose
samples saw load is CONTENDED: not a sign-off number (re-run it, benchmark_builds --update). With
--baseline-crux each block is also a paired A/B vs that binary (cpu_ratio_median in the JSON `ab`).

Final numbers need a quiet host (user window): close Vortex / other lanes first, pass --lease if a
lease file is in use. `--smoke` = 1 sample per row, short waits: checks the script end to end only.

Usage (Windows):
  python -I scripts/p2_signoff.py --crux <Release build>/crux.exe --work C:/repos/tmp/p2-signoff
      [--out-dir benchmarks/performance/<date>] [--baseline-crux OLD/crux.exe] [--lease PATH]
      [--blocks classic-100k,classic-1m,vortex-build,vortex-test,vortex-debug] [--smoke]
Exit 0 = every row PASS and uncontended; 1 = a MISS or a CONTENDED row; 2 = a block failed to run.
"""

import argparse
import datetime
import json
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BENCH = ROOT / "scripts" / "benchmark_builds.py"
BUDGETS = ROOT / "benchmarks" / "budgets.json"

# name -> (benchmark_builds arguments, target kind)
BLOCKS = {
    "classic-100k": (["--sizes", "100k", "--opts", "O0",
                      "--scenarios", "noop,link-only,one-body,public,cold"], "budget"),
    "classic-1m": (["--sizes", "1M", "--opts", "O0", "--opts-1m", "O0",
                    "--scenarios", "noop,link-only,one-body,public,cold"], "budget"),
    "vortex-build": (["--shape", "vortex", "--opts", "O0"], "twin"),
    "vortex-test": (["--shape", "vortex", "--opts", "O0", "--command", "test",
                     "--scenarios", "noop,test-body,cold"], "twin"),
    "vortex-debug": (["--shape", "vortex", "--opts", "O0", "--crux-arg=--debug=full",
                      "--scenarios", "one-body"], "twin"),
}


def msvc_paths():
    """INCLUDE / LIB of the VS x64 environment (the C++ twin's clang needs them), '|'-joined."""
    include, lib = os.environ.get("INCLUDE"), os.environ.get("LIB")
    if include and lib:
        return include.replace(";", "|"), lib.replace(";", "|")
    vswhere = pathlib.Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = subprocess.run([str(vswhere), "-latest", "-products", "*", "-requires",
                              "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                              "installationPath"], capture_output=True, text=True, check=True).stdout.strip()
    vcvars = pathlib.Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    lines = subprocess.run(f'"{vcvars}" >nul && set', shell=True, capture_output=True, text=True,
                           check=True).stdout.splitlines()
    env = dict(line.split("=", 1) for line in lines if "=" in line)
    found = {k.upper(): v for k, v in env.items()}
    return found["INCLUDE"].strip(";").replace(";", "|"), found["LIB"].strip(";").replace(";", "|")


def run_block(name, args, out):
    extra, _ = BLOCKS[name]
    command = [sys.executable, "-I", str(BENCH), "--crux", args.crux, "--work", str(pathlib.Path(args.work) / name),
               "--out", str(out), "--label", f"p2-b8-{name}", "--tools", "crux,cpp",
               "--wait-idle", str(args.wait_idle), "--max-wait", str(args.max_wait),
               "--samples", str(args.samples), "--samples-1m", str(args.samples_1m), *extra]
    if sys.platform == "win32":
        include, lib = msvc_paths()
        command += ["--include", include, "--lib", lib]
    if args.baseline_crux:
        command += ["--baseline-crux", args.baseline_crux]
    if args.lease:
        command += ["--lease", args.lease]
    print(f"== {name}: {' '.join(command[:3])} ... ({out})", flush=True)
    return subprocess.run(command).returncode


def rows(name, path, budgets):
    data = json.loads(path.read_text(encoding="utf-8"))
    _, kind = BLOCKS[name]
    by = {(r["size"], r["opt"], r["scenario"], r["tool"]): r for r in data["results"]}
    for (size, opt, scenario, tool), r in sorted(by.items()):
        if tool != "crux":
            continue
        twin = by.get((size, opt, scenario, "cpp"))
        wall, cpu = r.get("median_ms"), r.get("cpu_median_ms")
        twin_wall = twin.get("median_ms") if twin else None
        if kind == "budget":
            target = budgets.get(size, {}).get(opt, {}).get(scenario)
            ok = wall is not None and target is not None and wall <= target
            target_text = f"<= {target} ms" if target is not None else "-"
        else:
            target = twin_wall
            ok = wall is not None and twin_wall is not None and wall <= twin_wall
            target_text = "<= C++"
        ratio = f"{wall / twin_wall:.2f}x" if wall and twin_wall else "-"
        status = "PASS" if ok and r.get("status") == "ok" else ("MISS" if r.get("status") == "ok" else r.get("status"))
        yield {"block": name, "row": f"{size} {opt} {scenario}", "crux_wall": wall, "crux_cpu": cpu,
               "cpp_wall": twin_wall, "ratio": ratio, "target": target_text, "status": status,
               "contended": bool(r.get("contended") or (twin or {}).get("contended"))}


def fmt(v):
    return "-" if v is None else f"{v:.0f}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--crux", required=True, help="Release crux.exe (cruxc next to it)")
    ap.add_argument("--work", default="C:/repos/tmp/p2-signoff")
    ap.add_argument("--out-dir", type=pathlib.Path,
                    default=ROOT / "benchmarks" / "performance" / datetime.date.today().isoformat())
    ap.add_argument("--blocks", default=",".join(BLOCKS))
    ap.add_argument("--baseline-crux")
    ap.add_argument("--lease")
    ap.add_argument("--wait-idle", type=float, default=25)
    ap.add_argument("--max-wait", type=float, default=600)
    ap.add_argument("--samples", type=int, default=5)
    ap.add_argument("--samples-1m", type=int, default=3)
    ap.add_argument("--smoke", action="store_true", help="1 sample per row, 30 s waits: script check only")
    ap.add_argument("--summary-only", action="store_true", help="re-read the block JSONs, run nothing")
    args = ap.parse_args()
    if args.smoke:
        args.samples, args.samples_1m, args.max_wait = 1, 1, 30
    names = [n for n in args.blocks.split(",") if n]
    unknown = [n for n in names if n not in BLOCKS]
    if unknown:
        ap.error(f"unknown blocks {unknown}; known: {list(BLOCKS)}")
    args.out_dir.mkdir(parents=True, exist_ok=True)
    budgets = json.loads(BUDGETS.read_text(encoding="utf-8"))["budgets"]
    failed = []
    table = []
    for name in names:
        out = args.out_dir / f"windows-builds-p2-b8-{name}{'-smoke' if args.smoke else ''}.json"
        if not args.summary_only and run_block(name, args, out) != 0 and not out.exists():
            failed.append(name)
            continue
        if out.exists():
            table.extend(rows(name, out, budgets))
        else:
            failed.append(name)
    header = f"{'block':13} {'row':22} {'crux wall':>9} {'crux cpu':>9} {'C++ wall':>9} {'ratio':>7} {'target':>10}  verdict"
    print(header)
    print("-" * len(header))
    for t in table:
        verdict = t["status"] + (" CONTENDED" if t["contended"] else "")
        print(f"{t['block']:13} {t['row']:22} {fmt(t['crux_wall']):>9} {fmt(t['crux_cpu']):>9} "
              f"{fmt(t['cpp_wall']):>9} {t['ratio']:>7} {t['target']:>10}  {verdict}")
    if args.smoke:
        print("SMOKE run: 1 sample per row, not sign-off numbers")
    if failed:
        print(f"blocks that did not run: {failed}")
        return 2
    return 0 if all(t["status"] == "PASS" and not t["contended"] for t in table) else 1


if __name__ == "__main__":
    sys.exit(main())
