#!/usr/bin/env python3
"""Paired SQLite benchmark: Crux std::sql vs Rust rusqlite (bundled) vs Go database/sql.

Builds the three twins (crux/, rust/, go/), records clean + incremental build time, binary size
and each one's SQLite version / compile options, then runs every workload in a fresh process on
a fresh database file, interleaving implementations and rotating their order each round.
Writes results/<date>-<host>.json + a markdown table next to it. See README.md.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH_DIR = Path(__file__).resolve().parent
EXE = ".exe" if os.name == "nt" else ""

IMPLS = ("crux", "rust", "go")

# workload -> (description, which size args it uses). `n` = timed ops, `rows` = setup table rows.
WORKLOADS = {
    "insert_bulk": "INSERT n rows (int, text, real, blob) in one tx, one prepared stmt; file DB",
    "insert_autocommit": "INSERT n rows, one implicit tx each (WAL + synchronous=NORMAL); file DB",
    "select_pk": "n point SELECTs by INTEGER PRIMARY KEY on a rows-row table, prepared once; file DB",
    "select_pk_row": "select_pk through Crux's owned Row (Rows.next + Row cells), Crux only",
    "scan_raw": "full scan of rows rows decoded into a Vec/ArrayList of structs via typed column getters",
    "scan_decode": "full scan decoded via Crux reflection (Rows.next_as<T>)",
    "scan_row": "scan_raw through Crux's owned Row (Rows.next + Row cells), Crux only",
    "scan_ref": "full scan through borrowed row views, no per-row copies (Crux next_ref, Rust get_ref, Go RawBytes)",
    "aggregate": "n runs of a GROUP BY (100 groups) COUNT/SUM/AVG/MAX query over rows rows",
    "pool_read": "n point SELECTs split over T threads through a connection pool, rows-row file DB",
    "mem_insert_bulk": "insert_bulk on :memory:",
    "mem_select_pk": "select_pk on :memory:",
}

# Workloads a twin does not implement, with the reason recorded in the results.
UNSUPPORTED = {
    ("rust", "scan_decode"): "no reflection row-decode in rusqlite (scan_raw is its typed-getter path)",
    ("go", "scan_decode"): "no reflection row-decode in database/sql (scan_raw is its Scan path)",
    ("rust", "scan_row"): "Crux-only owned-Row path (rusqlite rows are always borrowed views)",
    ("go", "scan_row"): "Crux-only owned-Row path",
    ("rust", "select_pk_row"): "Crux-only owned-Row path (rusqlite rows are always borrowed views)",
    ("go", "select_pk_row"): "Crux-only owned-Row path",
}

LABELS = {
    "crux": "Crux std::sql",
    "rust": "Rust rusqlite (bundled)",
    "go": "Go database/sql + modernc.org/sqlite (pure Go)",
}


def base_impl(impl: str) -> str:
    """`crux_b` (a `--crux-variant`) runs the Crux twin; anything else is its own impl."""
    return "crux" if impl.startswith("crux") else impl


def label(impl: str) -> str:
    if impl in LABELS:
        return LABELS[impl]
    return f"Crux std::sql [{impl}]"


def run_cmd(cmd, timeout, cwd=None, env=None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout, check=False)


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def find_cruxc(explicit: str | None) -> Path | None:
    if explicit:
        return Path(explicit)
    if os.environ.get("CRUXC"):
        return Path(os.environ["CRUXC"])
    exe = f"cruxc{EXE}"
    for cand in (ROOT / "build-release" / exe, ROOT / "build" / exe, ROOT / "build" / "Release" / exe):
        if cand.is_file():
            return cand
    found = shutil.which("cruxc")
    return Path(found) if found else None


def windows_cpu_load() -> float | None:
    if os.name != "nt":
        return None
    try:
        p = run_cmd(
            [
                "powershell",
                "-NoProfile",
                "-Command",
                "(Get-CimInstance Win32_Processor | Measure-Object -Property LoadPercentage -Average).Average",
            ],
            timeout=30,
        )
        return float(p.stdout.strip())
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return None


def build_crux(cruxc: Path | None, out_dir: Path, timeout: int, name: str = "crux") -> dict:
    if cruxc is None or not cruxc.is_file():
        return {"skip": f"cruxc not found for {name} (pass --cruxc / --crux-variant or set CRUXC)"}
    exe = out_dir / f"{name}_sql{EXE}"
    cache = out_dir / f"{name}-cache"
    src = BENCH_DIR / "crux" / "main.cx"
    base = [str(cruxc), "build", str(src), "--release", "-o", str(exe), "--cache-root", str(cache)]
    t0 = time.perf_counter()
    b = run_cmd(base + ["--no-incremental"], timeout, cwd=ROOT)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    os.utime(src)
    t0 = time.perf_counter()
    b = run_cmd(base, timeout, cwd=ROOT)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"incremental build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    return {
        "exe": str(exe),
        "clean_build_s": clean,
        "incr_build_s": incr,
        "toolchain": cruxc_version(cruxc),
        "cruxc": str(cruxc),
    }


def cruxc_version(cruxc: Path) -> str:
    p = run_cmd([str(cruxc), "--version"], 30)
    return p.stdout.strip().splitlines()[0] if p.stdout.strip() else "unknown"


def build_rust(out_dir: Path, timeout: int) -> dict:
    cargo = shutil.which("cargo")
    if not cargo:
        return {"skip": "cargo not installed"}
    target = out_dir / "rust-target"
    env = dict(os.environ, CARGO_TARGET_DIR=str(target))
    proj = BENCH_DIR / "rust"
    # Fetch crates first so the clean build time is compile + link only.
    f = run_cmd([cargo, "fetch", "--locked"], timeout, cwd=proj, env=env)
    if f.returncode != 0:
        return {"skip": f"cargo fetch failed: {f.stderr.strip()[-800:]}"}
    t0 = time.perf_counter()
    b = run_cmd([cargo, "build", "--release", "--locked", "--offline"], timeout, cwd=proj, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo build failed: {b.stderr.strip()[-800:]}"}
    os.utime(proj / "src" / "main.rs")
    t0 = time.perf_counter()
    b = run_cmd([cargo, "build", "--release", "--locked", "--offline"], timeout, cwd=proj, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo rebuild failed: {b.stderr.strip()[-800:]}"}
    exe = target / "release" / f"sql_bench{EXE}"
    ver = run_cmd(["rustc", "--version"], 30).stdout.strip()
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": ver}


def build_go(out_dir: Path, timeout: int) -> dict:
    go = shutil.which("go")
    if not go:
        return {"skip": "go not installed"}
    proj = BENCH_DIR / "go"
    exe = out_dir / f"go_sql{EXE}"
    # Fresh GOCACHE = clean build (module downloads excluded: `go mod download` first).
    env = dict(os.environ, GOCACHE=str(out_dir / "gocache"), CGO_ENABLED="0", GOFLAGS="-mod=readonly")
    d = run_cmd([go, "mod", "download"], timeout, cwd=proj, env=env)
    if d.returncode != 0:
        return {"skip": f"go mod download failed: {d.stderr.strip()[-800:]}"}
    t0 = time.perf_counter()
    b = run_cmd([go, "build", "-o", str(exe), "."], timeout, cwd=proj, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"go build failed: {b.stderr.strip()[-800:]}"}
    os.utime(proj / "main.go")
    t0 = time.perf_counter()
    b = run_cmd([go, "build", "-o", str(exe), "."], timeout, cwd=proj, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"go rebuild failed: {b.stderr.strip()[-800:]}"}
    ver = run_cmd([go, "version"], 30).stdout.strip()
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": ver}


def remove_db(db: Path) -> None:
    for suffix in ("", "-wal", "-shm", "-journal"):
        p = Path(str(db) + suffix)
        for _ in range(20):
            try:
                if p.exists():
                    p.unlink()
                break
            except PermissionError:
                time.sleep(0.1)  # Windows: AV / indexer may hold the file briefly


def workload_args(w: str, a) -> tuple[int, int]:
    return {
        "insert_bulk": (a.bulk_rows, 0),
        "mem_insert_bulk": (a.bulk_rows, 0),
        "insert_autocommit": (a.autocommit_rows, 0),
        "select_pk": (a.select_ops, a.select_rows),
        "mem_select_pk": (a.select_ops, a.select_rows),
        "select_pk_row": (a.select_ops, a.select_rows),
        "scan_raw": (0, a.scan_rows),
        "scan_decode": (0, a.scan_rows),
        "scan_row": (0, a.scan_rows),
        "scan_ref": (0, a.scan_rows),
        "aggregate": (a.agg_queries, a.scan_rows),
        "pool_read": (a.pool_ops, a.select_rows),
    }[w]


def summarize(samples: list[dict]) -> dict:
    ns_per_op = [s["ns"] / max(1, s["ops"]) for s in samples]
    med = statistics.median(ns_per_op)
    return {
        "runs": len(samples),
        "ops": samples[0]["ops"],
        "ns_per_op_median": med,
        "ns_per_op_min": min(ns_per_op),
        "ns_per_op_max": max(ns_per_op),
        "spread_pct": 100.0 * (max(ns_per_op) - min(ns_per_op)) / med if med else 0.0,
        "ops_per_s_median": 1e9 / med if med else 0.0,
        "samples_ns": [s["ns"] for s in samples],
        "rounds": [s.get("round", k) for k, s in enumerate(samples)],
        "check": samples[0]["check"],
    }


def fmt_ns(v: float) -> str:
    if v >= 1e6:
        return f"{v / 1e6:.2f} ms"
    if v >= 1e3:
        return f"{v / 1e3:.2f} us"
    return f"{v:.0f} ns"


def fmt_rate(v: float) -> str:
    if v >= 1e6:
        return f"{v / 1e6:.2f} M/s"
    if v >= 1e3:
        return f"{v / 1e3:.1f} k/s"
    return f"{v:.1f} /s"


SPREAD_WARN_PCT = 25


def fmt_load(v: float | None) -> str:
    return "n/a" if v is None else f"{v:.0f}%"


def paired_ratio(a: dict | None, b: dict | None) -> dict | None:
    """Median / min / max of per-round b/a ns-per-op ratios (rounds run back to back, so a
    load change on a shared host hits both samples of a pair)."""
    if not a or not b or "skip" in a or "skip" in b:
        return None
    ra, rb = a.get("rounds", []), b.get("rounds", [])
    common = sorted(set(ra) & set(rb))
    if not common:
        return None
    na = dict(zip(ra, a["samples_ns"]))
    nb = dict(zip(rb, b["samples_ns"]))
    ratios = [(nb[r] / b["ops"]) / (na[r] / a["ops"]) for r in common if na[r] > 0]
    if not ratios:
        return None
    return {"median": statistics.median(ratios), "min": min(ratios), "max": max(ratios), "pairs": len(ratios)}


def markdown(res: dict) -> str:
    impls = list(res["impls"])
    out = [f"# SQLite bench {res['date']} ({res['host']})", ""]
    out.append(f"Repeats: {res['config']['repeats']} (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).")
    out.append(
        f"Host CPU load: {fmt_load(res.get('cpu_load_pct_at_start'))} at start, "
        f"{fmt_load(res.get('cpu_load_pct_at_end'))} at end. "
        f"`NOISY` = spread above {SPREAD_WARN_PCT}% (rerun on a quiet host before trusting that cell)."
    )
    out.append("")
    out.append("| workload | ops | " + " | ".join(label(i) for i in impls) + " |")
    out.append("|---|---|" + "---|" * len(impls))
    for w in res["workloads"]:
        cells = []
        crux = res["results"].get("crux", {}).get(w)
        ops = ""
        row_noisy = False
        for i in impls:
            r = res["results"].get(i, {}).get(w)
            if r is None:
                cells.append("skip")
                continue
            if "skip" in r:
                cells.append(f"skip: {r['skip']}")
                continue
            ops = ops or str(r["ops"])
            ratio = ""
            if crux and "skip" not in crux and i != "crux":
                ratio = f", {r['ns_per_op_median'] / crux['ns_per_op_median']:.2f}x"
            noisy = " NOISY" if r["spread_pct"] > SPREAD_WARN_PCT else ""
            row_noisy = row_noisy or bool(noisy)
            cells.append(
                f"{fmt_ns(r['ns_per_op_median'])} ({fmt_rate(r['ops_per_s_median'])}) "
                f"[{r['spread_pct']:.0f}%{noisy}{ratio}]"
            )
        flag = " (NOISY)" if row_noisy else ""
        out.append(f"| {w}{flag} | {ops} | " + " | ".join(cells) + " |")
    out.append("")
    out.append("| impl | sqlite | clean build | incr build | binary |")
    out.append("|---|---|---|---|---|")
    for i in impls:
        m = res["impls"][i]
        if "skip" in m:
            out.append(f"| {label(i)} | skip: {m['skip']} | | | |")
            continue
        out.append(
            f"| {label(i)} | {m.get('sqlite_version', '?')} | {m['clean_build_s']:.1f} s | "
            f"{m['incr_build_s']:.1f} s | {m['binary_bytes'] / 1048576:.2f} MiB |"
        )
    variants = [i for i in impls if i != "crux" and base_impl(i) == "crux"]
    if "crux" in impls and variants:
        out.append("")
        out.append("Paired A/B vs `crux` (median of per-round ns/op ratios; < 1.00 = variant faster; [min-max]):")
        out.append("")
        out.append("| workload | " + " | ".join(variants) + " |")
        out.append("|---|" + "---|" * len(variants))
        for w in res["workloads"]:
            cells = []
            for v in variants:
                pr = res.get("paired", {}).get(v, {}).get(w)
                cells.append("n/a" if pr is None else f"{pr['median']:.3f}x [{pr['min']:.3f}-{pr['max']:.3f}]")
            out.append(f"| {w} | " + " | ".join(cells) + " |")
    loads = res.get("cpu_load_pct_per_round")
    if loads:
        out.append("")
        out.append("Host CPU load per round: " + ", ".join(fmt_load(x) for x in loads))
    if res.get("check_mismatches"):
        out.append("")
        out.append("Checksum mismatches: " + "; ".join(res["check_mismatches"]))
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--threads", type=int, default=4, help="pool_read reader threads")
    ap.add_argument("--bulk-rows", type=int, default=1_000_000)
    ap.add_argument("--autocommit-rows", type=int, default=10_000)
    ap.add_argument("--select-ops", type=int, default=1_000_000)
    ap.add_argument("--select-rows", type=int, default=100_000)
    ap.add_argument("--scan-rows", type=int, default=1_000_000)
    ap.add_argument("--agg-queries", type=int, default=10)
    ap.add_argument("--pool-ops", type=int, default=1_000_000)
    ap.add_argument("--smoke", action="store_true", help="tiny sizes, 1 repeat, no JSON unless --out")
    ap.add_argument("--impls", default=",".join(IMPLS))
    ap.add_argument("--workloads", default=",".join(WORKLOADS))
    ap.add_argument("--cruxc", default=None)
    ap.add_argument(
        "--crux-variant",
        action="append",
        default=[],
        metavar="NAME=CRUXC",
        help="extra Crux build to A/B against `crux` (e.g. crux_b=C:/b/cruxc.exe); add NAME to --impls "
        "or it is appended; runs interleaved with the others, paired ratios in the report",
    )
    ap.add_argument(
        "--crux-exe",
        action="append",
        default=[],
        metavar="NAME=EXE",
        help="prebuilt Crux bench exe for `crux` or a crux_<name> variant (no build; keeps a "
        "step's binary for later A/B when its cruxc reads a live stdlib tree)",
    )
    ap.add_argument("--scratch", type=Path, default=None, help="work dir for builds + DB file (local disk)")
    ap.add_argument("--host", default=platform.system().lower())
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--quiet-pct", type=int, default=25, help="Windows: wait while host CPU load is above this")
    ap.add_argument("--quiet-wait-min", type=int, default=0, help="max minutes to wait for a quiet host (0 = no wait)")
    ap.add_argument("--build-timeout", type=int, default=1200)
    ap.add_argument("--run-timeout", type=int, default=900)
    a = ap.parse_args()
    if a.smoke:
        a.repeats = 1
        a.bulk_rows, a.autocommit_rows, a.select_ops = 20_000, 1_000, 20_000
        a.select_rows, a.scan_rows, a.agg_queries, a.pool_ops = 5_000, 20_000, 2, 20_000

    variants: dict[str, Path] = {}
    for spec in a.crux_variant:
        name, _, path = spec.partition("=")
        if not name.startswith("crux_") or not path:
            ap.error(f"--crux-variant wants crux_<name>=<cruxc path>, got {spec!r}")
        variants[name] = Path(path)
    prebuilt: dict[str, Path] = {}
    for spec in a.crux_exe:
        name, _, path = spec.partition("=")
        if not (name == "crux" or name.startswith("crux_")) or not path or not Path(path).is_file():
            ap.error(f"--crux-exe wants crux or crux_<name>=<existing exe>, got {spec!r}")
        prebuilt[name] = Path(path)
        if name != "crux":
            variants.setdefault(name, Path(path))
    impls =[i for i in a.impls.split(",") if i in IMPLS or i in variants]
    impls += [v for v in variants if v not in impls]
    workloads = [w for w in a.workloads.split(",") if w in WORKLOADS]
    load = windows_cpu_load()
    deadline = time.monotonic() + 60 * a.quiet_wait_min
    while load is not None and load > a.quiet_pct and time.monotonic() < deadline:
        print(f"host CPU load {load:.0f}% > {a.quiet_pct}%: waiting for a quiet host ...", file=sys.stderr)
        time.sleep(15)
        load = windows_cpu_load()
    if load is not None:
        print(f"host CPU load: {load:.0f}%", file=sys.stderr)
        if load > a.quiet_pct:
            print(f"warning: host busy (>{a.quiet_pct}% CPU); numbers will be noisy", file=sys.stderr)

    own_tmp = a.scratch is None
    scratch = Path(tempfile.mkdtemp(prefix="crux_sql_bench_")) if own_tmp else a.scratch
    scratch.mkdir(parents=True, exist_ok=True)
    try:
        meta: dict[str, dict] = {}
        builders = {
            "crux": lambda: build_crux(find_cruxc(a.cruxc), scratch, a.build_timeout),
            "rust": lambda: build_rust(scratch, a.build_timeout),
            "go": lambda: build_go(scratch, a.build_timeout),
        }
        for v, path in variants.items():
            builders[v] = lambda v=v, path=path: build_crux(path, scratch, a.build_timeout, v)
        for v, exe in prebuilt.items():
            builders[v] = lambda exe=exe: {
                "exe": str(exe),
                "clean_build_s": 0.0,
                "incr_build_s": 0.0,
                "toolchain": "prebuilt",
                "cruxc": "prebuilt " + str(exe),
            }
        for i in impls:
            print(f"build {i} ...", file=sys.stderr)
            try:
                m = builders[i]()
            except subprocess.TimeoutExpired:
                m = {"skip": "build timed out"}
            if "exe" in m:
                m["binary_bytes"] = Path(m["exe"]).stat().st_size
                try:
                    v = run_cmd([m["exe"], "version"], 60)
                    kv = parse_kv(v.stdout) if v.returncode == 0 else {}
                except (OSError, subprocess.TimeoutExpired) as e:
                    kv = {}
                    print(f"  {i}: version query failed ({e})", file=sys.stderr)
                m["sqlite_version"] = kv.get("sqlite_version", "?")
                m["driver"] = kv.get("driver", "?")
                m["compile_options"] = kv.get("compile_options", "").split(",")
                print(f"  {i}: sqlite {m['sqlite_version']}, clean {m['clean_build_s']:.1f}s", file=sys.stderr)
            else:
                print(f"  {i}: skip ({m['skip']})", file=sys.stderr)
            meta[i] = m

        db = scratch / "bench.db"
        samples: dict[str, dict[str, list[dict]]] = {i: {} for i in impls}
        errors: dict[str, dict[str, str]] = {i: {} for i in impls}
        runnable = [i for i in impls if "exe" in meta[i]]
        round_loads: list[float | None] = []
        for r in range(a.repeats):
            round_loads.append(windows_cpu_load())
            order = runnable[r % len(runnable):] + runnable[: r % len(runnable)] if runnable else []
            for w in workloads:
                n, rows = workload_args(w, a)
                for i in order:
                    if (base_impl(i), w) in UNSUPPORTED or w in errors[i]:
                        continue
                    remove_db(db)
                    cmd = [meta[i]["exe"], w, str(db), str(n), str(rows), str(a.threads)]
                    try:
                        p = run_cmd(cmd, a.run_timeout, cwd=scratch)
                    except subprocess.TimeoutExpired:
                        errors[i][w] = f"timed out after {a.run_timeout}s"
                        continue
                    kv = parse_kv(p.stdout)
                    if p.returncode != 0 or kv.get("workload") != w:
                        errors[i][w] = f"rc={p.returncode} {(p.stdout + p.stderr).strip()[-400:]}"
                        continue
                    samples[i].setdefault(w, []).append(
                        {"ops": int(kv["ops"]), "ns": int(kv["ns"]), "check": kv["check"], "round": r}
                    )
                    print(f"  round {r + 1} {w:18s} {i:5s} {int(kv['ns']) / max(1, int(kv['ops'])):12.1f} ns/op", file=sys.stderr)
        remove_db(db)

        results: dict[str, dict[str, dict]] = {}
        for i in impls:
            results[i] = {}
            for w in workloads:
                if "skip" in meta[i]:
                    results[i][w] = {"skip": "impl not built"}
                elif (base_impl(i), w) in UNSUPPORTED:
                    results[i][w] = {"skip": UNSUPPORTED[(base_impl(i), w)]}
                elif w in errors[i]:
                    results[i][w] = {"skip": f"failed: {errors[i][w]}"}
                else:
                    results[i][w] = summarize(samples[i][w])
        mismatches = []
        for w in workloads:
            checks = {}
            for i in impls:
                for s in samples[i].get(w, []):
                    checks.setdefault(s["check"], set()).add(i)
            if len(checks) > 1:
                mismatches.append(f"{w}: " + ", ".join(f"{c}={sorted(v)}" for c, v in checks.items()))

        date = dt.date.today().isoformat()
        res = {
            "date": date,
            "host": a.host,
            "platform": platform.platform(),
            "cpu_count": os.cpu_count(),
            "cpu_load_pct_at_start": load,
            "cpu_load_pct_at_end": windows_cpu_load(),
            "config": {
                "repeats": a.repeats,
                "threads": a.threads,
                "bulk_rows": a.bulk_rows,
                "autocommit_rows": a.autocommit_rows,
                "select_ops": a.select_ops,
                "select_rows": a.select_rows,
                "scan_rows": a.scan_rows,
                "agg_queries": a.agg_queries,
                "pool_ops": a.pool_ops,
                "pragmas": ["journal_mode=WAL", "synchronous=NORMAL"],
                "smoke": a.smoke,
            },
            "workloads": workloads,
            "workload_desc": {w: WORKLOADS[w] for w in workloads},
            "impls": {i: {k: v for k, v in meta[i].items() if k != "exe"} | {"label": label(i)} for i in impls},
            "results": results,
            "check_mismatches": mismatches,
            "cpu_load_pct_per_round": round_loads,
            "paired": {
                v: {w: paired_ratio(results.get("crux", {}).get(w), results[v].get(w)) for w in workloads}
                for v in impls
                if v != "crux" and base_impl(v) == "crux" and "crux" in impls
            },
        }
        md = markdown(res)
        print(md)
        out = a.out
        if out is None and not a.smoke:
            out = BENCH_DIR / "results" / f"{date}-{a.host}.json"
        if out is not None:
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_text(json.dumps(res, indent=2) + "\n", encoding="utf-8")
            out.with_suffix(".md").write_text(md, encoding="utf-8")
            print(f"wrote {out}", file=sys.stderr)
        failed = [f"{i}/{w}: {msg}" for i in impls for w, msg in errors[i].items()]
        for f in failed:
            print(f"FAILED {f}", file=sys.stderr)
        return 1 if mismatches or failed else 0
    finally:
        if own_tmp:
            shutil.rmtree(scratch, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
