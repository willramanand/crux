#!/usr/bin/env python3
"""Generate src/codegen/arch_intrinsics.inc: the std::arch vendor intrinsic table (H7.5, D-H7.7).

Inputs (simd.md "std::arch generator inputs (H7.5)", D899): the pinned clang (23.1.1 @6dfe1677)
and its own resource headers. Surface = `-ast-dump` over immintrin.h (name, C signature,
`__target__` feature list); lowering recipe = the clang -O1 IR body of each intrinsic (every
intrinsic's address taken, so clang keeps one optimized definition per intrinsic). A row whose
body uses IR outside the replayable subset (see `normalize_line`) is skipped and counted by
reason in the output header; the compiler replays the kept bodies verbatim (lowering/arch.cpp).

H7.5 slice 3: the same pipeline over arm_neon.h (aarch64) -> arch_intrinsics_aarch64.inc (ARCHES).

Usage: python scripts/gen_arch_intrinsics.py [--clang PATH] [--out-dir DIR] [--check]
  --check: regenerate into memory and fail when a table differs (stale table / input change).
"""
import argparse
import collections
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

PINNED = "6dfe1677ab8dffbc6ec13d53a1e0215d75147689"

# C vendor vector type -> (Crux distinct name, its Simd representation).
VECTORS = {
    "__m128": ("M128", "f32x4"), "__m128d": ("M128d", "f64x2"), "__m128i": ("M128i", "i64x2"),
    "__m256": ("M256", "f32x8"), "__m256d": ("M256d", "f64x4"), "__m256i": ("M256i", "i64x4"),
    "__m512": ("M512", "f32x16"), "__m512d": ("M512d", "f64x8"), "__m512i": ("M512i", "i64x8"),
}
UNALIGNED = {"__m128_u": "__m128", "__m128d_u": "__m128d", "__m128i_u": "__m128i",
             "__m256_u": "__m256", "__m256d_u": "__m256d", "__m256i_u": "__m256i",
             "__m512_u": "__m512", "__m512d_u": "__m512d", "__m512i_u": "__m512i"}
SCALARS = {
    "int": "i32", "unsigned int": "u32", "long long": "i64", "unsigned long long": "u64",
    "short": "i16", "unsigned short": "u16", "char": "i8", "signed char": "i8",
    "unsigned char": "u8", "float": "f32", "double": "f64",
    "__mmask8": "u8", "__mmask16": "u16", "__mmask32": "u32", "__mmask64": "u64",
}

# H7.5 slice 3 (D-C394): NEON vector types are plain Simd (the lane type is in the C name), so
# `int8x16_t` = `i8x16` and the Crux spelling is the Simd alias itself. poly / mfloat8 / f16 /
# bf16 lanes and the `x2..x4` tuple structs are outside this slice (counted skips).
NEON_VECTORS = {}
for _lane, _crux in (("int8", "i8"), ("int16", "i16"), ("int32", "i32"), ("int64", "i64"),
                     ("uint8", "u8"), ("uint16", "u16"), ("uint32", "u32"), ("uint64", "u64"),
                     ("float32", "f32"), ("float64", "f64")):
    _bits = int(re.sub(r"\D", "", _lane))
    for _total in (64, 128):
        _n = _total // _bits
        NEON_VECTORS["%sx%d_t" % (_lane, _n)] = ("%sx%d" % (_crux, _n), "%sx%d" % (_crux, _n))
NEON_SCALARS = {
    "int8_t": "i8", "int16_t": "i16", "int32_t": "i32", "int64_t": "i64", "uint8_t": "u8",
    "uint16_t": "u16", "uint32_t": "u32", "uint64_t": "u64", "float32_t": "f32",
    "float64_t": "f64", "int": "i32", "unsigned int": "u32", "long": "i64",
    "unsigned long": "u64", "long long": "i64", "unsigned long long": "u64", "float": "f32",
    "double": "f64",
}

# One generated table per vendor module. `features`: when set, a row whose tags are not all in
# it is skipped (every tag must be guardable: feature_rows + runtime/cpu.c bit, H7.5 rule).
ARCHES = {
    "x86_64": {"header": "immintrin.h", "triple": "x86_64-unknown-linux-gnu",
               "names": r"_mm(?:256|512)?_\w+", "vectors": VECTORS, "scalars": SCALARS,
               "flags": ["-mavx512f"],  # 512-bit vectors by value (SysV level follows -m)
               "out": "arch_intrinsics.inc", "features": None},
    "aarch64": {"header": "arm_neon.h", "triple": "aarch64-unknown-linux-gnu",
                "names": r"v\w+", "vectors": NEON_VECTORS, "scalars": NEON_SCALARS, "flags": [],
                "out": "arch_intrinsics_aarch64.inc",
                # src/target.cpp runtime_feature_bit aarch64_detected
                "features": {"fp-armv8", "neon", "crc", "aes", "sha2", "lse", "rdm", "dotprod",
                             "fullfp16", "rcpc"}},
}


def crux_type(c, position, vectors=VECTORS, scalars=SCALARS):
    """The Crux spelling of C type `c` (None = not in this slice)."""
    c = re.sub(r"\s+", " ", c.strip())
    if c == "void":
        return "void" if position == "ret" else None
    if c.endswith("*"):
        if position == "ret":
            return None
        inner = c[:-1].strip()
        const = False
        for form in ("const ", " const"):
            if inner.startswith(form.strip() + " ") or inner.endswith(" const"):
                const = True
        inner = re.sub(r"\bconst\b", "", inner).strip()
        inner = UNALIGNED.get(inner, inner)
        if inner == "void":
            pointee = "u8"
        elif inner in vectors:
            pointee = vectors[inner][0]
        elif inner in scalars:
            pointee = scalars[inner]
        else:
            return None
        return ("const " if const else "") + pointee + "*"
    c = re.sub(r"\bconst\b", "", c).strip()
    if c in vectors:
        return vectors[c][0]
    return scalars.get(c)


def find_clang(explicit):
    for candidate in (explicit, os.environ.get("CRUX_CLANG"), shutil.which("clang"),
                      r"C:\Program Files\LLVM\bin\clang.exe"):
        if candidate and os.path.exists(candidate):
            return candidate
    sys.exit("gen_arch_intrinsics: no clang (pass --clang)")


def run(cmd, **kw):
    done = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if done.returncode != 0:
        sys.exit("gen_arch_intrinsics: %s failed:\n%s" % (cmd[0], done.stderr[-4000:]))
    return done.stdout


def decl_pattern(names):
    return re.compile(r"^[|`]-FunctionDecl 0x\w+ (?:prev 0x\w+ )?<[^>]*> \S+(?: used)? "
                      r"(" + names + r") '([^']*)'")


TARGET = re.compile(r"^[| ] [|`]-TargetAttr 0x\w+ <[^>]*> \"([^\"]*)\"")


def surface(clang, work, arch):
    source = os.path.join(work, "surface.c")
    with open(source, "w") as out:
        out.write("#include <%s>\n" % arch["header"])
    triple = "--target=" + arch["triple"]
    text = run([clang, triple, "-ffreestanding", "-fsyntax-only", "-Xclang",
                "-ast-dump", "-fno-color-diagnostics", source])
    found = collections.OrderedDict()
    current = None
    decl = decl_pattern(arch["names"])
    for line in text.splitlines():
        m = decl.match(line)
        if m:
            current = m.group(1)
            found.setdefault(current, {"type": m.group(2), "features": None})
            continue
        if line.startswith(("|-", "`-")):
            current = None
            continue
        t = TARGET.match(line)
        if t and current:
            found[current]["features"] = t.group(1)
    preprocessed = run([clang, triple, "-ffreestanding", "-E", "-P", source])
    return found, hashlib.sha256(preprocessed.encode()).hexdigest()


def split_signature(qual):
    m = re.match(r"^(.*?)\s*\((.*)\)$", qual)
    if not m:
        return None
    params = [] if m.group(2).strip() in ("", "void") else [p.strip() for p in m.group(2).split(",")]
    return m.group(1).strip(), params


# Replayable IR subset (lowering/arch.cpp parses exactly these forms).
BINOPS = {"add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr", "fadd", "fsub", "fmul",
          "fdiv", "udiv", "sdiv", "urem", "srem"}
CASTS = {"bitcast", "sext", "zext", "trunc", "sitofp", "uitofp", "fptosi", "fptoui", "fptrunc",
         "fpext"}
ICMP = {"eq", "ne", "slt", "sle", "sgt", "sge", "ult", "ule", "ugt", "uge"}
FCMP = {"oeq", "une", "olt", "ole", "ogt", "oge", "uno"}
TYPE = r"(?:<\d+ x (?:i\d+|float|double)>|i\d+|float|double|ptr)"


def float_hex(token):
    if token.startswith("0x") and len(token) == 18:
        return "0x" + token[2:].upper()
    if re.match(r"^-?\d+\.\d+e[+-]\d+$", token):
        return "0x" + struct.pack(">d", float(token)).hex().upper()
    return None


def normalize_operand(op):
    """Canonical operand text, or None when outside the subset."""
    op = op.strip()
    if re.match(r"^%\d+$", op) or re.match(r"^-?\d+$", op) or op in ("true", "false",
                                                                     "zeroinitializer", "poison"):
        return op
    if op == "undef":
        return "poison"  # replayed as poison: more defined is never less correct here
    h = float_hex(op)
    if h:
        return h
    m = re.match(r"^splat \((" + TYPE + r") (.+)\)$", op)
    if m:
        inner = normalize_operand(m.group(2))
        return None if inner is None else "splat (%s %s)" % (m.group(1), inner)
    m = re.match(r"^<(.*)>$", op)
    if m:
        parts = []
        for element in split_top(m.group(1)):
            em = re.match(r"^(" + TYPE + r") (.+)$", element.strip())
            if not em:
                return None
            inner = normalize_operand(em.group(2))
            if inner is None:
                return None
            parts.append("%s %s" % (em.group(1), inner))
        return "<" + ", ".join(parts) + ">"
    return None


def split_top(text):
    parts, depth, start = [], 0, 0
    for i, ch in enumerate(text):
        if ch in "<([":
            depth += 1
        elif ch in ">)]":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    parts.append(text[start:])
    return [p for p in (x.strip() for x in parts) if p]


def typed(text):
    """`T operand` -> (T, operand) normalized, or None."""
    m = re.match(r"^(" + TYPE + r")\s+(?:noundef\s+)?(.+)$", text.strip())
    if not m:
        return None
    op = normalize_operand(m.group(2))
    return None if op is None else (m.group(1), op)


def normalize_line(line):
    """One body line in canonical form, or (None, reason)."""
    line = re.sub(r", !\w+ !\d+", "", line).strip()
    line = re.sub(r"\btail call\b", "call", line)
    if line.startswith("ret "):
        rest = line[4:]
        if rest == "void":
            return "ret void", None
        t = typed(rest)
        return ("ret %s %s" % t, None) if t else (None, "ret operand")
    if line.startswith("store "):
        m = re.match(r"^store (?:volatile )?(.+), ptr (%\d+), align (\d+)$", line)
        t = typed(m.group(1)) if m else None
        if not t:
            return None, "store form"
        return "store %s %s, ptr %s, align %s" % (t[0], t[1], m.group(2), m.group(3)), None
    m = re.match(r"^(%\d+) = (\w+) (.*)$", line)
    if not m:
        return None, "line form"
    dest, op, rest = m.groups()
    if op in BINOPS:
        rest = re.sub(r"^(?:(?:nsw|nuw|exact|disjoint) )+", "", rest)
        mm = re.match(r"^(" + TYPE + r") (.+)$", rest)
        parts = split_top(mm.group(2)) if mm else []
        if len(parts) != 2:
            return None, "binop form"
        a, b = normalize_operand(parts[0]), normalize_operand(parts[1])
        if a is None or b is None:
            return None, "binop operand"
        return "%s = %s %s %s, %s" % (dest, op, mm.group(1), a, b), None
    if op == "fneg":
        t = typed(rest)
        return ("%s = fneg %s %s" % (dest, t[0], t[1]), None) if t else (None, "fneg form")
    if op in CASTS:
        mm = re.match(r"^(.+) to (" + TYPE + r")$", rest)
        t = typed(mm.group(1)) if mm else None
        if not t:
            return None, "cast form"
        return "%s = %s %s %s to %s" % (dest, op, t[0], t[1], mm.group(2)), None
    if op in ("icmp", "fcmp"):
        mm = re.match(r"^(\w+) (" + TYPE + r") (.+)$", rest)
        if not mm or mm.group(1) not in (ICMP if op == "icmp" else FCMP):
            return None, op + " predicate"
        parts = split_top(mm.group(3))
        ops = [normalize_operand(p) for p in parts]
        if len(ops) != 2 or None in ops:
            return None, op + " operand"
        return "%s = %s %s %s %s, %s" % (dest, op, mm.group(1), mm.group(2), ops[0], ops[1]), None
    if op == "select":
        parts = split_top(rest)
        ts = [typed(p) for p in parts]
        if len(ts) != 3 or None in ts:
            return None, "select form"
        return "%s = select %s" % (dest, ", ".join("%s %s" % t for t in ts)), None
    if op in ("insertelement", "extractelement", "shufflevector"):
        parts = split_top(rest)
        ts = [typed(p) for p in parts]
        if None in ts or len(ts) != {"insertelement": 3, "extractelement": 2,
                                     "shufflevector": 3}[op]:
            return None, op + " form"
        return "%s = %s %s" % (dest, op, ", ".join("%s %s" % t for t in ts)), None
    if op == "load":
        mm = re.match(r"^(" + TYPE + r"), ptr (%\d+), align (\d+)$", rest)
        if not mm:
            return None, "load form"
        return "%s = load %s, ptr %s, align %s" % (dest, mm.group(1), mm.group(2), mm.group(3)), None
    if op == "call":
        mm = re.match(r"^(?:\w+ )*?(" + TYPE + r"|void) @(llvm\.[\w.]+)\((.*)\)(?: #\d+)?$", rest)
        if not mm:
            return None, "call form"
        args = []
        for p in split_top(mm.group(3)):
            p = re.sub(r"\b(?:noundef|immarg) ", "", p)
            t = typed(p)
            if not t:
                return None, "call operand"
            args.append("%s %s" % t)
        if mm.group(2).startswith(("llvm.masked.", "llvm.prefetch", "llvm.x86.sse.ldmxcsr",
                                   "llvm.x86.sse.stmxcsr")):
            return None, "memory intrinsic"
        return "%s = call %s @%s(%s)" % (dest, mm.group(1), mm.group(2), ", ".join(args)), None
    return None, "opcode " + op


DEFINE = re.compile(r"^define internal (.*?)(" + TYPE + r"|void) @([A-Za-z_]\w*)\((.*)\) #(\d+) \{$")


def recipes(clang, names, features, work, arch):
    source = os.path.join(work, "bodies.c")
    with open(source, "w") as out:
        out.write("#include <%s>\nvoid *const crux_arch_table[] = {\n" % arch["header"])
        for name in names:
            out.write("    (void *)%s,\n" % name)
        out.write("};\n")
    flags = list(arch["flags"])
    for f in sorted(features):
        flags += ["-Xclang", "-target-feature", "-Xclang", "+" + f]
    ir = run([clang, "--target=" + arch["triple"], "-ffreestanding", "-O1", "-S", "-emit-llvm",
              "-o", "-", source] + flags)
    return parse_bodies(ir)


def parse_bodies(ir):
    """Every `define internal` of clang IR text -> (result, param types, body, skip reason)."""
    bodies = {}
    lines = ir.splitlines()
    i = 0
    while i < len(lines):
        m = DEFINE.match(lines[i])
        if not m:
            i += 1
            continue
        ret, name, params = m.group(2), m.group(3), m.group(4)
        ptypes = []
        for p in split_top(params):
            pm = re.match(r"^(" + TYPE + r")(?=\s|$)", p)
            ptypes.append(pm.group(1) if pm and "byval" not in p else None)
        body, reason = [], None
        i += 1
        while lines[i] != "}":
            raw = lines[i]
            i += 1
            if not raw.strip():
                continue
            if raw.rstrip().endswith(":") or reason:
                reason = reason or "control flow"
                continue
            norm, why = normalize_line(raw)
            if norm is None:
                reason = why
            else:
                body.append(norm)
        if None in ptypes:
            reason = "byval parameter"
        bodies[name] = (ret, ptypes, body, reason)
    return bodies


# H7.5 slice 4 (D-C395): macro intrinsics. `_mm_shuffle_ps(a, b, imm)`, NEON `vgetq_lane_s32`,
# `vld1q_s32` are function-like macros (no FunctionDecl, no `__target__`), and an immediate
# operand changes the IR. Every macro becomes a typed C wrapper; clang itself decides which
# parameter is an immediate ("must be a constant integer"), which values it accepts (each
# value of its range, or 0..255, compiled once), the features (the header's `__target__`
# text, then codegen "needs target feature" errors until clean) and each value's -O1 body.
MACRO = re.compile(r"^#define (\w+)\(([^)]*)\) (.*)$")
LINEMARK = re.compile(r'^# \d+ "((?:[^"\\]|\\.)*)"')
TARGET_TEXT = re.compile(r'(?:__target__|\btarget)\("([^"]*)"\)')
RANGE = re.compile(r"argument value -?\d+ is outside the valid range \[(-?\d+), (-?\d+)\]")
DIAG = re.compile(r"^(.*?):(\d+):\d+: error: (.*)$")
C_TYPE = r"[A-Za-z_][\w ]*?(?:\s*\*)?"
NEON_MEMORY = re.compile(r"^v(ld|st)1q?_(?:dup_|lane_)?([suf])(8|16|32|64)$")
INTEGERS = {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64"}
MAX_VALUES = 256  # immediates outside one 256-value window are refused (E0852), not generated
PROBE = 1000000


def immediate_window(param, clang_range):
    """(lo, hi) of the values generated for an immediate of Crux type `param` ("i8", "u32"):
    the type's 256-value window (i8 -128..127, every other type 0..255) intersected with
    clang's [lo, hi] when clang names one (no range diagnostic = any value compiles, the window
    is kept). A clang range reaching past the window is an error, never truncated: pinned
    clang 23.1.1 has none, a newer header that adds one must widen the domain (H7.5 s4 review)."""
    bits = int(param[1:])
    lo = -(1 << (bits - 1)) if param[0] == "i" and bits == 8 else 0
    hi = lo + MAX_VALUES - 1
    if clang_range is None:
        return lo, hi
    if clang_range[0] < lo or clang_range[1] > hi:
        raise ValueError("clang range [%d, %d] reaches past the %d..%d window of %s" % (
            clang_range[0], clang_range[1], lo, hi, param))
    return clang_range


def macro_surface(clang, work, arch, functions):
    """name -> {params, body, features}: the header's function-like macros of the name pattern."""
    source = os.path.join(work, "surface.c")  # written by surface()
    text = run([clang, "--target=" + arch["triple"], "-ffreestanding", "-E", "-dD", source])
    name = re.compile("^(?:%s)$" % arch["names"])
    found = collections.OrderedDict()
    last, first, current = {}, {}, None
    for line in text.splitlines():
        m = LINEMARK.match(line)
        if m:
            current = m.group(1)
            continue
        for t in TARGET_TEXT.findall(line):
            last[current] = t
            first.setdefault(current, t)
        m = MACRO.match(line)
        if m and name.match(m.group(1)) and m.group(1) not in functions:
            found[m.group(1)] = {"params": [p.strip() for p in m.group(2).split(",") if p.strip()],
                                 "body": m.group(3).strip(), "file": current,
                                 "features": last.get(current)}
    for info in found.values():
        if info["features"] is None:
            info["features"] = first.get(info["file"], "")
    return found


def macro_signature(name, info, arch_name):
    """(C result, [C param or None]) read off the macro text: x86 casts `(__m128)(a)`, NEON
    `int32x4_t __s0 = __p0;` / `int32_t __ret;`; NEON vld1 / vst1 pointers per ACLE."""
    body, params = info["body"], info["params"]
    types = []
    if arch_name == "aarch64":
        m = re.search(r"\b(\w+) __ret(?:_\d+)?;", body)
        ret = m.group(1) if m else "void"
        for p in params:
            m = re.search(r"\b(\w+) __(?:s\d+|promote)(?:_\d+)? = %s;" % re.escape(p), body)
            types.append(m.group(1) if m else None)
        acle = NEON_MEMORY.match(name)
        if acle and types and types[0] is None:
            lane = {"s": "int", "u": "uint", "f": "float"}[acle.group(2)] + acle.group(3) + "_t"
            types[0] = ("const " if acle.group(1) == "ld" else "") + lane + " *"
    else:
        m = (re.match(r"^\(\s*\(\s*(%s)\s*\)" % C_TYPE, body) or
             re.match(r"^\(?\s*__builtin_bit_cast\(\s*(%s)\s*," % C_TYPE, body))
        ret = m.group(1).strip() if m else None
        for p in params:
            casts = set(c.strip() for c in re.findall(
                r"\(\s*(%s)\s*\)\s*\(\s*%s\s*\)" % (C_TYPE, re.escape(p)), body))
            types.append(casts.pop() if len(casts) == 1 else None)
    return ret, types


def call_args(body, open_):
    """Top-level `,`-split arguments of the call whose `(` is at body[open_], and its `)`."""
    depth, start, parts = 0, open_ + 1, []
    for i in range(open_, len(body)):
        if body[i] == "(":
            depth += 1
        elif body[i] == ")":
            depth -= 1
            if depth == 0:
                parts.append(body[start:i])
                return [p.strip() for p in parts if p.strip()], i
        elif body[i] == "," and depth == 1:
            parts.append(body[start:i])
            start = i + 1
    return None, None


def unparen(text):
    text = text.strip()
    while text.startswith("(") and call_args(text, 0)[1] == len(text) - 1:
        text = text[1:-1].strip()
    return text


def callee_types(body, params, types, ret, known):
    """Fill unknown param / result types from intrinsics the macro passes them to:
    `_mm_ceil_ps(X)` = `_mm_round_ps((X), ..)` gives X the type of `_mm_round_ps`'s first."""
    types = list(types)
    whole = unparen(body)
    for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", body):
        if m.group(1) not in known:
            continue
        c_ret, c_params = known[m.group(1)]
        args, close = call_args(body, m.end() - 1)
        if args is None or len(args) != len(c_params):
            continue
        for a, t in zip(args, c_params):
            a = unparen(a)
            if t is not None and a in params and types[params.index(a)] is None:
                types[params.index(a)] = t
        if ret is None and whole.startswith(m.group(1)) and \
                call_args(whole, whole.index("("))[1] == len(whole) - 1:
            ret = c_ret
    return ret, types


def value_name(v):
    return str(v) if v >= 0 else "m%d" % -v


def note(text):
    if os.environ.get("CRUX_GEN_VERBOSE"):
        import time
        print("%.1f %s" % (time.perf_counter(), text), file=sys.stderr, flush=True)


def diagnose(clang, work, arch, tag, lines, extra=(), emit=False, base=True):
    """Compile wrapper `lines` (one function each) -> {line index: [error messages]}. base=False
    drops the arch flags (`-mavx512f`), so codegen names every feature a builtin needs."""
    note("%s: %d lines" % (tag, len(lines)))
    source = os.path.join(work, tag + ".c")
    with open(source, "w") as out:
        out.write("#include <%s>\n" % arch["header"])
        out.write("\n".join(lines) + "\n")
    mode = ["-S", "-emit-llvm", "-O0", "-o", os.devnull] if emit else ["-fsyntax-only"]
    done = subprocess.run([clang, "--target=" + arch["triple"], "-ffreestanding",
                           "-ferror-limit=0", "-fno-color-diagnostics"] + mode +
                          (list(arch["flags"]) if base else []) + list(extra) + [source],
                          capture_output=True, text=True)
    errors = collections.defaultdict(list)
    for line in done.stderr.splitlines():
        m = DIAG.match(line)
        if m and os.path.basename(m.group(1)) == tag + ".c":
            errors[int(m.group(2)) - 2].append(m.group(3))
    if done.returncode != 0 and not errors:
        sys.exit("gen_arch_intrinsics: %s probe failed:\n%s" % (tag, done.stderr[-4000:]))
    return errors


def diagnose_many(clang, work, arch, tag, lines, parts=16):
    """diagnose() over `parts` slices in parallel (indices stay global)."""
    size = max(1, -(-len(lines) // parts))
    slices = [(i, lines[i:i + size]) for i in range(0, len(lines), size)]
    merged = collections.defaultdict(list)
    for start, errors in parallel([lambda s=s: (s[0], diagnose(clang, work, arch, "%s%d" % (
            tag, s[0]), s[1])) for s in slices]):
        for index, messages in errors.items():
            merged[start + index] += messages
    return merged


def backend_refused(clang, work, arch, flags, items, size=256):
    """Keys of (key, wrapper line) items whose object compile fails. Sema can accept an
    immediate the backend cannot select (`_mm512_cvtts_roundps_epu64(a, 12)`: "Cannot
    select"); a fatal error names no function, so a failing chunk splits until it is one."""
    def compile_ok(tag, chunk):
        source = os.path.join(work, tag + ".c")
        with open(source, "w") as out:
            out.write("#include <%s>\n" % arch["header"])
            out.write("\n".join(line for _, line in chunk) + "\n")
        done = subprocess.run([clang, "--target=" + arch["triple"], "-ffreestanding", "-O1",
                               "-c", "-o", os.devnull, source] + list(arch["flags"]) +
                              list(flags), capture_output=True, text=True)
        return done.returncode == 0

    def split(tag, chunk):
        if compile_ok(tag, chunk):
            return []
        if len(chunk) == 1:
            note("backend: refused %s" % (chunk[0][0],))
            return [chunk[0][0]]
        half = len(chunk) // 2
        return split(tag + "a", chunk[:half]) + split(tag + "b", chunk[half:])

    chunks = [items[i:i + size] for i in range(0, len(items), size)]
    refused = set()
    for part in parallel([lambda c=c, i=i: split("backend%d_" % i, c)
                          for i, c in enumerate(chunks)]):
        refused.update(part)
    return refused


def parallel(jobs):
    import concurrent.futures
    with concurrent.futures.ThreadPoolExecutor(max(1, os.cpu_count() or 1)) as pool:
        return list(pool.map(lambda job: job(), jobs))


def feature_names(text):
    """clang's `needs target feature` expression -> names (first alternative of each `|`)."""
    names = []
    for part in split_top(text.replace("(", "").replace(")", "")):
        names.append(part.split("|")[0].strip())
    return [n for n in names if n]


def macro_rows(clang, work, arch, functions, skipped, union):
    """The macro intrinsics as rows: (name, feats, ret, params, imm, lo, ir_ret, ir_params,
    templates, values); imm None for a macro without an immediate."""
    found = macro_surface(clang, work, arch, functions)
    vectors, scalars = arch["vectors"], arch["scalars"]
    known = {}
    for name, info in functions.items():
        sig = split_signature(info["type"])
        if sig:
            known[name] = sig
    arch_name = "aarch64" if arch["header"] == "arm_neon.h" else "x86_64"
    signatures = {name: macro_signature(name, info, arch_name) for name, info in found.items()}
    for _ in range(4):  # macros over macros: `_mm512_maskz_max_round_pd` -> `.._max_round_pd`
        for name, info in found.items():
            ret, types = signatures[name]
            if ret is None or None in types:
                signatures[name] = callee_types(info["body"], info["params"], types, ret, known)
            if signatures[name][0] is not None:
                known[name] = signatures[name]
    macros = []  # [name, C ret, C params, crux ret, crux params, unknown flags]
    for name, info in found.items():
        c_ret, c_params = signatures[name]
        if c_ret is None:
            skipped["macro: result type unknown"] += 1
            note("skip result type: %s %s" % (name, info["body"][:90]))
            continue
        ret = crux_type(c_ret, "ret", vectors, scalars)
        unknown = [t is None for t in c_params]
        c_params = ["int" if t is None else t for t in c_params]
        params = [crux_type(t, "param", vectors, scalars) for t in c_params]
        if ret is None or None in params:
            skipped["macro: C type outside slice"] += 1
            continue
        macros.append({"name": name, "c_ret": c_ret, "c_params": c_params, "ret": ret,
                       "params": params, "unknown": unknown, "features": info["features"]})

    def call(m, args):
        return "%s(%s)" % (m["name"], ", ".join(args))

    def decl(m, skip=None):
        return ", ".join("%s a%d" % (t, i) for i, t in enumerate(m["c_params"])
                         if i != skip) or "void"

    def args(m, imm=None, value=None, pointer=False):
        return [str(value) if i == imm else ("*a%d" % i if pointer else "a%d" % i)
                for i in range(len(m["c_params"]))]

    # 1. Which integer parameter is an immediate: pass it a run-time int (others 0, then 1).
    lines, keys = [], []
    for k, m in enumerate(macros):
        candidates = [i for i, t in enumerate(m["params"]) if t in INTEGERS]
        m["candidates"] = candidates
        for j in candidates:
            for other in (0, 1):
                a = [("a%d" % i if i == j or i not in candidates else str(other))
                     for i in range(len(m["c_params"]))]
                ps = ", ".join("%s a%d" % (t, i) for i, t in enumerate(m["c_params"])
                               if i == j or i not in candidates) or "void"
                lines.append("void crux_d_%d_%d_%d(%s) { (void)(%s); }" % (k, j, other, ps,
                                                                         call(m, a)))
                keys.append((k, j))
    errors = diagnose_many(clang, work, arch, "immediates", lines)
    flagged = collections.defaultdict(set)
    for index, messages in errors.items():
        if any("must be a constant integer" in e for e in messages):
            flagged[keys[index][0]].add(keys[index][1])
    kept = []
    for k, m in enumerate(macros):
        imms = sorted(flagged.get(k, ()))
        if len(imms) > 1:
            skipped["macro: two immediates"] += 1
            continue
        m["imm"] = imms[0] if imms else None
        if any(u and i != m["imm"] for i, u in enumerate(m["unknown"])):
            skipped["macro: parameter type unknown"] += 1
            note("skip param type: %s %s" % (m["name"], found[m["name"]]["body"][:90]))
            continue
        kept.append(m)
    macros = kept

    # 2. The immediate's range: clang names it for an out-of-range probe value.
    lines = ["void crux_r_%d(%s) { (void)(%s); }" % (k, decl(m, m["imm"]),
                                                     call(m, args(m, m["imm"], PROBE)))
             for k, m in enumerate(macros) if m["imm"] is not None]
    owners = [k for k, m in enumerate(macros) if m["imm"] is not None]
    errors = diagnose(clang, work, arch, "ranges", lines)
    for k, m in enumerate(macros):
        if m["imm"] is None:
            m["domain"] = [None]
            continue
        lo, hi = immediate_window(m["params"][m["imm"]], None)
        m["domain"] = list(range(lo, hi + 1))
    for index, k in enumerate(owners):
        for e in errors.get(index, ()):
            r = RANGE.search(e)
            if r:
                m = macros[k]
                try:
                    lo, hi = immediate_window(m["params"][m["imm"]],
                                              (int(r.group(1)), int(r.group(2))))
                except ValueError as err:
                    sys.exit("gen_arch_intrinsics: %s: %s" % (m["name"], err))
                m["domain"] = list(range(lo, hi + 1))

    # 3. Each value clang accepts, and the result type the macro text implies.
    lines, keys = [], []
    for k, m in enumerate(macros):
        for v in m["domain"]:
            expr = call(m, args(m, m["imm"], v))
            check = ("" if m["c_ret"] == "void" else
                     "_Static_assert(__builtin_types_compatible_p(__typeof__(%s), %s), \"\"); "
                     % (expr, m["c_ret"]))
            lines.append("void crux_v_%d_%s(%s) { %s(void)(%s); }" % (
                k, value_name(v) if v is not None else "x", decl(m, m["imm"]), check, expr))
            keys.append((k, v))
    errors = diagnose_many(clang, work, arch, "values", lines)
    bad_type = set()
    for index, messages in errors.items():
        k, v = keys[index]
        if any("static assert" in e or "static_assert" in e for e in messages):
            bad_type.add(k)
        macros[k]["domain"] = [x for x in macros[k]["domain"] if x != v]
    kept = []
    for k, m in enumerate(macros):
        if k in bad_type:
            skipped["macro: result type mismatch"] += 1
        elif not m["domain"]:
            skipped["macro: no accepted value"] += 1
        else:
            kept.append(m)
    macros = kept

    # 4. Bodies: every accepted value's wrapper, -O1 with every feature on (as `recipes`).
    for m in macros:
        m["feats"] = [f.strip() for f in m["features"].split(",") if f.strip()]
    union = set(union) | set(f for m in macros for f in m["feats"])
    flags = []
    for f in sorted(union):
        flags += ["-Xclang", "-target-feature", "-Xclang", "+" + f]
    groups = [list(range(len(macros)))[i::8] for i in range(8)]

    def compile_group(group, g):
        # The union misses a feature only a macro's builtin names (`__target__` text is a
        # heuristic): codegen names it, the group recompiles with it. A wrapper that stays
        # refused drops its macro ("no IR body").
        group, extra = list(group), []
        for _ in range(64):
            source = os.path.join(work, "macro_bodies%d.c" % g)
            names, owner = [], {}
            with open(source, "w") as out:
                out.write("#include <%s>\n" % arch["header"])
                for k in group:
                    m = macros[k]
                    for v in m["domain"]:
                        fn = "crux_m_%d__%s" % (k, "x" if v is None else value_name(v))
                        names.append(fn)
                        owner[len(names) + 1] = k
                        expr = call(m, args(m, m["imm"], v))
                        out.write("static %s %s(%s) { %s%s; }\n" % (
                            m["c_ret"], fn, decl(m, m["imm"]),
                            "" if m["c_ret"] == "void" else "return ", expr))
                out.write("void *const crux_arch_table[] = {\n%s};\n" %
                          "".join("    (void *)%s,\n" % n for n in names))
            done = subprocess.run([clang, "--target=" + arch["triple"], "-ffreestanding", "-O1",
                                   "-S", "-emit-llvm", "-ferror-limit=0", "-o", "-", source] +
                                  list(arch["flags"]) + flags + extra,
                                  capture_output=True, text=True)
            if done.returncode == 0:
                return parse_bodies(done.stdout)
            bad, grow = set(), set()
            for line in done.stderr.splitlines():
                d = DIAG.match(line)
                if not d or os.path.basename(d.group(1)) != os.path.basename(source):
                    continue
                need = re.search(r"(?:needs|requires) target feature '?([^'\s]+)", d.group(3))
                names_ = feature_names(need.group(1)) if need else []
                new = [f for f in names_ if "+" + f not in flags + extra]
                if new:
                    grow.update(new)
                else:
                    bad.add(owner.get(int(d.group(2))))
                    note("bodies: %s" % d.group(3)[:160])
            for f in sorted(grow):
                union.add(f)
                extra += ["-Xclang", "-target-feature", "-Xclang", "+" + f]
            bad.discard(None)
            if not bad and not grow:
                sys.exit("gen_arch_intrinsics: macro bodies failed:\n" + done.stderr[-4000:])
            if bad:
                note("bodies: dropped %s" % sorted(macros[k]["name"] for k in bad))
            group = [k for k in group if k not in bad]
        sys.exit("gen_arch_intrinsics: macro bodies did not converge")
    bodies = {}
    for part in parallel([lambda g=g: compile_group(groups[g], g) for g in range(8)]):
        bodies.update(part)
    flags = []
    for f in sorted(union):
        flags += ["-Xclang", "-target-feature", "-Xclang", "+" + f]
    items = []
    for k, m in enumerate(macros):
        for v in m["domain"]:
            expr = call(m, args(m, m["imm"], v))
            items.append(((k, v), "%s crux_b_%d_%s(%s) { %s%s; }" % (
                m["c_ret"], k, "x" if v is None else value_name(v), decl(m, m["imm"]),
                "" if m["c_ret"] == "void" else "return ", expr)))
    refused = backend_refused(clang, work, arch, flags, items)
    kept = []
    for k, m in enumerate(macros):
        m["domain"] = [v for v in m["domain"] if (k, v) not in refused]
        if not m["domain"]:
            skipped["macro: no value the backend selects"] += 1
            continue
        per_value, reason, shape = {}, None, None
        for v in m["domain"]:
            fn = "crux_m_%d__%s" % (k, "x" if v is None else value_name(v))
            if fn not in bodies:
                reason = "no IR body"
                break
            ir_ret, ir_params, body, why = bodies[fn]
            if why:
                reason = "IR: " + why
                break
            if shape is None:
                shape = (ir_ret, ir_params)
            elif shape != (ir_ret, ir_params):
                reason = "immediate changes the signature"
                break
            per_value[v] = "\n".join(body)
        if not reason and len(shape[1]) != len(m["params"]) - (m["imm"] is not None):
            reason = "IR parameter count"
        if reason:
            skipped["macro: " + reason] += 1
            continue
        m["shape"] = shape
        if m["imm"] is None:
            m["body"], m["probe"] = per_value[None], [None]
        else:
            templates, m["values"], m["probe"] = templatize(per_value)
            m["body"] = "\n\n".join(templates)
            if len(m["values"]) > 60000:
                skipped["macro: immediate table too large"] += 1
                continue
        kept.append(m)
    macros = kept

    # 5. Features: the header's `__target__` text, grown by codegen errors until clean, probed
    # with one value per template (a value can pick another builtin: `_mm512_add_round_ps`).
    # One codegen error stops a compile, so each probe is its own compile, in parallel, round by
    # round (a chunk would serialize: its members after the first error wait a round each).
    # Codegen is the oracle: features start empty (the `__target__` text is a guess per header
    # file: gfni.h's 128-bit macros sit under its avx512bw attribute) and the header text is
    # the fallback only when codegen names none (a `__builtin_shufflevector` macro).
    for m in macros:
        m["header_feats"], m["feats"] = m["feats"], []
    pending = [(k, v) for k, m in enumerate(macros) for v in m["probe"]]
    for round_ in range(16):
        if not pending:
            break
        chunks = [pending[i:i + 1] for i in range(len(pending))]

        def probe(chunk, index, round_=round_):
            lines = []
            for k, v in chunk:
                m = macros[k]
                attr = ('__attribute__((target("%s"))) ' % ",".join(m["feats"])
                        if m["feats"] else "")
                ps = ", ".join(([("%s *r" % m["c_ret"])] if m["c_ret"] != "void" else []) +
                               ["%s *a%d" % (t, i) for i, t in enumerate(m["c_params"])
                                if i != m["imm"]]) or "void"
                expr = call(m, args(m, m["imm"], v, pointer=True))
                lines.append("%svoid crux_f_%d_%s(%s) { %s; }" % (
                    attr, k, "x" if v is None else value_name(v), ps,
                    expr if m["c_ret"] == "void" else "*r = " + expr))
            return chunk, diagnose(clang, work, arch, "features%d_%d" % (round_, index),
                                   lines, emit=True, base=False)
        pending = []
        for chunk, errors in parallel([lambda c=c, i=i: probe(c, i)
                                       for i, c in enumerate(chunks)]):
            first_bad = len(chunk)
            for index, messages in errors.items():
                k = chunk[index][0]
                first_bad = min(first_bad, index)
                # Two probe values of one macro can name the same feature in one round: any
                # named feature counts (a need that never clears runs out of rounds: "left").
                grew = False
                for e in messages:
                    need = re.search(r"needs target feature (.+)$", e)
                    names = feature_names(need.group(1)) if need else []
                    need = re.search(r"requires target feature '([^']+)'", e)
                    names += [need.group(1)] if need else []
                    for n in names:
                        grew = True
                        if n not in macros[k]["feats"]:
                            macros[k]["feats"].append(n)
                if grew:
                    pending.append(chunk[index])
                else:
                    macros[k]["broken"] = True
                    note("feature probe: %s %s" % (macros[k]["name"], messages[:2]))
            # A chunk stops at its first error: the members after it are re-probed too.
            pending += [item for item in chunk[first_bad + 1:]
                        if item not in pending and not macros[item[0]].get("broken")]
    left = set(k for k, _ in pending)
    for m in macros:
        m["feats"] = m["feats"] or m["header_feats"]
    rows = []
    for k, m in enumerate(macros):
        if m.get("broken") or k in left:
            skipped["macro: feature probe"] += 1
            note("feature probe left: %s %s" % (m["name"], m["feats"]))
        elif any(f.startswith("no-") for f in m["feats"]):
            skipped["macro: negative feature"] += 1
        elif arch["features"] is not None and not set(m["feats"]) <= arch["features"]:
            skipped["macro: feature not detectable"] += 1
        elif m["imm"] is None:
            rows.append((m["name"], ",".join(m["feats"]), m["ret"], ",".join(m["params"]), None,
                         None, m["shape"][0], ",".join(m["shape"][1]), m["body"], None))
        else:
            rows.append((m["name"], ",".join(m["feats"]), m["ret"], ",".join(m["params"]),
                         m["imm"], m["domain"][0], m["shape"][0], ",".join(m["shape"][1]),
                         m["body"], m["values"]))
    return rows


TOKEN = re.compile(r"0x[0-9A-Fa-f]+|-?\d+|%\d+|[A-Za-z_.$][\w.]*|\S")
LITERAL = re.compile(r"^(?:-?\d+|0x[0-9A-Fa-f]+|poison)$")


def templatize(per_value):
    """{value: body} -> (templates, values text, one probe value per template). Bodies of one token shape share a template;
    a literal that differs between them is a hole `$k`, or `$v` when it is always the value.
    values = one entry per value lo..hi joined by `;`: "" (not accepted), "t" or "t:h0,h1"."""
    groups = collections.OrderedDict()
    for v, body in sorted(per_value.items()):
        tokens = [(m.group(0), m.span()) for m in TOKEN.finditer(body)]
        key = tuple("#" if LITERAL.match(t) else t for t, _ in tokens)
        groups.setdefault(key, []).append((v, body, tokens))
    templates, entry = [], {}
    for t_index, members in enumerate(groups.values()):
        first_body, first_tokens = members[0][1], members[0][2]
        holes, identity = [], []
        for pos, (tok, _) in enumerate(first_tokens):
            if not LITERAL.match(tok):
                continue
            seen = [mem[2][pos][0] for mem in members]
            if len(members) > 1 and all(s == str(mem[0]) for s, mem in zip(seen, members)):
                identity.append(pos)
            elif len(set(seen)) > 1:
                holes.append(pos)
        text = first_body
        marks = {p: "$v" for p in identity}
        marks.update({p: "$%d" % i for i, p in enumerate(holes)})
        for pos in sorted(marks, reverse=True):
            a, b = first_tokens[pos][1]
            text = text[:a] + marks[pos] + text[b:]
        templates.append(text)
        for v, _, tokens in members:
            fill = [tokens[p][0] for p in holes]
            entry[v] = str(t_index) + (":" + ",".join(fill) if fill else "")
    lo, hi = min(per_value), max(per_value)
    probes = [members[0][0] for members in groups.values()]
    return templates, ";".join(entry.get(v, "") for v in range(lo, hi + 1)), probes


def c_string(text):
    # Adjacent literals of <= 4000 source chars (MSVC caps one literal piece at 16380 bytes).
    pieces = [text[i:i + 4000] for i in range(0, max(len(text), 1), 4000)]
    return " ".join('"' + p.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'
                    for p in pieces)


def generate(clang, arch):
    version = run([clang, "--version"]).splitlines()[0]
    if PINNED not in version:
        sys.exit("gen_arch_intrinsics: clang is not the pinned %s: %s" % (PINNED, version))
    work = tempfile.mkdtemp(prefix="crux-arch-")
    try:
        found, input_hash = surface(clang, work, arch)
        skipped = collections.Counter()
        candidates = []
        for name, info in found.items():
            sig = split_signature(info["type"])
            if not sig or info["features"] is None:
                skipped["no signature / target attr"] += 1
                continue
            ret = crux_type(sig[0], "ret", arch["vectors"], arch["scalars"])
            params = [crux_type(p, "param", arch["vectors"], arch["scalars"]) for p in sig[1]]
            if ret is None or None in params:
                skipped["C type outside slice"] += 1
                continue
            feats = [f.strip() for f in info["features"].split(",") if f.strip()]
            if any(f.startswith("no-") for f in feats):
                skipped["negative feature"] += 1
                continue
            if arch["features"] is not None and not set(feats) <= arch["features"]:
                skipped["feature not detectable"] += 1
                continue
            candidates.append((name, feats, ret, params))
        union = set(f for c in candidates for f in c[1])
        bodies = recipes(clang, [c[0] for c in candidates], union, work, arch)
        macros = macro_rows(clang, work, arch, found, skipped, union)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    rows = []
    for name, feats, ret, params in candidates:
        if name not in bodies:
            skipped["no IR body"] += 1
            continue
        ir_ret, ir_params, body, reason = bodies[name]
        if reason:
            skipped["IR: " + reason] += 1
            continue
        if len(ir_params) != len(params):
            skipped["IR parameter count"] += 1
            continue
        rows.append((name, ",".join(feats), ret, ",".join(params), ir_ret, ",".join(ir_params),
                     "\n".join(body)))
    immediates = sum(1 for m in macros if m[4] is not None)
    out = ["// Generated by scripts/gen_arch_intrinsics.py (H7.5, D-H7.7). Do not edit.",
           "// clang: " + version,
           "// %s preprocessed sha256: %s" % (arch["header"], input_hash),
           "// target: " + arch["triple"] + "; rows: %d; skipped: %d" % (
               len(rows) + len(macros), sum(skipped.values())),
           "// macro rows: %d (immediate: %d)" % (len(macros), immediates)]
    for reason, count in sorted(skipped.items()):
        out.append("//   skipped %-36s %d" % (reason + ":", count))
    out.append("// CRUX_ARCH_ROW(name, features, crux result, crux params, IR result, IR params,")
    out.append("//               body: clang -O1 IR lines, `%0..` = parameters)")
    out.append("// CRUX_ARCH_IMM_ROW(.., IR params without the immediate, templates (blank-line")
    out.append("//               separated; `$v` = the value, `$k` = hole k), immediate index,")
    out.append("//               lowest value, values: per value from it `;`-joined, \"\" refused,")
    out.append("//               \"t\" or \"t:h0,h1\" = template t with its holes)")
    for row in rows:
        out.append("CRUX_ARCH_ROW(" + ", ".join(c_string(x) for x in row) + ")")
    for (name, feats, ret, params, imm, lo, ir_ret, ir_params, body, values) in macros:
        fields = [c_string(x) for x in (name, feats, ret, params, ir_ret, ir_params, body)]
        if imm is None:
            out.append("CRUX_ARCH_ROW(" + ", ".join(fields) + ")")
        else:
            out.append("CRUX_ARCH_IMM_ROW(" + ", ".join(fields + [str(imm), str(lo),
                                                                c_string(values)]) + ")")
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--clang")
    parser.add_argument("--out-dir", default=os.path.join(os.path.dirname(__file__), "..", "src",
                                                          "codegen"))
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--arch", choices=sorted(ARCHES), help="only this table")
    args = parser.parse_args()
    clang = find_clang(args.clang)
    for key, arch in ARCHES.items():
        if args.arch and key != args.arch:
            continue
        text = generate(clang, arch)
        out = os.path.join(args.out_dir, arch["out"])
        if args.check:
            with open(out, newline="") as f:
                if f.read() != text:
                    sys.exit("gen_arch_intrinsics: %s is stale" % out)
            continue
        with open(out, "w", newline="\n") as f:
            f.write(text)
        print(text.splitlines()[3])


if __name__ == "__main__":
    main()
