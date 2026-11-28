"""P3.0 Crux frontend seam (docs/architecture/frontend-crux.md "Steps" P3.0).

  test_frontend_cx.py CRUXC CRUX WORK

- `--frontend=crux` / CRUX_FRONTEND=crux: the ABI handshake + selftest pass, the build succeeds;
  `cx.start` shows in --timings; bad values are E0005.
- CRUX_INTERNAL_FRONTEND_SELFTEST: `threads` (8 pool threads, one session each), `forged-handle`
  (forged, foreign, null and double-freed handles refused), `abi-mismatch` (E9000), `panic` (a Crux
  panic ends cruxc with the E9000 crash report, exit 70, human and JSON).
- D-P3.7: a crux build never takes the cxx input manifest (no `(cache hit)` across frontends).
- The crux driver passes CRUX_FRONTEND through to cruxc.
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

failures = []
HELLO = "module hello;\nfn main(): i32 {\n    return 0;\n}\n"


def check(condition, label, result=None):
    if condition:
        return
    detail = ""
    if result is not None:
        detail = f"\n  exit {result.returncode}\n  stdout: {result.stdout[-800:]}\n  stderr: {result.stderr[-800:]}"
    failures.append(label + detail)


def run(command, cwd, **env):
    environment = dict(os.environ)
    for key in ("CRUX_FRONTEND", "CRUX_INTERNAL_FRONTEND_SELFTEST"):
        environment.pop(key, None)
    environment.update(env)
    return subprocess.run([str(part) for part in command], cwd=cwd, capture_output=True,
                          text=True, timeout=300, env=environment)


def main():
    cruxc, crux, work = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    hello = work / "hello.cx"
    hello.write_text(HELLO, encoding="utf-8")

    result = run([cruxc, "check", hello, "--frontend=crux"], work)
    check(result.returncode == 0 and result.stderr == "", "handshake: check --frontend=crux", result)
    result = run([cruxc, "check", hello], work, CRUX_FRONTEND="crux")
    check(result.returncode == 0, "handshake: CRUX_FRONTEND=crux", result)
    result = run([cruxc, "check", hello, "--frontend=cxx"], work, CRUX_FRONTEND="crux")
    check(result.returncode == 0, "--frontend=cxx overrides CRUX_FRONTEND", result)
    for bad in (["--frontend=rust"], ["--frontend="]):
        result = run([cruxc, "check", hello, *bad], work)
        check(result.returncode == 1 and "E0005" in result.stderr, f"E0005 for {bad}", result)
    result = run([cruxc, "check", hello], work, CRUX_FRONTEND="zz")
    check(result.returncode == 1 and "E0005" in result.stderr, "E0005 for CRUX_FRONTEND=zz", result)

    timings = work / "timings.json"
    result = run([cruxc, "check", hello, "--frontend=crux", "--timings", timings], work)
    check(result.returncode == 0 and "cx.start" in timings.read_text(encoding="utf-8"),
          "--timings has cx.start", result)

    for mode in ("threads", "forged-handle"):
        result = run([cruxc, "check", hello, "--frontend=crux"], work,
                     CRUX_INTERNAL_FRONTEND_SELFTEST=mode)
        check(result.returncode == 0 and f"cxfront selftest {mode}: ok" in result.stderr,
              f"selftest {mode}", result)
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="abi-mismatch")
    check(result.returncode == 1 and "E9000" in result.stderr and
          "refused the handshake (host ABI 2, library ABI 1)" in result.stderr,
          "ABI mismatch is E9000", result)
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="panic")
    check(result.returncode == 70 and "cxfront selftest panic" in result.stderr and
          "E9000: internal compiler error: the Crux frontend panicked" in result.stderr,
          "Crux panic -> E9000 crash report", result)
    result = run([cruxc, "check", hello, "--frontend=crux", "--format", "json"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="panic")
    report = None
    try:
        report = json.loads(result.stdout)
    except ValueError:
        pass
    check(result.returncode == 70 and report is not None and
          report["diagnostics"][0]["code"] == "E9000", "Crux panic -> JSON E9000 report", result)

    # D-P3.7: the frontend joins the identity, so a switch never reuses the other's no-op.
    out = work / ("hello" + (".exe" if os.name == "nt" else ""))
    cache = work / "cache"
    build = [cruxc, "build", hello, "-o", out, "--cache-root", cache]
    first = run(build, work)
    again = run(build, work)
    switched = run([*build, "--frontend=crux"], work)
    switched_again = run([*build, "--frontend=crux"], work)
    check(first.returncode == 0 and "(cache hit)" in again.stdout, "cxx rebuild is a no-op", again)
    check(switched.returncode == 0 and "(cache hit)" not in switched.stdout,
          "crux build does not take the cxx no-op", switched)
    check("(cache hit)" in switched_again.stdout, "crux rebuild is a no-op", switched_again)

    # The crux driver passes CRUX_FRONTEND through to the cruxc it spawns.
    package = work / "package"
    (package / "src").mkdir(parents=True)
    (package / "crux.toml").write_text(
        '[package]\nname = "hello"\nversion = "0.1.0"\nentry = "src/main.cx"\n', encoding="utf-8")
    (package / "src" / "main.cx").write_text(HELLO, encoding="utf-8")
    result = run([crux, "check"], package, CRUX_FRONTEND="crux",
                 CRUX_INTERNAL_FRONTEND_SELFTEST="abi-mismatch")
    check(result.returncode != 0 and "refused the handshake" in result.stdout + result.stderr,
          "crux passes CRUX_FRONTEND to cruxc", result)

    for failure in failures:
        print("FAIL", failure)
    print(f"test_frontend_cx: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
