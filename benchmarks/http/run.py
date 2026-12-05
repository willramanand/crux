#!/usr/bin/env python3
"""Paired HTTP server benchmark: Crux std::http vs Rust (hyper / quinn+h3) vs Go (net/http / quic-go).

Protocols: h1 (plaintext HTTP/1.1, keep-alive), h2 (HTTP/2 over TLS ALPN), h3 (HTTP/3 over QUIC).
Endpoints: GET /plaintext, GET /json, POST /echo with 1 KiB and 64 KiB bodies.
One shared Rust load generator (loadgen/) drives every server, so client cost is constant.

Each cell (protocol x endpoint x impl) starts a fresh server, pins it to the same CPU set, runs a
closed-loop warmup + timed window, samples server CPU time across the window and peak RSS after it.
Repeats are interleaved (impl order rotates per repeat); the report gives median + min/max spread.
Also records cold metrics per impl: clean build time, rebuild time, binary size.

Usage: python benchmarks/http/run.py [--duration 10] [--repeats 5] [--protos h1,h2,h3] ...
A/B of two Crux builds: --crux-exe crux_base=<old server exe> (or --crux-variant crux_b=<cruxc>);
paired per-repeat ratios vs `crux` are reported. Extra h1 rows (opt-in via --endpoints):
pipe16, c1024, idle1k, idle10k, slow50ms (see ENDPOINTS).
See README.md for fairness notes.
"""

from __future__ import annotations

import argparse
import ctypes
import datetime as dt
import json
import os
import platform
import queue
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH_DIR = Path(__file__).resolve().parent
EXE = ".exe" if os.name == "nt" else ""
IS_WIN = os.name == "nt"

ENDPOINTS = {
    "plaintext": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13},
    "json": {"method": "GET", "path": "/json", "body": 0, "expect": 27},
    "echo1k": {"method": "POST", "path": "/echo", "body": 1024, "expect": 1024},
    "echo64k": {"method": "POST", "path": "/echo", "body": 65536, "expect": 65536},
    # Extra h1 rows (not in the default set; pick with --endpoints):
    # 16 pipelined requests per write on 16 conns.
    "pipe16": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13, "protos": ("h1",), "pipeline": 16, "conns": 16},
    # 1024 concurrent keep-alive conns, one request in flight each.
    "c1024": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13, "protos": ("h1",), "conns": 1024},
    # Plaintext load + 1k / 10k extra idle keep-alive conns held open: peak RSS = idle-conn cost.
    "idle1k": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13, "protos": ("h1",), "idle": 1000},
    "idle10k": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13, "protos": ("h1",), "idle": 10000},
    # Plaintext load measured while 16 other conns hammer GET /slow (handler sleeps 50 ms):
    # a blocking handler must not raise other conns' latency.
    "slow50ms": {"method": "GET", "path": "/plaintext", "body": 0, "expect": 13, "protos": ("h1",), "bg_path": "/slow", "bg_conns": 16},
}
DEFAULT_ENDPOINTS = ("plaintext", "json", "echo1k", "echo64k")
PROTOS = ("h1", "h2", "h3")
IMPLS = ("crux", "rust", "go")


def base_impl(impl: str) -> str:
    """`crux_<name>` (a --crux-exe / --crux-variant build) runs the Crux server; else its own impl."""
    return "crux" if impl.startswith("crux") else impl


# ----------------------------------------------------------------------------- process metrics


class ProcStats:
    """CPU time, peak RSS and CPU affinity for a child process (Windows ctypes or Linux /proc)."""

    def __init__(self, proc: subprocess.Popen):
        self.proc = proc

    def set_affinity(self, cpus: list[int] | None) -> None:
        if not cpus:
            return
        if IS_WIN:
            mask = 0
            for c in cpus:
                mask |= 1 << c
            k32 = ctypes.windll.kernel32
            k32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
            k32.SetProcessAffinityMask(int(self.proc._handle), mask)  # type: ignore[attr-defined]
        elif hasattr(os, "sched_setaffinity"):
            try:
                os.sched_setaffinity(self.proc.pid, set(cpus))
            except OSError:
                pass

    def cpu_ns(self) -> int:
        if IS_WIN:
            ft = [ctypes.c_ulonglong() for _ in range(4)]
            k32 = ctypes.windll.kernel32
            k32.GetProcessTimes.argtypes = [ctypes.c_void_p] + [ctypes.c_void_p] * 4
            ok = k32.GetProcessTimes(int(self.proc._handle), *[ctypes.byref(f) for f in ft])  # type: ignore[attr-defined]
            if not ok:
                return 0
            return (ft[2].value + ft[3].value) * 100
        try:
            fields = Path(f"/proc/{self.proc.pid}/stat").read_text().rsplit(")", 1)[1].split()
            ticks = int(fields[11]) + int(fields[12])
            return ticks * 1_000_000_000 // os.sysconf("SC_CLK_TCK")
        except (OSError, IndexError, ValueError):
            return 0

    def peak_rss_bytes(self) -> int:
        if IS_WIN:

            class PMC(ctypes.Structure):
                _fields_ = [
                    ("cb", ctypes.c_ulong),
                    ("PageFaultCount", ctypes.c_ulong),
                    ("PeakWorkingSetSize", ctypes.c_size_t),
                    ("WorkingSetSize", ctypes.c_size_t),
                    ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                    ("PagefileUsage", ctypes.c_size_t),
                    ("PeakPagefileUsage", ctypes.c_size_t),
                ]

            pmc = PMC()
            pmc.cb = ctypes.sizeof(PMC)
            psapi = ctypes.windll.psapi
            psapi.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
            if psapi.GetProcessMemoryInfo(int(self.proc._handle), ctypes.byref(pmc), pmc.cb):  # type: ignore[attr-defined]
                return int(pmc.PeakWorkingSetSize)
            return 0
        try:
            for line in Path(f"/proc/{self.proc.pid}/status").read_text().splitlines():
                if line.startswith("VmHWM:"):
                    return int(line.split()[1]) * 1024
        except (OSError, ValueError):
            pass
        return 0


def host_times() -> tuple[int, int] | None:
    """(idle, total) CPU time summed over all CPUs, arbitrary units (GetSystemTimes / /proc/stat)."""
    if IS_WIN:
        idle, kern, user = ctypes.c_ulonglong(), ctypes.c_ulonglong(), ctypes.c_ulonglong()
        if not ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kern), ctypes.byref(user)):
            return None
        return idle.value, kern.value + user.value  # kernel time includes idle
    try:
        v = [int(x) for x in Path("/proc/stat").read_text().splitlines()[0].split()[1:]]
        return v[3] + v[4], sum(v)
    except (OSError, IndexError, ValueError):
        return None


def busy_fraction(a: tuple[int, int] | None, b: tuple[int, int] | None) -> float | None:
    if not a or not b or b[1] <= a[1]:
        return None
    return 1.0 - (b[0] - a[0]) / (b[1] - a[1])


def host_busy_percent(sample_s: float = 1.0) -> float | None:
    """Whole-host CPU busy % over `sample_s`."""
    a = host_times()
    time.sleep(sample_s)
    f = busy_fraction(a, host_times())
    return None if f is None else 100.0 * f


# ----------------------------------------------------------------------------- helpers


def parse_cpus(spec: str | None) -> list[int] | None:
    if not spec or spec == "none":
        return None
    out: list[int] = []
    for part in spec.split(","):
        if "-" in part:
            a, b = part.split("-", 1)
            out.extend(range(int(a), int(b) + 1))
        elif part:
            out.append(int(part))
    return out


def parse_kv(line: str) -> dict[str, float]:
    out: dict[str, float] = {}
    for tok in line.strip().split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                out[k] = float(v)
            except ValueError:
                pass
    return out


def tool_version(cmd: list[str]) -> str:
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        return (p.stdout or p.stderr).strip().splitlines()[0]
    except (OSError, subprocess.TimeoutExpired, IndexError):
        return "unavailable"


def find_cruxc(explicit: str | None) -> Path | None:
    cands: list[Path] = []
    if explicit:
        cands.append(Path(explicit))
    if os.environ.get("CRUXC"):
        cands.append(Path(os.environ["CRUXC"]))
    roots = [ROOT]
    # Worktrees under <main>/.claude/worktrees/<name> have no build dir: fall back to the main tree.
    if ROOT.parent.name == "worktrees" and ROOT.parent.parent.name == ".claude":
        roots.append(ROOT.parent.parent.parent)
    for r in roots:
        for sub in ("build-release", "build", "build/Release", "build/Debug"):
            cands.append(r / sub / f"cruxc{EXE}")
    for c in cands:
        if c.is_file():
            return c
    return None


def timed(cmd: list[str], cwd: Path, env: dict | None = None, timeout: int = 900) -> tuple[float, subprocess.CompletedProcess]:
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True, timeout=timeout)
    return time.perf_counter() - t0, p


def tail(text: str, n: int = 6) -> str:
    return " | ".join(text.strip().splitlines()[-n:])


# ----------------------------------------------------------------------------- build


def build_all(args, work: Path) -> tuple[dict[str, Path], dict[str, dict], dict[str, str]]:
    """Returns (server binaries, build metrics, skip reasons). Loadgen lands in bins['loadgen']."""
    bins: dict[str, Path] = {}
    metrics: dict[str, dict] = {}
    skipped: dict[str, str] = {}
    out = work / "bin"
    out.mkdir(parents=True, exist_ok=True)
    cargo = shutil.which("cargo")
    go = shutil.which("go")

    # Loadgen first: mandatory (also generates the shared certificate).
    if not cargo:
        raise SystemExit("cargo not found: the shared load generator needs Rust")
    lg_target = work / "target-loadgen"
    _, p = timed([cargo, "build", "--release", "--locked"], BENCH_DIR / "loadgen", {**os.environ, "CARGO_TARGET_DIR": str(lg_target)})
    if p.returncode != 0:
        raise SystemExit(f"loadgen build failed: {tail(p.stderr, 20)}")
    bins["loadgen"] = lg_target / "release" / f"http_loadgen{EXE}"

    want = set(args.impls)
    for name in [i for i in args.impls if base_impl(i) == "crux"]:
        if name in args.crux_exe:
            exe = Path(args.crux_exe[name])
            bins[name] = exe
            metrics[name] = {
                "compiler": "prebuilt " + str(exe),
                "flags": "prebuilt server exe",
                "clean_build_s": 0.0,
                "rebuild_s": 0.0,
                "binary_bytes": exe.stat().st_size,
            }
            continue
        cruxc = Path(args.crux_variant[name]) if name in args.crux_variant else find_cruxc(args.cruxc)
        if not cruxc or not cruxc.is_file():
            skipped[name] = "cruxc not found (build/ or build-release/, or set --cruxc / CRUXC / --crux-variant)"
        else:
            exe = out / f"{name}_server{EXE}"
            src = BENCH_DIR / "crux" / "server.cx"
            cmd = [str(cruxc), "build", str(src), "--release", "-o", str(exe)]
            cold, p = timed(cmd, ROOT)
            if p.returncode != 0:
                skipped[name] = f"cruxc build failed: {tail(p.stdout + p.stderr)}"
            else:
                warm, _ = timed(cmd, ROOT)
                bins[name] = exe
                metrics[name] = {
                    "compiler": str(cruxc),
                    "version": tool_version([str(cruxc), "--version"]),
                    "flags": "cruxc build --release (O2)",
                    "clean_build_s": round(cold, 3),
                    "rebuild_s": round(warm, 3),
                    "binary_bytes": exe.stat().st_size,
                }
    if "rust" in want:
        if not cargo:
            skipped["rust"] = "cargo not found"
        else:
            # Clean build = fresh target dir (crates already fetched into the cargo registry).
            target = work / "target-rust-clean"
            shutil.rmtree(target, ignore_errors=True)
            env = {**os.environ, "CARGO_TARGET_DIR": str(target)}
            cold, p = timed([cargo, "build", "--release", "--locked"], BENCH_DIR / "rust", env)
            if p.returncode != 0:
                skipped["rust"] = f"cargo build failed: {tail(p.stderr)}"
            else:
                (BENCH_DIR / "rust" / "src" / "main.rs").touch()
                warm, _ = timed([cargo, "build", "--release", "--locked"], BENCH_DIR / "rust", env)
                exe = out / f"rust_server{EXE}"
                shutil.copy2(target / "release" / f"http_bench_rust{EXE}", exe)
                bins["rust"] = exe
                metrics["rust"] = {
                    "version": tool_version([cargo, "--version"]),
                    "flags": "cargo build --release (opt-level 2, codegen-units 1)",
                    "clean_build_s": round(cold, 3),
                    "rebuild_s": round(warm, 3),
                    "binary_bytes": exe.stat().st_size,
                }
    if "go" in want:
        if not go:
            skipped["go"] = "go not found"
        else:
            exe = out / f"go_server{EXE}"
            gocache = work / "gocache-clean"
            shutil.rmtree(gocache, ignore_errors=True)
            env = {**os.environ, "GOCACHE": str(gocache), "GOFLAGS": "-mod=readonly"}
            cold, p = timed([go, "build", "-o", str(exe), "."], BENCH_DIR / "go", env)
            if p.returncode != 0:
                skipped["go"] = f"go build failed: {tail(p.stderr)}"
            else:
                (BENCH_DIR / "go" / "server.go").touch()
                warm, _ = timed([go, "build", "-o", str(exe), "."], BENCH_DIR / "go", env)
                bins["go"] = exe
                metrics["go"] = {
                    "version": tool_version([go, "version"]),
                    "flags": "go build (default)",
                    "clean_build_s": round(cold, 3),
                    "rebuild_s": round(warm, 3),
                    "binary_bytes": exe.stat().st_size,
                }
    return bins, metrics, skipped


# ----------------------------------------------------------------------------- one measurement


def read_line(stream, q: queue.Queue) -> None:
    for line in iter(stream.readline, ""):
        q.put(line.rstrip("\r\n"))
    q.put(None)


def kill(proc: subprocess.Popen | None) -> None:
    if proc and proc.poll() is None:
        proc.kill()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass


def run_cell(args, bins, impl: str, proto: str, ep: str, cert_dir: Path, log_dir: Path) -> dict:
    """Starts `impl` server for `proto`, drives `ep` with loadgen, returns metrics or {'error': ...}."""
    spec = ENDPOINTS[ep]
    env = dict(os.environ)
    cmd = [str(bins[impl]), proto, str(cert_dir / "cert.pem"), str(cert_dir / "key.pem")]
    if base_impl(impl) in ("rust", "crux"):
        cmd.append(str(args.server_threads))
    if base_impl(impl) == "go":
        env["GOMAXPROCS"] = str(args.server_threads)
    err_path = log_dir / f"{impl}-{proto}-{ep}.stderr.txt"
    srv = lg = bg = None
    with open(err_path, "w", encoding="utf-8", errors="replace") as err_f:
        try:
            srv = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=err_f, text=True, env=env)
            srv_stats = ProcStats(srv)
            srv_stats.set_affinity(args.server_cpu_list)
            sq: queue.Queue = queue.Queue()
            threading.Thread(target=read_line, args=(srv.stdout, sq), daemon=True).start()
            try:
                ready = sq.get(timeout=args.start_timeout)
            except queue.Empty:
                return {"error": f"server not READY within {args.start_timeout}s"}
            if not ready or not ready.startswith("READY "):
                srv.wait(timeout=5) if srv.poll() is None else None
                return {"error": f"server exited before READY (rc={srv.poll()}, line={ready!r})"}
            port = ready.split()[1]

            conns = args.conns * args.streams if proto == "h1" else args.conns
            conns = spec.get("conns", conns)
            streams = 1 if proto == "h1" else args.streams
            lg_cmd = [
                str(bins["loadgen"]), "run", "--proto", proto, "--port", port,
                "--method", spec["method"], "--path", spec["path"], "--body", str(spec["body"]),
                "--expect-len", str(spec["expect"]), "--conns", str(conns), "--streams", str(streams),
                "--threads", str(args.client_threads), "--warmup", str(args.warmup),
                "--duration", str(args.duration),
            ]
            if spec.get("pipeline"):
                lg_cmd += ["--pipeline", str(spec["pipeline"])]
            if spec.get("idle"):
                lg_cmd += ["--idle-conns", str(spec["idle"])]
            if spec.get("bg_path"):
                # Background load on the slow route; runs a little longer than the measured loadgen.
                bg_cmd = [
                    str(bins["loadgen"]), "run", "--proto", proto, "--port", port, "--method", "GET",
                    "--path", spec["bg_path"], "--body", "0", "--expect-len", str(spec["expect"]),
                    "--conns", str(spec["bg_conns"]), "--streams", "1", "--threads", "2",
                    "--warmup", "0", "--duration", str(args.warmup + args.duration + 5),
                ]
                bg = subprocess.Popen(bg_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, text=True)
                ProcStats(bg).set_affinity(args.client_cpu_list)
                time.sleep(0.5)
            lg = subprocess.Popen(lg_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            lg_stats = ProcStats(lg)
            lg_stats.set_affinity(args.client_cpu_list)
            lq: queue.Queue = queue.Queue()
            threading.Thread(target=read_line, args=(lg.stdout, lq), daemon=True).start()
            deadline = time.monotonic() + args.warmup + args.duration + 60
            cpu0 = cpu1 = lcpu0 = lcpu1 = None
            h0 = h1 = None
            result: dict[str, float] | None = None
            while time.monotonic() < deadline:
                try:
                    line = lq.get(timeout=max(0.1, deadline - time.monotonic()))
                except queue.Empty:
                    break
                if line is None:
                    break
                if line == "MEASURE_START":
                    cpu0, lcpu0, h0 = srv_stats.cpu_ns(), lg_stats.cpu_ns(), host_times()
                elif line == "MEASURE_END":
                    cpu1, lcpu1, h1 = srv_stats.cpu_ns(), lg_stats.cpu_ns(), host_times()
                elif line.startswith("RESULT "):
                    result = parse_kv(line)
                    break
            peak = srv_stats.peak_rss_bytes()
            alive = srv.poll() is None
            try:
                lg.wait(timeout=15)
            except subprocess.TimeoutExpired:
                kill(lg)
            if result is None:
                lg_err = lg.stderr.read() if lg.stderr and lg.poll() is not None else ""
                return {"error": f"loadgen gave no RESULT (rc={lg.poll()}): {tail(lg_err)}; server alive={alive}"}
            reqs = result.get("reqs", 0.0)
            out = {
                "rps": result.get("rps", 0.0),
                "reqs": int(reqs),
                "errors": int(result.get("errors", 0)),
                "reconnects": int(result.get("reconnects", 0)),
                "p50_us": result.get("p50_us", 0.0),
                "p99_us": result.get("p99_us", 0.0),
                "p999_us": result.get("p999_us", 0.0),
                "max_us": result.get("max_us", 0.0),
                "mib_s": result.get("mib_s", 0.0),
                "peak_rss_mib": round(peak / 1048576.0, 2),
                "server_alive": alive,
            }
            if spec.get("idle"):
                out["idle_ok"] = int(result.get("idle_ok", 0))
            if cpu0 is not None and cpu1 is not None:
                win = result.get("wall_s", args.duration)
                out["server_cpu_cores"] = round((cpu1 - cpu0) / 1e9 / max(1e-9, win), 3)
                out["server_cpu_us_per_req"] = round((cpu1 - cpu0) / 1000.0 / max(1.0, reqs), 3)
                out["client_cpu_cores"] = round(((lcpu1 or 0) - (lcpu0 or 0)) / 1e9 / max(1e-9, win), 3)
                # Noise indicator: host-wide busy cores minus our server + loadgen during the window.
                f = busy_fraction(h0, h1)
                if f is not None:
                    other = f * (os.cpu_count() or 1) - out["server_cpu_cores"] - out["client_cpu_cores"]
                    out["other_load_cores"] = round(max(0.0, other), 2)
            if reqs == 0:
                out["error"] = f"0 successful requests ({out['errors']} errors); server alive={alive}"
            return out
        finally:
            kill(lg)
            kill(bg)
            kill(srv)


# ----------------------------------------------------------------------------- report


def summarize(runs: list[dict]) -> dict:
    ok = [r for r in runs if "error" not in r]
    if not ok:
        return {"error": runs[-1].get("error", "no runs") if runs else "no runs"}

    def med(k):
        vals = [r[k] for r in ok if k in r]
        return round(statistics.median(vals), 3) if vals else None

    rps = [r["rps"] for r in ok]
    m = statistics.median(rps)
    return {
        "rps_median": round(m, 1),
        "rps_min": round(min(rps), 1),
        "rps_max": round(max(rps), 1),
        "rps_spread_pct": round(100.0 * (max(rps) - min(rps)) / max(1e-9, m), 1),
        "p50_us": med("p50_us"),
        "p99_us": med("p99_us"),
        "p999_us": med("p999_us"),
        "server_cpu_us_per_req": med("server_cpu_us_per_req"),
        "server_cpu_cores": med("server_cpu_cores"),
        "client_cpu_cores": med("client_cpu_cores"),
        "peak_rss_mib": med("peak_rss_mib"),
        "other_load_cores": med("other_load_cores"),
        "idle_ok": med("idle_ok"),
        "errors_total": sum(r["errors"] for r in ok),
        "failed_runs": len(runs) - len(ok),
        "runs": len(ok),
    }


def fmt_rps(v: float) -> str:
    return f"{v / 1000:.1f}k" if v >= 1000 else f"{v:.0f}"


SPREAD_WARN_PCT = 25


def markdown(report: dict) -> str:
    impls = report["settings"]["impls"]
    st = report["settings"]
    thr = st.get("max_host_busy_pct", 30.0)
    lines = []
    busy0 = report.get("host_busy_pct_before")
    log = report.get("host_busy_pct_per_cell") or []
    n_busy = sum(1 for b in log if b > thr)
    if busy0 is not None and busy0 > thr:
        lines.append(f"> WARNING: host was {busy0:.0f}% busy before the run (limit {thr:.0f}%): results are suspect.")
    if log and n_busy * 2 > len(log):
        lines.append(f"> WARNING: host above {thr:.0f}% busy before {n_busy} of {len(log)} cells: results are suspect.")
    qt = report.get("quiet_wait_timeouts") or []
    if qt:
        lines.append(
            f"> WARNING: quiet-wait timed out ({st.get('quiet_wait_s')} s) before {len(qt)} runs, "
            f"measured on a busy host: {', '.join(qt[:6])}{' ...' if len(qt) > 6 else ''}."
        )
    if lines:
        lines.append("")
    lines.append(
        f"`NOISY` = spread above {SPREAD_WARN_PCT}% (rerun on a quiet host before trusting that value); "
        "a row marked (NOISY) has at least one such value. Latency and throughput come from a closed-loop "
        "loadgen (coordinated omission: p99 under overload is understated)."
    )
    lines += ["", "### Throughput (median req/s +- spread %) / p99 latency / server CPU us per request", ""]
    hdr = "| proto | endpoint | " + " | ".join(impls) + " |"
    lines += [hdr, "|" + "---|" * (2 + len(impls))]
    for cell in report["cells"]:
        row = [cell["proto"], cell["endpoint"]]
        row_noisy = False
        for impl in impls:
            s = cell["impls"].get(impl, {})
            if "skipped" in s:
                row.append("skip")
            elif "error" in s:
                row.append("FAIL")
            elif s:
                err = f", {s['errors_total']} err" if s["errors_total"] else ""
                bad = f", {s['failed_runs']} failed runs" if s["failed_runs"] else ""
                noisy = s["rps_spread_pct"] > SPREAD_WARN_PCT
                row_noisy = row_noisy or noisy
                row.append(
                    f"{fmt_rps(s['rps_median'])} +-{s['rps_spread_pct']:.0f}%{' NOISY' if noisy else ''}"
                    f" / p99 {s['p99_us'] / 1000:.2f} ms / {s['server_cpu_us_per_req'] or 0:.1f} us{err}{bad}"
                )
            else:
                row.append("-")
        if row_noisy:
            row[1] += " (NOISY)"
        lines.append("| " + " | ".join(row) + " |")
    variants = [i for i in impls if i != "crux" and base_impl(i) == "crux"]
    if "crux" in impls and variants and report.get("paired"):
        lines += [
            "",
            "### Paired A/B vs `crux` (median of per-repeat ratios [min-max]; rps > 1 = variant faster, "
            "p99 / cpu < 1 = variant better)",
            "",
            "| proto | endpoint | variant | rps | p99 | cpu us/req |",
            "|---|---|---|---|---|---|",
        ]
        for pr in report["paired"]:
            def f(k):
                v = pr.get(k)
                return "n/a" if not v else f"{v['median']:.3f}x [{v['min']:.3f}-{v['max']:.3f}]"
            lines.append(f"| {pr['proto']} | {pr['endpoint']} | {pr['variant']} | {f('rps')} | {f('p99')} | {f('cpu')} |")
    lines += ["", "### Peak server RSS (MiB, median)", "", hdr, "|" + "---|" * (2 + len(impls))]
    for cell in report["cells"]:
        row = [cell["proto"], cell["endpoint"]]
        for impl in impls:
            s = cell["impls"].get(impl, {})
            idle = f" ({s['idle_ok']:.0f} idle up)" if s.get("idle_ok") is not None else ""
            row.append(f"{s['peak_rss_mib']:.1f}{idle}" if s.get("peak_rss_mib") is not None else "-")
        lines.append("| " + " | ".join(row) + " |")
    lines += ["", "### Cold metrics", "", "| impl | clean build s | rebuild s | binary KiB |", "|---|---|---|---|"]
    for impl in impls:
        b = report["build"].get(impl)
        if b:
            lines.append(f"| {impl} | {b['clean_build_s']:.2f} | {b['rebuild_s']:.2f} | {b['binary_bytes'] / 1024:.0f} |")
        else:
            lines.append(f"| {impl} | skip | skip | skip |")
    skips = report.get("skipped", {})
    if skips:
        lines += ["", "### Skipped / failed", ""]
        for k, v in skips.items():
            lines.append(f"- {k}: {v}")
    return "\n".join(lines) + "\n"


# ----------------------------------------------------------------------------- main


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--duration", type=float, default=10.0, help="measured seconds per cell")
    ap.add_argument("--warmup", type=float, default=2.0, help="warmup seconds per cell (not measured)")
    ap.add_argument("--repeats", type=int, default=5, help="interleaved repeats per cell")
    ap.add_argument("--conns", type=int, default=4, help="h2/h3 connections (h1 uses conns*streams connections)")
    ap.add_argument("--streams", type=int, default=16, help="concurrent requests per h2/h3 connection")
    ap.add_argument("--server-threads", type=int, default=4, help="tokio workers / GOMAXPROCS; affinity for all")
    ap.add_argument("--client-threads", type=int, default=8, help="loadgen tokio workers")
    ap.add_argument("--server-cpus", default="auto", help="e.g. 0,2,4,6 ; 'none' disables pinning")
    ap.add_argument("--client-cpus", default="auto", help="e.g. 8-15 ; 'none' disables pinning")
    ap.add_argument("--impls", default=",".join(IMPLS))
    ap.add_argument("--protos", default=",".join(PROTOS))
    ap.add_argument("--endpoints", default=",".join(DEFAULT_ENDPOINTS), help="also: " + ",".join(e for e in ENDPOINTS if e not in DEFAULT_ENDPOINTS))
    ap.add_argument("--cruxc", default=None, help="cruxc path (default: build-release/ or build/, or $CRUXC)")
    ap.add_argument(
        "--crux-variant", action="append", default=[], metavar="NAME=CRUXC",
        help="extra Crux build to A/B against `crux` (e.g. crux_b=C:/b/cruxc.exe; that cruxc's own stdlib); "
        "NAME is appended to --impls if missing; runs interleaved, paired ratios in the report",
    )
    ap.add_argument(
        "--crux-exe", action="append", default=[], metavar="NAME=EXE",
        help="prebuilt Crux server exe for `crux` or a crux_<name> variant (no build; keeps a step's "
        "binary for later A/B, since cruxc compiles against its own live stdlib tree)",
    )
    ap.add_argument("--work-dir", type=Path, default=Path(tempfile.gettempdir()) / "crux_http_bench")
    ap.add_argument("--start-timeout", type=float, default=15.0)
    ap.add_argument("--max-host-busy", type=float, default=30.0, help="quiet threshold: host CPU busy %% (other processes)")
    ap.add_argument("--quiet-wait", type=float, default=120.0, help="max seconds to wait for a quiet host before each repeat")
    ap.add_argument("--start-quiet-wait", type=float, default=0.0, help="max seconds to wait for a quiet host before the first cell")
    ap.add_argument("--skip-build", action="store_true", help="reuse binaries + build metrics from --work-dir")
    ap.add_argument("--out", type=Path, default=None, help="result JSON (default results/<date>-<host>.json)")
    args = ap.parse_args()
    args.impls = [x for x in args.impls.split(",") if x]
    variants: dict[str, str] = {}
    for spec in args.crux_variant:
        name, _, path = spec.partition("=")
        if not name.startswith("crux_") or not path:
            ap.error(f"--crux-variant wants crux_<name>=<cruxc path>, got {spec!r}")
        variants[name] = path
    prebuilt: dict[str, str] = {}
    for spec in args.crux_exe:
        name, _, path = spec.partition("=")
        if not (name == "crux" or name.startswith("crux_")) or not path or not Path(path).is_file():
            ap.error(f"--crux-exe wants crux or crux_<name>=<existing exe>, got {spec!r}")
        prebuilt[name] = path
    args.crux_variant, args.crux_exe = variants, prebuilt
    for v in list(variants) + [n for n in prebuilt if n != "crux"]:
        if v not in args.impls:
            args.impls.append(v)
    for i in args.impls:
        if base_impl(i) not in IMPLS:
            ap.error(f"unknown impl {i}")
    args.protos = [x for x in args.protos.split(",") if x]
    args.endpoints = [x for x in args.endpoints.split(",") if x]
    for e in args.endpoints:
        if e not in ENDPOINTS:
            ap.error(f"unknown endpoint {e}")

    ncpu = os.cpu_count() or 1
    if args.server_cpus == "auto":
        # Distinct physical cores (even logical ids = one SMT thread each on Windows / Intel).
        args.server_cpu_list = [2 * i for i in range(args.server_threads)] if ncpu >= 4 * args.server_threads else None
    else:
        args.server_cpu_list = parse_cpus(args.server_cpus)
    if args.client_cpus == "auto":
        start = 2 * args.server_threads
        args.client_cpu_list = list(range(start, start + args.client_threads)) if ncpu >= start + args.client_threads else None
    else:
        args.client_cpu_list = parse_cpus(args.client_cpus)

    work: Path = args.work_dir
    work.mkdir(parents=True, exist_ok=True)
    log_dir = work / "logs"
    log_dir.mkdir(exist_ok=True)

    cache = work / "build.json"
    if args.skip_build and cache.is_file():
        saved = json.loads(cache.read_text(encoding="utf-8"))
        bins = {k: Path(v) for k, v in saved["bins"].items() if Path(v).is_file()}
        build_metrics, skipped = saved["metrics"], saved["skipped"]
        print(f"reusing binaries from {cache} (build metrics from that build)", flush=True)
    else:
        print("building ...", flush=True)
        bins, build_metrics, skipped = build_all(args, work)
        cache.write_text(
            json.dumps({"bins": {k: str(v) for k, v in bins.items()}, "metrics": build_metrics, "skipped": skipped}, indent=2),
            encoding="utf-8",
        )
    skipped = dict(skipped)
    cert_dir = work / "cert"
    p = subprocess.run([str(bins["loadgen"]), "gencert", str(cert_dir)], capture_output=True, text=True, timeout=60)
    if p.returncode != 0:
        raise SystemExit(f"gencert failed: {p.stderr}")
    for impl, b in build_metrics.items():
        print(f"  {impl}: clean {b['clean_build_s']:.2f}s rebuild {b['rebuild_s']:.2f}s size {b['binary_bytes'] / 1024:.0f} KiB")
    for impl, why in skipped.items():
        print(f"  {impl}: SKIP {why}")

    busy = host_busy_percent()
    waited = 0.0
    while busy is not None and busy > args.max_host_busy and waited < args.start_quiet_wait:
        print(f"host {busy:.0f}% busy: waiting for a quiet host ({waited:.0f}/{args.start_quiet_wait:.0f} s)", flush=True)
        time.sleep(15.0)
        waited += 16.0
        busy = host_busy_percent()
    if busy is not None:
        print(f"host CPU busy before run: {busy:.1f}%", flush=True)
        if busy > args.max_host_busy:
            print(f"WARNING: host busy {busy:.1f}% > {args.max_host_busy}%: results will be noisy", flush=True)

    impls = [i for i in args.impls if i in bins]
    runs: dict[tuple[str, str, str], list[dict]] = {}
    broken: dict[tuple[str, str], str] = {}  # (impl, proto) -> reason, stops retrying a dead path
    t_start = time.monotonic()
    busy_log: list[float] = []
    quiet_timeouts: list[str] = []
    for r in range(args.repeats):
        for proto in args.protos:
            for ep in args.endpoints:
                if proto not in ENDPOINTS[ep].get("protos", PROTOS):
                    continue
                k = r % max(1, len(impls))
                order = impls[k:] + impls[:k]
                for impl in order:
                    if (impl, proto) in broken:
                        continue
                    # Shared host: wait (bounded) for other load to drop before every cell.
                    waited = 0.0
                    b = host_busy_percent(0.5)
                    while b is not None and b > args.max_host_busy and waited < args.quiet_wait:
                        time.sleep(2.0)
                        waited += 2.5
                        b = host_busy_percent(0.5)
                    timed_out = b is not None and b > args.max_host_busy
                    if b is not None:
                        busy_log.append(round(b, 1))
                        if timed_out:
                            print(f"  host still {b:.1f}% busy after {waited:.0f}s quiet-wait: noisy cell", flush=True)
                    res = run_cell(args, bins, impl, proto, ep, cert_dir, log_dir)
                    if b is not None:
                        res["host_busy_pct_before"] = round(b, 1)
                    if timed_out:
                        res["quiet_wait_timed_out"] = True
                        quiet_timeouts.append(f"{proto}/{ep}/{impl}#{r + 1}")
                    runs.setdefault((proto, ep, impl), []).append(res)
                    if "error" in res:
                        print(f"  [{r + 1}/{args.repeats}] {proto} {ep:9} {impl:9}: FAIL {res['error']}", flush=True)
                        if res.get("reqs", 0) == 0:
                            broken[(impl, proto)] = res["error"]
                    else:
                        print(
                            f"  [{r + 1}/{args.repeats}] {proto} {ep:9} {impl:9}: {res['rps']:>10.0f} rps "
                            f"p99 {res['p99_us']:>8.1f} us cpu {res.get('server_cpu_us_per_req', 0):>7.2f} us/req "
                            f"rss {res['peak_rss_mib']:.1f} MiB err {res['errors']} "
                            f"other-load {res.get('other_load_cores', -1):.1f} cores",
                            flush=True,
                        )
    for (impl, proto), why in broken.items():
        skipped[f"{impl}/{proto}"] = why

    cells = []
    for proto in args.protos:
        for ep in args.endpoints:
            if proto not in ENDPOINTS[ep].get("protos", PROTOS):
                continue
            per: dict[str, dict] = {}
            for impl in args.impls:
                if impl not in bins:
                    per[impl] = {"skipped": skipped.get(impl, "not built")}
                elif (proto, ep, impl) in runs:
                    per[impl] = summarize(runs[(proto, ep, impl)])
                else:
                    per[impl] = {"skipped": broken.get((impl, proto), "not run")}
            cells.append({"proto": proto, "endpoint": ep, "impls": per})

    paired = []
    for v in [i for i in impls if i != "crux" and base_impl(i) == "crux"]:
        if "crux" not in impls:
            break
        for proto in args.protos:
            for ep in args.endpoints:
                a = runs.get((proto, ep, "crux"), [])
                b = runs.get((proto, ep, v), [])
                ratios: dict[str, list[float]] = {"rps": [], "p99": [], "cpu": []}
                for ra, rb in zip(a, b):
                    if "error" in ra or "error" in rb:
                        continue
                    for key, field in (("rps", "rps"), ("p99", "p99_us"), ("cpu", "server_cpu_us_per_req")):
                        if ra.get(field) and rb.get(field):
                            ratios[key].append(rb[field] / ra[field])
                if not any(ratios.values()):
                    continue
                row = {"proto": proto, "endpoint": ep, "variant": v}
                for key, vals in ratios.items():
                    if vals:
                        row[key] = {
                            "median": round(statistics.median(vals), 4),
                            "min": round(min(vals), 4),
                            "max": round(max(vals), 4),
                        }
                paired.append(row)

    host = socket.gethostname()
    git_rev = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=str(ROOT), capture_output=True, text=True).stdout.strip()
    report = {
        "date": dt.datetime.now().isoformat(timespec="seconds"),
        "host": host,
        "platform": platform.platform(),
        "cpu": platform.processor(),
        "logical_cpus": ncpu,
        "git_rev": git_rev,
        "host_busy_pct_before": None if busy is None else round(busy, 1),
        "host_busy_pct_per_cell": busy_log,
        "quiet_wait_timeouts": quiet_timeouts,
        "elapsed_s": round(time.monotonic() - t_start, 1),
        "settings": {
            "duration_s": args.duration,
            "max_host_busy_pct": args.max_host_busy,
            "quiet_wait_s": args.quiet_wait,
            "warmup_s": args.warmup,
            "repeats": args.repeats,
            "conns": args.conns,
            "streams": args.streams,
            "h1_conns": args.conns * args.streams,
            "server_threads": args.server_threads,
            "client_threads": args.client_threads,
            "server_cpus": args.server_cpu_list,
            "client_cpus": args.client_cpu_list,
            "impls": args.impls,
            "protos": args.protos,
            "endpoints": {e: ENDPOINTS[e] for e in args.endpoints},
        },
        "build": build_metrics,
        "skipped": skipped,
        "cells": cells,
        "paired": paired,
        "raw_runs": [
            {"proto": p_, "endpoint": e_, "impl": i_, "runs": v} for (p_, e_, i_), v in runs.items()
        ],
    }
    out = args.out or (BENCH_DIR / "results" / f"{dt.date.today().isoformat()}-{host.lower()}.json")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    md = markdown(report)
    out.with_suffix(".md").write_text(md, encoding="utf-8")
    print()
    print(md)
    print(f"wrote {out} (+ .md)")
    failed = [
        f"{c['proto']}/{c['endpoint']}/{impl}: {s.get('error') or str(s['failed_runs']) + ' failed runs'}"
        for c in cells
        for impl, s in c["impls"].items()
        if "error" in s or s.get("failed_runs")
    ]
    failed += [f"{impl}/{proto}: {why}" for (impl, proto), why in broken.items()]
    for f in failed:
        print(f"FAILED {f}", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
