"""ctest c-scalar-twins (R6a.1, r6a-os-interop.md Steps 1b, spec 14): every C scalar both ways
against clang-compiled C, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_c_scalars.py <cruxc> <work_dir>
       python -I tests/interop_twins/test_c_scalars.py --ir-only <c-abi-probe> <work_dir>

Crux calls C (`extern C fn c_echo_* / c_widen_*`) and C calls Crux (`export C fn x_echo_* /
x_widen_*`, driven by the C function `c_drive`). The C object reaches the link line through the
test-only vendor fixture (CRUX_INTERNAL_VENDOR_LINKS / _ROOT) until `crux.toml` libraries land
(R6a.8). `widen` returns the argument as a 64-bit value, so a missing `signext` / `zeroext` on a
SysV caller shows as a wrong result. The IR check compares each definition's / declaration's
extension attributes with `clang -S -emit-llvm` of the same C prototypes (host triple; the Linux
triple runs the same script under G4). `--ir-only` (ctest c-abi-ir) repeats that comparison for all
six targets of the table from tests/c_abi_probe.cpp's IR, without linking or running.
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
WINDOWS = os.name == "nt"
failures = []

# (suffix, Crux type, C type, values, widen?) - values as Crux / C literals.
def scalars(windows):
    return [
        ("char", "c_char", "char", ["-128", "127", "0"], True),
        ("schar", "c_schar", "signed char", ["-128", "127"], True),
        ("uchar", "c_uchar", "unsigned char", ["255", "0"], True),
        ("short", "c_short", "short", ["-32768", "32767"], True),
        ("ushort", "c_ushort", "unsigned short", ["65535", "1"], True),
        ("int", "c_int", "int", ["-2147483648", "2147483647"], True),
        ("uint", "c_uint", "unsigned int", ["4294967295", "7"], True),
        ("long", "c_long", "long", ["-2147483648", "2147483647"], True),
        ("ulong", "c_ulong", "unsigned long", ["4294967295", "3"], True),
        ("llong", "c_longlong", "long long", ["-9223372036854775808", "9223372036854775807"],
         False),
        ("ullong", "c_ulonglong", "unsigned long long", ["18446744073709551615", "5"], False),
        ("size", "c_size", "unsigned long long" if windows else "unsigned long",
         ["18446744073709551615", "9"], False),
        ("ptrdiff", "c_ptrdiff", "long long" if windows else "long", ["-9223372036854775807", "11"],
         False),
        ("bool", "c_bool", "_Bool", ["true", "false"], False),
        ("i8", "i8", "signed char", ["-128", "127"], True),
        ("u16", "u16", "unsigned short", ["65535", "2"], True),
        ("u32", "u32", "unsigned int", ["4294967295", "2"], True),
        ("f32", "f32", "float", ["1.5", "-2.25"], False),
        ("f64", "f64", "double", ["3.125", "-0.5"], False),
        # H7.2: clang passes both in XMM / an H register, IR half / bfloat.
        ("f16", "f16", "_Float16", ["1.5", "-65504.0"], False),
        ("bf16", "bf16", "__bf16", ["2.5", "-0.125"], False),
    ]


SCALARS = scalars(WINDOWS)


def c_literal(ctype, value):
    if value in ("true", "false"):
        return "1" if value == "true" else "0"
    if ctype == "float":
        return value + "f"
    if value.startswith("-") and value[1:] in ("9223372036854775808",):
        return "(-9223372036854775807LL - 1)"
    if value == "-2147483648":
        return "(-2147483647 - 1)"
    if "unsigned" in ctype:
        return value + "ULL"
    return value + ("LL" if "long" in ctype else "")


def crux_source(windows=WINDOWS, scalar_rows=None, ir_only=False):
    scalar_rows = scalar_rows or SCALARS
    lines = ["module app;", "extern C fn c_drive(): c_int;",
             "export C fn x_take(b: c_bool): c_int { if (b) { return 1; } return 0; }"]
    if windows:
        lines.append("extern C fn c_dirty(b: c_bool): c_bool;")
    for s, t, _, _, widen in scalar_rows:
        lines.append(f"extern C fn c_echo_{s}(x: {t}): {t};")
        lines.append(f"export C fn x_echo_{s}(x: {t}): {t} {{ return x; }}")
        if widen:
            lines.append(f"extern C fn c_widen_{s}(x: {t}): i64;")
            lines.append(f"export C fn x_widen_{s}(x: {t}): i64 {{ return x as i64; }}")
    lines.append("fn main(): i32 {")
    lines.append("    var failed: c_int = 0;")
    lines.append("    unsafe {")
    code = 0
    for s, t, _, values, widen in scalar_rows:
        if ir_only:
            # Typed on every target (-128 is no u8, the plain char of linux-arm64); the calls only
            # make lowering declare each extern.
            values = ["false" if t == "c_bool" else "0.0" if t.startswith("f") else "0"]
        for v in values:
            code += 1
            lines.append(f"        if (c_echo_{s}({v}) != {v}) {{ return {code}; }}")
            if widen:
                code += 1
                lines.append(f"        if (c_widen_{s}({v}) != {v}) {{ return {code}; }}")
    if windows:
        # D-C2 port: MSVC returns a bool in AL only; the rest of EAX is garbage.
        lines.append("        if (c_dirty(true) != true) { return 90; }")
        lines.append("        if (c_dirty(false) != false) { return 91; }")
    lines.append("        failed = c_drive();")
    lines.append("    }")
    lines.append("    if (failed != 0) { return 100 + failed; }")
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def c_source(windows=WINDOWS, scalar_rows=None):
    scalar_rows = scalar_rows or SCALARS
    lines = []
    for s, _, c, _, widen in scalar_rows:
        lines.append(f"{c} c_echo_{s}({c} x) {{ return x; }}")
        lines.append(f"{c} x_echo_{s}({c} x);")
        if widen:
            lines.append(f"long long c_widen_{s}({c} x) {{ return (long long)x; }}")
            lines.append(f"long long x_widen_{s}({c} x);")
    lines.append("int x_take(_Bool b);")
    if windows:
        # D-C2 port (was test_bool_c_round_trip): MSVC passes / returns a bool in the low byte
        # with the upper bits unspecified, so 0x100 is false and 0x..01 true both ways.
        lines.append('int x_take_raw(unsigned b) __asm__("x_take");')
        lines.append('unsigned c_dirty_raw(unsigned b) __asm__("c_dirty");')
        lines.append("unsigned c_dirty_raw(unsigned b) { return (b & 0xffu) | 0xabcd00u; }")
    lines.append("int c_drive(void) {")
    lines.append("    if (x_take(1) != 1 || x_take(0) != 0) return 80;")
    if windows:
        lines.append("    if (x_take_raw(0x100u) != 0 || x_take_raw(0xabcdef01u) != 1) return 81;")
    code = 0
    for s, _, c, values, widen in scalar_rows:
        for v in values:
            code += 1
            lit = c_literal(c, v)
            lines.append(f"    if (x_echo_{s}(({c}){lit}) != ({c}){lit}) return {code};")
            if widen:
                code += 1
                lines.append(f"    if (x_widen_{s}(({c}){lit}) != (long long)({c}){lit}) "
                             f"return {code};")
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail[-4000:])
    return condition


EXT = re.compile(r"\b(signext|zeroext)\b")


def ext_shape(header):
    """`define|declare <result attrs> T @name(<params>)` -> (result exts, [param exts])."""
    match = re.match(r"(?:define|declare)\s+([^@]*)@[\w.$\"]+\((.*)\)", header)
    if not match:
        return None
    result = tuple(EXT.findall(match.group(1)))
    params = [tuple(EXT.findall(p)) for p in match.group(2).split(",") if p.strip()]
    return result, params


def headers(ir, kind):
    found = {}
    for line in ir.splitlines():
        m = re.match(rf"{kind}\b[^@]*@\"?([\w$]+)\"?\(", line)
        if m:
            found[m.group(1)] = ext_shape(line)
    return found


def compare_shapes(label, crux_defs, crux_decls, c_defs, c_decls, rows, require_decls):
    """Crux's signature extension attributes against clang's for every echo / widen function."""
    for s, *_rest in rows:
        widen = _rest[-1]
        for stem in ("echo",) + (("widen",) if widen else ()):
            # Crux defines x_*: same shape as clang's declaration of it (C caller side).
            expect(f"{label} x_{stem}_{s} ext attrs match clang",
                   crux_defs.get(f"x_{stem}_{s}") == c_decls.get(f"x_{stem}_{s}"),
                   f"crux {crux_defs.get(f'x_{stem}_{s}')} clang {c_decls.get(f'x_{stem}_{s}')}")
            # Crux declares c_*: same shape as clang's definition (C callee side). At O2 an
            # unused declaration may be gone; then the call was checked by the run.
            name = f"c_{stem}_{s}"
            if name in crux_decls or require_decls:
                expect(f"{label} {name} ext attrs match clang",
                       crux_decls.get(name) == c_defs.get(name),
                       f"crux {crux_decls.get(name)} clang {c_defs.get(name)}")


def ir_only(probe, work):
    """Every target of the table (R6a.1 fix round 1): the extension attributes lowering gives each
    C signature against `clang --target=<triple> -S -emit-llvm`. No linking, no running, so the
    targets this host cannot build (linux-arm64, macOS, Windows ARM64) are compared too."""
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    # One Crux source for every target (the C model only changes the C twin's types).
    (work / "main.cx").write_text(crux_source(False, scalars(False), True), encoding="utf-8")
    probed = subprocess.run([str(probe), str(work / "main.cx")], capture_output=True, text=True,
                            timeout=300)
    if not expect("probe lowers every target", probed.returncode == 0,
                  probed.stdout + probed.stderr):
        return 1
    groups = {}
    current = None
    for line in probed.stdout.splitlines():
        if line.startswith("target "):
            _, name, triple = line.split()
            current = groups.setdefault(name, (triple, []))
        elif current is not None:
            current[1].append(line)
    expect("probe printed the six targets", len(groups) == 6, str(list(groups)))
    for name, (triple, lines) in groups.items():
        windows = name.startswith("windows")
        rows = scalars(windows)
        twin = work / f"twin-{name}.c"
        twin.write_text(c_source(windows, rows), encoding="utf-8")
        emitted = subprocess.run([clang, f"--target={triple}", "-S", "-emit-llvm", "-O0", "-o",
                                  "-", str(twin)], capture_output=True, text=True)
        if not expect(f"{name}: clang emits IR for {triple}", emitted.returncode == 0,
                      emitted.stderr):
            continue
        ir = "\n".join(lines)
        compare_shapes(name, headers(ir, "define"), headers(ir, "declare"),
                       headers(emitted.stdout, "define"), headers(emitted.stdout, "declare"),
                       rows, True)
        # The blocker this guards: AAPCS64 (and Windows ARM64) take plain i8 / i16 / i1, only
        # Apple arm64 and x86_64 SysV extend (Win64 extends nothing but `_Bool`).
        shape = headers(ir, "declare").get("c_echo_short")
        expected = ((("signext",), [("signext",)]) if name in ("linux-x64", "macos-x64",
                                                               "macos-arm64") else ((), [()]))
        expect(f"{name}: c_echo_short extension is {expected[0] or 'none'}", shape == expected,
               str(shape))
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("c abi ir shapes match clang on all targets")
    return 0


def main():
    if sys.argv[1] == "--ir-only":
        return ir_only(Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve())
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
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
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} runs both directions (exit 0, else failing check index)",
               ran.returncode == 0, f"exit {ran.returncode}")
        ir = "".join(p.read_text() for p in sorted(cache.glob("cache/*/ir/*.ll")))
        compare_shapes(level, headers(ir, "define"), headers(ir, "declare"), c_defs, c_decls,
                       SCALARS, level == "O0")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c scalar twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
