"""ctest c-callback-twins (R6a.7 slice 1, r6a-os-interop.md Steps 7a, spec 14): `extern C fn(T): R`
pointers both ways against clang-compiled C, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_callbacks.py <cruxc> <work_dir>

C calls back into Crux through `export C fn` values (a qsort-style comparator, a messenger-shaped
register-then-dispatch with a `void*` context the callback writes through, a `WndProc`-shaped
handler, `c struct` records by value: Win64 / SysV coercion and indirect copies from R6a.6), and
Crux calls C code through pointers C hands back (scalars, records, sret). The C object reaches
the link line through the test-only vendor fixture (CRUX_INTERNAL_VENDOR_LINKS / _ROOT) until
`crux.toml` libraries land (R6a.8). A wrong convention shows as a wrong value: the program exits
with the index of the first failing check.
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

typedef struct { int32_t a; int32_t b; } Pair;            /* 8 bytes: Win64 i64, SysV one INTEGER */
typedef struct { double x; double y; } Vec2;              /* SysV two SSE, Win64 indirect */
typedef struct { int64_t a; int64_t b; int64_t c; } Big;  /* Win64 indirect, SysV MEMORY */

/* qsort-style: insertion sort over `count` elements of `size` bytes. */
void c_sort(void *base, size_t count, size_t size, int (*cmp)(const void *, const void *)) {
    unsigned char *bytes = (unsigned char *)base;
    unsigned char tmp[64];
    for (size_t i = 1; i < count; ++i) {
        for (size_t j = i; j > 0 && cmp(bytes + (j - 1) * size, bytes + j * size) > 0; --j) {
            for (size_t k = 0; k < size; ++k) tmp[k] = bytes[(j - 1) * size + k];
            for (size_t k = 0; k < size; ++k) bytes[(j - 1) * size + k] = bytes[j * size + k];
            for (size_t k = 0; k < size; ++k) bytes[j * size + k] = tmp[k];
        }
    }
}

/* messenger-shaped: register a handler + context, dispatch later. */
static int (*g_handler)(void *, int32_t);
static void *g_context;
void c_register(int (*handler)(void *, int32_t), void *context) {
    g_handler = handler;
    g_context = context;
}
int c_dispatch(int32_t message) { return g_handler ? g_handler(g_context, message) : -1; }

/* R6a.7 slice 2: nullable boundary (Crux `T*?` / `(extern C fn ..)?` = NULL-able pointer). */
static int32_t (*g_opt_handler)(void *, int32_t);
static void *g_opt_ctx;
int32_t c_set_opt(int32_t (*h)(void *, int32_t), void *ctx) {
    g_opt_handler = h;
    g_opt_ctx = ctx;
    return (h != NULL) * 10 + (ctx != NULL);
}
void *c_get_ctx(void) { return g_opt_ctx; }
int32_t (*c_get_opt(void))(void *, int32_t) { return g_opt_handler; }
int32_t c_call_opt(int32_t v) { return g_opt_handler ? g_opt_handler(g_opt_ctx, v) : -1; }
int32_t c_probe(void *(*f)(void *)) {
    int32_t x = 5;
    return (f(NULL) == NULL) + (f(&x) == &x) * 2;
}

/* WndProc-shaped: (hwnd, msg, wparam, lparam) -> LRESULT. */
int64_t c_send(int64_t (*proc)(void *, uint32_t, uint64_t, int64_t), void *hwnd, uint32_t msg,
               uint64_t wparam, int64_t lparam) {
    return proc(hwnd, msg, wparam, lparam);
}

/* Records by value through a callback, both directions. */
int64_t c_fold_pair(int64_t (*f)(Pair), int32_t a, int32_t b) {
    Pair p = {a, b};
    return f(p);
}
double c_fold_vec(double (*f)(Vec2, double), double x, double y) {
    Vec2 v = {x, y};
    return f(v, 0.5);
}
int64_t c_fold_big(Big (*f)(int64_t), int64_t n) {
    Big b = f(n);
    return b.a + b.b + b.c;
}

/* C hands Crux pointers to C code. */
static int32_t c_mul(int32_t a, int32_t b) { return a * b; }
static Pair c_swap(Pair p) { Pair q = {p.b, p.a}; return q; }
static Big c_big(int64_t n, Vec2 v) { Big b = {n, (int64_t)v.x, (int64_t)v.y}; return b; }
static int8_t c_neg8(int8_t v) { return (int8_t)-v; }
int32_t (*c_get_mul(void))(int32_t, int32_t) { return c_mul; }
Pair (*c_get_swap(void))(Pair) { return c_swap; }
Big (*c_get_big(void))(int64_t, Vec2) { return c_big; }
int8_t (*c_get_neg8(void))(int8_t) { return c_neg8; }

/* A callback field in a C struct (WNDCLASS.lpfnWndProc, ops tables): by pointer and by value. */
typedef struct { int32_t (*f)(int32_t, int32_t); int32_t n; } Ops;
int32_t c_run_ops(const Ops *o, int32_t x) { return o->f(x, o->n); }
Ops c_get_ops(void) { Ops o = {c_mul, 6}; return o; }
int32_t c_call_ops(Ops o, int32_t x) { return o.f(x, o.n); }

/* R6a.7 slice 3: a C enum by value both ways (switch in C; an unnamed value stays valid), a
   u8-represented one (SysV zero extension), and an opaque handle C owns (Crux holds Tally*). */
typedef enum { ST_OK = 0, ST_FAILED = 1, ST_BUSY = 7 } Status;
int32_t c_status_code(Status s) {
    switch (s) {
    case ST_OK: return 100;
    case ST_FAILED: return 101;
    case ST_BUSY: return 107;
    default: return (int32_t)s;
    }
}
Status c_next_status(Status s) {
    switch (s) {
    case ST_OK: return ST_BUSY;
    case ST_BUSY: return ST_FAILED;
    default: return (Status)42;
    }
}
Status c_apply_status(Status (*f)(Status), Status s) { return f(s); }
int32_t c_small(uint8_t s) { return s == 200 ? 1 : 0; }
uint8_t c_small_back(void) { return 201; }
typedef struct Tally Tally;
struct Tally { int32_t n; int32_t live; };
static Tally c_pool[2];
Tally *c_tally_new(int32_t start) {
    for (int i = 0; i < 2; ++i) {
        if (!c_pool[i].live) { c_pool[i].live = 1; c_pool[i].n = start; return &c_pool[i]; }
    }
    return NULL;
}
void c_tally_add(Tally *c, int32_t d) { c->n += d; }
int32_t c_tally_get(const Tally *c) { return c->n; }
int32_t c_tally_free(Tally *c) { int32_t was = c->live; c->live = 0; return was; }

/* H4.2c: nullable pointer fields in a C struct are one word (NULL = None): layout pinned against
   clang, both directions, by pointer and by value (24 bytes: Win64 indirect, SysV MEMORY). */
typedef struct { int32_t (*cb)(int32_t); const uint8_t *data; uint32_t n; } Hook;
uint32_t c_hook_layout(void) {
    return (uint32_t)(sizeof(Hook) * 10000 + offsetof(Hook, data) * 100 + offsetof(Hook, n));
}
static const uint8_t c_bytes[2] = {7, 9};
static int32_t c_twice(int32_t v) { return v * 2; }
int32_t c_hook_run(const Hook *h) {
    int32_t r = h->cb ? h->cb((int32_t)h->n) : -1;
    return r * 10 + (h->data ? h->data[0] : 0);
}
int32_t c_hook_value(Hook h) { return (h.cb == NULL) + (h.data == NULL) * 2 + (int32_t)h.n * 4; }
Hook c_hook_make(int32_t full) {
    Hook h = {full ? c_twice : NULL, full ? c_bytes : NULL, 5};
    return h;
}
"""

CRUX_SOURCE = """module app;
import std::memory;
c struct Pair { a: i32; b: i32; }
c struct Vec2 { x: f64; y: f64; }
c struct Big { a: i64; b: i64; c: i64; }
extern C fn c_sort(base: void*, count: c_size, size: c_size,
                   cmp: extern C fn(const void*, const void*): c_int);
extern C fn c_register(handler: extern C fn(void*, i32): c_int, context: void*);
extern C fn c_dispatch(message: i32): c_int;
extern C fn c_send(handler: extern C fn(void*, u32, u64, i64): i64, hwnd: void*, msg: u32,
                   wparam: u64, lparam: i64): i64;
extern C fn c_fold_pair(f: extern C fn(Pair): i64, a: i32, b: i32): i64;
extern C fn c_fold_vec(f: extern C fn(Vec2, f64): f64, x: f64, y: f64): f64;
extern C fn c_fold_big(f: extern C fn(i64): Big, n: i64): i64;
extern C fn c_get_mul(): extern C fn(i32, i32): i32;
extern C fn c_get_swap(): extern C fn(Pair): Pair;
extern C fn c_get_big(): extern C fn(i64, Vec2): Big;
extern C fn c_get_neg8(): extern C fn(i8): i8;
c struct Ops { f: extern C fn(i32, i32): i32; n: i32; }
extern C fn c_run_ops(o: const Ops*, x: i32): i32;
extern C fn c_get_ops(): Ops;
extern C fn c_call_ops(o: Ops, x: i32): i32;
c enum Status { ok = 0, failed = 1, busy = 7 }
c enum Small: u8 { big = 200 }
c opaque Tally;
extern C fn c_status_code(s: Status): i32;
extern C fn c_next_status(s: Status): Status;
extern C fn c_apply_status(f: extern C fn(Status): Status, s: Status): Status;
extern C fn c_small(s: Small): i32;
extern C fn c_small_back(): Small;
extern C fn c_tally_new(start: i32): Tally*?;
extern C fn c_tally_add(c: Tally*, d: i32);
extern C fn c_tally_get(c: const Tally*): i32;
extern C fn c_tally_free(c: Tally*): i32;
c struct Hook { cb: (extern C fn(i32): i32)?; data: (const u8*)?; n: u32; }
extern C fn c_hook_layout(): u32;
extern C fn c_hook_run(h: const Hook*): i32;
extern C fn c_hook_value(h: Hook): i32;
extern C fn c_hook_make(full: i32): Hook;
export C fn flip_status(s: Status): Status {
    match s {
        .ok => { return Status.failed; }
        _ => { return Status.from_raw(s.raw() + 1); }
    }
}
export C fn add3(a: i32, b: i32): i32 { return a + b + 3; }
export C fn plus3(v: i32): i32 { return v + 3; }
extern C fn c_set_opt(h: (extern C fn(void*, i32): i32)?, ctx: void*?): i32;
extern C fn c_get_ctx(): void*?;
extern C fn c_get_opt(): (extern C fn(void*, i32): i32)?;
extern C fn c_call_opt(v: i32): i32;
extern C fn c_probe(f: extern C fn(void*?): void*?): i32;
export C fn add_ctx(ctx: void*, v: i32): i32 {
    unsafe { return ctx.cast<i32>().read() + v; }
}
export C fn echo(p: void*?): void*? { return p; }

export C fn by_value(a: const void*, b: const void*): c_int {
    var x: i32 = 0;
    var y: i32 = 0;
    unsafe { x = a.cast<i32>().read(); y = b.cast<i32>().read(); }
    if (x < y) { return -1; }
    if (x > y) { return 1; }
    return 0;
}
struct Counter { total: i32; calls: i32; }
export C fn on_message(context: void*, message: i32): c_int {
    let counter = context.cast<Counter>();
    unsafe {
        var c = counter.read();
        c.total = c.total + message;
        c.calls = c.calls + 1;
        counter.write(c);
        return c.total;
    }
}
export C fn window_proc(hwnd: void*, msg: u32, wparam: u64, lparam: i64): i64 {
    if (msg == 0x0010) { return -(wparam as i64) + lparam; }
    return (msg as i64) * 1000 + (wparam as i64) - lparam;
}
export C fn fold_pair(p: Pair): i64 { return (p.a as i64) * 100 + (p.b as i64); }
export C fn fold_vec(v: Vec2, k: f64): f64 { return v.x * k + v.y; }
export C fn fill_big(n: i64): Big { return Big { a: n, b: n * 2, c: n * 3 }; }

fn main(): i32 {
    var values: i32[6] = [5, -3, 9, 0, 2, -7];
    unsafe { c_sort((&raw mut values[0]).cast<void>(), 6, 4, by_value); }
    if (values[0] != -7 || values[1] != -3 || values[2] != 0 || values[5] != 9) { return 1; }

    var counter = Counter { total: 0, calls: 0 };
    unsafe { c_register(on_message, (&raw mut counter).cast<void>()); }
    var last: c_int = 0;
    unsafe { c_dispatch(40); last = c_dispatch(2); }
    if (last != 42 || counter.total != 42 || counter.calls != 2) { return 2; }

    var r: i64 = 0;
    unsafe { r = c_send(window_proc, (&raw mut counter).cast<void>(), 0x0100, 7, 3); }
    if (r != 256004) { return 3; }
    unsafe { r = c_send(window_proc, (&raw mut counter).cast<void>(), 0x0010, 5, 11); }
    if (r != 6) { return 4; }

    unsafe { r = c_fold_pair(fold_pair, 4, -2); }
    if (r != 398) { return 5; }
    var d: f64 = 0.0;
    unsafe { d = c_fold_vec(fold_vec, 3.0, 0.25); }
    if (d != 1.75) { return 6; }
    unsafe { r = c_fold_big(fill_big, 5); }
    if (r != 30) { return 7; }

    var m: i32 = 0;
    unsafe { let mul = c_get_mul(); m = mul(6, 7); }
    if (m != 42) { return 8; }
    var p = Pair { a: 1, b: 2 };
    unsafe { let swap = c_get_swap(); p = swap(p); }
    if (p.a != 2 || p.b != 1) { return 9; }
    var b = Big { a: 0, b: 0, c: 0 };
    unsafe { let big = c_get_big(); b = big(9, Vec2 { x: 4.0, y: -6.0 }); }
    if (b.a != 9 || b.b != 4 || b.c != -6) { return 10; }
    var n: i8 = 0;
    unsafe { let neg = c_get_neg8(); n = neg(-128 + 1); }
    if (n != 127) { return 11; }

    // A Crux export called through a pointer from Crux (same C convention).
    let own_fold: extern C fn(Pair): i64 = fold_pair;
    unsafe { r = own_fold(Pair { a: 1, b: 1 }); }
    if (r != 101) { return 12; }
    let opt: (extern C fn(i64): Big)? = fill_big;
    if let fill = opt { unsafe { r = fill(1).c; } }
    if (r != 3) { return 13; }

    // Callback fields: Crux-made struct read by C (pointer and by value), C-made struct called by Crux.
    let mine = Ops { f: add3, n: 10 };
    var q: i32 = 0;
    unsafe { q = c_run_ops(&raw mine, 4); }
    if (q != 17) { return 14; }
    unsafe { q = c_call_ops(mine, 5); }
    if (q != 18) { return 15; }
    unsafe { let theirs = c_get_ops(); q = (theirs.f)(7, theirs.n); }
    if (q != 42) { return 16; }

    // Nullable boundary: None crosses as NULL, NULL comes back as None, Some keeps the address.
    var k: i32 = 0;
    unsafe { k = c_set_opt(null, null); }
    if (k != 0) { return 17; }
    unsafe { k = c_call_opt(1); }
    if (k != -1) { return 18; }
    var none_back = false;
    unsafe { none_back = c_get_ctx() == null && c_get_opt() == null; }
    if (!none_back) { return 19; }
    var base: i32 = 40;
    let ctx: void*? = (&raw mut base).cast<void>();
    let handler: (extern C fn(void*, i32): i32)? = add_ctx;
    unsafe { k = c_set_opt(handler, ctx); }
    if (k != 11) { return 20; }
    unsafe { k = c_call_opt(2); }
    if (k != 42) { return 21; }
    var round = 0;
    unsafe {
        if let back = c_get_ctx() { round = back.cast<i32>().read(); }
        if let h = c_get_opt() {
            if let raw = ctx { round = round + h(raw, 1); }
        }
    }
    if (round != 81) { return 22; }
    unsafe { k = c_probe(echo); }
    if (k != 3) { return 23; }
    // R6a.7 slice 3: c enum by value both ways, opaque handle round trip.
    unsafe { k = c_status_code(Status.busy) + c_status_code(Status.from_raw(5)); }
    if (k != 112) { return 24; }
    var st = Status.ok;
    unsafe { st = c_next_status(Status.ok); }
    if (st != Status.busy) { return 25; }
    unsafe { st = c_next_status(Status.failed); }
    if (st.raw() != 42) { return 26; }
    unsafe { k = c_small(Small.big); }
    if (k != 1) { return 27; }
    var sb = Small.big;
    unsafe { sb = c_small_back(); }
    if (sb.raw() != 201) { return 28; }
    unsafe { st = c_apply_status(flip_status, Status.busy); }
    if (st.raw() != 8) { return 29; }
    unsafe { st = c_apply_status(flip_status, Status.ok); }
    if (st != Status.failed) { return 30; }
    k = 0;
    unsafe {
        if let c = c_tally_new(40) {
            c_tally_add(c, 2);
            k = c_tally_get(c) + c_tally_free(c);
        }
    }
    if (k != 43) { return 31; }
    // H4.2c: nullable pointer fields = one word each, NULL = None, as clang lays them out.
    unsafe { k = c_hook_layout() as i32; }
    if (k != 240816 || memory::size_of<Hook>() != 24) { return 32; }
    var bytes: u8[1] = [3];
    let full = Hook { cb: plus3, data: &raw bytes[0], n: 4 };
    let empty = Hook { cb: null, data: null, n: 6 };
    unsafe { k = c_hook_run(&raw full) * 1000 + c_hook_run(&raw empty); }
    if (k != 73000 - 10) { return 33; }
    unsafe { k = c_hook_value(full) * 100 + c_hook_value(empty); }
    if (k != 1600 + 27) { return 34; }
    var seen = 0;
    unsafe {
        let made = c_hook_make(1);
        if let f = made.cb { seen = f(20); }
        if let d = made.data { seen = seen + d.read() as i32; }
        let none = c_hook_make(0);
        if (none.cb == null && none.data == null && none.n == 5) { seen = seen + 100; }
    }
    if (seen != 147) { return 35; }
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
    lib = work / "vendor" / "ccb"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "ccb-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("ccb-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=ccb"
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"twin-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} callbacks run both directions (exit 0, else failing check index)",
               ran.returncode == 0, f"exit {ran.returncode}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c callback twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
