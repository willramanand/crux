#!/usr/bin/env python3
"""Paired QUIC benchmark (std::net::quic vs Microsoft msquic 2.5.12)."""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH_DIR = Path(__file__).resolve().parent


def find_cruxc() -> Path:
    exe = "cruxc.exe" if os.name == "nt" else "cruxc"
    for cand in (ROOT / "build" / exe, ROOT / "build" / "Release" / exe, ROOT / "build" / "Debug" / exe):
        if cand.is_file():
            return cand
    raise FileNotFoundError(f"cruxc not found under {ROOT / 'build'}")


def parse_kv(line: str) -> dict[str, int]:
    out: dict[str, int] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = int(v)
    return out


def check_msquic() -> tuple[bool, str]:
    pwsh = shutil.which("pwsh")
    if not pwsh:
        return False, "pwsh not installed"
    p = subprocess.run(
        [
            pwsh,
            "-NoProfile",
            "-Command",
            "Write-Output ([System.Net.Quic.QuicConnection]::IsSupported -and [System.Net.Quic.QuicListener]::IsSupported)",
        ],
        capture_output=True,
        text=True,
        timeout=15,
    )
    if p.returncode != 0 or p.stdout.strip() != "True":
        return False, "System.Net.Quic unsupported on host"
    return True, pwsh


def run_pair(srv_cmd: list[str], cli_cmd_fn) -> tuple[dict[str, int], dict[str, int]]:
    srv = subprocess.Popen(srv_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready = srv.stdout.readline().strip() if srv.stdout else ""
        parts = ready.split()
        if len(parts) != 3 or parts[0] != "READY":
            srv_err = srv.stderr.read() if srv.stderr else ""
            raise RuntimeError(f"bad server ready line: {ready!r} err={srv_err}")
        port, pin = parts[1], parts[2]
        cli = subprocess.run(cli_cmd_fn(port, pin), capture_output=True, text=True, timeout=120)
        srv_out = srv.stdout.readline().strip() if srv.stdout else ""
        srv_rc = srv.wait(timeout=30)
        srv_err = srv.stderr.read() if srv.stderr else ""
        if cli.returncode != 0 or srv_rc != 0:
            raise RuntimeError(
                f"pair failed: cli_rc={cli.returncode} srv_rc={srv_rc}\n"
                f"cli_out={cli.stdout}\ncli_err={cli.stderr}\nsrv_out={srv_out}\nsrv_err={srv_err}"
            )
        return parse_kv(srv_out), parse_kv(cli.stdout)
    finally:
        if srv.poll() is None:
            srv.kill()
            srv.wait(timeout=5)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--bulk-mib", type=int, default=1024)
    ap.add_argument("--clients", type=int, default=32)
    ap.add_argument("--chunk-mib", type=int, default=16)
    ap.add_argument("--out", type=Path, default=None)
    args = ap.parse_args()

    cruxc = find_cruxc()
    has_msquic, pwsh_or_reason = check_msquic()

    with tempfile.TemporaryDirectory(prefix="crux_quic_bench_", ignore_cleanup_errors=True) as tmp:
        ext = ".exe" if os.name == "nt" else ""
        crux_exe = Path(tmp) / f"crux_bench{ext}"
        b = subprocess.run(
            [str(cruxc), "build", str(BENCH_DIR / "crux_bench.cx"), "--release", "-o", str(crux_exe)],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            timeout=120,
        )
        if b.returncode != 0:
            print(f"build failed: {b.stdout}\n{b.stderr}", file=sys.stderr)
            return 1

        # Warm up PowerShell Add-Type assembly cache once if msquic present.
        ms_ps1 = str(BENCH_DIR / "msquic_bench.ps1")

        crux_bulk_mibs: list[float] = []
        crux_bulk_ns_per_b: list[float] = []
        ms_bulk_mibs: list[float] = []
        ms_bulk_ns_per_b: list[float] = []

        crux_mix_ns_per_b: list[float] = []
        crux_mix_p99_ms: list[float] = []
        ms_mix_ns_per_b: list[float] = []

        for r in range(args.rounds):
            # Interleave order across rounds: even = Crux first, odd = msquic first
            order = ("crux", "msquic") if (r % 2 == 0) else ("msquic", "crux")
            for engine in order:
                if engine == "crux":
                    s_kv, c_kv = run_pair(
                        [str(crux_exe), "bulk-server", str(args.bulk_mib)],
                        lambda port, pin: [str(crux_exe), "bulk-client", port, pin, str(args.bulk_mib)],
                    )
                    mibs = (s_kv["bytes"] / 1048576.0) / max(1e-9, s_kv["wall_ns"] / 1e9)
                    crux_bulk_mibs.append(mibs)
                    crux_bulk_ns_per_b.append(s_kv["cpu_ns"] / max(1, s_kv["bytes"]))

                    sm_kv, cm_kv = run_pair(
                        [str(crux_exe), "mixed-server", str(args.clients), str(args.chunk_mib)],
                        lambda port, pin: [
                            str(crux_exe),
                            "mixed-client",
                            port,
                            pin,
                            str(args.clients),
                            str(args.chunk_mib),
                            "1",
                        ],
                    )
                    crux_mix_ns_per_b.append(sm_kv["cpu_ns"] / max(1, sm_kv["bytes"]))
                    crux_mix_p99_ms.append(cm_kv["p99_us"] / 1000.0)
                elif has_msquic:
                    s_kv, _ = run_pair(
                        [pwsh_or_reason, "-NoProfile", "-File", ms_ps1, "-Mode", "bulk-server", "-Mib", str(args.bulk_mib)],
                        lambda port, pin: [
                            pwsh_or_reason,
                            "-NoProfile",
                            "-File",
                            ms_ps1,
                            "-Mode",
                            "bulk-client",
                            "-Port",
                            port,
                            "-Pin",
                            pin,
                            "-Mib",
                            str(args.bulk_mib),
                        ],
                    )
                    mibs = (s_kv["bytes"] / 1048576.0) / max(1e-9, s_kv["wall_ns"] / 1e9)
                    ms_bulk_mibs.append(mibs)
                    ms_bulk_ns_per_b.append(s_kv["cpu_ns"] / max(1, s_kv["bytes"]))

                    sm_kv, _ = run_pair(
                        [
                            pwsh_or_reason,
                            "-NoProfile",
                            "-File",
                            ms_ps1,
                            "-Mode",
                            "mixed-server",
                            "-Clients",
                            str(args.clients),
                            "-ChunkMib",
                            str(args.chunk_mib),
                        ],
                        lambda port, pin: [
                            pwsh_or_reason,
                            "-NoProfile",
                            "-File",
                            ms_ps1,
                            "-Mode",
                            "mixed-client",
                            "-Port",
                            port,
                            "-Pin",
                            pin,
                            "-Clients",
                            str(args.clients),
                            "-ChunkMib",
                            str(args.chunk_mib),
                        ],
                    )
                    ms_mix_ns_per_b.append(sm_kv["cpu_ns"] / max(1, sm_kv["bytes"]))

            print(
                f"round {r + 1}/{args.rounds}: "
                f"crux_bulk={crux_bulk_mibs[-1]:.1f} MiB/s crux_mix={crux_mix_ns_per_b[-1]:.2f} ns/B "
                f"p99_dg={crux_mix_p99_ms[-1]:.3f} ms"
                + (
                    f" | msquic_bulk={ms_bulk_mibs[-1]:.1f} MiB/s msquic_mix={ms_mix_ns_per_b[-1]:.2f} ns/B"
                    if has_msquic
                    else ""
                )
            )

        summary = {
            "platform": platform.platform(),
            "rounds": args.rounds,
            "bulk_mib": args.bulk_mib,
            "clients": args.clients,
            "chunk_mib": args.chunk_mib,
            "crux": {
                "bulk_mib_per_s": crux_bulk_mibs,
                "bulk_median_mib_per_s": statistics.median(crux_bulk_mibs),
                "bulk_cpu_ns_per_byte": crux_bulk_ns_per_b,
                "bulk_median_cpu_ns_per_byte": statistics.median(crux_bulk_ns_per_b),
                "mixed_cpu_ns_per_byte": crux_mix_ns_per_b,
                "mixed_median_cpu_ns_per_byte": statistics.median(crux_mix_ns_per_b),
                "mixed_dgram_p99_ms": crux_mix_p99_ms,
                "mixed_median_dgram_p99_ms": statistics.median(crux_mix_p99_ms),
            },
            "msquic": (
                {
                    "bulk_mib_per_s": ms_bulk_mibs,
                    "bulk_median_mib_per_s": statistics.median(ms_bulk_mibs),
                    "bulk_cpu_ns_per_byte": ms_bulk_ns_per_b,
                    "bulk_median_cpu_ns_per_byte": statistics.median(ms_bulk_ns_per_b),
                    "mixed_cpu_ns_per_byte": ms_mix_ns_per_b,
                    "mixed_median_cpu_ns_per_byte": statistics.median(ms_mix_ns_per_b),
                    "datagram_note": "System.Net.Quic does not expose RFC 9221 datagrams; Crux datagrams tested alone",
                }
                if has_msquic
                else {"skipped_reason": pwsh_or_reason}
            ),
        }
        if has_msquic:
            c_mix = summary["crux"]["mixed_median_cpu_ns_per_byte"]
            m_mix = summary["msquic"]["mixed_median_cpu_ns_per_byte"]
            c_blk = summary["crux"]["bulk_median_mib_per_s"]
            m_blk = summary["msquic"]["bulk_median_mib_per_s"]
            summary["ratios"] = {
                "mixed_cpu_ns_per_byte_crux_over_msquic": c_mix / max(1e-9, m_mix),
                "bulk_throughput_crux_over_msquic": c_blk / max(1e-9, m_blk),
            }
        text = json.dumps(summary, indent=2) + "\n"
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(text, encoding="utf-8")
        print(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
