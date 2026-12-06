#!/usr/bin/env python3
"""Paired ODBC benchmark: Crux std::sql (ODBC) vs Rust odbc-api (ODBC) vs Go go-mssqldb.

Builds the twins (crux/, rust/, go/), records clean + incremental build time and binary size,
then runs every workload in a fresh process against the same server, interleaving the
implementations and rotating their order each round. `--server` picks SQL Server (default),
PostgreSQL or MySQL; the Go twin is go-mssqldb, so it runs against SQL Server only. Writes
results/<date>-<host>[-<server>].json + a markdown table next to it. Needs the docker server from
`python scripts/sql_servers.py up` and its installed ODBC driver; skips (exit 0) when either is
missing. Never part of the default test suite. See README.md.
"""

from __future__ import annotations

import argparse
import datetime as dt
import importlib.util
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
ROOT = BENCH_DIR.parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# Shared helpers (stats, formatting, CPU load, Crux build) from the SQLite bench; its module is
# also called `run`, hence the explicit load.
sqlb = _load("sqlite_bench_run", ROOT / "benchmarks" / "sql" / "run.py")
sys.path.insert(0, str(ROOT / "tests"))
import sql_backends  # noqa: E402

IMPLS = ("crux", "rust", "go")
LABELS = {
    "crux": "Crux std::sql (ODBC)",
    "rust": "Rust odbc-api (ODBC)",
    "go": "Go go-mssqldb (TDS)",
}
WORKLOADS = {
    "insert_bulk": "prepared INSERT of N rows (5 cols) in one transaction",
    "insert_batch": "Tx.insert_many of N rows (chunked multi-row INSERT; Crux only)",
    "select_pk": "N point lookups by primary key, one prepared statement, single connection",
    "scan": "SELECT all rows, decode into a list of structs",
    "pool_read": "N point lookups across T threads over a pool (warm connections)",
}
UNSUPPORTED = {
    ("rust", "insert_batch"): "no Tx.insert_many twin",
    ("go", "insert_batch"): "no Tx.insert_many twin",
}
SERVERS = {
    "mssql": "SQL Server 2022",
    "postgres": "PostgreSQL 17",
    "mysql": "MySQL 8.4",
}
GO_URL = f"sqlserver://sa:Crux_test_pw_1@127.0.0.1:{sql_backends.PORTS['mssql']}?database=tempdb&encrypt=disable"

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--server", default="mssql", choices=tuple(SERVERS))
ap.add_argument("--impls", default=",".join(IMPLS))
ap.add_argument("--workloads", default=",".join(WORKLOADS))
ap.add_argument("--repeats", type=int, default=5)
ap.add_argument("--threads", type=int, default=4)
ap.add_argument("--bulk-rows", type=int, default=5_000)
ap.add_argument("--select-ops", type=int, default=5_000)
ap.add_argument("--select-rows", type=int, default=10_000)
ap.add_argument("--scan-rows", type=int, default=50_000)
ap.add_argument("--pool-ops", type=int, default=20_000)
ap.add_argument("--cruxc", default=None)
ap.add_argument("--host", default=f"{platform.system().lower()}")
ap.add_argument("--out", type=Path, default=None)
ap.add_argument("--scratch", type=Path, default=None, help="build dir (default: a temp dir, removed after)")
ap.add_argument("--smoke", action="store_true", help="tiny sizes, 1 repeat, no results file")
ap.add_argument("--build-timeout", type=int, default=1800)
ap.add_argument("--run-timeout", type=int, default=600)
ap.add_argument("--quiet-pct", type=float, default=30.0)
ap.add_argument("--quiet-wait-min", type=float, default=10.0)


def build_rust(out_dir: Path, timeout: int) -> dict:
    cargo = shutil.which("cargo")
    if not cargo:
        return {"skip": "cargo not installed"}
    target = out_dir / "rust-target"
    shutil.rmtree(target, ignore_errors=True)  # a reused --scratch must not turn "clean" into a no-op
    env = dict(os.environ, CARGO_TARGET_DIR=str(target))
    proj = BENCH_DIR / "rust"
    f = sqlb.run_cmd([cargo, "fetch", "--locked"], timeout, cwd=proj, env=env)
    if f.returncode != 0:
        return {"skip": f"cargo fetch failed: {f.stderr.strip()[-800:]}"}
    cmd = [cargo, "build", "--release", "--locked", "--offline"]
    t0 = time.perf_counter()
    b = sqlb.run_cmd(cmd, timeout, cwd=proj, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo build failed: {b.stderr.strip()[-800:]}"}
    os.utime(proj / "src" / "main.rs")
    t0 = time.perf_counter()
    b = sqlb.run_cmd(cmd, timeout, cwd=proj, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo rebuild failed: {b.stderr.strip()[-800:]}"}
    exe = target / "release" / f"sql_odbc_bench{EXE}"
    ver = sqlb.run_cmd(["rustc", "--version"], 30).stdout.strip()
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": ver}


def build_go(out_dir: Path, timeout: int) -> dict:
    go = shutil.which("go")
    if not go:
        return {"skip": "go not installed"}
    proj = BENCH_DIR / "go"
    exe = out_dir / f"go_sql_odbc{EXE}"
    shutil.rmtree(out_dir / "gocache", ignore_errors=True)
    env = dict(os.environ, GOCACHE=str(out_dir / "gocache"), CGO_ENABLED="0", GOFLAGS="-mod=readonly")
    d = sqlb.run_cmd([go, "mod", "download"], timeout, cwd=proj, env=env)
    if d.returncode != 0:
        return {"skip": f"go mod download failed: {d.stderr.strip()[-800:]}"}
    t0 = time.perf_counter()
    b = sqlb.run_cmd([go, "build", "-o", str(exe), "."], timeout, cwd=proj, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"go build failed: {b.stderr.strip()[-800:]}"}
    os.utime(proj / "main.go")
    t0 = time.perf_counter()
    b = sqlb.run_cmd([go, "build", "-o", str(exe), "."], timeout, cwd=proj, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"go rebuild failed: {b.stderr.strip()[-800:]}"}
    ver = sqlb.run_cmd([go, "version"], 30).stdout.strip()
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": ver}


def build_crux(cruxc: Path | None, out_dir: Path, timeout: int) -> dict:
    if cruxc is None or not cruxc.is_file():
        return {"skip": "cruxc not found (pass --cruxc or set CRUXC)"}
    exe = out_dir / f"crux_sql_odbc{EXE}"
    src = BENCH_DIR / "crux" / "main.cx"
    base = [str(cruxc), "build", str(src), "--release", "-o", str(exe), "--cache-root", str(out_dir / "crux-cache")]
    t0 = time.perf_counter()
    b = sqlb.run_cmd(base + ["--no-incremental"], timeout, cwd=ROOT)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    os.utime(src)
    t0 = time.perf_counter()
    b = sqlb.run_cmd(base, timeout, cwd=ROOT)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"incremental build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": sqlb.cruxc_version(cruxc)}


def workload_args(w: str, a) -> tuple[int, int]:
    return {
        "insert_bulk": (a.bulk_rows, 0),
        "insert_batch": (a.bulk_rows, 0),
        "select_pk": (a.select_ops, a.select_rows),
        "scan": (0, a.scan_rows),
        "pool_read": (a.pool_ops, a.select_rows),
    }[w]


def markdown(res: dict) -> str:
    impls = list(res["impls"])
    out = [f"# {SERVERS[res['server_key']]} (ODBC) bench {res['date']} ({res['host']})", ""]
    out.append(
        f"Server: {res['server']}. ODBC driver: {res['odbc_driver']}. Threads (pool_read): "
        f"{res['config']['threads']}. Repeats: {res['config']['repeats']} (median ns/op, [spread %], "
        "ratio vs Crux; lower ns/op = faster)."
    )
    out.append(
        f"Host CPU load: {sqlb.fmt_load(res.get('cpu_load_pct_at_start'))} at start, "
        f"{sqlb.fmt_load(res.get('cpu_load_pct_at_end'))} at end. `NOISY` = spread above "
        f"{sqlb.SPREAD_WARN_PCT}% (rerun on a quiet host before trusting that cell)."
    )
    out.append("")
    out.append("| workload | ops | " + " | ".join(LABELS[i] for i in impls) + " |")
    out.append("|---|---|" + "---|" * len(impls))
    for w in res["workloads"]:
        cells = []
        crux = res["results"].get("crux", {}).get(w)
        ops = ""
        row_noisy = False
        for i in impls:
            r = res["results"][i].get(w)
            if r is None or "skip" in r:
                cells.append("skip" if r is None else f"skip: {r['skip']}")
                continue
            ops = ops or str(r["ops"])
            ratio = ""
            if crux and "skip" not in crux and i != "crux":
                ratio = f", {r['ns_per_op_median'] / crux['ns_per_op_median']:.2f}x"
            noisy = " NOISY" if r["spread_pct"] > sqlb.SPREAD_WARN_PCT else ""
            row_noisy = row_noisy or bool(noisy)
            cells.append(
                f"{sqlb.fmt_ns(r['ns_per_op_median'])} ({sqlb.fmt_rate(r['ops_per_s_median'])}) "
                f"[{r['spread_pct']:.0f}%{noisy}{ratio}]"
            )
        flag = " (NOISY)" if row_noisy else ""
        out.append(f"| {w}{flag} | {ops} | " + " | ".join(cells) + " |")
    others = [i for i in impls if i != "crux"]
    if "crux" in impls and others:
        out.append("")
        out.append("Paired per-round ratio impl/Crux (median [min-max]; > 1.00 = Crux faster):")
        out.append("")
        out.append("| workload | " + " | ".join(LABELS[i] for i in others) + " |")
        out.append("|---|" + "---|" * len(others))
        for w in res["workloads"]:
            cells = []
            for i in others:
                pr = res["paired"].get(i, {}).get(w)
                cells.append("n/a" if pr is None else f"{pr['median']:.3f}x [{pr['min']:.3f}-{pr['max']:.3f}]")
            out.append(f"| {w} | " + " | ".join(cells) + " |")
    out.append("")
    out.append("| impl | toolchain | clean build | incr build | binary |")
    out.append("|---|---|---|---|---|")
    for i in impls:
        m = res["impls"][i]
        if "skip" in m:
            out.append(f"| {LABELS[i]} | skip: {m['skip']} | | | |")
            continue
        out.append(
            f"| {LABELS[i]} | {m['toolchain']} | {m['clean_build_s']:.1f} s | {m['incr_build_s']:.1f} s | "
            f"{m['binary_bytes'] / 1048576:.2f} MiB |"
        )
    out.append("")
    out.append("Native-driver twins (pgx, go-sql-driver/mysql): skip: Crux std::sql reaches these servers through "
               "ODBC only, so the like-for-like twin is odbc-api over the same driver.")
    loads = res.get("cpu_load_pct_per_round")
    if loads:
        out.append("")
        out.append("Host CPU load per round: " + ", ".join(sqlb.fmt_load(x) for x in loads))
    if res.get("check_mismatches"):
        out.append("")
        out.append("Checksum mismatches: " + "; ".join(res["check_mismatches"]))
    return "\n".join(out) + "\n"


def main() -> int:
    a = ap.parse_args()
    if a.smoke:
        a.repeats = 1
        a.bulk_rows, a.select_ops, a.select_rows, a.scan_rows, a.pool_ops = 500, 500, 1_000, 2_000, 1_000
    server = a.server
    if not sql_backends.port_open(sql_backends.PORTS[server]):
        print(f"skip: {SERVERS[server]} not reachable (python scripts/sql_servers.py up {server})", file=sys.stderr)
        return 0
    cs, why = sql_backends.conn_str(server)
    if cs is None:
        print(f"skip: {why}", file=sys.stderr)
        return 0
    if server == "mssql":
        cs += "ConnectRetryCount=0;"
    driver = cs.split("Driver={", 1)[1].split("}", 1)[0] if "Driver={" in cs else "?"
    env = dict(os.environ, SQL_BENCH_CONN=cs, SQL_BENCH_URL=GO_URL, SQL_BENCH_DIALECT=server)

    impls = [i for i in a.impls.split(",") if i in IMPLS]
    workloads = [w for w in a.workloads.split(",") if w in WORKLOADS]
    load = sqlb.windows_cpu_load()
    deadline = time.monotonic() + 60 * a.quiet_wait_min
    while load is not None and load > a.quiet_pct and time.monotonic() < deadline:
        print(f"host CPU load {load:.0f}% > {a.quiet_pct}%: waiting for a quiet host ...", file=sys.stderr)
        time.sleep(15)
        load = sqlb.windows_cpu_load()
    if load is not None:
        print(f"host CPU load: {load:.0f}%", file=sys.stderr)

    own_tmp = a.scratch is None
    scratch = Path(tempfile.mkdtemp(prefix="crux_odbc_bench_")) if own_tmp else a.scratch
    scratch.mkdir(parents=True, exist_ok=True)
    try:
        builders = {
            "crux": lambda: build_crux(sqlb.find_cruxc(a.cruxc), scratch, a.build_timeout),
            "rust": lambda: build_rust(scratch, a.build_timeout),
            "go": lambda: build_go(scratch, a.build_timeout),
        }
        meta: dict[str, dict] = {}
        for i in impls:
            print(f"build {i} ...", file=sys.stderr)
            try:
                if i == "go" and server != "mssql":
                    m = {"skip": "the Go twin is go-mssqldb (SQL Server only)"}
                else:
                    m = builders[i]()
            except subprocess.TimeoutExpired:
                m = {"skip": "build timed out"}
            if "exe" in m:
                m["binary_bytes"] = Path(m["exe"]).stat().st_size
                print(f"  {i}: clean {m['clean_build_s']:.1f}s", file=sys.stderr)
            else:
                print(f"  {i}: skip ({m['skip']})", file=sys.stderr)
            meta[i] = m

        samples: dict[str, dict[str, list[dict]]] = {i: {} for i in impls}
        errors: dict[str, dict[str, str]] = {i: {} for i in impls}
        runnable = [i for i in impls if "exe" in meta[i]]
        round_loads: list[float | None] = []
        for r in range(a.repeats):
            round_loads.append(sqlb.windows_cpu_load())
            order = runnable[r % len(runnable):] + runnable[: r % len(runnable)] if runnable else []
            for w in workloads:
                n, rows = workload_args(w, a)
                for i in order:
                    if (i, w) in UNSUPPORTED or w in errors[i]:
                        continue
                    cmd = [meta[i]["exe"], w, str(n), str(rows), str(a.threads)]
                    try:
                        p = sqlb.run_cmd(cmd, a.run_timeout, cwd=scratch, env=env)
                    except subprocess.TimeoutExpired:
                        errors[i][w] = f"timed out after {a.run_timeout}s"
                        continue
                    kv = sqlb.parse_kv(p.stdout)
                    if p.returncode != 0 or kv.get("workload") != w:
                        errors[i][w] = f"rc={p.returncode} {(p.stdout + p.stderr).strip()[-400:]}"
                        continue
                    samples[i].setdefault(w, []).append(
                        {"ops": int(kv["ops"]), "ns": int(kv["ns"]), "check": kv["check"], "round": r}
                    )
                    per = int(kv["ns"]) / max(1, int(kv["ops"]))
                    print(f"  round {r + 1} {w:13s} {i:5s} {per:12.1f} ns/op", file=sys.stderr)

        results: dict[str, dict[str, dict]] = {}
        for i in impls:
            results[i] = {}
            for w in workloads:
                if "skip" in meta[i]:
                    results[i][w] = {"skip": "impl not built"}
                elif (i, w) in UNSUPPORTED:
                    results[i][w] = {"skip": UNSUPPORTED[(i, w)]}
                elif w in errors[i]:
                    results[i][w] = {"skip": f"failed: {errors[i][w]}"}
                else:
                    results[i][w] = sqlb.summarize(samples[i][w])
        mismatches = []
        for w in workloads:
            checks: dict[str, set] = {}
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
            "server": f"{SERVERS[server]} (docker, scripts/sql_servers.py)",
            "server_key": server,
            "odbc_driver": driver,
            "cpu_load_pct_at_start": load,
            "cpu_load_pct_at_end": sqlb.windows_cpu_load(),
            "config": {
                "repeats": a.repeats,
                "threads": a.threads,
                "bulk_rows": a.bulk_rows,
                "select_ops": a.select_ops,
                "select_rows": a.select_rows,
                "scan_rows": a.scan_rows,
                "pool_ops": a.pool_ops,
                "smoke": a.smoke,
            },
            "workloads": workloads,
            "workload_desc": {w: WORKLOADS[w] for w in workloads},
            "impls": {i: {k: v for k, v in meta[i].items() if k != "exe"} | {"label": LABELS[i]} for i in impls},
            "results": results,
            "check_mismatches": mismatches,
            "cpu_load_pct_per_round": round_loads,
            "paired": {
                i: {w: sqlb.paired_ratio(results.get("crux", {}).get(w), results[i].get(w)) for w in workloads}
                for i in impls
                if i != "crux" and "crux" in impls
            },
        }
        md = markdown(res)
        print(md)
        out = a.out
        if out is None and not a.smoke:
            suffix = "" if server == "mssql" else f"-{server}"
            out = BENCH_DIR / "results" / f"{date}-{a.host}{suffix}.json"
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
