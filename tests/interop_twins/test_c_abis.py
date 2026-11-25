"""ctest c-abi-twins (H6.1, codegen-control.md `### ABI names (H6.1)`, spec 15): `extern <abi> fn`
/ `export <abi> fn` / the body form `extern <abi> fn f(..) {..}` and `extern <abi> fn(..)` pointers
both ways against clang-compiled C, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_abis.py <cruxc> <work_dir>

Per ABI the C side defines `<p>_c_*` with the matching clang attribute (`ms_abi`, `sysv_abi`,
`vectorcall`) and Crux exports `<p>_x_*`. Every host runs win64, sysv64 and efiapi, so the foreign
one (sysv64 on Windows, win64 / efiapi on Linux) crosses with an explicit LLVM convention; Windows
also runs vectorcall (scalars and pointers only, D-C364). Shapes: small-integer extension, nine
mixed scalars (stack slots), `c_bool`, 8 / 16 / 24 / 3-byte records and a float+int record by value
both ways (Win64 coercion / indirect vs SysV eightbytes), a body-form callback handed to C, a C
pointer handed back and called. Crux's `main` checks the c_* calls, C's `<p>_c_drive` checks the
x_* exports; a failing check returns its index (abi number * 40 + check, under 256). The O0 leg also runs
with CRUX_INTERNAL_SINK_CHECK=1 (text and LLVM sinks print the same conventions).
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
WINDOWS = os.name == "nt"

# (Crux ABI name, C prefix, clang attribute, records by value)
ABIS = [("win64", "w", "__attribute__((ms_abi))", True),
        ("sysv64", "s", "__attribute__((sysv_abi))", True),
        ("efiapi", "e", "__attribute__((ms_abi))", True)]
if WINDOWS:
    ABIS.append(("vectorcall", "v", "__vectorcall", False))

C_HEADER = r"""
#include <stdint.h>
typedef struct { int32_t a; int32_t b; } Pair;
typedef struct { double x; double y; } Vec2;
typedef struct { int64_t a; int64_t b; int64_t c; } Big;
typedef struct { uint8_t b[3]; } Odd;
typedef struct { float f; int32_t i; } Mix;
"""

# One definition per line; lines tagged REC need records by value.
C_TEMPLATE = r"""
ATTR int32_t P_c_ext(int8_t a, uint8_t b, int16_t c, uint16_t d) { return a + b + c + d; }
ATTR double P_c_many(int8_t a, double b, int32_t c, float d, int64_t e, double f, uint16_t g, double h, int32_t i) { return a + b + c + d + e + f + g + h + i; }
ATTR _Bool P_c_not(_Bool v) { return !v; }
ATTR int8_t P_c_neg(int8_t v) { return (int8_t)-v; }
ATTR Pair P_c_pair(int32_t s) { Pair p = {s, s * 2}; return p; } /*REC*/
ATTR int64_t P_c_pair_sum(Pair p) { return p.a * 10 + p.b; } /*REC*/
ATTR Vec2 P_c_vec(double s) { Vec2 v = {s, s + 0.5}; return v; } /*REC*/
ATTR double P_c_vec_sum(Vec2 v, Vec2 w) { return v.x + v.y * 10 + w.x * 100 + w.y * 1000; } /*REC*/
ATTR Big P_c_big(int64_t s) { Big b = {s, s + 1, s + 2}; return b; } /*REC*/
ATTR int64_t P_c_big_sum(int32_t pre, Big b, int32_t post) { return pre + b.a * 10 + b.b * 100 + b.c * 1000 + post * 10000; } /*REC*/
ATTR Odd P_c_odd(uint8_t s) { Odd o = {{s, (uint8_t)(s + 1), (uint8_t)(s + 2)}}; return o; } /*REC*/
ATTR int32_t P_c_odd_sum(Odd o) { return o.b[0] + o.b[1] * 10 + o.b[2] * 100; } /*REC*/
ATTR Mix P_c_mix(int32_t s) { Mix m = {(float)s * 0.5f, s}; return m; } /*REC*/
ATTR double P_c_mix_sum(Mix m) { return m.f + m.i * 10; } /*REC*/
ATTR int64_t P_c_apply(int64_t (ATTR *cb)(int64_t, double), int64_t v, double w) { return cb(v, w) + 1; }
static ATTR int64_t P_c_twice(int64_t v, double w) { return 2 * v + (int64_t)w; }
int64_t (ATTR *P_c_get(void))(int64_t, double) { return P_c_twice; }
ATTR int32_t P_x_ext(int8_t a, uint8_t b, int16_t c, uint16_t d);
ATTR double P_x_many(int8_t a, double b, int32_t c, float d, int64_t e, double f, uint16_t g, double h, int32_t i);
ATTR _Bool P_x_not(_Bool v);
ATTR int8_t P_x_neg(int8_t v);
ATTR Pair P_x_pair(int32_t s); /*REC*/
ATTR int64_t P_x_pair_sum(Pair p); /*REC*/
ATTR Vec2 P_x_vec(double s); /*REC*/
ATTR double P_x_vec_sum(Vec2 v, Vec2 w); /*REC*/
ATTR Big P_x_big(int64_t s); /*REC*/
ATTR int64_t P_x_big_sum(int32_t pre, Big b, int32_t post); /*REC*/
ATTR Odd P_x_odd(uint8_t s); /*REC*/
ATTR int32_t P_x_odd_sum(Odd o); /*REC*/
ATTR Mix P_x_mix(int32_t s); /*REC*/
ATTR double P_x_mix_sum(Mix m); /*REC*/
int P_c_drive(void) {
    if (P_x_ext(-3, 200, -300, 60000) != 59897) return 1;
    if (P_x_many(-1, 2.5, -3, 1.5f, 40, 0.25, 65535, 8.0, -9) != 65574.25) return 2;
    if (P_x_not(1) != 0 || P_x_not(0) != 1) return 3;
    if (P_x_neg(5) != -5) return 4;
    { Pair p = P_x_pair(7); if (p.a != 7 || p.b != 14) return 5; } /*REC*/
    { Pair p = {3, 4}; if (P_x_pair_sum(p) != 34) return 6; } /*REC*/
    { Vec2 v = P_x_vec(2.0); if (v.x != 2.0 || v.y != 2.5) return 7; } /*REC*/
    { Vec2 v = {1, 2}, w = {3, 4}; if (P_x_vec_sum(v, w) != 4321) return 8; } /*REC*/
    { Big b = P_x_big(5); if (b.a != 5 || b.b != 6 || b.c != 7) return 9; } /*REC*/
    { Big b = {1, 2, 3}; if (P_x_big_sum(9, b, 4) != 43219) return 10; } /*REC*/
    { Odd o = P_x_odd(4); if (o.b[0] != 4 || o.b[1] != 5 || o.b[2] != 6) return 11; } /*REC*/
    { Odd o = {{1, 2, 3}}; if (P_x_odd_sum(o) != 321) return 12; } /*REC*/
    { Mix m = P_x_mix(6); if (m.f != 3.0f || m.i != 6) return 13; } /*REC*/
    { Mix m = {0.5f, 4}; if (P_x_mix_sum(m) != 40.5) return 14; } /*REC*/
    return 0;
}
"""

CRUX_HEADER = """module app;
c struct Pair { a: i32; b: i32; }
c struct Vec2 { x: f64; y: f64; }
c struct Big { a: i64; b: i64; c: i64; }
c struct Odd { b: u8[3]; }
c struct Mix { f: f32; i: i32; }
"""

CRUX_TEMPLATE = """
extern ABI fn P_c_ext(a: i8, b: u8, c: i16, d: u16): i32;
extern ABI fn P_c_many(a: i8, b: f64, c: i32, d: f32, e: i64, f: f64, g: u16, h: f64, i: i32): f64;
extern ABI fn P_c_not(v: c_bool): c_bool;
extern ABI fn P_c_neg(v: i8): i8;
extern ABI fn P_c_pair(s: i32): Pair; //REC
extern ABI fn P_c_pair_sum(p: Pair): i64; //REC
extern ABI fn P_c_vec(s: f64): Vec2; //REC
extern ABI fn P_c_vec_sum(v: Vec2, w: Vec2): f64; //REC
extern ABI fn P_c_big(s: i64): Big; //REC
extern ABI fn P_c_big_sum(pre: i32, b: Big, post: i32): i64; //REC
extern ABI fn P_c_odd(s: u8): Odd; //REC
extern ABI fn P_c_odd_sum(o: Odd): i32; //REC
extern ABI fn P_c_mix(s: i32): Mix; //REC
extern ABI fn P_c_mix_sum(m: Mix): f64; //REC
extern ABI fn P_c_apply(cb: extern ABI fn(i64, f64): i64, v: i64, w: f64): i64;
extern C fn P_c_get(): extern ABI fn(i64, f64): i64;
extern C fn P_c_drive(): c_int;
export ABI fn P_x_ext(a: i8, b: u8, c: i16, d: u16): i32 { return (a as i32) + (b as i32) + (c as i32) + (d as i32); }
export ABI fn P_x_many(a: i8, b: f64, c: i32, d: f32, e: i64, f: f64, g: u16, h: f64, i: i32): f64 { return (a as f64) + b + (c as f64) + (d as f64) + (e as f64) + f + (g as f64) + h + (i as f64); }
export ABI fn P_x_not(v: c_bool): c_bool { return !v; }
export ABI fn P_x_neg(v: i8): i8 { return -v; }
export ABI fn P_x_pair(s: i32): Pair { return Pair { a: s, b: s * 2 }; } //REC
export ABI fn P_x_pair_sum(p: Pair): i64 { return (p.a as i64) * 10 + (p.b as i64); } //REC
export ABI fn P_x_vec(s: f64): Vec2 { return Vec2 { x: s, y: s + 0.5 }; } //REC
export ABI fn P_x_vec_sum(v: Vec2, w: Vec2): f64 { return v.x + v.y * 10.0 + w.x * 100.0 + w.y * 1000.0; } //REC
export ABI fn P_x_big(s: i64): Big { return Big { a: s, b: s + 1, c: s + 2 }; } //REC
export ABI fn P_x_big_sum(pre: i32, b: Big, post: i32): i64 { return (pre as i64) + b.a * 10 + b.b * 100 + b.c * 1000 + (post as i64) * 10000; } //REC
export ABI fn P_x_odd(s: u8): Odd { return Odd { b: [s, s + 1, s + 2] }; } //REC
export ABI fn P_x_odd_sum(o: Odd): i32 { return (o.b[0] as i32) + (o.b[1] as i32) * 10 + (o.b[2] as i32) * 100; } //REC
export ABI fn P_x_mix(s: i32): Mix { return Mix { f: (s as f32) * 0.5, i: s }; } //REC
export ABI fn P_x_mix_sum(m: Mix): f64 { return (m.f as f64) + (m.i as f64) * 10.0; } //REC
extern ABI fn P_cb(v: i64, w: f64): i64 { return v * 3 + (w as i64); }
fn P_check(): i32 {
    var r = 0;
    unsafe { r = P_c_drive(); }
    if (r != 0) { return 20 + r; }
    var k: i64 = 0;
    unsafe { k = P_c_ext(-3, 200, -300, 60000) as i64; }
    if (k != 59897) { return 1; }
    var d: f64 = 0.0;
    unsafe { d = P_c_many(-1, 2.5, -3, 1.5, 40, 0.25, 65535, 8.0, -9); }
    if (d != 65574.25) { return 2; }
    var t = false;
    unsafe { t = P_c_not(true) == false && P_c_not(false) == true; }
    if (!t) { return 3; }
    var n: i8 = 0;
    unsafe { n = P_c_neg(5); }
    if (n != -5) { return 4; }
    unsafe { //REC
        let p = P_c_pair(7); //REC
        if (p.a != 7 || p.b != 14) { return 5; } //REC
        if (P_c_pair_sum(Pair { a: 3, b: 4 }) != 34) { return 6; } //REC
        let v = P_c_vec(2.0); //REC
        if (v.x != 2.0 || v.y != 2.5) { return 7; } //REC
        if (P_c_vec_sum(Vec2 { x: 1.0, y: 2.0 }, Vec2 { x: 3.0, y: 4.0 }) != 4321.0) { return 8; } //REC
        let b = P_c_big(5); //REC
        if (b.a != 5 || b.b != 6 || b.c != 7) { return 9; } //REC
        if (P_c_big_sum(9, Big { a: 1, b: 2, c: 3 }, 4) != 43219) { return 10; } //REC
        let o = P_c_odd(4); //REC
        if (o.b[0] != 4 || o.b[1] != 5 || o.b[2] != 6) { return 11; } //REC
        if (P_c_odd_sum(Odd { b: [1, 2, 3] }) != 321) { return 12; } //REC
        let m = P_c_mix(6); //REC
        if (m.f != 3.0 || m.i != 6) { return 13; } //REC
        if (P_c_mix_sum(Mix { f: 0.5, i: 4 }) != 40.5) { return 14; } //REC
    } //REC
    // The body form: safe to call from Crux, its address an `extern ABI fn` pointer for C.
    if (P_cb(1, 2.0) != 5) { return 15; }
    let local: extern ABI fn(i64, f64): i64 = P_cb;
    unsafe { k = local(2, 1.0) + P_c_apply(P_cb, 5, 3.0); }
    if (k != 7 + 19) { return 16; }
    unsafe {
        let back = P_c_get();
        k = back(4, 3.0);
    }
    if (k != 11) { return 17; }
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


def instantiate(template, abi, prefix, attr, records, marker):
    lines = []
    for line in template.splitlines():
        if marker in line and not records:
            continue
        lines.append(line.replace("ATTR", attr).replace("ABI", abi).replace("P_", prefix + "_"))
    return "\n".join(lines) + "\n"


def sources():
    c = C_HEADER
    crux = CRUX_HEADER
    main = "fn main(): i32 {\n    var r = 0;\n"
    for index, (abi, prefix, attr, records) in enumerate(ABIS, start=1):
        c += instantiate(C_TEMPLATE, abi, prefix, attr, records, "/*REC*/")
        crux += instantiate(CRUX_TEMPLATE, abi, prefix, attr, records, "//REC")
        main += f"    r = {prefix}_check();\n    if (r != 0) {{ return {index * 40} + r; }}\n"
    return c, crux + main + "    return 0;\n}\n"


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    c_source, crux_source = sources()
    (work / "twin.c").write_text(c_source, encoding="utf-8")
    (work / "main.cx").write_text(crux_source, encoding="utf-8")
    lib = work / "vendor" / "cabi"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "cabi-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("cabi-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=cabi"
    for level, flags, sink_check in (("O0", [], "1"), ("O2", ["--release"], None)):
        exe = work / f"twin-{level}{EXE}"
        leg_env = dict(env)
        if sink_check:
            leg_env["CRUX_INTERNAL_SINK_CHECK"] = sink_check
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=leg_env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} {', '.join(a[0] for a in ABIS)} both directions (exit 0, else "
               "abi * 40 + check)", ran.returncode == 0, f"exit {ran.returncode}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c abi twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
