"""ctest bind-c (R6a.9a, r6a-os-interop.md Steps 9a, D984 / D985): `crux bind-c` over the
fixture header -> golden module (both x86_64 triples), the golden compiles and runs against a
clang-compiled C TU (host, O0), and the refusals: a file outside the include roots, a Crux
name collision (E0611), libclang absent (named error, other subcommands unaffected, crux
does not import libclang), bad usage.

Usage: python -I tests/bind_c/test_bind_c.py <crux> <cruxc> <work_dir>
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
FIXTURE = HERE / "fixture"
GOLDEN = FIXTURE / "shapes.cx.golden"
TARGETS = ("windows-x64", "linux-x64")
HOST = "windows-x64" if os.name == "nt" else "linux-x64"

C_SOURCE = r"""
#include "shapes.h"
int shapes_add(int a, int b) { return a + b; }
long long shapes_scale(long long value, short by) { return value * by; }
struct Point shapes_point(int x, int y) { struct Point p = {x, y}; return p; }
double shapes_area(Rect r) { return r.size.width * r.size.height + r.origin.x + r.tag[3]; }
size_t shapes_length(const char *text) { size_t n = 0; while (text && text[n]) n++; return n; }
shape_id shapes_count(const struct Node *head) {
    shape_id n = 0;
    for (; head; head = head->next) n += head->id;
    return n;
}
void shapes_fill(int *out, size_t count, int value) { for (size_t i = 0; i < count; i++) out[i] = value; }
void *shapes_identity(void *p) { return p; }
shapes_handle shapes_reopen(shapes_handle handle) { return handle; }
u8 shapes_byte(u8 value) { return value + 1; }
_Bool shapes_flag(unsigned int bits, signed char shift) { return (bits >> shift) & 1; }
float shapes_half(float value) { return value / 2; }
int type(int match) { return match + 100; }
int shapes_printf(const char *format, ...) { return 0; }
long double shapes_wide(void) { return 0; }
"""

MAIN_SOURCE = """module app;
import shapes;
fn main(): i32 {
    var k: i32 = 0;
    unsafe {
        if (shapes::shapes_add(2, 3) != 5) { return 1; }
        if (shapes::shapes_scale(1000000000000, 3) != 3000000000000) { return 2; }
        let p = shapes::shapes_point(7, -2);
        if (p.x != 7 || p.y != -2) { return 3; }
        let r: shapes::Rect = { origin: p, size: { width: 2.0, height: 3.0 }, tag: [1, 2, 3, 4] };
        if (shapes::shapes_area(r) != 17.0) { return 4; }
        let text: c_char[4] = [104, 105, 33, 0];
        if (shapes::shapes_length(&raw text[0]) != 3) { return 5; }
        if (shapes::shapes_length(null) != 0) { return 6; }
        if (shapes::shapes_count(null) != 0) { return 7; }
        var buffer: c_int[3] = [0, 0, 0];
        shapes::shapes_fill(&raw mut buffer[0], 3, 9);
        if (buffer[0] + buffer[1] + buffer[2] != 27) { return 8; }
        if (!shapes::shapes_flag(4, 2)) { return 9; }
        if (shapes::shapes_half(5.0) != 2.5) { return 10; }
        if (shapes::shapes_reopen(null) != null) { return 12; }
        if (shapes::shapes_byte(41) != 42) { return 13; }
        k = shapes::type_(1);
    }
    if (k != 101) { return 11; }
    return 0;
}
"""

failures = []


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
        return True
    failures.append(name)
    print(f"FAIL {name}")
    if detail:
        print(detail[-4000:])
    return False


def bind(crux, header, out, target=HOST, env=None, extra=()):
    return subprocess.run([str(crux), "bind-c", "--header", str(header), "--module", "shapes",
                           "--target", target, "--out", str(out), *extra],
                          capture_output=True, text=True, timeout=120, env=env)


def golden_cases(crux, work):
    golden = GOLDEN.read_text(encoding="utf-8")
    for target in TARGETS:
        out = work / f"shapes-{target}.cx"
        result = bind(crux, FIXTURE / "shapes.h", out, target)
        if expect(f"bind-c {target} exits 0", result.returncode == 0, result.stderr):
            expect(f"bind-c {target} output == golden",
                   out.read_text(encoding="utf-8") == golden, out.read_text(encoding="utf-8"))


def run_case(crux, cruxc, work):
    app = work / "app"
    app.mkdir()
    shutil.copy(GOLDEN, app / "shapes.cx")
    (app / "main.cx").write_text(MAIN_SOURCE, encoding="utf-8")
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "shapes.c").write_text(C_SOURCE, encoding="utf-8")
    subprocess.run([clang, "-O2", "-c", "-I", str(FIXTURE), str(work / "shapes.c"), "-o",
                    str(work / "shapes.o")], check=True)
    lib = work / "vendor" / "cshapes"
    lib.mkdir(parents=True)
    subprocess.run([ar, "rcs", str(lib / "cshapes-1.0.a"), str(work / "shapes.o")], check=True)
    (lib / "ARCHIVES").write_text("cshapes-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test fixture\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=cshapes"
    exe = work / f"app{EXE}"
    built = subprocess.run([str(cruxc), "build", str(app / "main.cx"), "-o", str(exe),
                            "--cache-root", str(work / "cache")],
                           capture_output=True, text=True, timeout=300, cwd=app, env=env)
    if expect("golden bindings compile + link against C", built.returncode == 0,
              built.stdout + built.stderr):
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect("calls through the bindings return C's results (exit 0, else check index)",
               ran.returncode == 0, f"exit {ran.returncode}")


def refusal_cases(crux, work):
    # D985: a file outside the header's directory / --include / --sysroot is refused.
    inner = work / "trust" / "inner"
    inner.mkdir(parents=True)
    (work / "trust" / "secret.h").write_text("int leaked(void);\n", encoding="utf-8")
    (inner / "escape.h").write_text('#include "../secret.h"\nint ok(void);\n', encoding="utf-8")
    out = work / "trust" / "escape.cx"
    result = bind(crux, inner / "escape.h", out)
    expect("include outside the roots -> exit 1, named error, nothing written",
           result.returncode == 1 and "outside the declared include roots" in result.stderr
           and not out.exists(), result.stderr)
    result = bind(crux, inner / "escape.h", out, extra=("--include", str(work / "trust")))
    expect("same include under a declared --include root -> accepted",
           result.returncode == 0 and "leaked" in out.read_text(encoding="utf-8"), result.stderr)
    out.unlink(missing_ok=True)

    # D985: two C entities on one Crux name (tag vs function, keyword escape) -> E0611.
    clash = work / "clash"
    clash.mkdir()
    (clash / "clash.h").write_text("struct stat { int size; };\nint stat(int fd);\n",
                                   encoding="utf-8")
    result = bind(crux, clash / "clash.h", clash / "clash.cx")
    expect("struct + function of one name -> E0611, nothing written",
           result.returncode == 1 and "E0611" in result.stderr
           and not (clash / "clash.cx").exists(), result.stderr)
    (clash / "escape.h").write_text("int match(void);\nint match_(void);\n", encoding="utf-8")
    result = bind(crux, clash / "escape.h", clash / "escape.cx")
    expect("keyword escape onto a taken name -> E0611",
           result.returncode == 1 and "E0611" in result.stderr, result.stderr)

    (clash / "broken.h").write_text("int broken(;\n", encoding="utf-8")
    result = bind(crux, clash / "broken.h", clash / "broken.cx")
    expect("C syntax error -> exit 1, nothing written",
           result.returncode == 1 and "C errors" in result.stderr
           and not (clash / "broken.cx").exists(), result.stderr)

    result = subprocess.run([str(crux), "bind-c", "--header", str(FIXTURE / "shapes.h")],
                            capture_output=True, text=True, timeout=60)
    expect("missing required options -> usage, exit 2", result.returncode == 2
           and "usage: crux bind-c" in result.stderr, result.stderr)


def libclang_absent_cases(crux, work):
    env = dict(os.environ)
    env["CRUX_LIBCLANG"] = str(work / "no-such-libclang" / ("libclang.dll" if os.name == "nt"
                                                            else "libclang.so"))
    out = work / "absent.cx"
    result = bind(crux, FIXTURE / "shapes.h", out, env=env)
    expect("libclang absent -> exit 1, 'cannot load libclang', nothing written",
           result.returncode == 1 and "cannot load libclang" in result.stderr
           and not out.exists(), result.stderr)
    project = work / "plain"
    created = subprocess.run([str(crux), "new", str(project)], capture_output=True, text=True,
                             timeout=120, env=env)
    checked = subprocess.run([str(crux), "check", "--manifest-path", str(project / "crux.toml")],
                             capture_output=True, text=True, timeout=300, env=env)
    expect("crux new + check work with libclang absent",
           created.returncode == 0 and checked.returncode == 0,
           created.stderr + checked.stdout + checked.stderr)
    # D984: crux never links libclang (loaded at run time by bind-c only).
    readobj = vendor_c.find_tool(None, ["llvm-readobj"])
    flag = "--coff-imports" if os.name == "nt" else "--needed-libs"
    imports = subprocess.run([readobj, flag, str(crux)], capture_output=True, text=True,
                             timeout=60)
    expect("crux import table has no libclang",
           imports.returncode == 0 and "clang" not in imports.stdout.lower(), imports.stdout)


def main():
    crux, cruxc, work = (Path(arg).resolve() for arg in sys.argv[1:4])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    golden_cases(crux, work)
    run_case(crux, cruxc, work)
    refusal_cases(crux, work)
    libclang_absent_cases(crux, work)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all bind-c cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
