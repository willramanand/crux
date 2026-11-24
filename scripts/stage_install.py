"""Stage a `cmake --install` tree and check the shipped formatter (D-C263, crux-fmt-s1.md S1.9b).

Installs BUILD_DIR into a fresh PREFIX (`cmake --install BUILD_DIR --prefix PREFIX [--config C]`),
then checks, against the staged copies only:
- `bin/crux` and `bin/fmt-cx` sit side by side (src/format_main.cpp run_fmt_cx spawns the
  `fmt-cx` next to `crux`, so a package without it formats with the C++ path);
- staged `fmt-cx --help` exits 0 and names itself;
- staged `crux fmt --stdin --stdin-filepath` output (Crux engine) equals the
  `CRUX_FMT_ENGINE=cxx` output (C++ oracle) on an unformatted sample, and `--check` on it exits 1;
  the Crux-engine runs set `CRUX_FMT_ENGINE=crux`, so a silent fallback to C++ fails them;
- with the staged fmt-cx removed, `CRUX_FMT_ENGINE=crux` exits 2 (the guard itself works).
Usage: stage_install.py CMAKE BUILD_DIR PREFIX [--config CONFIG]
Exit 0 pass, 1 check failed, 2 usage / install failure."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

SAMPLE = b"module sample;\nfn main( ):i32{return 0;}\n"


def run(arguments, environment=None, stdin=None):
    return subprocess.run(arguments, input=stdin, capture_output=True, env=environment, timeout=300)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cmake")
    parser.add_argument("build_dir")
    parser.add_argument("prefix")
    parser.add_argument("--config", default="")
    args = parser.parse_args()
    prefix = Path(args.prefix)
    if prefix.exists():
        shutil.rmtree(prefix)
    install = [args.cmake, "--install", args.build_dir, "--prefix", str(prefix)]
    if args.config:
        install += ["--config", args.config]
    result = run(install)
    if result.returncode != 0:
        sys.stderr.write(result.stdout.decode(errors="replace") + result.stderr.decode(errors="replace"))
        return 2
    suffix = ".exe" if os.name == "nt" else ""
    crux = prefix / "bin" / f"crux{suffix}"
    fmt_cx = prefix / "bin" / f"fmt-cx{suffix}"
    failures = []
    for tool in (crux, fmt_cx):
        if not tool.is_file():
            failures.append(f"missing {tool}")
    if not failures:
        help_run = run([str(fmt_cx), "--help"])
        if help_run.returncode != 0 or b"fmt-cx" not in help_run.stdout:
            failures.append(f"staged fmt-cx --help: exit {help_run.returncode}")
        stdin_args = [str(crux), "fmt", "--stdin", "--stdin-filepath", str(prefix / "sample.cx")]
        engine = dict(os.environ)
        oracle = dict(engine, CRUX_FMT_ENGINE="cxx")
        engine["CRUX_FMT_ENGINE"] = "crux"
        crux_out = run(stdin_args, engine, SAMPLE)
        cxx_out = run(stdin_args, oracle, SAMPLE)
        if crux_out.returncode != 0 or cxx_out.returncode != 0 or crux_out.stdout != cxx_out.stdout:
            failures.append(
                f"staged crux fmt --stdin: exit {crux_out.returncode} vs cxx {cxx_out.returncode}, "
                f"same bytes {crux_out.stdout == cxx_out.stdout}")
        if crux_out.stdout == SAMPLE:
            failures.append("staged crux fmt left the unformatted sample unchanged")
        check = run(stdin_args + ["--check"], engine, SAMPLE)
        if check.returncode != 1:
            failures.append(f"staged crux fmt --check: exit {check.returncode}, want 1")
        fmt_cx.unlink()
        fallback = run(stdin_args, engine, SAMPLE)
        if fallback.returncode != 2:
            failures.append(f"CRUX_FMT_ENGINE=crux without fmt-cx: exit {fallback.returncode}, want 2")
    for failure in failures:
        print(f"FAIL: {failure}")
    print(f"stage-install: {len(failures)} failed ({prefix})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
