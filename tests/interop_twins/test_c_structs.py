"""ctest c-struct-twins (R6a.6, r6a-os-interop.md Steps 6, spec 14): `c struct` / `c union` by value
and `i128` / `u128` across the C boundary, both directions, against clang-compiled C at O0 and O2.

Usage: python -I tests/interop_twins/test_c_structs.py <cruxc> <work_dir>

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
Slice 1 = Win64 (windows-x64 host). Other targets refuse records by value (E0609), checked with
`cruxc check --target`; the SysV leg (R6a.6b) runs under G4.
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
}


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
        return f"{crux_type(ty[1])}[{ty[2]}]"
    return ty


def c_decl(name, ty, bits, align):
    pre = f"_Alignas({align}) " if align else ""
    if isinstance(ty, tuple):
        return f"{pre}{c_type(ty[1])} {name}[{ty[2]}];"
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
    terms = [f"({p} as u64) * {i + 1}" for i, (p, _, _) in enumerate(rows)]
    return " + ".join(terms)


def c_sum(rows):
    return " + ".join(f"(unsigned long long){p} * {i + 1}ULL" for i, (p, _, _) in enumerate(rows))


def compare(rows, vals, var, lang):
    conds = []
    for (p, t, _), (v, _) in zip(rows, vals):
        conds.append(f"{var}{p[1:]} != {lit(v, t, lang)}")
    return " || ".join(conds)


def crux_source():
    lines = ["module app;"] + crux_records()
    lines.append("extern C fn c_drive(): i32;")
    lines.append("extern C fn c_get_sink(): u64;")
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
        lines.append(f"export C fn x_make_{name}(): {name} {{ "
                     f"return {literal(name, iter(vals), 'crux')}; }}")
        lines.append(f"export C fn x_echo_{name}(x: {name}): {name} {{ return x; }}")
        lines.append(f"export C fn x_mix_{name}(a: u8, x: {name}, d: f64, y: {name}, "
                     f"z: {name}): u64 {{ return (a as u64) + (d as u64) + x_sum_{name}(x) "
                     f"+ x_sum_{name}(y) * 3 + x_sum_{name}(z) * 7; }}")
        if name in CONTEXT_SHAPES:
            lines += context_decls(name, rows)
        v = f"v_{name}"
        main.append(f"        let {v}: {name} = {literal(name, iter(vals), 'crux')};")
        code += 1
        main.append(f"        if (c_sum_{name}({v}) != {checksum}) {{ return {code}; }}")
        code += 1
        main.append(f"        let m_{name} = c_make_{name}();")
        main.append(f"        if ({compare(rows, vals, 'm_' + name, 'crux')}) {{ return {code}; }}")
        code += 1
        main.append(f"        let e_{name} = c_echo_{name}({v});")
        main.append(f"        if ({compare(rows, vals, 'e_' + name, 'crux')}) {{ return {code}; }}")
        code += 1
        main.append(f"        if (c_mix_{name}(9, {v}, 4.0, {v}, {v}) != {13 + checksum * 11}) "
                    f"{{ return {code}; }}")
    lines.append("fn main(): i32 {")
    lines.append("    unsafe {")
    lines += main
    for salt, (name, *_r) in enumerate(SHAPES):
        if name in CONTEXT_SHAPES:
            lines += context_checks(name, *plan(name, salt))
    big = (1 << 100) + 5
    lines.append(f"        if (c_wide(-{big}, {big + 7}, 3) != {wide(-big, big + 7, 3)}) "
                 "{ return 9000; }")
    lines.append("        let failed = c_drive();")
    lines.append("        if (failed != 0) { return 10000 + failed; }")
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
        out.append(f"        if ({cond}) {{ return {code[0]}; }}")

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
                     f"return {code}; }}")
    big = (1 << 100) + 5
    lines.append("int c_drive(void) {")
    lines.append(f"    __int128 big = ((__int128)1 << 100) + 5;")
    lines.append(f"    if (x_wide(-big, (unsigned __int128)big + 7, 3) != "
                 f"{wide(-big, big + 7, 3)}ULL) return 9000;")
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


PARAM_ATTRS = re.compile(r"\b(sret|byval|signext|zeroext)\b")


def shape(header):
    """`define|declare [attrs] T @name(params)` -> (result type, [(param type, attrs)])."""
    m = re.match(r"(?:define|declare)\s+(.*?)\s*@\"?([\w$]+)\"?\((.*)\)", header)
    if not m:
        return None
    result_words = [w for w in m.group(1).split() if w not in (
        "dso_local", "noundef", "internal", "hidden", "dllexport", "dllimport", "zeroext",
        "signext", "external", "local_unnamed_addr")]
    result = result_words[-1] if result_words else "?"
    params = []
    depth = 0
    cur = ""
    for ch in m.group(3):
        depth += ch in "({"
        depth -= ch in ")}"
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
        out.append((p.split()[0], tuple(PARAM_ATTRS.findall(p))))
    return result, out


def headers(ir, kind):
    found = {}
    for line in ir.splitlines():
        m = re.match(rf"{kind}\b[^@]*@\"?([\w$]+)\"?\(", line)
        if m:
            found[m.group(1)] = shape(line)
    return found


def compare_ir(label, ir, c_defs, c_decls, require_decls):
    defs, decls = headers(ir, "define"), headers(ir, "declare")
    names = [n for n, *_ in SHAPES]
    for name in names:
        for stem in ("sum", "make", "echo", "mix"):
            x = f"x_{stem}_{name}"
            expect(f"{label} {x} shape matches clang", defs.get(x) == c_decls.get(x),
                   f"crux {defs.get(x)} clang {c_decls.get(x)}")
            c = f"c_{stem}_{name}"
            if c in decls or require_decls:
                expect(f"{label} {c} shape matches clang", decls.get(c) == c_defs.get(c),
                       f"crux {decls.get(c)} clang {c_defs.get(c)}")
    expect(f"{label} x_wide shape matches clang", defs.get("x_wide") == c_decls.get("x_wide"),
           f"crux {defs.get('x_wide')} clang {c_decls.get('x_wide')}")
    if "c_wide" in decls or require_decls:
        expect(f"{label} c_wide shape matches clang", decls.get("c_wide") == c_defs.get("c_wide"),
               f"crux {decls.get('c_wide')} clang {c_defs.get('c_wide')}")


def refusals(cruxc, work):
    """Targets without an implemented record rule refuse by value, never guess (E0609)."""
    src = work / "refuse.cx"
    src.write_text("module app;\nc struct P { a: i32; b: i32; }\n"
                   "extern C fn f(p: P): i32;\nextern C fn g(): P;\n"
                   "extern C fn w(): i128;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    for target in ("linux-x64", "macos-x64", "linux-arm64", "macos-arm64", "windows-arm64"):
        r = subprocess.run([str(cruxc), "check", str(src), "--target", target],
                           capture_output=True, text=True, timeout=120)
        text = r.stdout + r.stderr
        expect(f"{target} refuses c struct by value (E0609)",
               r.returncode != 0 and text.count("E0609") == 2 and "pass a pointer" in text, text)
    r = subprocess.run([str(cruxc), "check", str(src), "--target", "windows-x64"],
                       capture_output=True, text=True, timeout=120)
    text = r.stdout + r.stderr
    expect("windows-x64 refuses only the i128 result (XMM0)",
           r.returncode != 0 and text.count("E0609") == 1 and "128-bit C result" in text, text)


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    refusals(cruxc, work)
    if os.name != "nt":
        print("SysV record twins land with R6a.6b; refusal checks only")
        return finish()
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.c").write_text(c_source(), encoding="utf-8")
    (work / "main.cx").write_text(crux_source(), encoding="utf-8")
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
        expect(f"{level} runs both directions (exit 0, else failing check index)",
               ran.returncode == 0, f"exit {ran.returncode}")
        ir = "".join(p.read_text() for p in sorted(cache.glob("cache/*/ir/*.ll")))
        compare_ir(level, ir, c_defs, c_decls, level == "O0")
    return finish()


def finish():
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print(f"all c struct twins pass ({len(SHAPES)} shapes x 4 fns x 2 directions, O0 + O2)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
