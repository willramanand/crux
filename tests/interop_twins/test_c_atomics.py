"""ctest c-atomic-twins (H4.2b, memory-model.md `## H4.2 implementation notes`, spec 12 Atomics):
an `Atomic<u32>` shared with clang-compiled C `_Atomic uint32_t` code, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_atomics.py <cruxc> <work_dir>

Crux owns one `Atomic<u32>` and hands `as_ptr()` to C. A C thread increments it with a
`atomic_compare_exchange_weak` loop while the Crux main thread runs `fetch_add_wrapping` on the
same object; after the join both sides must read 2 * ROUNDS (a lost update = a non-atomic side or
a layout mismatch). C also pins `sizeof` / `_Alignof(_Atomic uint32_t)` against Crux
`size_of` / `align_of<Atomic<u32>>`. The C object reaches the link line through the test-only
vendor fixture (CRUX_INTERNAL_VENDOR_LINKS / _ROOT), like the other twins; H4.4 litmus twins can
reuse `build_and_run`. A failing check exits with its index.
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
ROUNDS = 200000

C_SOURCE = r"""
#include <stdatomic.h>
#include <stdint.h>
#ifdef _WIN32
/* kernel32 prototypes (no Windows SDK headers needed; Crux links kernel32). */
typedef void *HANDLE;
typedef unsigned long DWORD;
typedef void *LPVOID;
#define WINAPI __stdcall
#define INFINITE 0xFFFFFFFFul
__declspec(dllimport) HANDLE WINAPI CreateThread(void *, unsigned long long,
                                                 DWORD(WINAPI *)(LPVOID), LPVOID, DWORD, DWORD *);
__declspec(dllimport) DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
__declspec(dllimport) int WINAPI CloseHandle(HANDLE);
#else
#include <pthread.h>
#endif
static _Atomic uint32_t *shared;
static uint32_t rounds;
static void hammer(void) {
    for (uint32_t i = 0; i < rounds; i++) {
        uint32_t seen = atomic_load_explicit(shared, memory_order_relaxed);
        while (!atomic_compare_exchange_weak(shared, &seen, seen + 1)) {
        }
    }
}
#ifdef _WIN32
static HANDLE worker;
static DWORD WINAPI run(LPVOID unused) { (void)unused; hammer(); return 0; }
#else
static pthread_t worker;
static void *run(void *unused) { (void)unused; hammer(); return 0; }
#endif
int32_t c_start(uint32_t *p, uint32_t n) {
    shared = (_Atomic uint32_t *)p;
    rounds = n;
#ifdef _WIN32
    worker = CreateThread(0, 0, run, 0, 0, 0);
    return worker != 0;
#else
    return pthread_create(&worker, 0, run, 0) == 0;
#endif
}
void c_join(void) {
#ifdef _WIN32
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
#else
    pthread_join(worker, 0);
#endif
}
uint32_t c_load(uint32_t *p) { return atomic_load((_Atomic uint32_t *)p); }
uint32_t c_size(void) { return sizeof(_Atomic uint32_t); }
uint32_t c_align(void) { return _Alignof(_Atomic uint32_t); }
/* H4.2c: Atomic<i32*?> is C's `_Atomic(int32_t *)` (one word, NULL = None). */
uint32_t c_ptr_layout(void) {
    return (uint32_t)(sizeof(_Atomic(int32_t *)) * 100 + _Alignof(_Atomic(int32_t *)));
}
int32_t c_ptr_cas(int32_t **slot, int32_t *want) {
    int32_t *expected = NULL;
    return atomic_compare_exchange_strong((_Atomic(int32_t *) *)slot, &expected, want);
}
int32_t c_ptr_read(int32_t **slot) {
    int32_t *p = atomic_load((_Atomic(int32_t *) *)slot);
    return p ? *p : -1;
}
"""

CRUX_SOURCE = """module app;
import std::atomic::Atomic;
import std::memory;
extern C fn c_start(p: u32*, n: u32): i32;
extern C fn c_join();
extern C fn c_load(p: u32*): u32;
extern C fn c_size(): u32;
extern C fn c_align(): u32;
extern C fn c_ptr_layout(): u32;
extern C fn c_ptr_cas(slot: (i32*?)*, want: i32*): i32;
extern C fn c_ptr_read(slot: (i32*?)*): i32;
fn main(): i32 {
    var size: u32 = 0;
    var align: u32 = 0;
    unsafe {
        size = c_size();
        align = c_align();
    }
    if (size as usize != memory::size_of<Atomic<u32>>() ||
        align as usize != memory::align_of<Atomic<u32>>()) {
        return 1;
    }
    let hits = Atomic<u32>.new(0);
    let n: u32 = ROUNDS;
    var started: i32 = 0;
    unsafe { started = c_start(hits.as_ptr(), n); }
    if (started != 1) { return 2; }
    var i: u32 = 0;
    while (i < n) {
        hits.fetch_add_wrapping(1);
        i += 1;
    }
    unsafe { c_join(); }
    if (hits.load() != 2 * n) { return 3; }
    var seen: u32 = 0;
    unsafe { seen = c_load(hits.as_ptr()); }
    if (seen != 2 * n) { return 4; }
    // H4.2c: a null-niche Atomic<i32*?> shared with C's `_Atomic(int32_t *)`.
    let head = Atomic<i32*?>.new(null);
    var value: i32 = 42;
    var other: i32 = 7;
    var got: i32 = 0;
    unsafe { got = c_ptr_layout() as i32 * 1000 + c_ptr_read(head.as_ptr()); }
    if (got != 808000 - 1 || memory::size_of<Atomic<i32*?>>() != 8) { return 5; }
    unsafe { got = c_ptr_cas(head.as_ptr(), &raw mut value); }
    if (got != 1 || head.load() == null) { return 6; }
    let lost = match head.compare_exchange(null, &raw mut other) {
        ok(v) => false,
        err(v) => true,
    };
    if (!lost) { return 7; }
    unsafe { got = c_ptr_read(head.as_ptr()) + c_ptr_cas(head.as_ptr(), &raw mut other); }
    if (got != 42) { return 8; }
    head.store(null);
    unsafe { got = c_ptr_read(head.as_ptr()); }
    if (got != -1) { return 9; }
    return 0;
}
""".replace("ROUNDS", str(ROUNDS))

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


def build_and_run(cruxc, work, source, links, label):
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
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, cwd=work)
        expect(f"{label} {level} Crux + C atomics agree (exit 0, else failing check index)",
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
    subprocess.run([ar, "rcs", str(work / "catomic-1.0.a"), str(work / "twin.o")], check=True)
    vendor(work, "catomic", work / "catomic-1.0.a")
    build_and_run(cruxc, work, work / "main.cx", "app=catomic", "atomic")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c atomic twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
