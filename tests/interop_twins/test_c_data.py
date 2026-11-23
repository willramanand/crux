"""ctest c-data-twins (R6a.7 slice 4, r6a-os-interop.md Steps 7c, spec 14 Foreign storage):
`extern C let / var` against clang-compiled C globals, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_data.py <cruxc> <work_dir>

Static object: Crux reads C globals (scalar, `const` object through `extern C let`, `c struct`,
array, pointer), writes them (`=`, `+=`, field, element, `&raw mut` + write) and C functions read
the result back. Windows only: the same through a test DLL whose data is reached through the
import table (`@link::dllimport`, D-C241: `__imp_name`). The C side reaches the link line through
the test-only vendor fixture (CRUX_INTERNAL_VENDOR_LINKS / _ROOT) until `crux.toml` libraries land
(R6a.8). A wrong access shows as a wrong value: the program exits with the failing check's index.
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

C_SOURCE = r"""
#include <stdint.h>
typedef struct { int32_t a; int32_t b; } Pair;
uint32_t c_version = 7;
int32_t c_counter = 5;
const int32_t c_limit = 100;
Pair c_pair = {3, 4};
int32_t c_table[4] = {1, 2, 3, 4};
static int32_t c_target = 9;
int32_t *c_ptr = &c_target;
uint8_t c_flag = 0;
int32_t c_read_counter(void) { return c_counter; }
int32_t c_pair_sum(void) { return c_pair.a + c_pair.b; }
int32_t c_table_sum(void) { return c_table[0] + c_table[1] + c_table[2] + c_table[3]; }
int32_t c_flag_value(void) { return c_flag; }
"""

CRUX_SOURCE = """module app;
c struct Pair { a: i32; b: i32; }
extern C let c_version: u32;
extern C var c_counter: i32;
extern C let c_limit: c_int;
extern C var c_pair: Pair;
extern C var c_table: i32[4];
extern C let c_ptr: i32*;
extern C var c_flag: u8;
extern C fn c_read_counter(): i32;
extern C fn c_pair_sum(): i32;
extern C fn c_table_sum(): i32;
extern C fn c_flag_value(): i32;
fn main(): i32 {
    var ok = false;
    unsafe { ok = c_version == 7 && c_limit == 100 && c_counter == 5; }
    if (!ok) { return 1; }
    var k: i32 = 0;
    unsafe {
        c_counter = 41;
        c_counter += 1;
        k = c_read_counter();
    }
    if (k != 42) { return 2; }
    unsafe { k = c_pair.a * 10 + c_pair.b; }
    if (k != 34) { return 3; }
    unsafe {
        c_pair.b = 10;
        k = c_pair_sum();
    }
    if (k != 13) { return 4; }
    unsafe {
        c_table[2] = 30;
        k = c_table_sum() + c_table[3];
    }
    if (k != 41) { return 5; }
    unsafe {
        let p = &raw mut c_counter;
        p.write(7);
        k = c_read_counter();
    }
    if (k != 7) { return 6; }
    unsafe {
        let q = &raw c_limit;
        k = q.read();
    }
    if (k != 100) { return 7; }
    unsafe { k = c_ptr.read(); }
    if (k != 9) { return 8; }
    unsafe {
        c_flag = 200;
        k = c_flag_value();
    }
    if (k != 200) { return 9; }
    return 0;
}
"""

DLL_SOURCE = r"""
#include <stdint.h>
__declspec(dllexport) int32_t dll_value = 11;
__declspec(dllexport) const int32_t dll_const = 99;
__declspec(dllexport) int32_t dll_get(void) { return dll_value; }
"""

DLL_CRUX_SOURCE = """module dllapp;
@link::dllimport
extern C var dll_value: i32;
@link::dllimport
extern C let dll_const: i32;
extern C fn dll_get(): i32;
fn main(): i32 {
    var k: i32 = 0;
    unsafe { k = dll_value + dll_const; }
    if (k != 110) { return 1; }
    unsafe {
        dll_value = 40;
        dll_value += 2;
        k = dll_get();
    }
    if (k != 42) { return 2; }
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


def vendor(work, name, archive):
    lib = work / "vendor" / name
    lib.mkdir(parents=True)
    shutil.copy(archive, lib / archive.name)
    (lib / "ARCHIVES").write_text(archive.name + "\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")


def build_and_run(cruxc, work, source, links, label, extra_dir=None):
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = links
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"{label}-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(source), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{label}-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{label} {level} builds", built.returncode == 0,
                      built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                             cwd=extra_dir or work)
        expect(f"{label} {level} reads and writes C globals (exit 0, else failing check index)",
               ran.returncode == 0, f"exit {ran.returncode}")


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.c").write_text(C_SOURCE, encoding="utf-8")
    (work / "main.cx").write_text(CRUX_SOURCE, encoding="utf-8")
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(work / "cdata-1.0.a"), str(work / "twin.o")], check=True)
    vendor(work, "cdata", work / "cdata-1.0.a")
    build_and_run(cruxc, work, work / "main.cx", "app=cdata", "static")
    if os.name == "nt":
        # A DLL exports its data only through the import table (`__imp_dll_value`): a direct
        # reference would not link, so this run proves the dllimport path.
        (work / "dll.c").write_text(DLL_SOURCE, encoding="utf-8")
        (work / "dllapp.cx").write_text(DLL_CRUX_SOURCE, encoding="utf-8")
        # No CRT (data + one function, no DllMain): links without the MSVC libraries.
        subprocess.run([clang, "-O2", "-shared", "-nostdlib", "-Wl,/NOENTRY", str(work / "dll.c"),
                        "-o", str(work / "cdll.dll")], check=True)
        vendor(work, "cdll", work / "cdll.lib")
        build_and_run(cruxc, work, work / "dllapp.cx", "dllapp=cdll", "dll")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c data twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
