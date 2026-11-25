"""H7.7 (simd.md D-H7.10, D920): the crux_math_* members of the runtime archive need no libc.

  check_math_archive.py LLVM_NM ARCHIVE

Every member named crux_math_<name>.o must define crux_math_<name> and leave nothing undefined
except the MSVC float marker `_fltused` (defined by the CRT every float-using program links
anyway). rc 1 on any other undefined symbol (errno, TLS, libc++ runtime, a libm libcall), a member
missing its symbol, or no math member at all.
"""
import re
import subprocess
import sys

ALLOWED_UNDEFINED = {"_fltused"}


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    nm, archive = argv[1], argv[2]
    result = subprocess.run([nm, "--print-file-name", archive], capture_output=True, text=True)
    if result.returncode != 0:
        print(f"check_math_archive: {nm} failed: {result.stderr.strip()}", file=sys.stderr)
        return 1
    defined: dict[str, set[str]] = {}
    problems = []
    for line in result.stdout.splitlines():
        match = re.match(r"^.*[:(](crux_math_\w+)\.o\)?:\s*(?:[0-9a-fA-F]+\s+)?([A-Za-z])\s+(\S+)$", line)
        if not match:
            continue
        member, kind, symbol = match.groups()
        defined.setdefault(member, set())
        if kind == "U":
            if symbol not in ALLOWED_UNDEFINED:
                problems.append(f"{member}.o needs {symbol}")
        elif kind in "TtWw" and symbol.lstrip("_") == member:
            defined[member].add(symbol)
    if not defined:
        problems.append(f"no crux_math_* member in {archive}")
    for member, symbols in sorted(defined.items()):
        if not symbols:
            problems.append(f"{member}.o does not define {member}")
    for problem in problems:
        print(f"check_math_archive: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"{len(defined)} math members, no libc dependency")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
