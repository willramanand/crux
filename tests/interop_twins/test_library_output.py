"""ctest library-output (RF2.a1, docs/architecture/library-output.md): `cruxc build --lib
shared|static` against clang-built C hosts, O0 + O2.

Usage: python -I tests/interop_twins/test_library_output.py <cruxc> <work_dir>

- shared: `<name>.dll` + import library `<name>.lib` (Windows) / `lib<name>.so` (Linux); the export
  table is exactly the `export C fn`s (llvm-readobj --coff-exports / llvm-nm -D --defined-only); a C
  host links it (import lib / -l) and runs scalar, `c struct` by value, callback and pointer calls.
- static: `<name>.lib` / `lib<name>.a`; the same host links it in and runs.
- determinism: two shared builds into separate dirs = identical bytes.
- a panic inside an exported fn ends the host non-zero with the Crux panic text.
- a --lib root defining `fn main` is refused (E0005).
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
failures = []

CRUX_SOURCE = """module mathlib;
c struct Pair { a: i32; b: i32; }
fn helper(x: i32): i32 { return x * 2; }
export C fn ml_add(a: i32, b: i32): i32 { return a + b; }
export C fn ml_sum(p: Pair): i32 { return p.a + p.b; }
export C fn ml_swap(p: Pair): Pair { return Pair { a: p.b, b: p.a }; }
export C fn ml_apply(f: extern C fn(i32): i32, x: i32): i32 { unsafe { return f(helper(x)); } }
export C fn ml_read(p: const i32*): i32 {
    unsafe { return p.read() + 1; }
}
export C fn ml_check(x: i32): i32 {
    let table: i32[2] = [5, 9];
    return table[x as usize];
}
"""

C_HOST = r"""
#include <stdio.h>
typedef struct { int a; int b; } Pair;
#if defined(_WIN32) && defined(CRUX_SHARED)
#define API __declspec(dllimport)
#else
#define API
#endif
API int ml_add(int a, int b);
API int ml_sum(Pair p);
API Pair ml_swap(Pair p);
API int ml_apply(int (*f)(int), int x);
API int ml_read(const int *p);
API int ml_check(int x);
static int inc(int v) { return v + 1; }
int main(int argc, char **argv) {
    Pair p = {3, 4};
    Pair s = ml_swap(p);
    int v = 41;
    printf("%d %d %d %d %d %d\n", ml_add(2, 5), ml_sum(p), s.a * 10 + s.b, ml_apply(inc, 10),
           ml_read(&v), ml_check(1));
    fflush(stdout);
    if (argc > 1) {
        ml_check(7);
    }
    return 0;
}
"""
EXPECTED = "7 7 43 21 42 9"
EXPORTS = ["ml_add", "ml_apply", "ml_check", "ml_read", "ml_sum", "ml_swap"]


def run(args, **kw):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=240, **kw)


def check(label, ok, detail=""):
    if not ok:
        failures.append(f"{label}: {detail}")
        print(f"FAIL {label}: {detail}")


def exported(clang, library):
    if WINDOWS:
        readobj = vendor_c.find_tool(None, ["llvm-readobj"])
        out = run([readobj, "--coff-exports", library]).stdout
        return sorted(line.split(":", 1)[1].strip() for line in out.splitlines()
                      if line.strip().startswith("Name:"))
    nm = vendor_c.find_tool(None, ["llvm-nm"])
    out = run([nm, "-D", "--defined-only", library]).stdout
    return sorted(line.split()[-1] for line in out.splitlines() if line.strip())


def main():
    cruxc = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    clang = vendor_c.find_tool(None, ["clang"])
    host_env = vendor_c.msvc_environment()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    source = work / "mathlib.cx"
    source.write_text(CRUX_SOURCE, encoding="utf-8")
    host_c = work / "host.c"
    host_c.write_text(C_HOST, encoding="utf-8")
    for release in (False, True):
        level = "O2" if release else "O0"
        flags = ["--release"] if release else []
        for kind in ("shared", "static"):
            out_dir = work / f"{kind}-{level}"
            out_dir.mkdir()
            if WINDOWS:
                name = "mathlib.dll" if kind == "shared" else "mathlib.lib"
            else:
                name = "libmathlib.so" if kind == "shared" else "libmathlib.a"
            library = out_dir / name
            built = run([cruxc, "build", source, "--lib", kind, "-o", library, *flags], cwd=work)
            check(f"{kind} {level} build", built.returncode == 0, built.stdout + built.stderr)
            if built.returncode:
                continue
            if kind == "shared":
                names = exported(clang, library)
                check(f"{kind} {level} exports", names == EXPORTS, names)
                if WINDOWS:
                    check(f"{kind} {level} import lib", (out_dir / "mathlib.lib").is_file())
            host = out_dir / ("host" + EXE)
            link = [clang, host_c, "-o", host]
            if kind == "shared":
                link += ["-DCRUX_SHARED"]
                link += [out_dir / "mathlib.lib"] if WINDOWS else \
                    ["-L", out_dir, "-lmathlib", f"-Wl,-rpath,{out_dir}"]
            else:
                link += [library] + ([] if WINDOWS else ["-lm"])
            linked = run(link, cwd=out_dir, env=host_env)
            check(f"{kind} {level} host link", linked.returncode == 0, linked.stdout + linked.stderr)
            if linked.returncode:
                continue
            ran = run([host], cwd=out_dir)
            check(f"{kind} {level} host run", ran.returncode == 0 and ran.stdout.strip() == EXPECTED,
                  f"{ran.returncode} {ran.stdout!r} {ran.stderr!r}")
            panicked = run([host, "panic"], cwd=out_dir)
            check(f"{kind} {level} panic", panicked.returncode != 0 and
                  "index" in panicked.stderr, f"{panicked.returncode} {panicked.stderr!r}")
    # Determinism: the same shared build into two directories, identical bytes.
    images = []
    for index in (1, 2):
        out_dir = work / f"repro-{index}"
        out_dir.mkdir()
        library = out_dir / ("mathlib.dll" if WINDOWS else "libmathlib.so")
        built = run([cruxc, "build", source, "--lib", "shared", "-o", library], cwd=work)
        check(f"repro {index} build", built.returncode == 0, built.stderr)
        images.append(library.read_bytes() if library.exists() else b"")
    check("repro identical", images[0] == images[1] and images[0], "bytes differ")
    # One root, one artifact kind.
    with_main = work / "withmain.cx"
    with_main.write_text("module withmain;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    refused = run([cruxc, "build", with_main, "--lib", "shared", "-o", work / "x.dll"], cwd=work)
    check("main refused", refused.returncode == 1 and "E0005" in refused.stderr and
          "must not define fn main" in refused.stderr, refused.stderr)
    bad = run([cruxc, "build", source, "--lib", "dynamic"], cwd=work)
    check("bad kind refused", bad.returncode == 1 and "--lib takes shared, static, or reloadable" in bad.stderr,
          bad.stderr)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("library-output: all rows pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
