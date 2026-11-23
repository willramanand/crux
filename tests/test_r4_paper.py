"""R4d d5 dogfood runner: the generics-borrowing.md paper code as real programs.

Usage: test_r4_paper.py CRUXC WORK_DIR

Every tests/r4_paper/<name>.cx builds at O0 (default) and O2 (--release), runs, exits 0 and
prints exactly tests/r4_paper/<name>.expected (line endings normalized). Deviations from the
paper code are listed in each program's header and in docs/friction-log.md (R4d d5 entries).
"""

import pathlib
import shutil
import subprocess
import sys

CORPUS = pathlib.Path(__file__).resolve().parent / "r4_paper"
MODES = (("O0", []), ("O2", ["--release"]))


def check_program(cruxc, work, source):
    problems = []
    expected_path = source.with_suffix(".expected")
    if not expected_path.exists():
        return [f"{source.name}: missing {expected_path.name}"]
    expected = expected_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    for mode, flags in MODES:
        exe = work / f"{source.stem}-{mode}.exe"
        built = subprocess.run([cruxc, "build", str(source), "-o", str(exe), *flags],
                               capture_output=True, text=True, cwd=work)
        if built.returncode != 0:
            problems.append(f"{source.name} {mode}: build failed\n{built.stdout}{built.stderr}")
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, cwd=work, timeout=60)
        if ran.returncode != 0:
            problems.append(f"{source.name} {mode}: exit {ran.returncode}")
        got = ran.stdout.replace("\r\n", "\n")
        if got != expected:
            problems.append(f"{source.name} {mode}: stdout\n{got!r}\n!= expected\n{expected!r}")
    return problems


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cruxc = str(pathlib.Path(sys.argv[1]).resolve())
    work = pathlib.Path(sys.argv[2])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    sources = sorted(CORPUS.glob("*.cx"))
    if not sources:
        print(f"FAIL: no programs under {CORPUS}")
        return 1
    failed = 0
    for source in sources:
        problems = check_program(cruxc, work, source)
        for problem in problems:
            print(f"FAIL {problem}")
        failed += bool(problems)
    print(f"r4_paper: {len(sources) - failed}/{len(sources)} programs pass O0 + O2")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
