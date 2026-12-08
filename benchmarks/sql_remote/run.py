#!/usr/bin/env python3
"""Paired remote SQL benchmark: Crux std::sql (native + async + ODBC) vs Rust vs Go.

Servers (--server):
  postgres : PostgreSQL 17 (crux_native, crux_async, crux_odbc, rust_pg, rust_odbc, go [pgx/v5])
  mysql    : MySQL 8.4     (crux_native, crux_async, crux_odbc, rust_sqlx, rust_mysql, rust_odbc, go [go-sql-driver/mysql])
  mssql    : SQL Server 2022 (crux_native, crux_async, crux_odbc, rust_mssql [tiberius+bb8], rust_odbc, go [go-mssqldb])

Needs docker servers from `python scripts/sql_servers.py up`; skips (exit 0) when unreachable.
Writes results/<date>-<host>-<server>.json + .md. Never part of the default test suite.
"""

from __future__ import annotations

import argparse
import datetime as dt
import importlib.util
import json
import os
import platform
import re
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


sqlb = _load("sqlite_bench_run", ROOT / "benchmarks" / "sql" / "run.py")
sys.path.insert(0, str(ROOT / "tests"))
import sql_backends  # noqa: E402

def resolve_ca_cert() -> Path | None:
    cands = [ROOT / "tests" / "sql_servers" / "certs" / "ca.crt"]
    if ROOT.parent.name == "worktrees" and ROOT.parent.parent.name == ".claude":
        cands.append(ROOT.parent.parent.parent / "tests" / "sql_servers" / "certs" / "ca.crt")
    for cand in cands:
        if cand.is_file():
            return cand
    return None


MSSQL_CA_CERT = resolve_ca_cert()

ALL_IMPLS = (
    "crux_native",
    "crux_async",
    "crux_odbc",
    "rust_pg",
    "rust_sqlx",
    "rust_mysql",
    "rust_mssql",
    "rust_odbc",
    "go",
)
SERVER_IMPLS = {
    "postgres": ("crux_native", "crux_async", "crux_odbc", "rust_pg", "rust_odbc", "go"),
    "mysql": ("crux_native", "crux_async", "crux_odbc", "rust_sqlx", "rust_mysql", "rust_odbc", "go"),
    "mssql": ("crux_native", "crux_async", "crux_odbc", "rust_mssql", "rust_odbc", "go"),
}
WORKLOADS = {
    "insert_bulk": "N prepared INSERTs in one transaction (one round trip each)",
    "insert_batch": "N rows via chunked multi-row INSERT VALUES (1000 rows/stmt on PG/MySQL, 400 on MSSQL)",
    "select_pk": "N point lookups by primary key, one prepared statement, single connection",
    "scan": "SELECT all rows, decode 5 columns into structs",
    "scan_rich": "SELECT all rows across bool, i32, i64, f64, Decimal, Date, Timestamp, Uuid, Bytea + nulls",
    "pool_read": "N point lookups across T OS threads over a warm pool",
    "batch": "N heterogeneous ops in 50-op batches (25 INSERT + 25 SELECT; SqlBatch / pgx.Batch / tokio-postgres pipeline)",
    "bulk": "N rows via native bulk load (PG binary COPY / bulk_insert<T> / CopyFrom / BinaryCopyInWriter; MySQL 2000-row chunked INSERT)",
    "concurrent": "N point lookups across C concurrent tasks on 1 OS thread over a 32-conn pool",
}
SERVERS = {
    "postgres": "PostgreSQL 17",
    "mysql": "MySQL 8.4",
    "mssql": "SQL Server 2022",
}

UNSUPPORTED = {
    ("crux_async", "insert_batch"): "async twin covers insert_bulk/select_pk/scan/pool_read/concurrent",
    ("crux_async", "scan_rich"): "async twin covers insert_bulk/select_pk/scan/pool_read/concurrent",
    ("crux_async", "batch"): "async twin covers insert_bulk/select_pk/scan/pool_read/concurrent",
    ("crux_async", "bulk"): "async twin covers insert_bulk/select_pk/scan/pool_read/concurrent",
    ("crux_native", "concurrent"): "sync client (see crux_async)",
    ("crux_odbc", "concurrent"): "sync ODBC client (see crux_async)",
    ("rust_odbc", "batch"): "no SqlBatch twin over ODBC",
    ("rust_odbc", "bulk"): "no bulk_insert twin over ODBC",
    ("rust_odbc", "concurrent"): "sync ODBC client",
    ("rust_mysql", "concurrent"): "sync mysql crate (see rust_sqlx)",
}

SERVER_URLS = {
    "postgres": f"postgres://crux:crux_test_pw_1@127.0.0.1:{sql_backends.PORTS['postgres']}/crux?sslmode=disable",
    "mysql": f"mysql://crux:crux_test_pw_1@127.0.0.1:{sql_backends.PORTS['mysql']}/crux?ssl-mode=DISABLED",
    "mssql": f"sqlserver://sa:Crux_test_pw_1@127.0.0.1:{sql_backends.PORTS['mssql']}/tempdb?encrypt=mandatory",
}


def impl_label(impl: str, server: str) -> str:
    go_labels = {
        "postgres": "Go pgx/v5 (native)",
        "mysql": "Go go-sql-driver/mysql",
        "mssql": "Go go-mssqldb (TDS)",
    }
    fixed = {
        "crux_native": "Crux std::sql (native)",
        "crux_async": "Crux std::sql (async)",
        "crux_odbc": "Crux std::sql (ODBC)",
        "crux_mysql_off": "Crux MySQL (off)",
        "crux_mysql_zlib": "Crux MySQL (zlib)",
        "crux_mysql_zstd": "Crux MySQL (zstd)",
        "rust_pg": "Rust tokio-postgres + deadpool",
        "rust_sqlx": "Rust sqlx (MySQL)",
        "rust_mysql": "Rust mysql (sync)",
        "rust_mssql": "Rust tiberius + bb8",
        "rust_odbc": "Rust odbc-api (ODBC)",
        "go": go_labels.get(server, "Go"),
    }
    if impl in fixed:
        return fixed[impl]
    return f"Crux [{impl}]"


def base_impl(impl: str) -> str:
    if impl.startswith("crux_native"):
        return "crux_native"
    if impl.startswith("crux_async"):
        return "crux_async"
    if impl.startswith("crux_odbc"):
        return "crux_odbc"
    if impl.startswith("crux_"):
        return "crux_native"
    return impl


def find_cruxc(explicit: str | None) -> Path | None:
    cands: list[Path] = []
    if explicit:
        cands.append(Path(explicit))
    if os.environ.get("CRUXC"):
        cands.append(Path(os.environ["CRUXC"]))
    roots = [ROOT]
    if ROOT.parent.name == "worktrees" and ROOT.parent.parent.name == ".claude":
        roots.append(ROOT.parent.parent.parent)
    for r in roots:
        for sub in ("build-release", "build", "build/Release", "build/Debug"):
            cands.append(r / sub / f"cruxc{EXE}")
    for c in cands:
        if c.is_file():
            return c
    found = shutil.which("cruxc")
    return Path(found) if found else None


def crux_env(cruxc: Path) -> dict[str, str]:
    env = dict(os.environ)
    env.setdefault("CLYNX_DAEMON", "0")
    if "CRUX_INTERNAL_VENDOR_ROOT" not in env:
        vs = cruxc.parent / "vendor-stage"
        if vs.is_dir():
            env["CRUX_INTERNAL_VENDOR_ROOT"] = str(vs)
    return env


def git_rev() -> str:
    try:
        p = sqlb.run_cmd(["git", "rev-parse", "--short", "HEAD"], 15, cwd=ROOT)
        return p.stdout.strip() if p.returncode == 0 else "unknown"
    except (OSError, subprocess.TimeoutExpired):
        return "unknown"


def dep_versions() -> dict[str, dict[str, str]]:
    rust_deps: dict[str, str] = {}
    lock_path = BENCH_DIR / "rust" / "Cargo.lock"
    if lock_path.is_file():
        want = {
            "odbc-api",
            "tokio-postgres",
            "deadpool-postgres",
            "sqlx",
            "mysql",
            "tiberius",
            "bb8",
            "bb8-tiberius",
            "tokio",
        }
        cur_name: str | None = None
        for line in lock_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            m_name = re.match(r'^name = "([^"]+)"$', line.strip())
            if m_name:
                cur_name = m_name.group(1)
                continue
            m_ver = re.match(r'^version = "([^"]+)"$', line.strip())
            if m_ver and cur_name in want and cur_name not in rust_deps:
                rust_deps[cur_name] = m_ver.group(1)
            elif line.strip() == "[[package]]":
                cur_name = None

    go_deps: dict[str, str] = {}
    gomod_path = BENCH_DIR / "go" / "go.mod"
    if gomod_path.is_file():
        want_go = (
            "github.com/jackc/pgx/v5",
            "github.com/go-sql-driver/mysql",
            "github.com/microsoft/go-mssqldb",
        )
        text = gomod_path.read_text(encoding="utf-8", errors="ignore")
        for pkg in want_go:
            m = re.search(rf"{re.escape(pkg)}\s+(v[^\s]+)", text)
            if m:
                go_deps[pkg] = m.group(1)
    return {"rust": rust_deps, "go": go_deps}


def build_crux_target(cruxc: Path | None, src_name: str, out_dir: Path, timeout: int, name: str) -> dict:
    if cruxc is None or not cruxc.is_file():
        return {"skip": "cruxc not found (pass --cruxc or set CRUXC)"}
    exe = out_dir / f"{name}{EXE}"
    src = BENCH_DIR / "crux" / f"{src_name}.cx"
    env = crux_env(cruxc)
    base = [str(cruxc), "build", str(src), "--release", "-o", str(exe), "--cache-root", str(out_dir / f"{name}-cache")]
    t0 = time.perf_counter()
    b = sqlb.run_cmd(base + ["--no-incremental"], timeout, cwd=ROOT, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    os.utime(src)
    t0 = time.perf_counter()
    b = sqlb.run_cmd(base, timeout, cwd=ROOT, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"incremental build failed: {(b.stdout + b.stderr).strip()[-800:]}"}
    ver = sqlb.run_cmd([str(cruxc), "--version"], 30, env=env).stdout.strip().splitlines()
    return {
        "exe": str(exe),
        "clean_build_s": clean,
        "incr_build_s": incr,
        "toolchain": ver[0] if ver else "unknown",
    }


def build_rust_bin(bin_name: str, out_dir: Path, timeout: int, fetched: list[bool]) -> dict:
    cargo = shutil.which("cargo")
    if not cargo:
        return {"skip": "cargo not installed"}
    proj = BENCH_DIR / "rust"
    target = out_dir / f"rust-target-{bin_name}"
    shutil.rmtree(target, ignore_errors=True)
    env = dict(os.environ, CARGO_TARGET_DIR=str(target))
    if not fetched[0]:
        f = sqlb.run_cmd([cargo, "fetch", "--locked"], timeout, cwd=proj, env=env)
        if f.returncode != 0:
            return {"skip": f"cargo fetch failed: {f.stderr.strip()[-800:]}"}
        fetched[0] = True
    cmd = [cargo, "build", "--release", "--locked", "--offline", "--bin", bin_name]
    t0 = time.perf_counter()
    b = sqlb.run_cmd(cmd, timeout, cwd=proj, env=env)
    clean = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo build failed: {b.stderr.strip()[-800:]}"}
    os.utime(proj / "src" / "bin" / f"{bin_name}.rs")
    t0 = time.perf_counter()
    b = sqlb.run_cmd(cmd, timeout, cwd=proj, env=env)
    incr = time.perf_counter() - t0
    if b.returncode != 0:
        return {"skip": f"cargo rebuild failed: {b.stderr.strip()[-800:]}"}
    exe = target / "release" / f"{bin_name}{EXE}"
    ver = sqlb.run_cmd(["rustc", "--version"], 30).stdout.strip()
    return {"exe": str(exe), "clean_build_s": clean, "incr_build_s": incr, "toolchain": ver}


def build_go(out_dir: Path, timeout: int) -> dict:
    go = shutil.which("go")
    if not go:
        return {"skip": "go not installed"}
    proj = BENCH_DIR / "go"
    exe = out_dir / f"go_sql_remote{EXE}"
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


def workload_args(w: str, a) -> tuple[int, int, int]:
    return {
        "insert_bulk": (a.bulk_rows, 0, a.threads),
        "insert_batch": (a.bulk_rows, 0, a.threads),
        "select_pk": (a.select_ops, a.select_rows, a.threads),
        "scan": (0, a.scan_rows, a.threads),
        "scan_rich": (0, a.scan_rows, a.threads),
        "pool_read": (a.pool_ops, a.select_rows, a.threads),
        "batch": (a.batch_ops, 0, a.threads),
        "bulk": (a.copy_rows, 0, a.threads),
        "concurrent": (a.concurrent_ops, a.select_rows, a.concurrency),
    }[w]


def round_order(runnable: list[str], round_idx: int) -> list[str]:
    if not runnable:
        return []
    shift = (round_idx // 2) % len(runnable)
    rot = runnable[shift:] + runnable[:shift]
    return list(reversed(rot)) if (round_idx % 2 == 1) else rot


def ref_impl_for(impl: str, w: str, server: str, impls: list[str]) -> str | None:
    bi = base_impl(impl)
    if impl not in ALL_IMPLS and bi in impls and bi != impl:
        return bi
    if w == "concurrent" and "crux_async" in impls:
        return "crux_async"
    if "crux_native" in impls:
        return "crux_native"
    if "crux_mysql_off" in impls:
        return "crux_mysql_off"
    if "crux_odbc" in impls:
        return "crux_odbc"
    return None


def markdown(res: dict) -> str:
    server = res["server_key"]
    impls = list(res["impls"])
    out = [f"# {SERVERS[server]} remote SQL bench {res['date']} ({res['host']})", ""]
    if res.get("host_noisy"):
        out.append(
            f"> **WARNING — HOST NOISY**: host CPU load was {sqlb.fmt_load(res.get('cpu_load_pct_at_start'))} "
            f"(above quiet threshold {res['config'].get('quiet_pct')}%) when the timed run began. Rerun on a quiet host before trusting absolute timings."
        )
        out.append("")
    out.append(
        f"Server: {res['server']}. ODBC driver: {res['odbc_driver']}. Commit: `{res.get('git_rev', 'unknown')}`. "
        f"Threads (`pool_read`): {res['config']['threads']}. "
        f"Concurrency (`concurrent`): {res['config']['concurrency']} on 1 OS thread. "
        f"Repeats: {res['config']['repeats']} (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster)."
    )
    out.append(
        f"Host CPU load: {sqlb.fmt_load(res.get('cpu_load_pct_at_start'))} at start, "
        f"{sqlb.fmt_load(res.get('cpu_load_pct_at_end'))} at end. `NOISY` = spread above "
        f"{sqlb.SPREAD_WARN_PCT}% (rerun on a quiet host before trusting that cell)."
    )
    out.append("")
    out.append("| workload | ops | " + " | ".join(impl_label(i, server) for i in impls) + " |")
    out.append("|---|---|" + "---|" * len(impls))
    for w in res["workloads"]:
        cells = []
        ops = ""
        row_noisy = False
        for i in impls:
            r = res["results"][i].get(w)
            if r is None or "skip" in r:
                cells.append("skip" if r is None else f"skip: {r['skip']}")
                continue
            ops = ops or str(r["ops"])
            ref = ref_impl_for(i, w, server, impls)
            ref_res = res["results"].get(ref, {}).get(w) if ref else None
            ratio = ""
            if ref_res and "skip" not in ref_res and i != ref:
                ratio = f", {r['ns_per_op_median'] / ref_res['ns_per_op_median']:.2f}x"
            noisy = " NOISY" if r["spread_pct"] > sqlb.SPREAD_WARN_PCT else ""
            row_noisy = row_noisy or bool(noisy)
            cells.append(
                f"{sqlb.fmt_ns(r['ns_per_op_median'])} ({sqlb.fmt_rate(r['ops_per_s_median'])}) "
                f"[{r['spread_pct']:.0f}%{noisy}{ratio}]"
            )
        flag = " (NOISY)" if row_noisy else ""
        out.append(f"| {w}{flag} | {ops} | " + " | ".join(cells) + " |")

    default_ref = "crux_native" if "crux_native" in impls else ("crux_mysql_off" if "crux_mysql_off" in impls else "crux_odbc")
    others = [i for i in impls if i != default_ref]
    if others:
        out.append("")
        out.append(
            "Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; "
            "`crux_async` ref for `concurrent`, `crux_native` ref for other workloads; "
            "variants compared against their matching base impl):"
        )
        out.append("")
        out.append("| workload | " + " | ".join(impl_label(i, server) for i in others) + " |")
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
            out.append(f"| {impl_label(i, server)} | skip: {m['skip']} | | | |")
            continue
        out.append(
            f"| {impl_label(i, server)} | {m['toolchain']} | {m['clean_build_s']:.1f} s | {m['incr_build_s']:.1f} s | "
            f"{m['binary_bytes'] / 1048576:.2f} MiB |"
        )

    loads = res.get("cpu_load_pct_per_round")
    if loads:
        out.append("")
        out.append("Host CPU load per round: " + ", ".join(sqlb.fmt_load(x) for x in loads))
    if res.get("check_mismatches"):
        out.append("")
        out.append("Checksum mismatches: " + "; ".join(res["check_mismatches"]))
    return "\n".join(out) + "\n"


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--server", default="postgres", choices=tuple(SERVERS))
    ap.add_argument("--impls", default="auto", help="comma-separated impls or 'auto' for server defaults")
    ap.add_argument("--workloads", default=",".join(WORKLOADS))
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--concurrency", type=int, default=256)
    ap.add_argument("--bulk-rows", type=int, default=5_000)
    ap.add_argument("--select-ops", type=int, default=5_000)
    ap.add_argument("--select-rows", type=int, default=10_000)
    ap.add_argument("--scan-rows", type=int, default=50_000)
    ap.add_argument("--pool-ops", type=int, default=20_000)
    ap.add_argument("--batch-ops", type=int, default=5_000)
    ap.add_argument("--copy-rows", type=int, default=100_000)
    ap.add_argument("--concurrent-ops", type=int, default=20_480)
    ap.add_argument("--cruxc", default=None)
    ap.add_argument("--crux-variant", action="append", default=[], metavar="NAME=CRUXC")
    ap.add_argument("--crux-exe", action="append", default=[], metavar="NAME=EXE")
    ap.add_argument("--mysql-compress", default="off", choices=("off", "zlib", "zstd"))
    ap.add_argument("--mysql-compress-ab", action="store_true", help="compare MySQL compression off vs zlib vs zstd")
    ap.add_argument("--host", default=f"{platform.system().lower()}")
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--scratch", type=Path, default=None, help="build dir (default: a temp dir, removed after)")
    ap.add_argument("--smoke", action="store_true", help="tiny sizes, 1 repeat, no results file")
    ap.add_argument("--build-timeout", type=int, default=1800)
    ap.add_argument("--run-timeout", type=int, default=600)
    ap.add_argument("--quiet-pct", type=float, default=30.0)
    ap.add_argument("--quiet-wait-min", type=float, default=10.0)
    return ap.parse_args(), ap


def main() -> int:
    a, ap = parse_args()
    if a.smoke:
        a.repeats = 1
        a.bulk_rows = 500
        a.select_ops = 500
        a.select_rows = 1_000
        a.scan_rows = 2_000
        a.pool_ops = 1_000
        a.batch_ops = 500
        a.copy_rows = 2_000
        a.concurrent_ops = 1_024

    variants: dict[str, Path] = {}
    for spec in a.crux_variant:
        name, _, path = spec.partition("=")
        if not name.startswith("crux_") or not path:
            ap.error(f"--crux-variant wants crux_<name>=<cruxc path>, got {spec!r}")
        variants[name] = Path(path)
    prebuilt: dict[str, Path] = {}
    for spec in a.crux_exe:
        name, _, path = spec.partition("=")
        if not name.startswith("crux_") or not path or not Path(path).is_file():
            ap.error(f"--crux-exe wants crux_<name>=<existing exe>, got {spec!r}")
        prebuilt[name] = Path(path)
        variants.setdefault(name, Path(path))

    if a.mysql_compress != "off":
        if a.server != "mysql":
            ap.error("--mysql-compress requires --server mysql")
        if not a.mysql_compress_ab and not a.smoke:
            ap.error("--mysql-compress requires --mysql-compress-ab (or --smoke) so default baseline results stay uncompressed")
    if a.mysql_compress_ab:
        if a.server != "mysql":
            ap.error("--mysql-compress-ab requires --server mysql")
        ab_impls = ["crux_mysql_off", "crux_mysql_zlib", "crux_mysql_zstd"]
        if a.impls == "auto":
            impls = ab_impls
        else:
            requested = [i.strip() for i in a.impls.split(",") if i.strip()]
            known = set(ALL_IMPLS) | set(variants) | set(ab_impls)
            unknown = [i for i in requested if i not in known]
            if unknown:
                ap.error(f"unknown --impls: {', '.join(unknown)}")
            impls = ab_impls + [i for i in requested if i not in ab_impls]
    elif a.impls == "auto":
        impls = list(SERVER_IMPLS[a.server])
    else:
        requested = [i.strip() for i in a.impls.split(",") if i.strip()]
        known = set(ALL_IMPLS) | set(variants)
        unknown = [i for i in requested if i not in known]
        if unknown:
            ap.error(f"unknown --impls: {', '.join(unknown)}")
        impls = requested
    impls += [v for v in variants if v not in impls]

    requested_w = [w.strip() for w in a.workloads.split(",") if w.strip()]
    unknown_w = [w for w in requested_w if w not in WORKLOADS]
    if unknown_w:
        ap.error(f"unknown --workloads: {', '.join(unknown_w)}")
    workloads = requested_w

    server = a.server
    if not sql_backends.port_open(sql_backends.PORTS[server]):
        print(f"skip: {SERVERS[server]} not reachable (python scripts/sql_servers.py up {server})", file=sys.stderr)
        return 0

    cs, odbc_why = sql_backends.conn_str(server)
    driver = cs.split("Driver={", 1)[1].split("}", 1)[0] if cs and "Driver={" in cs else (odbc_why or "n/a")
    if cs is not None:
        if server == "mssql":
            cs = re.sub(r"Encrypt=(no|disable);", "Encrypt=yes;", cs, flags=re.IGNORECASE)
            if "TRUSTSERVERCERTIFICATE=" not in cs.upper():
                cs += "TrustServerCertificate=yes;"
            if "CONNECTRETRYCOUNT=" not in cs.upper():
                cs += "ConnectRetryCount=0;"
        elif server == "mysql" and "MySQL ODBC" in driver and "SSLMODE" not in cs.upper():
            cs += "SSLMODE=DISABLED;"

    env = dict(
        os.environ,
        SQL_BENCH_CONN=cs or "",
        SQL_BENCH_URL=SERVER_URLS[server],
        SQL_BENCH_DIALECT=server,
        SQL_BENCH_MYSQL_COMPRESS=a.mysql_compress,
        SQL_BENCH_CA=str(MSSQL_CA_CERT) if MSSQL_CA_CERT is not None else "",
    )

    load = sqlb.windows_cpu_load()
    if not a.smoke:
        deadline = time.monotonic() + 60 * a.quiet_wait_min
        while load is not None and load > a.quiet_pct and time.monotonic() < deadline:
            print(f"host CPU load {load:.0f}% > {a.quiet_pct}%: waiting for a quiet host ...", file=sys.stderr)
            time.sleep(15)
            load = sqlb.windows_cpu_load()
    host_noisy = bool(load is not None and load > a.quiet_pct)
    if not a.smoke and host_noisy:
        print(f"warning: host CPU load {load:.0f}% > {a.quiet_pct}% after wait (marking host_noisy)", file=sys.stderr)
    if load is not None:
        print(f"host CPU load: {load:.0f}%", file=sys.stderr)

    own_tmp = a.scratch is None
    scratch = Path(tempfile.mkdtemp(prefix="crux_sql_remote_")) if own_tmp else a.scratch
    scratch.mkdir(parents=True, exist_ok=True)
    if server == "mssql" and MSSQL_CA_CERT is not None:
        ca_pem = scratch / "ca.pem"
        shutil.copyfile(MSSQL_CA_CERT, ca_pem)
        env["SQL_BENCH_CA"] = str(ca_pem)
        env["SQL_BENCH_URL"] = f"{SERVER_URLS['mssql']}&ssl-ca={ca_pem}"
    try:
        fetched = [False]
        cruxc_path = find_cruxc(a.cruxc)
        builders = {
            "crux_native": lambda: build_crux_target(cruxc_path, "native", scratch, a.build_timeout, "crux_native"),
            "crux_async": lambda: build_crux_target(cruxc_path, "async", scratch, a.build_timeout, "crux_async"),
            "crux_odbc": lambda: build_crux_target(cruxc_path, "odbc", scratch, a.build_timeout, "crux_odbc"),
            "rust_pg": lambda: build_rust_bin("rust_pg", scratch, a.build_timeout, fetched),
            "rust_sqlx": lambda: build_rust_bin("rust_sqlx", scratch, a.build_timeout, fetched),
            "rust_mysql": lambda: build_rust_bin("rust_mysql", scratch, a.build_timeout, fetched),
            "rust_mssql": lambda: build_rust_bin("rust_mssql", scratch, a.build_timeout, fetched),
            "rust_odbc": lambda: build_rust_bin("rust_odbc", scratch, a.build_timeout, fetched),
            "go": lambda: build_go(scratch, a.build_timeout),
        }
        shared_native: dict | None = None
        if a.mysql_compress_ab:
            shared_native = build_crux_target(cruxc_path, "native", scratch, a.build_timeout, "crux_native")
            for mode in ("off", "zlib", "zstd"):
                builders[f"crux_mysql_{mode}"] = lambda shared_native=shared_native: dict(shared_native)
        for v, path in variants.items():
            bi = base_impl(v)
            src_kind = "async" if bi == "crux_async" else ("odbc" if bi == "crux_odbc" else "native")
            builders[v] = lambda v=v, path=path, src_kind=src_kind: build_crux_target(path, src_kind, scratch, a.build_timeout, v)
        for v, exe in prebuilt.items():
            builders[v] = lambda exe=exe: {
                "exe": str(exe),
                "clean_build_s": 0.0,
                "incr_build_s": 0.0,
                "toolchain": "prebuilt",
            }

        meta: dict[str, dict] = {}
        for i in impls:
            print(f"build {i} ...", file=sys.stderr)
            try:
                bi = base_impl(i)
                if bi in ("crux_odbc", "rust_odbc") and cs is None:
                    m = {"skip": odbc_why or "ODBC driver unavailable"}
                elif server == "mssql" and bi in ("rust_pg", "rust_sqlx", "rust_mysql"):
                    m = {"skip": f"{i} does not target SQL Server"}
                elif server != "mssql" and bi == "rust_mssql":
                    m = {"skip": f"{i} is SQL Server-only"}
                elif server == "postgres" and bi in ("rust_sqlx", "rust_mysql"):
                    m = {"skip": f"{i} is MySQL-only"}
                elif server == "mysql" and bi == "rust_pg":
                    m = {"skip": f"{i} is PostgreSQL-only"}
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

        def skip_reason(impl: str, w: str) -> str | None:
            bi = base_impl(impl)
            if (bi, w) in UNSUPPORTED:
                return UNSUPPORTED[(bi, w)]
            return None

        impl_envs: dict[str, dict[str, str]] = {}
        for mode in ("off", "zlib", "zstd"):
            e = dict(env)
            e["SQL_BENCH_MYSQL_COMPRESS"] = mode
            impl_envs[f"crux_mysql_{mode}"] = e

        samples: dict[str, dict[str, list[dict]]] = {i: {} for i in impls}
        errors: dict[str, dict[str, str]] = {i: {} for i in impls}
        runnable = [i for i in impls if "exe" in meta[i]]
        round_loads: list[float | None] = []
        for r in range(a.repeats):
            round_loads.append(sqlb.windows_cpu_load())
            order = round_order(runnable, r)
            for w in workloads:
                n, rows, thr = workload_args(w, a)
                for i in order:
                    if skip_reason(i, w) is not None or w in errors[i]:
                        continue
                    cmd = [meta[i]["exe"], w, str(n), str(rows), str(thr)]
                    try:
                        p = sqlb.run_cmd(cmd, a.run_timeout, cwd=scratch, env=impl_envs.get(i, env))
                    except subprocess.TimeoutExpired:
                        errors[i][w] = f"timed out after {a.run_timeout}s"
                        continue
                    kv = sqlb.parse_kv(p.stdout)
                    if p.returncode != 0 or kv.get("workload") != w:
                        errors[i][w] = f"rc={p.returncode} {(p.stdout + p.stderr).strip()[-400:]}"
                        continue
                    if not all(k in kv for k in ("ops", "ns", "check")):
                        errors[i][w] = f"malformed output line: {p.stdout.strip()[-200:]}"
                        continue
                    try:
                        ops_v = int(kv["ops"])
                        ns_v = int(kv["ns"])
                    except ValueError:
                        errors[i][w] = f"non-integer metrics in output: {p.stdout.strip()[-200:]}"
                        continue
                    samples[i].setdefault(w, []).append(
                        {"ops": ops_v, "ns": ns_v, "check": kv["check"], "round": r}
                    )
                    per = ns_v / max(1, ops_v)
                    print(f"  round {r + 1} {w:13s} {i:12s} {per:12.1f} ns/op", file=sys.stderr)

        results: dict[str, dict[str, dict]] = {}
        for i in impls:
            results[i] = {}
            for w in workloads:
                sr = skip_reason(i, w)
                if "skip" in meta[i]:
                    results[i][w] = {"skip": meta[i]["skip"]}
                elif sr is not None:
                    results[i][w] = {"skip": sr}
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

        paired: dict[str, dict[str, dict | None]] = {}
        for i in impls:
            paired[i] = {}
            for w in workloads:
                ref = ref_impl_for(i, w, server, impls)
                if ref is None or i == ref:
                    paired[i][w] = None
                else:
                    paired[i][w] = sqlb.paired_ratio(results.get(ref, {}).get(w), results[i].get(w))

        date = dt.date.today().isoformat()
        res = {
            "date": date,
            "git_rev": git_rev(),
            "host": a.host,
            "platform": platform.platform(),
            "cpu_count": os.cpu_count(),
            "server": f"{SERVERS[server]} (docker, scripts/sql_servers.py)",
            "server_key": server,
            "odbc_driver": driver,
            "host_noisy": host_noisy,
            "cpu_load_pct_at_start": load,
            "cpu_load_pct_at_end": sqlb.windows_cpu_load(),
            "deps": dep_versions(),
            "config": {
                "repeats": a.repeats,
                "threads": a.threads,
                "concurrency": a.concurrency,
                "bulk_rows": a.bulk_rows,
                "select_ops": a.select_ops,
                "select_rows": a.select_rows,
                "scan_rows": a.scan_rows,
                "pool_ops": a.pool_ops,
                "batch_ops": a.batch_ops,
                "copy_rows": a.copy_rows,
                "concurrent_ops": a.concurrent_ops,
                "quiet_pct": a.quiet_pct,
                "smoke": a.smoke,
            },
            "workloads": workloads,
            "workload_desc": {w: WORKLOADS[w] for w in workloads},
            "impls": {i: {k: v for k, v in meta[i].items() if k != "exe"} | {"label": impl_label(i, server)} for i in impls},
            "results": results,
            "check_mismatches": mismatches,
            "cpu_load_pct_per_round": round_loads,
            "paired": paired,
        }
        md = markdown(res)
        print(md)
        out = a.out
        if out is None and not a.smoke:
            suffix = "mysql-compress-ab" if a.mysql_compress_ab else server
            out = BENCH_DIR / "results" / f"{date}-{a.host}-{suffix}.json"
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
