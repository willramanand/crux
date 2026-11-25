"""ctest c-abi-twins (H6.1, codegen-control.md `### ABI names (H6.1)`, spec 15): `extern <abi> fn`
/ `export <abi> fn` / the body form `extern <abi> fn f(..) {..}` and `extern <abi> fn(..)` pointers
both ways against clang-compiled C, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_abis.py <cruxc> <work_dir>

Per ABI the C side defines `<p>_c_*` with the matching clang attribute (`ms_abi`, `sysv_abi`,
`vectorcall`) and Crux exports `<p>_x_*`. Every host runs win64, sysv64 and efiapi, so the foreign
one (sysv64 on Windows, win64 / efiapi on Linux) crosses with an explicit LLVM convention; Windows
also runs vectorcall (H6.1b: every shape plus the HFA block). Shapes: small-integer extension, nine
mixed scalars (stack slots), `c_bool`, 8 / 16 / 24 / 3-byte records and a float+int record by value
both ways (Win64 coercion / indirect vs SysV eightbytes), a body-form callback handed to C, a C
pointer handed back and called. Crux's `main` checks the c_* calls, C's `<p>_c_drive` checks the
x_* exports; a failing check returns its index (abi number * 40 + check, under 256). Vectorcall
adds HFA lines (/*HFA*/, //HFA): 4 x f32 and 3 x f64 records in and out, XMM exhaustion (a second
HFA, an HFA after five doubles -> by reference, a later one-member HFA still in XMM), an HFA past
the sixth parameter, and `i128` (by reference in, XMM0 out). The O0 leg also runs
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
    ABIS.append(("vectorcall", "v", "__vectorcall", True))

C_HEADER = r"""
#include <stdint.h>
typedef struct { int32_t a; int32_t b; } Pair;
typedef struct { double x; double y; } Vec2;
typedef struct { int64_t a; int64_t b; int64_t c; } Big;
typedef struct { uint8_t b[3]; } Odd;
typedef struct { float f; int32_t i; } Mix;
typedef struct { float a; float b; float c; float d; } H4f;
typedef struct { double v[3]; } H3d;
typedef struct { float a; } H1f;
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
ATTR H4f P_c_h4(float s) { H4f h = {s, s + 1, s + 2, s + 3}; return h; } /*HFA*/
ATTR float P_c_h4_sum(H4f a, H4f b) { return a.a + a.b * 2 + a.c * 3 + a.d * 4 + b.a * 10 + b.b * 20 + b.c * 30 + b.d * 40; } /*HFA*/
ATTR H3d P_c_h3(double s) { H3d h = {{s, s * 2, s * 3}}; return h; } /*HFA*/
ATTR double P_c_h_late(double a, double b, double c, double d, double e, Vec2 v, H1f f) { return a + b + c + d + e + v.x * 10 + v.y * 100 + f.a * 1000; } /*HFA*/
ATTR double P_c_h_mixed(Vec2 a, double b, H3d c, int32_t i) { return a.x + a.y * 10 + b * 100 + c.v[0] * 1000 + c.v[1] * 10000 + c.v[2] * 100000 + i * 1000000.0; } /*HFA*/
ATTR double P_c_h_seventh(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f, int32_t g, H1f h) { return a + b + c + d + e + f + g + h.a * 100; } /*HFA*/
ATTR __int128 P_c_wide(__int128 v, int32_t k) { return v * k; } /*HFA*/
ATTR H4f P_x_h4(float s); /*HFA*/
ATTR float P_x_h4_sum(H4f a, H4f b); /*HFA*/
ATTR H3d P_x_h3(double s); /*HFA*/
ATTR double P_x_h_late(double a, double b, double c, double d, double e, Vec2 v, H1f f); /*HFA*/
ATTR double P_x_h_mixed(Vec2 a, double b, H3d c, int32_t i); /*HFA*/
ATTR double P_x_h_seventh(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f, int32_t g, H1f h); /*HFA*/
ATTR __int128 P_x_wide(__int128 v, int32_t k); /*HFA*/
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
    { H4f h = P_x_h4(1.5f); if (h.a != 1.5f || h.b != 2.5f || h.c != 3.5f || h.d != 4.5f) return 15; } /*HFA*/
    { H4f a = {1, 2, 3, 4}, b = {0.5f, 1, 1.5f, 2}; if (P_x_h4_sum(a, b) != 180.0f) return 15; } /*HFA*/
    { Vec2 v = {0.5, 0.25}; H1f f = {0.125f}; if (P_x_h_late(1, 2, 3, 4, 5, v, f) != 170.0) return 16; } /*HFA*/
    { H3d h = P_x_h3(2.0); if (h.v[0] != 2.0 || h.v[1] != 4.0 || h.v[2] != 6.0) return 17; } /*HFA*/
    { Vec2 a = {1, 2}; H3d c = {{4, 5, 6}}; if (P_x_h_mixed(a, 3, c, 7) != 7654321.0) return 17; } /*HFA*/
    { H1f h = {0.5f}; if (P_x_h_seventh(1, 2, 3, 4, 5, 6, 7, h) != 78.0) return 18; } /*HFA*/
    { __int128 v = (__int128)3 << 64; if (P_x_wide(v, 5) != (__int128)15 << 64) return 19; } /*HFA*/
    return 0;
}
"""

CRUX_HEADER = """module app;
c struct Pair { a: i32; b: i32; }
c struct Vec2 { x: f64; y: f64; }
c struct Big { a: i64; b: i64; c: i64; }
c struct Odd { b: u8[3]; }
c struct Mix { f: f32; i: i32; }
c struct H4f { a: f32; b: f32; c: f32; d: f32; }
c struct H3d { v: f64[3]; }
c struct H1f { a: f32; }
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
extern ABI fn P_c_h4(s: f32): H4f; //HFA
extern ABI fn P_c_h4_sum(a: H4f, b: H4f): f32; //HFA
extern ABI fn P_c_h3(s: f64): H3d; //HFA
extern ABI fn P_c_h_late(a: f64, b: f64, c: f64, d: f64, e: f64, v: Vec2, f: H1f): f64; //HFA
extern ABI fn P_c_h_mixed(a: Vec2, b: f64, c: H3d, i: i32): f64; //HFA
extern ABI fn P_c_h_seventh(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: H1f): f64; //HFA
extern ABI fn P_c_wide(v: i128, k: i32): i128; //HFA
export ABI fn P_x_h4(s: f32): H4f { return H4f { a: s, b: s + 1.0, c: s + 2.0, d: s + 3.0 }; } //HFA
export ABI fn P_x_h4_sum(a: H4f, b: H4f): f32 { return a.a + a.b * 2.0 + a.c * 3.0 + a.d * 4.0 + b.a * 10.0 + b.b * 20.0 + b.c * 30.0 + b.d * 40.0; } //HFA
export ABI fn P_x_h3(s: f64): H3d { return H3d { v: [s, s * 2.0, s * 3.0] }; } //HFA
export ABI fn P_x_h_late(a: f64, b: f64, c: f64, d: f64, e: f64, v: Vec2, f: H1f): f64 { return a + b + c + d + e + v.x * 10.0 + v.y * 100.0 + (f.a as f64) * 1000.0; } //HFA
export ABI fn P_x_h_mixed(a: Vec2, b: f64, c: H3d, i: i32): f64 { return a.x + a.y * 10.0 + b * 100.0 + c.v[0] * 1000.0 + c.v[1] * 10000.0 + c.v[2] * 100000.0 + (i as f64) * 1000000.0; } //HFA
export ABI fn P_x_h_seventh(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: H1f): f64 { return ((a + b + c + d + e + f + g) as f64) + (h.a as f64) * 100.0; } //HFA
export ABI fn P_x_wide(v: i128, k: i32): i128 { return v * (k as i128); } //HFA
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
    unsafe { //HFA
        let h = P_c_h4(1.5); //HFA
        if (h.a != 1.5 || h.b != 2.5 || h.c != 3.5 || h.d != 4.5) { return 18; } //HFA
        if (P_c_h4_sum(H4f { a: 1.0, b: 2.0, c: 3.0, d: 4.0 }, H4f { a: 0.5, b: 1.0, c: 1.5, d: 2.0 }) != 180.0) { return 19; } //HFA
        let t = P_c_h3(2.0); //HFA
        if (t.v[0] != 2.0 || t.v[1] != 4.0 || t.v[2] != 6.0) { return 30; } //HFA
        if (P_c_h_late(1.0, 2.0, 3.0, 4.0, 5.0, Vec2 { x: 0.5, y: 0.25 }, H1f { a: 0.125 }) != 170.0) { return 31; } //HFA
        if (P_c_h_mixed(Vec2 { x: 1.0, y: 2.0 }, 3.0, H3d { v: [4.0, 5.0, 6.0] }, 7) != 7654321.0) { return 32; } //HFA
        if (P_c_h_seventh(1, 2, 3, 4, 5, 6, 7, H1f { a: 0.5 }) != 78.0) { return 33; } //HFA
        let half: i128 = 4294967296; //HFA
        let big = half * half * 3; //HFA
        if (P_c_wide(big, 5) != big * 5) { return 34; } //HFA
    } //HFA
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


def instantiate(template, abi, prefix, attr, records, marker, hfa_marker):
    lines = []
    for line in template.splitlines():
        if (marker in line and not records) or (hfa_marker in line and abi != "vectorcall"):
            continue
        lines.append(line.replace("ATTR", attr).replace("ABI", abi).replace("P_", prefix + "_"))
    return "\n".join(lines) + "\n"


def sources():
    c = C_HEADER
    crux = CRUX_HEADER
    main = "fn main(): i32 {\n    var r = 0;\n"
    for index, (abi, prefix, attr, records) in enumerate(ABIS, start=1):
        c += instantiate(C_TEMPLATE, abi, prefix, attr, records, "/*REC*/", "/*HFA*/")
        crux += instantiate(CRUX_TEMPLATE, abi, prefix, attr, records, "//REC", "//HFA")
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
