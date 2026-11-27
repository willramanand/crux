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


def c_string(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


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
    out = ["// Generated by scripts/gen_arch_intrinsics.py (H7.5, D-H7.7). Do not edit.",
           "// clang: " + version,
           "// %s preprocessed sha256: %s" % (arch["header"], input_hash),
           "// target: " + arch["triple"] + "; rows: %d; skipped: %d" % (len(rows),
                                                                      sum(skipped.values()))]
    for reason, count in sorted(skipped.items()):
        out.append("//   skipped %-28s %d" % (reason + ":", count))
    out.append("// CRUX_ARCH_ROW(name, features, crux result, crux params, IR result, IR params,")
    out.append("//               body: clang -O1 IR lines, `%0..` = parameters)")
    for row in rows:
        out.append("CRUX_ARCH_ROW(" + ", ".join(c_string(x) for x in row) + ")")
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--clang")
    parser.add_argument("--out-dir", default=os.path.join(os.path.dirname(__file__), "..", "src",
                                                          "codegen"))
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    clang = find_clang(args.clang)
    for arch in ARCHES.values():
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
