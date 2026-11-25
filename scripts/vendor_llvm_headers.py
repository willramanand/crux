"""Vendor the LLVM C API headers Crux loads at run time (docs/archive/fast-builds-p1b-plan.md, D20).

  vendor_llvm_headers.py copy SRC DEST
  vendor_llvm_headers.py copy-builtins SRC DEST
  vendor_llvm_headers.py copy-libc-math SRC DEST CLANG
  vendor_llvm_headers.py --check DIR

copy-builtins: copies BUILTIN_ROOTS from SRC/compiler-rt/lib/builtins plus their `#include "..."`
  closure into DEST/builtins, SRC/compiler-rt/LICENSE.TXT to DEST, and the same MANIFEST
  (R1d step 2, int128.md D45 / D531).

copy-libc-math: H7.7 (simd.md D-H7.10): compiles one probe TU that includes
  SRC/libc/shared/math/<fn>.h for every LIBC_MATH_FUNCTIONS entry with CLANG and the runtime's math
  flags (LIBC_MATH_FLAGS) for each LIBC_MATH_TRIPLES triple, takes the union of the `-MD` dependency
  lists under SRC/libc, copies it byte for byte into DEST (same relative paths),
  SRC/libc/LICENSE.TXT to DEST, and the same MANIFEST.

copy: SRC is the pinned LLVM checkout (SOURCE_COMMIT) with a configured build tree at SRC/build.
  Starting from ROOTS (plus EXTRA_ROOTS), follows every `#include "llvm..."` / `<llvm...>` through
  SRC/llvm/include and SRC/build/include, copies the closure byte for byte into DEST/include,
  copies SRC/llvm/LICENSE.TXT to DEST, and writes DEST/MANIFEST: one `sha256  path` line per file
  (path relative to DEST, sorted), then `source <commit>`. A C++ header in the closure (anything
  under llvm/ outside ALLOWED_CONFIG), an unresolved include, or a checkout HEAD other than
  SOURCE_COMMIT stops the copy with rc 1: the C API must not reach the C++ headers.
check: rc 1 on a hash mismatch, a missing file, a file the MANIFEST does not list, or a missing
  or wrong `source` line. Files are hashed as bytes; .gitattributes marks third_party/llvm -text so
  git never rewrites them.
"""
import hashlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

SOURCE_COMMIT = "6dfe1677"
ROOTS = [
    "llvm-c/Core.h", "llvm-c/Target.h", "llvm-c/TargetMachine.h", "llvm-c/Analysis.h", "llvm-c/IRReader.h",
    "llvm-c/Error.h", "llvm-c/ErrorHandling.h", "llvm-c/Transforms/PassBuilder.h", "llvm-c/Comdat.h",
    "llvm-c/DebugInfo.h", "llvm-c/Support.h",
]
# Named by the plan but not reached by the include closure of ROOTS.
EXTRA_ROOTS = ["llvm/Config/abi-breaking.h"]
# The only llvm/ (C++ tree) headers the closure may reach: generated, macro-only configuration.
ALLOWED_CONFIG = {
    "llvm/Config/llvm-config.h", "llvm/Config/abi-breaking.h", "llvm/Config/Targets.def",
    "llvm/Config/AsmPrinters.def", "llvm/Config/AsmParsers.def", "llvm/Config/Disassemblers.def",
}
INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*[<"](llvm[^>"]*)[>"]', re.MULTILINE)
MANIFEST = "MANIFEST"
LICENSE = "LICENSE.TXT"


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fail(message: str) -> int:
    print(f"vendor_llvm_headers: {message}", file=sys.stderr)
    return 1


def copy(src: Path, dest: Path) -> int:
    head = subprocess.run(["git", "-C", str(src), "rev-parse", "HEAD"], capture_output=True, text=True)
    if head.returncode != 0 or not head.stdout.strip().startswith(SOURCE_COMMIT):
        return fail(f"{src} HEAD is {head.stdout.strip() or 'unreadable'}, expected {SOURCE_COMMIT}")
    search = [src / "llvm" / "include", src / "build" / "include"]
    found: dict[str, Path] = {}
    pending = list(ROOTS + EXTRA_ROOTS)
    while pending:
        name = pending.pop()
        if name in found:
            continue
        if name.startswith("llvm/") and name not in ALLOWED_CONFIG:
            return fail(f"closure reaches C++ header {name}")
        path = next((base / name for base in search if (base / name).is_file()), None)
        if path is None:
            return fail(f"include {name} not found under {search[0]} or {search[1]}")
        found[name] = path
        for match in INCLUDE.finditer(path.read_bytes()):
            pending.append(match.group(1).decode("ascii"))
    include_dir = dest / "include"
    if include_dir.exists():
        shutil.rmtree(include_dir)
    lines = []
    for name in sorted(found):
        target = include_dir / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(found[name], target)
        lines.append(f"{sha256(target)}  include/{name}")
    license_target = dest / LICENSE
    shutil.copyfile(src / "llvm" / LICENSE, license_target)
    lines.append(f"{sha256(license_target)}  {LICENSE}")
    lines.sort(key=lambda line: line.split("  ", 1)[1])
    lines.append(f"source {SOURCE_COMMIT}")
    (dest / MANIFEST).write_bytes(("\n".join(lines) + "\n").encode("ascii"))
    print(f"vendored {len(found)} headers + {LICENSE} into {dest}")
    return 0


# R1d step 2 (int128.md D45, D531): the compiler-rt builtins every program's 128-bit libcalls
# need (measured set, int128.md Notes `- 2`) plus what they call: __udivmodti4 (div / mod) and
# __clzti2 (int -> float).
BUILTIN_ROOTS = [
    "udivmodti4.c", "clzti2.c", "divti3.c", "modti3.c", "udivti3.c", "umodti3.c",
    "fixdfti.c", "fixsfti.c", "fixunsdfti.c", "fixunssfti.c",
    "floattidf.c", "floattisf.c", "floatuntidf.c", "floatuntisf.c",
    # H7.2 (simd.md f16 / bf16): the half / bfloat conversions LLVM calls on targets without
    # native f16 (x86-64 baseline; measured clang 23 -O2 probe: no other half libcall).
    "extendhfsf2.c", "truncsfhf2.c", "truncdfhf2.c", "truncsfbf2.c", "truncdfbf2.c",
]
QUOTED = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.MULTILINE)


def copy_builtins(src: Path, dest: Path) -> int:
    head = subprocess.run(["git", "-C", str(src), "rev-parse", "HEAD"], capture_output=True, text=True)
    if head.returncode != 0 or not head.stdout.strip().startswith(SOURCE_COMMIT):
        return fail(f"{src} HEAD is {head.stdout.strip() or 'unreadable'}, expected {SOURCE_COMMIT}")
    base = src / "compiler-rt" / "lib" / "builtins"
    found: dict[str, Path] = {}
    pending = list(BUILTIN_ROOTS)
    while pending:
        name = pending.pop()
        if name in found:
            continue
        path = base / name
        if not path.is_file() or "/" in name or "\\" in name:
            return fail(f"builtin source {name} not found in {base}")
        found[name] = path
        for match in QUOTED.finditer(path.read_bytes()):
            pending.append(match.group(1).decode("ascii"))
    builtins_dir = dest / "builtins"
    if builtins_dir.exists():
        shutil.rmtree(builtins_dir)
    builtins_dir.mkdir(parents=True)
    lines = []
    for name in sorted(found):
        target = builtins_dir / name
        shutil.copyfile(found[name], target)
        lines.append(f"{sha256(target)}  builtins/{name}")
    license_target = dest / LICENSE
    shutil.copyfile(src / "compiler-rt" / LICENSE, license_target)
    lines.append(f"{sha256(license_target)}  {LICENSE}")
    lines.sort(key=lambda line: line.split("  ", 1)[1])
    lines.append(f"source {SOURCE_COMMIT}")
    (dest / MANIFEST).write_bytes(("\n".join(lines) + "\n").encode("ascii"))
    print(f"vendored {len(found)} compiler-rt builtin files + {LICENSE} into {dest}")
    return 0


# H7.7 (simd.md D-H7.10, D920): the LLVM libc correctly-rounded math functions behind the
# compiler-known float methods. Same list as CMakeLists.txt CRUX_MATH_FUNCTIONS (name:kind).
LIBC_MATH_FUNCTIONS = [
    "cbrtf", "hypotf", "expf", "exp2f", "expm1f", "logf", "log2f", "log10f", "log1pf", "powf",
    "sinf", "cosf", "tanf", "sincosf", "asinf", "acosf", "atanf", "atan2f",
    "sinhf", "coshf", "tanhf", "asinhf", "acoshf", "atanhf",
    "cbrt", "hypot", "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "pow",
    "sin", "cos", "tan", "sincos", "asin", "acos", "atan", "atan2",
]
LIBC_MATH_TRIPLES = [
    "x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc", "x86_64-unknown-linux-gnu",
    "aarch64-unknown-linux-gnu", "riscv64-unknown-linux-gnu", "arm64-apple-darwin",
    "x86_64-apple-darwin",
]
# Freestanding, no errno / fenv / assert / OS layer (D920): the OS macros are undefined so the
# libc headers take their generic (OS-free) paths; math is OS-independent.
LIBC_MATH_FLAGS = [
    "-std=c++17", "-O2", "-ffreestanding", "-nostdinc++", "-fno-exceptions", "-fno-rtti",
    "-fno-threadsafe-statics", "-fno-math-errno", "-ffp-contract=off", "-U__linux__", "-U__APPLE__", "-U__MACH__", "-DLIBC_FULL_BUILD",
    "-DLIBC_ERRNO_MODE=LIBC_ERRNO_MODE_UNDEFINED", "-DLIBC_COPT_USE_C_ASSERT", "-DLIBC_ASSERT(x)=",
    "-DLIBC_NAMESPACE=__crux_libc", "-DLIBC_MATH=0x2C",
]


def copy_libc_math(src: Path, dest: Path, clang: str) -> int:
    head = subprocess.run(["git", "-C", str(src), "rev-parse", "HEAD"], capture_output=True, text=True)
    if head.returncode != 0 or not head.stdout.strip().startswith(SOURCE_COMMIT):
        return fail(f"{src} HEAD is {head.stdout.strip() or 'unreadable'}, expected {SOURCE_COMMIT}")
    root = (src / "libc").resolve()
    work = dest.parent / (dest.name + ".probe")
    work.mkdir(parents=True, exist_ok=True)
    probe = work / "probe.cpp"
    probe.write_bytes("".join(f'#include "shared/math/{fn}.h"\n'
                              for fn in LIBC_MATH_FUNCTIONS).encode("ascii"))
    found: set[str] = set()
    for triple in LIBC_MATH_TRIPLES:
        depfile = work / f"{triple}.d"
        result = subprocess.run([clang, "-x", "c++", "-target", triple, *LIBC_MATH_FLAGS,
                                 f"-I{root}", f"-I{root / 'include'}", "-fsyntax-only",
                                 str(probe), "-MD", "-MF", str(depfile)],
                                capture_output=True, text=True)
        if result.returncode != 0:
            return fail(f"probe for {triple} failed:\n{result.stderr[:2000]}")
        text = depfile.read_text(encoding="utf-8").replace("\\\n", " ")
        for token in re.split(r"(?<!\\) ", text.split(": ", 1)[1]):
            token = token.strip().replace("\\ ", " ")
            if not token:
                continue
            path = Path(token).resolve()
            if path.is_relative_to(root):
                found.add(path.relative_to(root).as_posix())
    shutil.rmtree(work)
    for child in list(dest.iterdir()) if dest.exists() else []:
        if child.is_dir():
            shutil.rmtree(child)
        else:
            child.unlink()
    dest.mkdir(parents=True, exist_ok=True)
    lines = []
    for name in sorted(found):
        target = dest / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(root / name, target)
        lines.append(f"{sha256(target)}  {name}")
    license_target = dest / LICENSE
    shutil.copyfile(root / LICENSE, license_target)
    lines.append(f"{sha256(license_target)}  {LICENSE}")
    lines.sort(key=lambda line: line.split("  ", 1)[1])
    lines.append(f"source {SOURCE_COMMIT}")
    (dest / MANIFEST).write_bytes(("\n".join(lines) + "\n").encode("ascii"))
    print(f"vendored {len(found)} LLVM libc math files + {LICENSE} into {dest}")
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
    for path, digest in sorted(listed.items()):
        file = root / path
        if not file.is_file():
            problems.append(f"missing {path}")
        elif sha256(file) != digest:
            problems.append(f"hash mismatch {path}")
    present = {file.relative_to(root).as_posix() for file in root.rglob("*") if file.is_file()}
    for path in sorted(present - set(listed) - {MANIFEST}):
        problems.append(f"unlisted {path}")
    for problem in problems:
        print(f"vendor_llvm_headers: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"{len(listed)} vendored files match {MANIFEST}")
    return 0


def main(argv: list[str]) -> int:
    if len(argv) == 4 and argv[1] == "copy":
        return copy(Path(argv[2]), Path(argv[3]))
    if len(argv) == 4 and argv[1] == "copy-builtins":
        return copy_builtins(Path(argv[2]), Path(argv[3]))
    if len(argv) == 5 and argv[1] == "copy-libc-math":
        return copy_libc_math(Path(argv[2]), Path(argv[3]), argv[4])
    if len(argv) == 3 and argv[1] == "--check":
        return check(Path(argv[2]))
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
