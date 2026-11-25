"""Vendor the CORE-MATH correctly rounded binary64 hyperbolics (H7.7f, simd.md D923 / D930).

  vendor_core_math.py copy SRC DEST
  vendor_core_math.py --check DIR

copy: SRC is a CORE-MATH checkout (https://gitlab.inria.fr/core-math/core-math, MIT) that has
  SOURCE_COMMIT. Reads src/binary64/<fn>/<fn>.c for every FUNCTIONS entry and LICENSE as git blobs
  of SOURCE_COMMIT (the repository bytes, never a CRLF working-tree copy), applies PATCHES, writes
  them to DEST (same relative paths) and DEST/MANIFEST: one `sha256  path` line per vendored file
  (sorted), one `upstream <sha256> path` line per patched file (the blob before the patch), then
  `source <commit>`. A patch that does not apply stops the copy with rc 1.
check: rc 1 on a hash mismatch, a missing file, a file the MANIFEST does not list, an unpatched
  file, or a missing or wrong `source` line. .gitattributes marks third_party/core-math -text.

PATCHES (each one documented, applied by text, counted):
  `~0ul` -> `~0ull`: upstream masks the 52 mantissa bits with `~0ul>>12`, which is 2^20 - 1 on
  LLP64 Windows (32-bit unsigned long) instead of 2^52 - 1. Same value on LP64 hosts.
"""
import hashlib
import re
import subprocess
import sys
from pathlib import Path

SOURCE_COMMIT = "f83ac5e3483a8fcb82a051f0efdf7f1f408dd617"
FUNCTIONS = ["sinh", "cosh", "tanh", "asinh", "acosh", "atanh"]
LICENSE = "LICENSE"
MANIFEST = "MANIFEST"
PATCHES = [(b"~0ul", b"~0ull")]


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(message: str) -> int:
    print(f"vendor_core_math: {message}", file=sys.stderr)
    return 1


def blob(src: Path, path: str) -> bytes:
    result = subprocess.run(["git", "-C", str(src), "show", f"{SOURCE_COMMIT}:{path}"],
                            capture_output=True)
    if result.returncode != 0:
        raise FileNotFoundError(f"{path} at {SOURCE_COMMIT}: {result.stderr.decode(errors='replace')}")
    return result.stdout


def patch(data: bytes) -> bytes:
    for old, new in PATCHES:
        # `~0ull` already contains `~0ul`: patch only the bare `~0ul` (not followed by `l`).
        data = re.sub(re.escape(old) + rb"(?!l)", new, data)
    return data


def unpatched(data: bytes) -> bool:
    return any(re.search(re.escape(old) + rb"(?!l)", data) for old, _ in PATCHES)


def vendored_paths() -> list[str]:
    return [f"src/binary64/{fn}/{fn}.c" for fn in FUNCTIONS] + [LICENSE]


def copy(src: Path, dest: Path) -> int:
    files = vendored_paths()
    lines = []
    try:
        for path in files:
            original = blob(src, path)
            vendored = patch(original) if path.endswith(".c") else original
            target = dest / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(vendored)
            lines.append(f"{sha256(vendored)}  {path}")
            if vendored != original:
                lines.append(f"upstream {sha256(original)} {path}")
    except FileNotFoundError as error:
        return fail(str(error))
    lines.sort(key=lambda line: (line.split()[-1], line.startswith("upstream")))
    lines.append(f"source {SOURCE_COMMIT}")
    (dest / MANIFEST).write_bytes(("\n".join(lines) + "\n").encode("ascii"))
    print(f"vendored {len(files)} CORE-MATH files into {dest}")
    return 0


def check(root: Path) -> int:
    manifest = root / MANIFEST
    if not manifest.is_file():
        return fail(f"{manifest} is missing")
    listed: dict[str, str] = {}
    source = None
    for number, line in enumerate(manifest.read_text(encoding="ascii").splitlines(), 1):
        if line.startswith("source "):
            source = line[len("source "):]
        elif re.fullmatch(r"upstream [0-9a-f]{64} \S+", line):
            continue
        elif re.fullmatch(r"[0-9a-f]{64}  \S+", line):
            digest, path = line.split("  ", 1)
            if path in listed:
                return fail(f"{MANIFEST}:{number}: {path} listed twice")
            listed[path] = digest
        else:
            return fail(f"{MANIFEST}:{number}: malformed line")
    if source != SOURCE_COMMIT:
        return fail(f"{MANIFEST}: source is {source!r}, expected {SOURCE_COMMIT!r}")
    problems = []
    # The MANIFEST must list exactly the files copy() vendors: a .c deleted together with its
    # MANIFEST line (or an extra one added with its line) fails here, not at link time.
    expected = set(vendored_paths())
    for path in sorted(expected - set(listed)):
        problems.append(f"not in {MANIFEST}: {path} (FUNCTIONS / LICENSE expect it)")
    for path in sorted(set(listed) - expected):
        problems.append(f"unexpected {MANIFEST} entry {path} (not in FUNCTIONS)")
    for path, digest in sorted(listed.items()):
        file = root / path
        if not file.is_file():
            problems.append(f"missing {path}")
            continue
        data = file.read_bytes()
        if sha256(data) != digest:
            problems.append(f"hash mismatch {path}")
        if path.endswith(".c") and unpatched(data):
            problems.append(f"unpatched {path}")
    present = {file.relative_to(root).as_posix() for file in root.rglob("*") if file.is_file()}
    for path in sorted(present - set(listed) - {MANIFEST}):
        problems.append(f"unlisted {path}")
    for problem in problems:
        print(f"vendor_core_math: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"{len(listed)} vendored files match {MANIFEST}")
    return 0


def main(argv: list[str]) -> int:
    if len(argv) == 4 and argv[1] == "copy":
        return copy(Path(argv[2]), Path(argv[3]))
    if len(argv) == 3 and argv[1] == "--check":
        return check(Path(argv[2]))
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
