"""ctest c-struct-twins (R6a.6, r6a-os-interop.md Steps 6, spec 14): `c struct` / `c union` by value
and `i128` / `u128` across the C boundary, both directions, against clang-compiled C at O0 and O2.

Usage: python -I tests/interop_twins/test_c_structs.py <cruxc> <work_dir> [<crux-c-abi-probe>]

The shape matrix is generated (SHAPES below): byte arrays of every size 1-40, int / float mixes,
nested records and arrays of records, unions, packed, bitfield and aligned records. Per shape the
C side defines c_sum / c_make / c_echo / c_mix and Crux exports x_sum / x_make / x_echo / x_mix;
`mix` takes five arguments (records past the fourth register slot land on the stack). Crux's
`main` checks the c_* calls, the C function `c_drive` checks the x_* exports; a failing check
returns its index. The IR check compares every signature's shape (parameter / result types,
`sret`, `byval`, extension attributes) with `clang -S -emit-llvm` of the same prototypes.
CONTEXT_SHAPES (one 4-byte Coerce record, one 24-byte Indirect record) also run C calls in every
expression position: field read on a call result, assignment into an existing var, nested calls, a
C result as a native fn argument or inside a native struct literal, and `defer c_fn(c_fn(rec))`.
`e5` / `e6` / `f7` (five / six integer or seven double scalars before the record) exhaust the
SysV registers: the record moves to the stack whole (byval, or `iN` once no INTEGER register is
left) and a scalar after it still takes the register left over. A failing check calls `c_fail`,
which prints its index (Linux exit status keeps 8 bits).
The run leg is the host's convention (Win64 on Windows, SysV on Linux under G4). With the probe
(crux-c-abi-probe) every target's signatures (3 x86_64 + 3 arm64) are also compared with
`clang --target=<triple> -S -emit-llvm`, so the SysV and AAPCS64 IR is checked on any host;
ARM_SHAPES adds AArch64-only records (f16 / bf16 / Simd HFA / HVA and near misses) to that
IR leg. No AArch64 run leg yet (no runner on the hosts; hardening-debt R6a.6 slice 3).
"""
import os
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
failures = []

# Crux scalar -> (C type, bits, is_float, signed).
SCALAR = {
    "u8": ("unsigned char", 8, False, False), "i8": ("signed char", 8, False, True),
    "u16": ("unsigned short", 16, False, False), "i16": ("short", 16, False, True),
    "u32": ("unsigned int", 32, False, False), "i32": ("int", 32, False, True),
    "u64": ("unsigned long long", 64, False, False), "i64": ("long long", 64, False, True),
    "f32": ("float", 32, True, True), "f64": ("double", 64, True, True),
    "i128": ("__int128", 128, False, True),
    # A raw pointer leaf (HX1.5): Crux `u8*` made by memory::without_provenance, read by addr().
    "ptr": ("unsigned char*", 64, False, False),
}
# Extra scalar parameters of the register-exhaustion functions: (C type, Crux type, values).
EXHAUST = {
    "e5": ("unsigned long long", "u64", [1, 2, 3, 4, 5]),
    "e6": ("unsigned long long", "u64", [1, 2, 3, 4, 5, 6]),
    "f7": ("double", "f64", [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0]),
}
TAIL = {"e5": 2, "e6": None, "f7": 2.0}  # a scalar after the record (None = none)


# A field: (name, type, opts). type = scalar name, ("arr", elem, n) or record name.
# opts: bits=W (bitfield), align=N (field alignment).
def F(name, ty, **opts):
    return (name, ty, opts)


def shapes():
    """(name, kind, fields, record opts): kind 'struct' | 'union'; opts packed=1, align=N."""
    out = [(f"B{n}", "struct", [F("b", ("arr", "u8", n))], {}) for n in range(1, 41)]
    out += [
        ("I1", "struct", [F("a", "i8")], {}),
        ("I2", "struct", [F("a", "i16")], {}),
        ("I4", "struct", [F("a", "i32")], {}),
        ("I8", "struct", [F("a", "i64")], {}),
        ("Fl", "struct", [F("a", "f32")], {}),
        ("Db", "struct", [F("a", "f64")], {}),
        ("FF", "struct", [F("a", "f32"), F("b", "f32")], {}),
        ("IF", "struct", [F("a", "i32"), F("b", "f32")], {}),
        ("DI", "struct", [F("a", "f64"), F("b", "i32")], {}),
        ("III", "struct", [F("a", "i32"), F("b", "i32"), F("c", "i32")], {}),
        ("DD", "struct", [F("a", "f64"), F("b", "f64")], {}),
        ("LLL", "struct", [F("a", "i64"), F("b", "i64"), F("c", "i64")], {}),
        ("FFF", "struct", [F("a", "f32"), F("b", "f32"), F("c", "f32")], {}),
        ("S6", "struct", [F("a", "i16"), F("b", "i16"), F("c", "u16")], {}),
        ("CI", "struct", [F("a", "u8"), F("b", "u32")], {}),
        ("Mx", "struct", [F("a", "f64"), F("b", "i32"), F("c", ("arr", "u8", 3)),
                          F("d", ("arr", "f32", 5)), F("e", "u16")], {}),
        ("In", "struct", [F("x", "i8"), F("y", "u8")], {}),
        ("Ne", "struct", [F("a", "In"), F("b", ("arr", "u8", 2))], {}),
        ("NF", "struct", [F("p", "FF"), F("q", "FF")], {}),
        ("AR", "struct", [F("s", ("arr", "In", 3))], {}),
        ("U4", "union", [F("i", "u32"), F("f", "f32")], {}),
        ("U8", "union", [F("d", "f64"), F("b", ("arr", "u8", 3))], {}),
        ("U3", "union", [F("b", ("arr", "u8", 3)), F("c", "u8")], {}),
        ("U16", "union", [F("a", "u64"), F("b", ("arr", "u8", 9))], {}),
        ("SU", "struct", [F("u", "U4"), F("k", "u16")], {}),
        ("P5", "struct", [F("a", "u8"), F("b", "u32")], {"packed": 1}),
        ("P8", "struct", [F("a", "u8"), F("b", "u16"), F("c", "u8"), F("d", "u32")],
         {"packed": 1}),
        ("P3", "struct", [F("a", "u16"), F("b", "u8")], {"packed": 1}),
        ("T4", "struct", [F("a", "u32", bits=3), F("b", "u32", bits=5), F("c", "u32", bits=20)],
         {}),
        ("T8", "struct", [F("a", "u64", bits=40), F("b", "u64", bits=10)], {}),
        ("T2", "struct", [F("a", "u8", bits=3), F("b", "u8", bits=4), F("c", "u8")], {}),
        ("A16", "struct", [F("a", "u32", align=16)], {}),
        ("A8", "struct", [F("a", "u16", align=8)], {}),
        # R6a.6b SysV classing: float + int in one eightbyte (INTEGER), float / double / pair
        # parts, a union typed by its best-aligned member, i128 fields, an 8-byte-unit bitfield.
        ("FB", "struct", [F("a", "f32"), F("b", "u8")], {}),
        ("FD", "struct", [F("a", "f32"), F("b", "f64")], {}),
        ("DF", "struct", [F("a", "f64"), F("b", "f32")], {}),
        ("LFF", "struct", [F("a", "i64"), F("b", "f32"), F("c", "f32")], {}),
        ("FFI", "struct", [F("a", "f32"), F("b", "f32"), F("c", "i32")], {}),
        ("UFD", "union", [F("f", "f32"), F("d", "f64")], {}),
        ("U12", "union", [F("a", ("arr", "u32", 3)), F("f", "f32")], {}),
        ("W", "struct", [F("a", "i128")], {}),
        ("WL", "struct", [F("a", "i128"), F("b", "u8")], {}),
        ("T1", "struct", [F("a", "u64", bits=3)], {}),
        ("PD", "struct", [F("a", "u8"), F("b", "f64")], {"packed": 1}),
        # HX1.5 (L611): pointer fields, f32 next to bitfields, 2-D arrays, unions holding i128.
        ("PI", "struct", [F("p", "ptr"), F("a", "i32")], {}),
        ("PPP", "struct", [F("p", "ptr"), F("q", "ptr"), F("r", "ptr")], {}),
        ("FP", "struct", [F("f", "f32"), F("p", "ptr")], {}),
        ("FBt", "struct", [F("f", "f32"), F("a", "u32", bits=5), F("b", "u32", bits=7)], {}),
        ("BtF", "struct", [F("a", "u16", bits=3), F("b", "u16", bits=9), F("f", "f32")], {}),
        ("A2", "struct", [F("m", ("arr", ("arr", "u16", 3), 2))], {}),
        ("A2F", "struct", [F("m", ("arr", ("arr", "f32", 2), 2))], {}),
        ("A2D", "struct", [F("m", ("arr", ("arr", "f64", 1), 2)), F("k", "u8")], {}),
        ("UW", "union", [F("w", "i128"), F("d", "f64")], {}),
        ("UWd", "union", [F("d", "f64"), F("w", "i128")], {}),
        ("SW", "struct", [F("u", "UW")], {}),
        # RF2.d.4 (F-033 follow-up): a struct holding a `c union` by value across extern C /
        # export C: Rhift's repro (16 B: Win64 Indirect, SysV two INTEGER eightbytes) and a
        # D3D12_RESOURCE_BARRIER-like 32 B record (header + union of pointer records).
        ("UL", "union", [F("a", "u64"), F("b", "u64")], {}),
        ("SUL", "struct", [F("kind", "u32"), F("flags", "u32"), F("inner", "UL")], {}),
        ("TB", "struct", [F("p", "ptr"), F("a", "u32"), F("b", "u32")], {}),
        ("UBr", "union", [F("t", "TB"), F("x", "PPP")], {}),
        ("SBr", "struct", [F("kind", "u32"), F("flags", "u32"), F("u", "UBr")], {}),
    ]
    return out


SHAPES = shapes()
CONTEXT_SHAPES = ("B4", "LLL")  # Win64: 4 bytes -> Coerce(i32); 24 bytes -> Indirect
RECORDS = {name: (kind, fields, opts) for name, kind, fields, opts in SHAPES}


def leaves(record, prefix):
    """(access path, scalar type, bits limit) for each leaf a value is written to."""
    kind, fields, _ = RECORDS[record]
    if kind == "union":
        fields = fields[:1]  # initialization names one member; only it is read back
    out = []
    for name, ty, opts in fields:
        path = f"{prefix}.{name}"
        out += field_leaves(path, ty, opts.get("bits"))
    return out


def field_leaves(path, ty, bits=None):
    if isinstance(ty, tuple):
        out = []
        for i in range(ty[2]):
            out += field_leaves(f"{path}[{i}]", ty[1])
        return out
    if ty in RECORDS:
        return leaves(ty, path)
    return [(path, ty, bits)]


def leaf_value(index, ty, bits, salt):
    _, width, is_float, signed = SCALAR[ty]
    if is_float:
        return float((index * 3 + salt) % 50 + 1)
    width = bits or width
    limit = (1 << (width - 1 if signed and not bits else width)) - 1
    return (index * 37 + 11 + salt * 5) % limit + 1


def lit(v, ty, lang):
    if ty == "ptr":
        return f"(unsigned char*){v}ULL" if lang == "c" else f"memory::without_provenance<u8>({v})"
    if SCALAR[ty][2]:
        return f"{v:.1f}" + ("f" if lang == "c" and ty == "f32" else "")
    return str(v)


def literal(record, values, lang):
    """A literal of `record` with leaf values from the iterator `values`."""
    kind, fields, _ = RECORDS[record]
    if kind == "union":
        fields = fields[:1]
    parts = []
    for name, ty, _opts in fields:
        body = field_literal(ty, values, lang)
        parts.append(f".{name} = {body}" if lang == "c" else f"{name}: {body}")
    return "{ " + ", ".join(parts) + " }"


def field_literal(ty, values, lang):
    if isinstance(ty, tuple):
        items = [field_literal(ty[1], values, lang) for _ in range(ty[2])]
        return ("{ " + ", ".join(items) + " }") if lang == "c" else "[" + ", ".join(items) + "]"
    if ty in RECORDS:
        return literal(ty, values, lang)
    v, t = next(values)
    return lit(v, t, lang)


def plan(record, salt):
    rows = leaves(record, "x")
    vals = [(leaf_value(i, t, b, salt), t) for i, (_, t, b) in enumerate(rows)]
    checksum = sum(int(v) * (i + 1) for i, (v, _) in enumerate(vals))
    return rows, vals, checksum


def has_union(ty):
    if isinstance(ty, tuple):
        return has_union(ty[1])
    if ty not in RECORDS:
        return False
    kind, fields, _ = RECORDS[ty]
    return kind == "union" or any(has_union(t) for _, t, _ in fields)


def crux_type(ty):
    if isinstance(ty, tuple):
        return f"{crux_type(ty[1])}[{ty[2]}]"  # u16[3][2] = 2 rows of u16[3]
    return "u8*" if ty == "ptr" else ty


def has_ptr(ty):
    if isinstance(ty, tuple):
        return has_ptr(ty[1])
    if ty in RECORDS:
        return any(has_ptr(t) for _, t, _ in RECORDS[ty][1])
    return ty == "ptr"


def c_decl(name, ty, bits, align):
    pre = f"_Alignas({align}) " if align else ""
    dims = ""
    while isinstance(ty, tuple):  # C names the outer length first: m[2][3]
        dims += f"[{ty[2]}]"
        ty = ty[1]
    if dims:
        return f"{pre}{c_type(ty)} {name}{dims};"
    return f"{pre}{c_type(ty)} {name}{f' : {bits}' if bits else ''};"


def c_type(ty):
    return ty if ty in RECORDS else SCALAR[ty][0]


def crux_records():
    out = []
    for name, kind, fields, opts in SHAPES:
        attrs = "@layout::packed " if opts.get("packed") else ""
        body = []
        for fname, ty, fo in fields:
            a = (f"@layout::bits({fo['bits']}) " if "bits" in fo else "") + \
                (f"@layout::align({fo['align']}) " if "align" in fo else "")
            body.append(f"{a}{fname}: {crux_type(ty)};")
        out.append(f"{attrs}c {kind} {name} {{ " + " ".join(body) + " }")
    return out


def c_records():
    out = []
    for name, kind, fields, opts in SHAPES:
        body = " ".join(c_decl(f, t, o.get("bits"), o.get("align")) for f, t, o in fields)
        rec = f"typedef {kind} {name} {{ {body} }} {name};"
        out.append(f"#pragma pack(push, 1)\n{rec}\n#pragma pack(pop)" if opts.get("packed")
                   else rec)
    return out


def crux_sum(rows):
    terms = [f"({p}{'.addr()' if t == 'ptr' else ''} as u64) * {i + 1}"
             for i, (p, t, _) in enumerate(rows)]
    return " + ".join(terms)


def c_sum(rows):
    return " + ".join(f"(unsigned long long){p} * {i + 1}ULL" for i, (p, _, _) in enumerate(rows))


def compare(rows, vals, var, lang):
    conds = []
    for (p, t, _), (v, _) in zip(rows, vals):
        if t == "ptr" and lang == "crux":
            conds.append(f"{var}{p[1:]}.addr() != {v}")
        else:
            conds.append(f"{var}{p[1:]} != {lit(v, t, lang)}")
    return " || ".join(conds)


def exhaust_args(stem, v, lang):
    _ct, ty, args = EXHAUST[stem]
    parts = [lit(a, ty, lang) for a in args] + [v]
    if TAIL[stem] is not None:
        parts.append(lit(TAIL[stem], ty, lang))
    return ", ".join(parts)


def exhaust_want(stem, checksum):
    _ct, _ty, args = EXHAUST[stem]
    tail = TAIL[stem]
    return int(sum(args)) + checksum * 3 + (int(tail) * 5 if tail is not None else 0)


def crux_source():
    lines = ["module app;", "import std::memory;"] + crux_records()
    lines.append("extern C fn c_drive(): i32;")
    lines.append("extern C fn c_get_sink(): u64;")
    lines.append("extern C fn c_fail(code: i32): i32;")
    lines.append("extern C fn c_wmul(a: i128, k: i64): i128;")
    lines.append("extern C fn c_umix(b: u128): u128;")
    lines.append("export C fn x_wmul(a: i128, k: i64): i128 { return a * (k as i128); }")
    lines.append("export C fn x_umix(b: u128): u128 { return b ^ ((1 as u128) << 127); }")
    lines.append("extern C fn c_wide(a: i128, b: u128, c: i64): u64;")
    lines.append("export C fn x_wide(a: i128, b: u128, c: i64): u64 {"
                 " return (((a >> 64) & 0xffffffffffffffff) as u64) ^ ((b & 0xffffffffffffffff) as u64)"
                 " ^ ((b >> 64) as u64) ^ (c as u64); }")
    main = []
    code = 0
    for salt, (name, *_r) in enumerate(SHAPES):
        rows, vals, checksum = plan(name, salt)
        u = has_union(name)
        lines.append(f"extern C fn c_sum_{name}(x: {name}): u64;")
        lines.append(f"extern C fn c_make_{name}(): {name};")
        lines.append(f"extern C fn c_echo_{name}(x: {name}): {name};")
        lines.append(f"extern C fn c_mix_{name}(a: u8, x: {name}, d: f64, y: {name}, "
                     f"z: {name}): u64;")
        body = crux_sum(rows)
        wrap = (lambda s: f"unsafe {{ {s} }}") if u else (lambda s: s)
        lines.append(f"export C fn x_sum_{name}(x: {name}): u64 {{ "
                     + wrap(f"return {body};") + " }")
        made = f"return {literal(name, iter(vals), 'crux')};"
        lines.append(f"export C fn x_make_{name}(): {name} {{ "
                     + (f"unsafe {{ {made} }}" if has_ptr(name) else made) + " }")
        lines.append(f"export C fn x_echo_{name}(x: {name}): {name} {{ return x; }}")
        lines.append(f"export C fn x_mix_{name}(a: u8, x: {name}, d: f64, y: {name}, "
                     f"z: {name}): u64 {{ return (a as u64) + (d as u64) + x_sum_{name}(x) "
                     f"+ x_sum_{name}(y) * 3 + x_sum_{name}(z) * 7; }}")
        for stem, (_ct, ty, args) in EXHAUST.items():
            params = ", ".join(f"p{i}: {ty}" for i in range(len(args)))
            tail = f", t: {ty}" if TAIL[stem] is not None else ""
            lines.append(f"extern C fn c_{stem}_{name}({params}, x: {name}{tail}): u64;")
            total = " + ".join(f"(p{i} as u64)" for i in range(len(args)))
            tail_sum = " + (t as u64) * 5" if TAIL[stem] is not None else ""
            lines.append(f"export C fn x_{stem}_{name}({params}, x: {name}{tail}): u64 {{ "
                         f"return {total} + x_sum_{name}(x) * 3{tail_sum}; }}")
        if name in CONTEXT_SHAPES:
            lines += context_decls(name, rows)
        v = f"v_{name}"
        main.append(f"        let {v}: {name} = {literal(name, iter(vals), 'crux')};")
        code += 1
        main.append(f"        if (c_sum_{name}({v}) != {checksum}) {{ return c_fail({code}); }}")
        code += 1
        main.append(f"        let m_{name} = c_make_{name}();")
        main.append(f"        if ({compare(rows, vals, 'm_' + name, 'crux')}) {{ return c_fail({code}); }}")
        code += 1
        main.append(f"        let e_{name} = c_echo_{name}({v});")
        main.append(f"        if ({compare(rows, vals, 'e_' + name, 'crux')}) {{ return c_fail({code}); }}")
        code += 1
        main.append(f"        if (c_mix_{name}(9, {v}, 4.0, {v}, {v}) != {13 + checksum * 11}) "
                    f"{{ return c_fail({code}); }}")
        for stem in EXHAUST:
            code += 1
            main.append(f"        if (c_{stem}_{name}({exhaust_args(stem, v, 'crux')}) != "
                        f"{exhaust_want(stem, checksum)}) {{ return c_fail({code}); }}")
    lines.append("fn main(): i32 {")
    lines.append("    unsafe {")
    lines += main
    for salt, (name, *_r) in enumerate(SHAPES):
        if name in CONTEXT_SHAPES:
            lines += context_checks(name, *plan(name, salt))
    big = (1 << 100) + 5
    lines.append(f"        if (c_wide(-{big}, {big + 7}, 3) != {wide(-big, big + 7, 3)}) "
                 "{ return c_fail(9000); }")
    lines.append(f"        if (c_wmul(-{big}, 3) != -{big * 3}) {{ return c_fail(9001); }}")
    lines.append(f"        if (c_umix({big}) != {big ^ (1 << 127)}) {{ return c_fail(9002); }}")
    lines.append("        let failed = c_drive();")
    lines.append("        if (failed != 0) { return c_fail(10000 + failed); }")
    lines.append("    }")
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def context_decls(name, rows):
    """Crux helpers for the call-context checks: a native struct holding a C record, a native fn
    taking one, and a fn that defers a nested C call."""
    return [
        f"extern C fn c_sink_{name}(x: {name}): u64;",
        f"struct W_{name} {{ r: {name}; k: i32; }}",
        f"fn n_sum_{name}(x: {name}): u64 {{ return {crux_sum(rows)}; }}",
        f"fn run_defer_{name}(v: {name}) {{ unsafe {{ defer c_sink_{name}(c_echo_{name}(v)); }} }}",
    ]


def context_checks(name, rows, vals, checksum):
    """Main-body checks (inside `unsafe`) with C calls in non-initializer positions."""
    v = f"v_{name}"
    out = [f"        {{ let {v}: {name} = {literal(name, iter(vals), 'crux')};"]
    code = [20000 + 10 * [n for n, *_ in SHAPES].index(name)]

    def check(cond):
        code[0] += 1
        out.append(f"        if ({cond}) {{ return c_fail({code[0]}); }}")

    first = rows[0][0][1:]
    want = lit(vals[0][0], rows[0][1], "crux")
    check(f"c_echo_{name}({v}){first} != {want}")
    check(f"c_make_{name}(){first} != {want}")
    out.append(f"        var a_{name} = {v};")
    out.append(f"        a_{name} = c_echo_{name}(a_{name});")
    check(compare(rows, vals, f"a_{name}", "crux"))
    out.append(f"        let n_{name} = c_echo_{name}(c_echo_{name}({v}));")
    check(compare(rows, vals, f"n_{name}", "crux"))
    check(f"n_sum_{name}(c_echo_{name}({v})) != {checksum}")
    check(f"c_sum_{name}(c_echo_{name}(c_make_{name}())) != {checksum}")
    out.append(f"        let w_{name} = W_{name} {{ r: c_echo_{name}({v}), k: 7 }};")
    check(compare(rows, vals, f"w_{name}.r", "crux") + f" || w_{name}.k != 7")
    out.append(f"        run_defer_{name}({v});")
    check(f"c_get_sink() != {checksum ^ 0x5a5a}")
    out.append("        }")
    return out


def wide(a, b, c):
    m = (1 << 64) - 1
    return ((a >> 64) & m) ^ (b & m) ^ ((b >> 64) & m) ^ (c & m)


def c_source():
    lines = c_records()
    lines.append("typedef unsigned long long u64;")
    lines.append("u64 c_wide(__int128 a, unsigned __int128 b, long long c) {"
                 " return (u64)(a >> 64) ^ (u64)b ^ (u64)(b >> 64) ^ (u64)c; }")
    lines.append("u64 x_wide(__int128 a, unsigned __int128 b, long long c);")
    lines.append("static u64 c_sink;")
    lines.append("int printf(const char *, ...);")
    lines.append("int c_fail(int code) { printf(\"FAILED CHECK %d\\n\", code); return 1; }")
    lines.append("__int128 c_wmul(__int128 a, long long k) { return a * k; }")
    lines.append("unsigned __int128 c_umix(unsigned __int128 b) {"
                 " return b ^ ((unsigned __int128)1 << 127); }")
    lines.append("__int128 x_wmul(__int128 a, long long k);")
    lines.append("unsigned __int128 x_umix(unsigned __int128 b);")
    lines.append("u64 c_get_sink(void) { return c_sink; }")
    drive = []
    code = 0
    for salt, (name, *_r) in enumerate(SHAPES):
        rows, vals, checksum = plan(name, salt)
        lines.append(f"u64 c_sum_{name}({name} x) {{ return {c_sum(rows)}; }}")
        lines.append(f"{name} c_make_{name}(void) {{ {name} v = "
                     f"{literal(name, iter(vals), 'c')}; return v; }}")
        lines.append(f"{name} c_echo_{name}({name} x) {{ return x; }}")
        lines.append(f"u64 c_mix_{name}(unsigned char a, {name} x, double d, {name} y, "
                     f"{name} z) {{ return a + (u64)d + c_sum_{name}(x) + c_sum_{name}(y) * 3 "
                     f"+ c_sum_{name}(z) * 7; }}")
        for stem, (ct, _ty, args) in EXHAUST.items():
            params = ", ".join(f"{ct} p{i}" for i in range(len(args)))
            tail = f", {ct} t" if TAIL[stem] is not None else ""
            total = " + ".join(f"(u64)p{i}" for i in range(len(args)))
            tail_sum = " + (u64)t * 5" if TAIL[stem] is not None else ""
            proto = f"u64 c_{stem}_{name}({params}, {name} x{tail})"
            lines.append(f"{proto} {{ return {total} + c_sum_{name}(x) * 3{tail_sum}; }}")
            lines.append(f"u64 x_{stem}_{name}({params}, {name} x{tail});")
        if name in CONTEXT_SHAPES:
            lines.append(f"u64 c_sink_{name}({name} x) {{ c_sink = c_sum_{name}(x) ^ 0x5a5aULL; "
                         f"return c_sink; }}")
        lines.append(f"u64 x_sum_{name}({name} x);")
        lines.append(f"{name} x_make_{name}(void);")
        lines.append(f"{name} x_echo_{name}({name} x);")
        lines.append(f"u64 x_mix_{name}(unsigned char a, {name} x, double d, {name} y, "
                     f"{name} z);")
        v = f"v_{name}"
        drive.append(f"    {{ {name} {v} = {literal(name, iter(vals), 'c')};")
        code += 1
        drive.append(f"    if (x_sum_{name}({v}) != {checksum}ULL) return {code};")
        code += 1
        drive.append(f"    {{ {name} m = x_make_{name}(); "
                     f"if ({compare(rows, vals, 'm', 'c')}) return {code}; }}")
        code += 1
        drive.append(f"    {{ {name} e = x_echo_{name}({v}); "
                     f"if ({compare(rows, vals, 'e', 'c')}) return {code}; }}")
        code += 1
        drive.append(f"    if (x_mix_{name}(9, {v}, 4.0, {v}, {v}) != {13 + checksum * 11}ULL) "
                     f"return {code};")
        for stem in EXHAUST:
            code += 1
            drive.append(f"    if (x_{stem}_{name}({exhaust_args(stem, v, 'c')}) != "
                         f"{exhaust_want(stem, checksum)}ULL) return {code};")
        drive.append("    }")
    big = (1 << 100) + 5
    lines.append("int c_drive(void) {")
    lines.append(f"    __int128 big = ((__int128)1 << 100) + 5;")
    lines.append(f"    if (x_wide(-big, (unsigned __int128)big + 7, 3) != "
                 f"{wide(-big, big + 7, 3)}ULL) return 9000;")
    lines.append(f"    if (x_wmul(-big, 3) != -big * 3) return 9001;")
    lines.append(f"    if (x_umix((unsigned __int128)big) != ((unsigned __int128)big ^ "
                 f"((unsigned __int128)1 << 127))) return 9002;")
    lines += drive
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def expect(name, condition, detail=""):
    if not condition:
        print("FAIL " + name)
        failures.append(name)
        if detail:
            print(detail[-4000:])
    return condition



TOKEN = re.compile(r"\{[^}]*\}|<[^>]*>|\[[^\]]*\]|\S+")
SKIP = ("dso_local", "noundef", "internal", "hidden", "dllexport", "dllimport", "zeroext",
        "signext", "external", "local_unnamed_addr")
X86_TARGETS = ("windows-x64", "linux-x64", "macos-x64")
ARM_TARGETS = ("linux-arm64", "macos-arm64", "windows-arm64")
TYPEDEF = re.compile(r"^(%[\w.$\"]+) = type (\{.*\})\s*$", re.M)


def split_top(text):
    parts, depth, cur = [], 0, ""
    for ch in text:
        depth += ch in "({[<"
        depth -= ch in ")}]>"
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur.strip())
    return parts


def flat(ty, defs):
    """The leaf types of an IR struct (named ones resolved, arrays inside expanded): clang
    returns an AArch64 HFA as its named record, Crux as the literal `{ base.. }`; the
    registers are the leaves either way."""
    ty = ty.strip()
    if ty in defs:
        return flat(defs[ty], defs)
    if ty.startswith("{"):
        return [leaf for part in split_top(ty[1:-1]) for leaf in flat(part, defs)]
    m = re.match(r"\[(\d+) x (.*)\]$", ty)
    if m:
        return flat(m.group(2), defs) * int(m.group(1))
    return [ty]


def shape(header, defs=None):
    """`define|declare [attrs] T @name(params)` -> (result type, [(param type, attrs)]).
    Attributes compared: sret, signext, zeroext, alignstack, and byval with its alignment.
    A struct result compares by its leaves (see flat)."""
    m = re.match(r"(?:define|declare)\s+(.*?)\s*@\"?([\w$]+)\"?\((.*)\)", header)
    if not m:
        return None
    result_words = [w for w in TOKEN.findall(m.group(1)) if w not in SKIP]
    result = result_words[-1] if result_words else "?"
    if result.startswith(("{", "%")):
        result = "{ " + ", ".join(flat(result, defs or {})) + " }"
    params = []
    depth = 0
    cur = ""
    for ch in m.group(3):
        depth += ch in "({<"
        depth -= ch in ")}>"
        if ch == "," and depth == 0:
            params.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        params.append(cur)
    out = []
    for p in params:
        p = p.strip()
        attrs = re.findall(r"\b(sret|signext|zeroext|alignstack\(\d+\))", p)
        byval = re.search(r"\bbyval\([^)]*\)\s+align (\d+)", p)
        if byval:
            attrs.append("byval align " + byval.group(1))
        out.append((TOKEN.findall(p)[0], tuple(attrs)))
    return result, out


def headers(ir, kind):
    found = {}
    defs = {m.group(1): m.group(2) for m in TYPEDEF.finditer(ir)}
    for line in ir.splitlines():
        m = re.match(rf"{kind}\b[^@]*@\"?([\w$]+)\"?\(", line)
        if m:
            found[m.group(1)] = shape(line, defs)
    return found


def compare_ir(label, ir, c_defs, c_decls, require_decls, names=None):
    defs, decls = headers(ir, "define"), headers(ir, "declare")
    if names is None:
        names = [f"{stem}_{n}" for n, *_ in SHAPES
                 for stem in ("sum", "make", "echo", "mix", *EXHAUST)] + ["wide", "wmul", "umix"]
    for name in names:
        x = f"x_{name}"
        expect(f"{label} {x} shape matches clang",
               x in defs and defs.get(x) == c_decls.get(x),
               f"crux {defs.get(x)} clang {c_decls.get(x)}")
        c = f"c_{name}"
        if c in decls or require_decls:
            expect(f"{label} {c} shape matches clang",
                   c in decls and decls.get(c) == c_defs.get(c),
                   f"crux {decls.get(c)} clang {c_defs.get(c)}")


def refusals(cruxc, work):
    """Every target has a record rule (R6a.6c AArch64); an f16 / bf16 record is AArch64 only
    (HFA rule), x86_64 refuses it by value, never guesses (E0609)."""
    src = work / "refuse.cx"
    src.write_text("module app;\nc struct P { a: i32; b: i32; }\n"
                   "extern C fn f(p: P): i32;\nextern C fn g(): P;\n"
                   "extern C fn w(): i128;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    half = work / "half.cx"
    half.write_text("module app;\nc struct H { a: f16; b: f16; }\n"
                    "extern C fn h(x: H): H;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    simd = work / "simd.cx"
    simd.write_text("module app;\nc struct V { a: Simd<f32, 4>; }\n"
                    "export C fn v(x: V): V { return x; }\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8")
    for target in X86_TARGETS + ARM_TARGETS:
        r = subprocess.run([str(cruxc), "check", str(src), "--target", target],
                           capture_output=True, text=True, timeout=120)
        expect(f"{target} accepts records and an i128 result by value", r.returncode == 0,
               r.stdout + r.stderr)
        r = subprocess.run([str(cruxc), "check", str(half), "--target", target],
                           capture_output=True, text=True, timeout=120)
        text = r.stdout + r.stderr
        if target in ARM_TARGETS:
            expect(f"{target} accepts an f16 record by value", r.returncode == 0, text)
        else:
            expect(f"{target} refuses an f16 record by value (E0609)",
                   r.returncode != 0 and "E0609" in text and "f16 / bf16" in text, text)
        # SysV has no vector class yet: refused (E0609), never an internal error in lowering.
        r = subprocess.run([str(cruxc), "check", str(simd), "--target", target],
                           capture_output=True, text=True, timeout=120)
        text = r.stdout + r.stderr
        if target in ("linux-x64", "macos-x64"):
            expect(f"{target} refuses a Simd record by value (E0609)",
                   r.returncode != 0 and "E0609" in text and "a Simd field" in text, text)
        else:
            expect(f"{target} accepts a Simd record by value", r.returncode == 0, text)


# R6a.6c AArch64-only shapes (f16 / bf16 records are refused on x86_64, Simd fields have no
# SysV class yet): HFA / HVA of every base, the f16 + bf16 mix (base = the first), HVA of four,
# and the near misses (vector + scalar, padding, union of mixed sizes, five members).
ARM_SHAPES = [
    ("H2", "struct", [("a", "f16"), ("b", "f16")]),
    ("H3", "struct", [("a", "f16"), ("b", "f16"), ("c", "f16")]),
    ("HB", "struct", [("a", "f16"), ("b", "bf16")]),
    ("B4", "struct", [("a", ("arr", "bf16", 4))]),
    ("F4", "struct", [("a", ("arr", "f32", 4))]),
    ("V2", "struct", [("a", "v4f"), ("b", "v4f")]),
    ("V3", "struct", [("a", "v2f"), ("b", "v2f"), ("c", "v2f")]),
    ("VI", "struct", [("a", "v4f"), ("b", "v4i")]),
    ("V4", "struct", [("a", ("arr", "v4f", 4))]),
    ("V5", "struct", [("a", ("arr", "v2f", 5))]),
    ("VD", "struct", [("a", "v2f"), ("b", "f64")]),
    ("HF", "struct", [("a", "f16"), ("b", "f32")]),
    ("UH", "union", [("a", ("arr", "f16", 2)), ("b", "f32")]),
    ("UF", "union", [("a", ("arr", "f32", 2)), ("b", "f32")]),
    ("D5", "struct", [("a", ("arr", "f64", 5))]),
    ("AF", "struct", [("a", "f32"), ("b", "f32", 8)]),
    ("B12", "struct", [("a", ("arr", "u8", 12))]),
    ("B5", "struct", [("a", ("arr", "u8", 5))]),
    ("WA", "struct", [("a", "u64", 16), ("b", "u32")]),
]
ARM_CRUX = {"f16": "f16", "bf16": "bf16", "f32": "f32", "f64": "f64", "u8": "u8", "u32": "u32",
            "u64": "u64", "v4f": "Simd<f32, 4>", "v2f": "Simd<f32, 2>", "v4i": "Simd<i32, 4>"}
ARM_C = {"f16": "_Float16", "bf16": "__bf16", "f32": "float", "f64": "double",
         "u8": "unsigned char", "u32": "unsigned int", "u64": "unsigned long long",
         "v4f": "v4f", "v2f": "v2f", "v4i": "v4i"}


def arm_sources():
    """(Crux, C) sources: per shape `echo` and a `mix` with an i128 before the record (even
    register pair), each Crux export calling the C twin so both directions are declared."""
    cx, c = ["module app;"], ["typedef float v4f __attribute__((vector_size(16)));",
                              "typedef float v2f __attribute__((vector_size(8)));",
                              "typedef int v4i __attribute__((vector_size(16)));"]
    for name, kind, fields in ARM_SHAPES:
        cf, xf = [], []
        for fname, ty, *align in fields:
            arr = isinstance(ty, tuple)
            base = ty[1] if arr else ty
            xa = f"@layout::align({align[0]}) " if align else ""
            ca = f"_Alignas({align[0]}) " if align else ""
            xf.append(f"{xa}{fname}: {ARM_CRUX[base]}{f'[{ty[2]}]' if arr else ''};")
            cf.append(f"{ca}{ARM_C[base]} {fname}{f'[{ty[2]}]' if arr else ''};")
        cx.append(f"c {kind} {name} {{ {' '.join(xf)} }}")
        c.append(f"typedef {kind} {name} {{ {' '.join(cf)} }} {name};")
        cx.append(f"extern C fn c_echo_{name}(x: {name}): {name};")
        cx.append(f"extern C fn c_mix_{name}(a: u8, w: i128, x: {name}, d: f64, y: {name}): u64;")
        cx.append(f"export C fn x_echo_{name}(x: {name}): {name} {{ unsafe {{ "
                  f"return c_echo_{name}(x); }} }}")
        cx.append(f"export C fn x_mix_{name}(a: u8, w: i128, x: {name}, d: f64, y: {name}): u64 "
                  f"{{ unsafe {{ return c_mix_{name}(a, w, x, d, y); }} }}")
        c.append(f"{name} c_echo_{name}({name} x) {{ return x; }}")
        c.append(f"unsigned long long c_mix_{name}(unsigned char a, __int128 w, {name} x, "
                 f"double d, {name} y) {{ return a + (unsigned long long)w; }}")
        c.append(f"{name} x_echo_{name}({name} x);")
        c.append(f"unsigned long long x_mix_{name}(unsigned char a, __int128 w, {name} x, "
                 f"double d, {name} y);")
        c.append(f"{name} drive_{name}({name} x) {{ x_mix_{name}(1, 2, x, 3.0, x); "
                 f"return x_echo_{name}(x); }}")
    cx.append("fn main(): i32 { return 0; }")
    return "\n".join(cx) + "\n", "\n".join(c) + "\n"


def probe_groups(probe, source, targets):
    r = subprocess.run([str(probe), str(source), *targets],
                       capture_output=True, text=True, timeout=600)
    if not expect(f"probe lowers {source.name} for {', '.join(targets)}", r.returncode == 0,
                  r.stdout + r.stderr):
        return {}
    groups = {}
    current = None
    for line in r.stdout.splitlines():
        if line.startswith("target "):
            _, name, triple = line.split()
            current = groups.setdefault(name, [triple, []])
        elif current is not None:
            current[1].append(line)
    return groups


def probe_arm(probe, clang, work):
    """AArch64-only shapes on the three arm64 targets vs clang --target."""
    cx, c = arm_sources()
    (work / "arm.cx").write_text(cx, encoding="utf-8")
    (work / "arm.c").write_text(c, encoding="utf-8")
    groups = probe_groups(probe, work / "arm.cx", ARM_TARGETS)
    names = [f"{stem}_{n}" for n, *_ in ARM_SHAPES for stem in ("echo", "mix")]
    for name in ARM_TARGETS:
        if not expect(f"probe printed {name} (arm shapes)", name in groups):
            continue
        triple, lines = groups[name]
        clang_ir = subprocess.run([clang, f"--target={triple}", "-S", "-emit-llvm", "-O0", "-o",
                                   "-", str(work / "arm.c")],
                                  capture_output=True, text=True, check=True).stdout
        compare_ir(f"probe {name} arm", "\n".join(lines), headers(clang_ir, "define"),
                   headers(clang_ir, "declare"), True, names)
    for source in ("main.cx", "arm.cx"):
        for name in ARM_TARGETS:
            backend_accepts(probe, clang, work, source, name)


def backend_accepts(probe, clang, work, source, target):
    """No AArch64 runner: the whole module (bodies: coercion loads / stores, zext / trunc,
    `[2 x i64]` insert / extract) must pass clang's IR verifier and that target's backend."""
    r = subprocess.run([str(probe), "--full", str(work / source), target],
                       capture_output=True, text=True, timeout=600)
    if not expect(f"probe --full {source} {target}", r.returncode == 0, r.stderr):
        return
    lines = r.stdout.splitlines()
    triple = lines[0].split()[2]
    units = []  # one module per `cgu N` line
    for line in lines[1:]:
        if re.match(r"cgu \d+$", line):
            units.append([])
        elif units:
            units[-1].append(line)
    expect(f"probe --full {source} {target} printed modules", len(units) > 0)
    for i, unit in enumerate(units):
        ll = work / f"{Path(source).stem}-{target}-{i}.ll"
        ll.write_text("\n".join(unit) + "\n", encoding="utf-8")
        built = subprocess.run([clang, f"--target={triple}", "-c", "-Wno-override-module", "-o",
                                str(ll.with_suffix(".o")), str(ll)],
                               capture_output=True, text=True, timeout=600)
        expect(f"{source} {target} cgu {i} IR compiles for {triple}", built.returncode == 0,
               built.stdout + built.stderr)


def probe_ir(probe, clang, work):
    """Every target's signatures (crux-c-abi-probe, no linking) vs clang --target."""
    groups = probe_groups(probe, work / "main.cx", X86_TARGETS + ARM_TARGETS)
    for name in X86_TARGETS + ARM_TARGETS:
        if not expect(f"probe printed {name}", name in groups):
            continue
        triple, lines = groups[name]
        clang_ir = subprocess.run([clang, f"--target={triple}", "-S", "-emit-llvm", "-O0", "-o",
                                   "-", str(work / "twin.c")],
                                  capture_output=True, text=True, check=True).stdout
        compare_ir(f"probe {name}", "\n".join(lines), headers(clang_ir, "define"),
                   headers(clang_ir, "declare"), True)


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    probe = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    refusals(cruxc, work)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.c").write_text(c_source(), encoding="utf-8")
    (work / "main.cx").write_text(crux_source(), encoding="utf-8")
    if probe:
        probe_ir(probe, clang, work)
        probe_arm(probe, clang, work)
    lib = work / "vendor" / "ctwin"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "ctwin-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("ctwin-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    clang_ir = subprocess.run([clang, "-S", "-emit-llvm", "-O0", "-o", "-", str(work / "twin.c")],
                              capture_output=True, text=True, check=True).stdout
    c_defs = headers(clang_ir, "define")
    c_decls = headers(clang_ir, "declare")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=ctwin"
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"twin-{level}{EXE}"
        cache = work / f"cache-{level}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(cache), "--emit-llvm"] + flags,
                               capture_output=True, text=True, timeout=600, cwd=work, env=env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} runs both directions (exit 0, else the failing check)",
               ran.returncode == 0, f"exit {ran.returncode}\n{ran.stdout}")
        ir = "".join(p.read_text() for p in sorted(cache.glob("cache/*/ir/*.ll")))
        compare_ir(level, ir, c_defs, c_decls, level == "O0")
    return finish()


def finish():
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print(f"all c struct twins pass ({len(SHAPES)} shapes x 7 fns x 2 directions, O0 + O2, "
          f"IR vs clang on {', '.join(X86_TARGETS + ARM_TARGETS)} + {len(ARM_SHAPES)} "
          f"AArch64-only shapes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
