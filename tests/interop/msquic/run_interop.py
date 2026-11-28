#!/usr/bin/env python3
"""Bidirectional QUIC wire interoperability test: std::net::quic <-> Microsoft msquic (System.Net.Quic)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
INTEROP_DIR = Path(__file__).resolve().parent


def find_cruxc() -> Path:
    exe = "cruxc.exe" if os.name == "nt" else "cruxc"
    for cand in (
        ROOT / "build" / exe,
        ROOT / "build" / "Release" / exe,
        ROOT / "build" / "Debug" / exe,
    ):
        if cand.is_file():
            return cand
    raise FileNotFoundError(f"cruxc binary not found under {ROOT / 'build'}")


def check_msquic_support() -> tuple[bool, str]:
    pwsh = shutil.which("pwsh")
    if not pwsh:
        return False, "pwsh not installed"
    probe = subprocess.run(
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
    if probe.returncode != 0 or probe.stdout.strip() != "True":
        return False, f"System.Net.Quic unsupported ({probe.stdout.strip()} {probe.stderr.strip()})"
    return True, pwsh


def main() -> int:
    cruxc = find_cruxc()
    ok_msquic, pwsh_or_reason = check_msquic_support()

    with tempfile.TemporaryDirectory(prefix="crux_msquic_interop_", ignore_cleanup_errors=True) as tmp:
        tmp_path = Path(tmp)
        ext = ".exe" if os.name == "nt" else ""
        peer_exe = tmp_path / f"crux_peer{ext}"
        build_res = subprocess.run(
            [str(cruxc), "build", str(INTEROP_DIR / "crux_peer.cx"), "--release", "-o", str(peer_exe)],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            timeout=120,
        )
        if build_res.returncode != 0:
            print(f"FAIL build crux_peer: {build_res.stdout}\n{build_res.stderr}", file=sys.stderr)
            return 1

        # Always run real-socket 20 Hz datagram + close code verification on Crux Endpoint.
        dg = subprocess.run([str(peer_exe), "dgram-loopback"], capture_output=True, text=True, timeout=30)
        if dg.returncode != 0:
            print(f"FAIL dgram-loopback rc={dg.returncode}: {dg.stdout} {dg.stderr}", file=sys.stderr)
            return 1
        print("OK: Crux Endpoint 20 Hz datagram + close code loopback")

        if not ok_msquic:
            print(f"SKIP msquic interop: {pwsh_or_reason}")
            return 0

        pwsh = pwsh_or_reason
        ps1 = INTEROP_DIR / "msquic_peer.ps1"

        # Direction 1: msquic client -> Crux server (100 streams, pinned SHA-256, close code 42)
        srv = subprocess.Popen(
            [str(peer_exe), "server", "nc7-interop", "100", "42"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            ready = srv.stdout.readline().strip() if srv.stdout else ""
            parts = ready.split()
            if len(parts) != 3 or parts[0] != "READY":
                raise RuntimeError(f"crux server bad ready line: {ready!r}")
            port, pin_hex = parts[1], parts[2]
            cli = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(ps1),
                    "-Mode",
                    "client",
                    "-Port",
                    port,
                    "-Alpn",
                    "nc7-interop",
                    "-Pin",
                    pin_hex,
                    "-Streams",
                    "100",
                    "-CloseCode",
                    "42",
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            if cli.returncode != 0:
                srv.kill()
                srv_err = srv.stderr.read() if srv.stderr else ""
                print(
                    f"FAIL Direction 1 client: cli_rc={cli.returncode}\n"
                    f"cli_out={cli.stdout}\ncli_err={cli.stderr}\nsrv_err={srv_err}",
                    file=sys.stderr,
                )
                return 1
            srv_rc = srv.wait(timeout=10)
            srv_err = srv.stderr.read() if srv.stderr else ""
            if srv_rc != 0:
                print(
                    f"FAIL Direction 1 server: cli_rc={cli.returncode} srv_rc={srv_rc}\n"
                    f"cli_out={cli.stdout}\ncli_err={cli.stderr}\nsrv_err={srv_err}",
                    file=sys.stderr,
                )
                return 1
            print("OK: Direction 1 (msquic 2.5.12 client -> Crux server, 100 streams + SHA-256 pin + close code 42)")
        finally:
            if srv.poll() is None:
                srv.kill()
                srv.wait(timeout=5)

        # Direction 2: Crux client -> msquic server (100 streams, pinned SHA-256, close code 77)
        ms_srv = subprocess.Popen(
            [
                pwsh,
                "-NoProfile",
                "-File",
                str(ps1),
                "-Mode",
                "server",
                "-Alpn",
                "nc7-interop",
                "-Streams",
                "100",
                "-ExpectedCloseCode",
                "77",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            ready2 = ms_srv.stdout.readline().strip() if ms_srv.stdout else ""
            parts2 = ready2.split()
            if len(parts2) != 3 or parts2[0] != "READY":
                ms_err = ms_srv.stderr.read() if ms_srv.stderr else ""
                raise RuntimeError(f"msquic server bad ready line: {ready2!r} stderr={ms_err}")
            port2, pin2 = parts2[1], parts2[2]
            c_cli = subprocess.run(
                [str(peer_exe), "client", port2, "nc7-interop", pin2, "100", "77"],
                capture_output=True,
                text=True,
                timeout=30,
            )
            if c_cli.returncode != 0:
                ms_srv.kill()
                ms_err = ms_srv.stderr.read() if ms_srv.stderr else ""
                print(
                    f"FAIL Direction 2 client: cli_rc={c_cli.returncode}\n"
                    f"cli_out={c_cli.stdout}\ncli_err={c_cli.stderr}\nms_err={ms_err}",
                    file=sys.stderr,
                )
                return 1
            ms_rc = ms_srv.wait(timeout=10)
            ms_err = ms_srv.stderr.read() if ms_srv.stderr else ""
            if ms_rc != 0:
                print(
                    f"FAIL Direction 2 server: cli_rc={c_cli.returncode} ms_rc={ms_rc}\n"
                    f"cli_out={c_cli.stdout}\ncli_err={c_cli.stderr}\nms_err={ms_err}",
                    file=sys.stderr,
                )
                return 1
            print("OK: Direction 2 (Crux client -> msquic 2.5.12 server, 100 streams + SHA-256 pin + close code 77)")
        finally:
            if ms_srv.poll() is None:
                ms_srv.kill()
                ms_srv.wait(timeout=5)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
