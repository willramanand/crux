"""ctest c-variadic-twins (H9.1b, native-interop.md `### C variadic imports`, D-C65 / D-C67): Crux
calls to C variadics vs the same calls in clang-compiled C.

Usage: python -I tests/interop_twins/test_c_variadics.py <cruxc> <work_dir>
       python -I tests/interop_twins/test_c_variadics.py --ir-only <c-abi-probe> <work_dir>

- Run twins (host: Windows UCRT, Linux glibc under G4 / WSL), O0 + O2: `printf` / `snprintf` with
  ints, `c_longlong`, promoted `f32`, pointers, strings, N7 (5 doubles: win64 GPR + XMM
  duplication, the 5th on the stack), N8 (9 doubles: more than 8 XMM, sysv `al` = 8), a call through
  an `extern C fn(.., ...)` pointer (D-C78), and a C callee reading its `va_list` (`c_sum`, `c_mix`)
  so every value is checked exactly, not only as printf text. stdout is byte-compared with the C twin.
- Linux x86-64 O0: require the fast backend for the twin and measure AL at callee entry.
- IR oracle (`--ir-only`, ctest c-variadic-ir, all six targets): each call's callee type and
  argument types from the probe vs `clang --target=<triple> -S -emit-llvm` of the same C calls (N9:
  the fixed-param count must be exact for Apple arm64).
"""
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
SYSV_X64 = sys.platform == "linux" and platform.machine().lower() in ("x86_64", "amd64")

# A normal va_start may treat any nonzero AL alike. Read it at function entry to
# distinguish the exact register counts, including fixed arguments and spills.
COUNT_LIBRARY = r"""
__attribute__((naked)) int c_count(int first, ...) {
    __asm__("movzbl %al, %eax\n\tret");
}
__attribute__((naked)) int c_count_fixed(double first, ...) {
    __asm__("movzbl %al, %eax\n\tret");
}
"""

COUNT_SOURCE = """module app;
extern C fn c_count(first: c_int, ...): c_int;
extern C fn c_count_fixed(first: f64, ...): c_int;
fn main(): i32 {
    let through: extern C fn(c_int, ...): c_int = c_count;
    unsafe {
        if (c_count(1) != 0) { return 1; }
        if (c_count(1, 1.5, 2, 3.5, 4.5) != 3) { return 2; }
        if (through(1, 1.5, 2.5) != 2) { return 3; }
        if (through(1, 2, 3, 4, 5, 6, 7) != 0) { return 4; }
        if (c_count_fixed(1.0, 2, 3.0) != 2) { return 5; }
        if (c_count_fixed(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0) != 8) { return 6; }
        if (c_count_fixed(1.0) != 1) { return 7; }
    }
    return 0;
}
"""

# The C callees that read their own va_list (linked into both programs).
C_LIBRARY = r"""
#include <stdarg.h>
#include <stdint.h>
double c_sum(int count, ...) {
    va_list list;
    va_start(list, count);
    double total = 0;
    for (int i = 0; i < count; ++i) total = total * 10 + va_arg(list, double);
    va_end(list);
    return total;
}
/* kinds: i = int, l = long long, d = double, p = pointer (its first byte). */
long long c_mix(const char *kinds, ...) {
    va_list list;
    va_start(list, kinds);
    long long out = 0;
    for (const char *k = kinds; *k; ++k) {
        if (*k == 'i') out = out * 3 + va_arg(list, int);
        else if (*k == 'l') out = out * 3 + va_arg(list, long long);
        else if (*k == 'd') out = out * 3 + (long long)(va_arg(list, double) * 4);
        else out = out * 3 + *va_arg(list, const unsigned char *);
    }
    va_end(list);
    return out;
}
"""

# The same calls, in the same order, in C (the run twin and the IR oracle share them).
C_CALLS = r"""
    float half = 1.5f;
    unsigned char small = 7;
    long long big = 1099511627776LL;
    char buffer[64];
    printf("%d %u %lld|%s|%d\n", -42, 4000000000u, big, "text", (int)small);
    printf("%f\n", (double)half);
    printf("%.1f %.1f %.1f %.1f %.1f\n", 1.0, 2.0, 3.0, 4.0, 5.0);
    printf("%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f\n", 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0,
           8.0, 9.0);
    printf("%d %.2f %d %.2f %lld %.2f %s %.2f %d %.2f\n", 1, 0.5, 2, 1.5, big, 2.5, "mid", 3.5,
           9, 4.5);
    int written = snprintf(buffer, 64, "%d-%d-%.2f", 1, -2, 0.25);
    printf("[%s] %d\n", buffer, written);
    printf("%.0f\n", c_sum(9, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0));
    printf("%lld\n", c_mix("ildpdl", 5, big, 0.75, "Z", 2.5, -3LL));
    int (*through)(const char *, ...) = printf;
    through("%u %s\n", 9u, "pointer");
"""

# Prototypes only (no headers: the same text for every target triple, and the run twin needs no
# C SDK). The IR oracle compiles it as is; the run twin links it as `c_twin` into a one-call Crux
# driver, so both programs share the CRT and link line.
C_PROTOTYPES = r"""
int printf(const char *, ...);
int snprintf(char *, unsigned long long, const char *, ...);
double c_sum(int count, ...);
long long c_mix(const char *kinds, ...);
"""
C_IR = C_PROTOTYPES + "int main(void) {\n" + C_CALLS + "    return 0;\n}\n"
C_TWIN = C_PROTOTYPES + "int c_twin(void) {\n" + C_CALLS + "    return 0;\n}\n"
CRUX_DRIVER = """module app;
extern C fn c_twin(): c_int;
fn main(): i32 {
    unsafe {
        return c_twin();
    }
}
"""

CRUX_SOURCE = r"""module app;

extern C fn printf(format: const c_char*, ...): c_int;
extern C fn snprintf(buffer: c_char*, size: usize, format: const c_char*, ...): c_int;
extern C fn c_sum(count: c_int, ...): f64;
extern C fn c_mix(kinds: const c_char*, ...): c_longlong;

fn main(): i32 {
    let half: f32 = 1.5;
    let small: u8 = 7;
    let big: c_longlong = 1099511627776;
    let huge: c_uint = 4000000000;
    var buffer: c_char[64] = [0; 64];
    let mine: c_longlong = -3;
    unsafe {
        printf(c"%d %u %lld|%s|%d\n".ptr(), -42, huge, big, c"text".ptr(), small as c_int);
        printf(c"%f\n".ptr(), half as f64);
        printf(c"%.1f %.1f %.1f %.1f %.1f\n".ptr(), 1.0, 2.0, 3.0, 4.0, 5.0);
        printf(c"%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f\n".ptr(), 1.0, 2.0, 3.0, 4.0, 5.0,
               6.0, 7.0, 8.0, 9.0);
        printf(c"%d %.2f %d %.2f %lld %.2f %s %.2f %d %.2f\n".ptr(), 1, 0.5, 2, 1.5, big, 2.5,
               c"mid".ptr(), 3.5, 9, 4.5);
        let written = snprintf(&raw mut buffer[0], 64, c"%d-%d-%.2f".ptr(), 1, -2, 0.25);
        printf(c"[%s] %d\n".ptr(), &raw buffer[0], written);
        printf(c"%.0f\n".ptr(), c_sum(9, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0));
        printf(c"%lld\n".ptr(), c_mix(c"ildpdl".ptr(), 5, big, 0.75, c"Z".ptr(), 2.5, mine));
        let through: extern C fn(const c_char*, ...): c_int = printf;
        through(c"%u %s\n".ptr(), 9 as c_uint, c"pointer".ptr());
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


def split_top(text):
    """Comma-split at depth 0 (a constant may hold parentheses or quotes)."""
    parts, depth, quoted, start = [], 0, False, 0
    for i, ch in enumerate(text):
        if ch == '"':
            quoted = not quoted
        elif not quoted and ch in "([{<":
            depth += 1
        elif not quoted and ch in ")]}>":
            depth -= 1
        elif not quoted and depth == 0 and ch == ",":
            parts.append(text[start:i].strip())
            start = i + 1
    if text[start:].strip():
        parts.append(text[start:].strip())
    return parts


CALL = re.compile(r"\bcall\s+(?:\w+\s+)*?(\w+)\s+(\([^)]*\))\s+@\"?(\w+)\"?\((.*)\)")
INDIRECT = re.compile(r"\bcall\s+(?:\w+\s+)*?(\w+)\s+(\([^)]*\))\s+%[\w.]+\((.*)\)")
NAMES = ("printf", "snprintf", "c_sum", "c_mix")


def call_shapes(ir):
    """(callee, result, fn type, [arg types]) per variadic call, in order; indirect calls as `*`."""
    out = []
    for line in ir.splitlines():
        m = CALL.search(line)
        if m and m.group(3) in NAMES:
            result, shape, name, args = m.groups()
        else:
            m = INDIRECT.search(line)
            if not m or "..." not in m.group(2):
                continue
            (result, shape, args), name = m.groups(), "*"
        out.append((name, result, shape.replace(" ", ""),
                    [a.split()[0] for a in split_top(args)]))
    return out


def ir_only(probe, work):
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    (work / "main.cx").write_text(CRUX_SOURCE, encoding="utf-8")
    (work / "twin.c").write_text(C_IR, encoding="utf-8")
    probed = subprocess.run([str(probe), "--calls", str(work / "main.cx")], capture_output=True,
                            text=True, timeout=300)
    if not expect("probe runs on every target", probed.returncode == 0,
                  probed.stdout + probed.stderr):
        return
    groups = {}
    current = None
    for line in probed.stdout.splitlines():
        if line.startswith("target "):
            _, name, triple = line.split()
            current = (name, triple)
            groups[current] = []
        elif current:
            groups[current].append(line)
    expect("six targets probed", len(groups) == 6, str(list(groups)))
    for (name, triple), lines in groups.items():
        emitted = subprocess.run([clang, f"--target={triple}", "-S", "-emit-llvm", "-O0", "-o",
                                  "-", str(work / "twin.c")], capture_output=True, text=True,
                                 timeout=120)
        if not expect(f"{name}: clang emits IR", emitted.returncode == 0, emitted.stderr):
            continue
        crux = call_shapes("\n".join(lines))
        clang_calls = call_shapes(emitted.stdout)
        expect(f"{name}: {len(crux)} variadic call shapes == clang", crux == clang_calls,
               f"crux:  {crux}\nclang: {clang_calls}")


def run_twins(cruxc, work):
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "lib.c").write_text(C_LIBRARY + (COUNT_LIBRARY if SYSV_X64 else ""), encoding="utf-8")
    (work / "twin.c").write_text(C_TWIN, encoding="utf-8")
    (work / "main.cx").write_text(CRUX_SOURCE, encoding="utf-8")
    (work / "driver.cx").write_text(CRUX_DRIVER, encoding="utf-8")
    lib = work / "vendor" / "cva"
    lib.mkdir(parents=True)
    objects = []
    for name in ("lib", "twin"):
        subprocess.run([clang, "-O0", "-c", str(work / f"{name}.c"), "-o",
                        str(work / f"{name}.o")], check=True)
        objects.append(str(work / f"{name}.o"))
    subprocess.run([ar, "rcs", str(lib / "cva-1.0.a")] + objects, check=True)
    (lib / "ARCHIVES").write_text("cva-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=cva"

    def build(source, exe, flags, cache, *, fast=False):
        timings = work / f"{exe.name}.json"
        if fast:
            flags = [*flags, "--backend=fast", "--timings", str(timings)]
        built = subprocess.run([str(cruxc), "build", str(work / source), "-o", str(exe),
                                "--cache-root", str(work / cache)] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{exe.name} builds", built.returncode == 0, built.stdout + built.stderr):
            return False
        if fast:
            counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
            expect(f"{exe.name} uses fast_x64 without fallback",
                   counters["fast_cgus"] > 0 and counters["llvm_cgus"] == 0, str(counters))
        return True

    twin = work / f"twin-c{EXE}"
    if not build("driver.cx", twin, [], "cache-c"):
        return
    reference = subprocess.run([str(twin)], capture_output=True, timeout=60)
    expect("C twin runs", reference.returncode == 0 and reference.stdout.count(b"\n") == 9,
           reference.stdout.decode(errors="replace"))
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"twin-{level}{EXE}"
        if not build("main.cx", exe, flags, f"cache-{level}", fast=SYSV_X64 and level == "O0"):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, timeout=60)
        expect(f"{level} variadic calls: stdout == C twin ({len(reference.stdout)} bytes)",
               ran.returncode == 0 and ran.stdout == reference.stdout,
               f"exit {ran.returncode}\ncrux:\n{ran.stdout!r}\nC:\n{reference.stdout!r}")

    if SYSV_X64:
        (work / "counts.cx").write_text(COUNT_SOURCE, encoding="utf-8")
        exe = work / "counts"
        if build("counts.cx", exe, [], "cache-counts", fast=True):
            ran = subprocess.run([str(exe)], capture_output=True, timeout=60)
            expect("SysV vector register counts", ran.returncode == 0,
                   f"exit {ran.returncode}\n{ran.stderr!r}")


def main():
    if sys.argv[1] == "--ir-only":
        ir_only(Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve())
    else:
        run_twins(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c variadic twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
