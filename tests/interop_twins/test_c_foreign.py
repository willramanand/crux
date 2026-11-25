"""ctest c-foreign-twins (Rhift H2-4 / H2-5, raw-memory.md D572 / D573 / D578): pointers that C
hands out, used from Crux against clang-compiled C, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_foreign.py <cruxc> <work_dir>

- Mapped memory (vkMapMemory shape): C writes a pointer to its own block through a `void**`
  out-param and reports the size; Crux views it as `SliceMut<u32>` (`from_raw_parts_mut`, length
  from the byte size), reads what C wrote, writes back, and C reads the writes. C then changes the
  block behind Crux's back (an opaque call) and Crux must see the new values: O2 may not assume
  the foreign pointer is private to Crux (D572: no noalias / provenance assumption).
- Proc addresses (vkGetInstanceProcAddr shape): C returns a generic `void (*)(void)` (NULL for
  an unknown name); Crux transmutes it to the real `extern C fn` type and calls it. The real OS
  loaders too: `GetProcAddress(GetModuleHandleW("kernel32.dll"), ..)` on Windows,
  `dlsym(RTLD_DEFAULT, ..)` on Linux, compared with what C gets from the same function.
The C object reaches the link line through the test-only vendor fixture (CRUX_INTERNAL_VENDOR_LINKS
/ _ROOT), like c-callback-twins. A wrong value shows as the exit code: the index of the first
failing check.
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
#include <stddef.h>
#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId(void);
#else
#include <unistd.h>
#endif

/* A driver-owned block, 64-byte aligned like device memory. */
static _Alignas(64) uint32_t g_block[64];
static int g_mapped;

/* vkMapMemory shape: the pointer goes out through `void **`, the size is the caller's. */
int32_t c_map_memory(uint64_t offset, uint64_t size, void **data) {
    if (g_mapped || offset + size > sizeof g_block || offset % 4 != 0) return -1;
    for (int i = 0; i < 64; ++i) g_block[i] = (uint32_t)i * 3u;
    g_mapped = 1;
    *data = (unsigned char *)g_block + offset;
    return 0;
}
/* The device "writes" behind the host's back while the block stays mapped. */
void c_device_write(uint32_t index, uint32_t value) { g_block[index] = value; }
/* Unmap: the sum of what the block holds (the host's writes must be there). */
uint32_t c_unmap_memory(void) {
    uint32_t sum = 0;
    for (int i = 0; i < 64; ++i) sum += g_block[i];
    g_mapped = 0;
    return sum;
}

static int32_t c_add(int32_t a, int32_t b) { return a + b; }
static int32_t c_scale(int32_t a, int32_t b) { return a * b + 1; }
typedef void (*PFN_void)(void);
/* vkGetInstanceProcAddr shape: one generic pointer type, NULL for an unknown name. */
PFN_void c_get_proc(const char *name) {
    if (name[0] == 'a' && name[1] == 'd' && name[2] == 'd' && name[3] == 0) return (PFN_void)c_add;
    if (name[0] == 's' && name[1] == 'c' && name[2] == 'a' && name[3] == 0) return (PFN_void)c_scale;
    return NULL;
}
uint32_t c_self_pid(void) {
#ifdef _WIN32
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}
"""

CRUX_SOURCE = r"""module app;

import std::memory;

extern C fn c_map_memory(offset: u64, size: u64, data: (void*?)*): i32;
extern C fn c_device_write(index: u32, value: u32);
extern C fn c_unmap_memory(): u32;
extern C fn c_get_proc(name: const u8*): (extern C fn())?;
extern C fn c_self_pid(): u32;

type Binary = extern C fn(i32, i32): i32;
type Pid = extern C fn(): u32;

@target::os("windows")
extern C fn GetModuleHandleW(name: const u16*): void*?;
@target::os("windows")
extern C fn GetProcAddress(library: void*, name: const u8*): void*?;
@target::os("linux")
extern C fn dlsym(library: void*?, name: const u8*): void*?;

// The OS loader's address of the process-id function (`GetCurrentProcessId` / `getpid`).
@target::os("windows")
fn os_pid_fn(): void*? {
    // "kernel32.dll" as UTF-16, NUL-terminated.
    let wide: u16[13] = [107, 101, 114, 110, 101, 108, 51, 50, 46, 100, 108, 108, 0];
    let name: u8[20] = [71, 101, 116, 67, 117, 114, 114, 101, 110, 116, 80, 114, 111, 99, 101,
                        115, 115, 73, 100, 0];
    unsafe {
        if let library = GetModuleHandleW(&raw wide[0]) {
            return GetProcAddress(library, &raw name[0]);
        }
    }
    return null;
}

@target::os("linux")
fn os_pid_fn(): void*? {
    let name: u8[7] = [103, 101, 116, 112, 105, 100, 0];
    unsafe {
        return dlsym(null, &raw name[0]); // RTLD_DEFAULT
    }
}

fn sum(s: Slice<u32>): u32 {
    var t: u32 = 0;
    var i: usize = 0;
    while (i < s.len()) {
        t = t + s[i];
        i = i + 1;
    }
    return t;
}

fn main(): i32 {
    // Mapped memory: 32 u32 starting at byte 64 of the driver block.
    let size: u64 = 128;
    var data: void*? = null;
    var status: i32 = 0;
    unsafe { status = c_map_memory(64, size, &raw mut data); }
    if (status != 0) { return 1; }
    var mapped: u32* = (&raw mut status).cast<u32>();
    if let p = data { mapped = p.cast<u32>(); } else { return 2; }
    let count = size as usize / memory::size_of<u32>();
    var observed: u32 = 0;
    unsafe {
        let view = SliceMut.from_raw_parts_mut(mapped, count);
        // C wrote i * 3 for block index i = 16 ..= 47.
        if (view.len() != 32 || view[0] != 48 || view[31] != 141) { return 3; }
        if (sum(view) != 3 * (16 + 47) * 16) { return 4; }
        var i: usize = 0;
        while (i < view.len()) {
            view[i] = i as u32 + 100;
            i = i + 1;
        }
        // The device changes the block behind the view; the next read sees it (no cached load).
        c_device_write(16, 7);
        observed = view[0];
        view[1] = view[0] + 1;
    }
    if (observed != 7) { return 5; }
    // Unmap sums all 64: i * 3 outside, then 7, 8, 102 ..= 131 inside.
    var total: u32 = 0;
    unsafe { total = c_unmap_memory(); }
    let outside: u32 = 3 * (0 + 15) * 16 / 2 + 3 * (48 + 63) * 16 / 2;
    if (total != outside + 7 + 8 + (102 + 131) * 30 / 2) { return 6; }

    // Proc addresses through one generic pointer type.
    let add_name: u8[4] = [97, 100, 100, 0];
    let scale_name: u8[4] = [115, 99, 97, 0];
    let none_name: u8[4] = [110, 111, 112, 0];
    var got: i32 = 0;
    unsafe {
        if let f = c_get_proc(&raw add_name[0]) {
            let add = memory::transmute<Binary>(f);
            got = add(40, 2);
        }
        if let f = c_get_proc(&raw scale_name[0]) {
            let scale = memory::transmute<Binary>(f);
            got = got * 100 + scale(4, 10);
        }
        if (c_get_proc(&raw none_name[0]) != null) { return 7; }
    }
    if (got != 4241) { return 8; }

    // The OS loader: GetProcAddress / dlsym, called through the cast.
    var pid: u32 = 0;
    unsafe {
        if let raw = os_pid_fn() {
            let f = memory::transmute<Pid>(raw);
            pid = f();
        } else {
            return 9;
        }
        if (pid == 0 || pid != c_self_pid()) { return 10; }
    }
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


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.c").write_text(C_SOURCE, encoding="utf-8")
    (work / "main.cx").write_text(CRUX_SOURCE, encoding="utf-8")
    lib = work / "vendor" / "cfp"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "cfp-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("cfp-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=cfp"
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"twin-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} foreign pointers: mapped view + proc addresses (exit 0, else check index)",
               ran.returncode == 0, f"exit {ran.returncode}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c foreign pointer twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
