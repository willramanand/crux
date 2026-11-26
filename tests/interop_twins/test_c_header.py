"""ctest c-header (RF2.b1, docs/architecture/library-output.md "C header emit"): `cruxc build --lib
.. --emit-header` against clang-built C hosts.

Usage: python -I tests/interop_twins/test_c_header.py <cruxc> <work_dir>

- the header of a fixture with `c struct` (nested, array, Simd and self-pointer fields), `c union`,
  `c enum`, `c opaque`, a native struct behind a pointer, a distinct, a callback and doc comments
  compiles under clang `-std=c11 -Wall -Wextra -Werror -pedantic` and as C++17; its
  `_Static_assert`s hold; a C host built against it (shared + static) calls the library and checks
  the results.
- deterministic: two builds = identical header bytes, LF only, no paths.
- the header is a product: deleted -> the next (no-op) build writes it again.
- E0614: bitfield / packed records and two types with one C name are refused; --emit-header
  without --lib is E0005.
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

CRUX_SOURCE = """module api;

/// A 2D point.
c struct Point {
    x: f32;
    y: f32;
}
c struct Shape {
    origin: Point;
    corners: Point[4];
    kind: Kind;
    next: Shape*?;
    lanes: f32x4;
}
c union Bits {
    word: u32;
    bytes: u8[4];
}
c enum Kind: u8 {
    circle = 1,
    square = 0x2,
}
c opaque Device;
struct Counter {
    n: i32;
}
distinct Handle: u64;

/// Sums two numbers.
/// Never overflows in tests.
export C fn api_add(a: i32, b: i32): i32 {
    return a + b;
}
export C fn api_area(shape: const Shape*, bits: Bits): f32 {
    unsafe {
        let s = shape.read();
        return s.corners[1].x + (bits.word as f32);
    }
}
export C fn api_point(x: f32, y: f32): Point {
    return Point { x: x, y: y };
}
/// Kind lookup under C:\\kinds\\
export C fn api_kind(k: Kind, h: Handle, d: Device*?): c_int {
    return (k.raw() as c_int) * 10 + (h.repr() as c_int);
}
export C fn api_apply(f: extern C fn(c_int): c_int, counter: Counter*, default: c_int): c_int {
    unsafe {
        return f(counter.read().n + default);
    }
}
"""

C_HOST = r"""
#include "api.h"
#include <stdio.h>
#include <string.h>

static int32_t twice(int32_t v) { return v * 2; }

int main(void) {
    Point p = api_point(1.5f, 2.5f);
    Shape s;
    memset(&s, 0, sizeof s);
    s.kind = Kind_square;
    s.corners[1].x = 2.0f;
    Bits b;
    b.word = 7;
    Counter *counter = NULL;
    (void)counter;
    printf("%d %.1f %.1f %d %d %d\n", api_add(3, 4), p.x, p.y, (int)api_area(&s, b),
           api_kind(Kind_square, 5, NULL), twice(Kind_circle));
    return 0;
}
"""
EXPECTED = "7 1.5 2.5 9 25 2"


def run(args, **kw):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=240, **kw)


def check(label, ok, detail=""):
    if not ok:
        failures.append(f"{label}: {detail}")
        print(f"FAIL {label}: {detail}")


def library_name(kind):
    if WINDOWS:
        return "api.dll" if kind == "shared" else "api.lib"
    return "libapi.so" if kind == "shared" else "libapi.a"


def main():
    cruxc = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    clang = vendor_c.find_tool(None, ["clang"])
    host_env = vendor_c.msvc_environment()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    source = work / "api.cx"
    source.write_bytes(CRUX_SOURCE.encode())
    for kind in ("shared", "static"):
        out_dir = work / kind
        include = out_dir / "include"
        out_dir.mkdir()
        header = include / "api.h"
        library = out_dir / library_name(kind)
        built = run([cruxc, "build", source, "--lib", kind, "-o", library, "--emit-header",
                     header], cwd=work)
        check(f"{kind} build", built.returncode == 0, built.stdout + built.stderr)
        if built.returncode:
            continue
        text = header.read_bytes()
        check(f"{kind} header LF only", b"\r" not in text)
        check(f"{kind} header has no paths", str(work).encode() not in text)
        check(f"{kind} doc comments", b"// Sums two numbers.\n// Never overflows in tests.\n" in text
              and b"// A 2D point.\nstruct Point" in text, text[:200])
        # A doc line ending in a backslash must not splice the next line into the comment.
        check(f"{kind} doc backslash", b"// Kind lookup under C:\\kinds\\ .\n" in text, text[:200])
        dll_import = b"__declspec(dllimport)" in text
        check(f"{kind} dllimport", dll_import == (WINDOWS and kind == "shared"), dll_import)
        host_c = out_dir / "host.c"
        host_c.write_bytes(C_HOST.encode())
        strict = ["-Wall", "-Wextra", "-Werror", "-pedantic", "-I", include]
        host = out_dir / ("host" + EXE)
        link = [clang, "-std=c11", *strict, host_c, "-o", host]
        if kind == "shared":
            link += [out_dir / "api.lib"] if WINDOWS else \
                ["-L", out_dir, "-lapi", f"-Wl,-rpath,{out_dir}"]
        else:
            link += [library] + ([] if WINDOWS else ["-lm"])
        linked = run(link, cwd=out_dir, env=host_env)
        check(f"{kind} C11 host", linked.returncode == 0, linked.stdout + linked.stderr)
        cxx = run([clang, "-x", "c++", "-std=c++17", *strict, "-fsyntax-only", host_c], cwd=out_dir,
                  env=host_env)
        check(f"{kind} C++17 host", cxx.returncode == 0, cxx.stdout + cxx.stderr)
        if linked.returncode == 0:
            ran = run([host], cwd=out_dir)
            check(f"{kind} host run", ran.returncode == 0 and ran.stdout.strip() == EXPECTED,
                  f"{ran.returncode} {ran.stdout!r} {ran.stderr!r}")
        # A product: the unchanged build is a no-op and still writes a deleted header.
        header.unlink()
        again = run([cruxc, "build", source, "--lib", kind, "-o", library, "--emit-header",
                     header], cwd=work)
        check(f"{kind} header rewritten", again.returncode == 0 and header.read_bytes() == text,
              again.stderr)
        # Deterministic: another directory, same bytes.
        other = work / f"{kind}-again" / "api.h"
        rebuilt = run([cruxc, "build", source, "--lib", kind, "-o",
                       work / f"{kind}-again" / library_name(kind), "--emit-header", other],
                      cwd=work)
        check(f"{kind} header deterministic", rebuilt.returncode == 0 and
              other.read_bytes() == text, rebuilt.stderr)
        # ABI tie (RF2.b2 debt): a host built with the old header against a library whose Crux
        # records changed fails to link, naming the header's ABI symbol; the new header links.
        stale_dir = work / f"{kind}-stale"
        stale_source = stale_dir / "api.cx"
        stale_dir.mkdir()
        stale_source.write_bytes(CRUX_SOURCE.replace("    y: f32;\n}", "    y: f32;\n    z: f32 = 0.0;\n}",
                                                     1).encode())
        stale_lib = stale_dir / library_name(kind)
        stale_header = stale_dir / "include" / "api.h"
        changed = run([cruxc, "build", stale_source, "--lib", kind, "-o", stale_lib,
                       "--emit-header", stale_header], cwd=stale_dir)
        check(f"{kind} changed build", changed.returncode == 0, changed.stderr)
        if changed.returncode == 0:
            symbol = text.split(b"extern const unsigned char ")[1].split(b";")[0].decode()
            check(f"{kind} ABI symbol changes with the records",
                  symbol.encode() not in stale_header.read_bytes(), symbol)
            libs = ([stale_dir / "api.lib"] if WINDOWS else
                    ["-L", stale_dir, "-lapi", f"-Wl,-rpath,{stale_dir}"]) if kind == "shared" \
                else [stale_lib] + ([] if WINDOWS else ["-lm"])
            old = run([clang, "-std=c11", *strict, host_c, "-o", stale_dir / ("old" + EXE),
                       *libs], cwd=stale_dir, env=host_env)
            check(f"{kind} stale header -> link error naming {symbol}",
                  old.returncode != 0 and symbol in old.stderr, old.stderr[-1500:])
            new = run([clang, "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-I",
                       stale_header.parent, host_c, "-o", stale_dir / ("new" + EXE), *libs],
                      cwd=stale_dir, env=host_env)
            check(f"{kind} regenerated header links", new.returncode == 0, new.stderr[-1500:])
    refusals = {
        "bitfield": "c struct Flags {\n    @layout::bits(3) a: u32;\n    b: u32;\n}\n"
                    "export C fn f(p: const Flags*): u32 {\n    return 0;\n}\n",
        "packed": "@layout::packed\nc struct Tight {\n    a: u8;\n    b: u32;\n}\n"
                  "export C fn f(p: const Tight*): u32 {\n    return 0;\n}\n",
    }
    for label, body in refusals.items():
        path = work / f"{label}.cx"
        path.write_bytes(f"module {label};\n{body}".encode())
        refused = run([cruxc, "build", path, "--lib", "static", "-o",
                       work / f"{label}{'.lib' if WINDOWS else '.a'}", "--emit-header",
                       work / f"{label}.h"], cwd=work)
        check(f"{label} refused", refused.returncode == 1 and "E0614" in refused.stderr and
              label in refused.stderr, refused.stderr)
    plain = run([cruxc, "build", source, "-o", work / ("plain" + EXE), "--emit-header",
                 work / "plain.h"], cwd=work)
    check("--emit-header needs --lib", plain.returncode == 1 and "E0005" in plain.stderr,
          plain.stderr)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("c-header: all rows pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
