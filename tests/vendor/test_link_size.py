"""ctest link-size (vendored-c.md step 6c slice 1, D-C39): pay only for what you use.

1. Hello world (`main` returning 0; no print builtin yet) links only `main` from the Crux side:
   the linker map's surviving symbols from Crux objects, the panic runtime and the 128-bit
   helpers are exactly {main}, in a release and a `--debug=full` build (/DEBUG must not turn
   section GC off).
2. Size gate: the Crux hello world is no larger than its C twin (`int main(void) { return 0; }`)
   linked by the very same captured link line (same linker, CRT, flags).
3. A vendored-style archive (one object, compiled with vendor_c.SECTION_FLAGS) whose caller uses
   one of two functions: the unused function's data is absent from the executable, the used
   one's present, with and without debug info. A C caller stands in for Crux until extern C
   (M3) lets a Crux module call vendored code.
5. io-only (R6a.2a): writing stdout through std::io keeps exactly the stream write path; no
   stdin / read / process / fs / collection code survives.
6. args-only (R6a.3).
7. fs read-only (R6a.4b): fs::read_file keeps the open / read / close path; no write / atomic /
   remove / stream code.
8. VG5: ArrayList-only / explicitly seeded Map programs link no OS random code and no bcrypt;
   a default-keyed Map links the runtime's os_random member.

Usage: test_link_size.py <cruxc> <work dir>
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

failures = []
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
TRIPLE = "x86_64-pc-windows-msvc" if WINDOWS else "x86_64-unknown-linux-gnu"
# A debug (O0) hello world keeps the Crux body beside the C entry point.
HELLO_DEBUG = {"main", "crux_fn_hello$main"}
# Reached from main: validate + its private helpers, used_helper (not unused_helper, not the other
# utf8 functions).
MULTI_DEBUG = {"main", "crux_fn_multi$main", "crux_fn_multi$used_helper", "crux_fn_std.string.utf8$validate",
               "crux_fn_std.string.utf8$step", "crux_fn_std.string.utf8$fail",
               "crux_fn_std.string.utf8$continuation"}
# Reached from an io-only main (generic instances without their `$g<hash>` suffix).
SYS = "crux_fn_std.sys." + ("windows" if WINDOWS else "posix")
IO_DEBUG = {"main", "crux_fn_io_only$main", "crux_fn_std.io.stdio$stdout", "crux_fn_std.io.stream$write_all",
            "crux_fn_std.io.stdio$Stdout.Write.write", "crux_fn_std.io.stdio$write_os", "crux_fn_std.io.error$os_error",
            "crux_fn_std.io.error$kind_of", SYS + "$std_handle", SYS + "$write_handle"}
IO_DEBUG.add(SYS + ("$win32_code" if WINDOWS else "$errno"))
# R6a.2b: stdout() asks whether the handle is a console; on Windows the console branch converts
# UTF-8 -> UTF-16 (std::string::utf16 converter + the utf8 decoder it uses) for WriteConsoleW.
IO_DEBUG.add("crux_fn_std.io.stdio$console_of")
if WINDOWS:
    IO_DEBUG.update({"crux_fn_std.io.stdio$write_console", SYS + "$is_console", SYS + "$write_console",
                     "crux_fn_std.string.utf16$Utf8ToUtf16.new", "crux_fn_std.string.utf16$Utf8ToUtf16.convert",
                     "crux_fn_std.string.utf16$convert_step", "crux_fn_std.string.utf16$put_point",
                     "crux_fn_std.string.utf8$decode_next", "crux_fn_std.string.utf8$first_error",
                     "crux_fn_std.string.utf8$maximal_subpart", "crux_fn_std.string.utf8$step",
                     "crux_fn_std.string.utf8$fail", "crux_fn_std.string.utf8$continuation"})
else:
    # POSIX: errno values that differ per OS map through `os_kind`; the console branch keeps the
    # POSIX `write_console` stub and its `Utf8ToUtf16.new` state (pinned from a Linux run).
    IO_DEBUG.update({"crux_fn_std.io.error$os_kind", "crux_fn_std.io.stdio$write_console",
                     "crux_fn_std.string.utf16$Utf8ToUtf16.new"})
# D780 (sv-std2d): `"..".bytes()` is the std leaf's `StringView.bytes`; D787 inlines that
# projection at the call site at O0 too, so no `StringView.bytes` body is linked (the exact
# sets above stay pinned).


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print("     " + str(detail).replace("\n", "\n     ")[:4000])
    return condition


def build(cruxc, work, label, *extra, source="hello.cx"):
    """Fresh-cache cruxc build of `source`; returns (run, exe, link line, map text)."""
    exe = work / (label + EXE)
    line_file, map_file = work / f"{label}.link", work / f"{label}.map"
    env = dict(os.environ, CRUX_INTERNAL_LINK_LINE=str(line_file), CRUX_INTERNAL_LINK_MAP=str(map_file))
    run = subprocess.run([str(cruxc), "build", str(work / source), "-o", str(exe), "--cache-root",
                          str(work / ("cache-" + label)), *extra], capture_output=True, text=True,
                         timeout=300, cwd=work, env=env)
    line = line_file.read_text(encoding="utf-8").splitlines() if line_file.is_file() else []
    text = map_file.read_text(encoding="utf-8", errors="replace") if map_file.is_file() else ""
    return run, exe, line, text


def crux_inputs(line, work):
    """The link inputs cruxc supplied (objects in the cache, the staged runtime / helpers)."""
    root = str(work / "cache-")
    return [arg for arg in line if arg.startswith(root)]


def surviving_symbols(map_text, inputs):
    """Symbols the linker map places from `inputs` (file names; archive members included);
    `inputs` None = from every input."""
    names = None if inputs is None else {Path(path).name for path in inputs}
    symbols = set()
    if WINDOWS:
        # lld-link: ` 0001:00000000  <symbol>  <address>  [f] [i] <object>`; an archive member
        # reads `<lib stem>:<member>.o` (`builtins:crux_math_sin.o`, no `.a`), so an archive
        # input also matches by its stem.
        if names is not None:
            names = names | {Path(name).stem for name in names if name.endswith((".a", ".lib"))}
        for row in map_text.splitlines():
            parts = row.split()
            if len(parts) >= 4 and re.match(r"^[0-9a-f]{4}:[0-9a-f]{8}$", parts[0]):
                source = parts[-1]
                if names is None or any(source == name or source.startswith(name + "(")
                                        or source.startswith(name + ":") for name in names):
                    symbols.add(parts[1])
        return symbols
    # ld.lld: `VMA LMA Size Align Out In Symbol`; an input section row names `<file>:(<section>)`,
    # the symbol rows below it carry a bare name.
    current = None
    for row in map_text.splitlines()[1:]:
        parts = row.split()
        if len(parts) < 5:
            continue
        last = row[row.rfind(" ") + 1:] if len(parts) == 5 else " ".join(parts[4:])
        if ":(" in last:
            path = last.split(":(")[0]
            member = re.match(r"^(.*)\((.*)\)$", path)
            current = names is None or Path(member.group(1) if member else path).name in names
        elif current and len(parts) == 5 and not last.startswith("."):
            symbols.add(last)
        elif len(parts) == 5 and last.startswith("."):
            current = None  # an output section row
    return symbols


def relink(line, work, inputs_now, output, extra=()):
    """The captured cruxc link line with its Crux inputs replaced by `inputs_now`."""
    ours = set(crux_inputs(line, work))
    staged = re.compile(r"[^\s\"]*\.crux-staged-[^\s\"]*")
    command, placed = [], False
    for arg in line:
        if arg in ours:
            if not placed:
                command.extend(str(p) for p in inputs_now)
                placed = True
            continue
        if arg.startswith("/MAP:") or arg.startswith("-Map="):
            continue
        if arg.lower().startswith("-out:"):
            command.append("-out:" + str(output))
        else:
            command.append(str(output) if staged.fullmatch(arg) else arg)
    command.extend(extra)
    return subprocess.run(command, capture_output=True, text=True, timeout=300, cwd=work)


def compile_c(clang, source, obj, *flags):
    pic = [] if WINDOWS else ["-fPIE"]
    subprocess.run([clang, f"--target={TRIPLE}", "-O2", *pic, *flags, "-c", str(source), "-o", str(obj)],
                   check=True)


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "hello.cx").write_text("module hello;\n\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")

    run, exe, line, release_map = build(cruxc, work, "release", "--release")
    if not expect("hello builds", run.returncode == 0 and exe.is_file(), run.stdout + run.stderr):
        return finish(work)
    expect("hello runs", subprocess.run([str(exe)]).returncode == 0)
    # R8.1 slice 3 (pay for what you use): no thread runtime in a program that starts no thread:
    # no OS thread import, no std::thread panic hooks.
    image = exe.read_bytes()
    threads = [name for name in (b"CreateThread", b"pthread_create") if name in image]
    threads += [name for name in ("crux_rt_threads_started", "crux_rt_main_thread",
                                  "crux_rt_record_main_thread",
                                  "crux_rt_thread_label", "crux_rt_thread_current",
                                  "crux_rt_thread_start") if name in release_map]
    expect("hello: no thread runtime linked", not threads, f"{threads}")
    inputs = crux_inputs(line, work)
    expect("link line has Crux object + runtime inputs", len(inputs) >= 3, f"{line}")

    # 2. Size gate vs the C twin on the same link line (its map = what the CRT itself needs).
    (work / "twin.c").write_text("int main(void) {\n    return 0;\n}\n", encoding="utf-8")
    compile_c(clang, work / "twin.c", work / "twin.o")
    twin = work / ("twin" + EXE)
    twin_map = work / "twin.map"
    linked = relink(line, work, [work / "twin.o"], twin,
                    [("/MAP:" if WINDOWS else "-Map=") + str(twin_map)])
    twin_symbols = set()
    if expect("C twin links", linked.returncode == 0 and twin.is_file(), linked.stdout + linked.stderr):
        crux_size, twin_size = exe.stat().st_size, twin.stat().st_size
        print(f"     hello world bytes: crux {crux_size}, C twin {twin_size}")
        expect("crux hello <= C twin", crux_size <= twin_size, f"crux {crux_size} > twin {twin_size}")
        twin_symbols = surviving_symbols(twin_map.read_text(encoding="utf-8", errors="replace"), None)

    # 1. From Crux objects + runtime only the pinned entry symbols survive, plus CRT inline
    # COMDATs the C twin links too (e.g. UCRT `__local_stdio_printf_options`: the runtime's copy
    # wins as the first definition, but the CRT needs it anyway). Debug (O0) keeps the Crux
    # body `crux_fn_hello$main` beside the C `main` (inlined at O2).
    def check_symbols(label, symbols, pinned):
        # `<fn>.<local>`: a function-local static of a CRT-shared inline (the CRT's own copy
        # names it the MSVC way, so the twin's map spells it differently).
        own = {s for s in symbols - twin_symbols if s.split(".")[0] not in twin_symbols}
        print(f"     {label} symbols from Crux inputs: {sorted(symbols)}")
        expect(f"{label}: only {sorted(pinned)} + CRT-shared survive from Crux / runtime inputs",
               own == pinned and twin_symbols, f"not in C twin: {sorted(own)}")

    check_symbols("release", surviving_symbols(release_map, inputs), {"main"} - twin_symbols)
    run, debug_exe, debug_line, debug_map = build(cruxc, work, "debug", "--debug=full")
    if expect("debug hello builds", run.returncode == 0, run.stdout + run.stderr):
        check_symbols("debug (GC stays on with debug info)",
                      surviving_symbols(debug_map, crux_inputs(debug_line, work)),
                      HELLO_DEBUG - twin_symbols)

    # 4. Slice 2 (D-C40): a program calling one std function (utf8::validate) and one of two own
    # helpers keeps only the reachable set: one section per function, so the CGU's unused std /
    # Crux functions are dropped even at O0 with debug info. O2 inlines the rest into `main`:
    # D-P2.30 per-module CGUs copy small callee bodies (validate) into main's CGU, and with them
    # every private function they reach (step, 2.5 KB), so all of it inlines as whole-program did.
    (work / "multi.cx").write_text(
        "module multi;\nimport std::string::utf8;\n\n"
        "fn used_helper(x: i32): i32 {\n    return x + 1;\n}\n\n"
        "fn unused_helper(x: i32): i32 {\n    return x * 7;\n}\n\n"
        "fn main(): i32 {\n    if (!utf8::validate(\"h\\u{E9}llo\".bytes())) {\n        return 100;\n    }\n"
        "    return used_helper(41) - 42;\n}\n", encoding="utf-8")
    for label, extra, pinned in (("multi", ["--release"], {"main"}), ("multi-debug", ["--debug=full"], MULTI_DEBUG)):
        built, multi_exe, multi_line, text = build(cruxc, work, label, *extra, source="multi.cx")
        if expect(f"{label}: builds", built.returncode == 0 and multi_exe.is_file(), built.stdout + built.stderr):
            expect(f"{label}: runs", subprocess.run([str(multi_exe)]).returncode == 0)
            # Crux functions pinned exactly; the O0 bounds checks reach the panic runtime, whose
            # symbols (crux_panic, its printf / literals) are not Crux functions.
            symbols = surviving_symbols(text, crux_inputs(multi_line, work))
            print(f"     {label} symbols from Crux inputs: {sorted(symbols)}")
            own = {s for s in symbols if s.startswith("crux_fn_") or s == "main"}
            expect(f"{label}: Crux functions == reachable set", own == pinned, f"{sorted(own)}")

    # 5. R6a.2a io-only: a program writing stdout through std::io keeps only the stream path
    # (stdout, write_all, the backend write + its error map); no read / stdin / read_to_end,
    # no process / fs symbols, at O0 with debug info too.
    (work / "io.cx").write_text(
        "module io_only;\nimport std::io;\n\n"
        "fn main(): i32 {\n    var out = io::stdout();\n"
        "    match io::write_all(&mut out, \"io-ok\".bytes()) {\n        ok() => {\n            return 0;\n"
        "        },\n        err(e) => {\n            return 1;\n        },\n    }\n}\n", encoding="utf-8")
    for label, extra in (("io", ["--release"]), ("io-debug", ["--debug=full"])):
        built, io_exe, io_line, text = build(cruxc, work, label, *extra, source="io.cx")
        if expect(f"{label}: builds", built.returncode == 0 and io_exe.is_file(), built.stdout + built.stderr):
            ran = subprocess.run([str(io_exe)], capture_output=True)
            expect(f"{label}: runs", ran.returncode == 0 and ran.stdout == b"io-ok", f"{ran}")
            symbols = surviving_symbols(text, crux_inputs(io_line, work))
            own = {s for s in symbols if s.startswith("crux_fn_") or s == "main"}
            print(f"     {label} Crux functions: {sorted(own)}")
            banned = [s for s in own if any(p in s for p in (
                "std.process", "std.fs", "read", "stdin", "stderr", "collection"))]
            expect(f"{label}: no read / process / fs / collection code", not banned, f"{sorted(banned)}")
            # H7.7: the CR math members sit in the runtime archive; a program without math
            # methods links none of them (hello --release stayed 156672 B through H7.7).
            math = sorted(s for s in symbols if s.startswith("crux_math_"))
            expect(f"{label}: no CR math member linked", not math, f"{math}")
            if label == "io-debug":
                plain = {re.sub(r"\$g[0-9a-f]+$", "", s) for s in own}
                expect(f"{label}: Crux functions == stream write path", plain == IO_DEBUG, f"{sorted(plain)}")

    # Positive control for the check above: a program calling `.sin()` links a CR math member
    # (Windows map rows name it `builtins:crux_math_<fn>.o`), so the filter can see one.
    (work / "math.cx").write_text(
        "module math_only;\n\n"
        "fn main(): i32 {\n    let x: f32 = 0.5;\n    return (x.sin() * 2.0) as i32;\n}\n", encoding="utf-8")
    built, math_exe, math_line, text = build(cruxc, work, "math", "--release", source="math.cx")
    if expect("math: builds", built.returncode == 0 and math_exe.is_file(), built.stdout + built.stderr):
        math = sorted(s for s in surviving_symbols(text, crux_inputs(math_line, work)) if s.startswith("crux_math_"))
        expect("math: a `.sin()` program links a CR math member", bool(math), f"{math}")

    # 6. R6a.3 args-only: a program counting env::args keeps the args path (Windows: own
    # command-line split; POSIX: the runtime argv hook) and no var / current_dir / stdout code.
    (work / "args.cx").write_text(
        "module args_only;\nimport std::env;\n\n"
        "fn main(): i32 {\n    return env::args().len() as i32;\n}\n", encoding="utf-8")
    for label, extra in (("args", ["--release"]), ("args-debug", ["--debug=full"])):
        built, args_exe, args_line, text = build(cruxc, work, label, *extra, source="args.cx")
        if expect(f"{label}: builds", built.returncode == 0 and args_exe.is_file(), built.stdout + built.stderr):
            ran = subprocess.run([str(args_exe), "one", "two words", ""])
            expect(f"{label}: runs", ran.returncode == 4, f"{ran}")
            symbols = surviving_symbols(text, crux_inputs(args_line, work))
            own = {s for s in symbols if s.startswith("crux_fn_") or s == "main"}
            print(f"     {label} Crux functions: {sorted(own)}")
            banned = [s for s in own if any(p in s for p in (
                "var_os", "current_dir", "env_var", "stdout", "write", "std.process", "std.fs"))]
            expect(f"{label}: no var / cwd / stream code", not banned, f"{sorted(banned)}")
            if label == "args-debug":
                expect(f"{label}: args path kept", any(s.startswith("crux_fn_std.env$args") for s in own) and
                       any(s.startswith(SYS + "$args") for s in own), f"{sorted(own)}")

    # 7. R6a.4b fs read-only: a program calling fs::read_file keeps the open / read / close path
    # and no write / atomic / remove / stream / env code.
    (work / "fs_read.cx").write_text(
        "module fs_read;\nimport std::fs;\nimport std::memory::AllocRef;\nimport std::path::PathView;\n\n"
        "fn main(): i32 {\n    match fs::read_file(\"fs_read.cx\", AllocRef.heap()) {\n"
        "        ok(data) => {\n            if (data.len() > 10) {\n                return 0;\n            }\n"
        "            return 1;\n        },\n        err(e) => {\n            return 2;\n        },\n    }\n}\n",
        encoding="utf-8")
    for label, extra in (("fs", ["--release"]), ("fs-debug", ["--debug=full"])):
        built, fs_exe, fs_line, text = build(cruxc, work, label, *extra, source="fs_read.cx")
        if expect(f"{label}: builds", built.returncode == 0 and fs_exe.is_file(), built.stdout + built.stderr):
            ran = subprocess.run([str(fs_exe)], cwd=work)
            expect(f"{label}: runs", ran.returncode == 0, f"{ran}")
            symbols = surviving_symbols(text, crux_inputs(fs_line, work))
            own = {s for s in symbols if s.startswith("crux_fn_") or s == "main"}
            print(f"     {label} Crux functions: {sorted(own)}")
            banned = [s for s in own if any(p in s for p in (
                "write", "atomic", "remove", "rename", "entropy", "stdout", "std.env", "std.process"))]
            expect(f"{label}: no write / atomic / remove / stream code", not banned, f"{sorted(banned)}")
            if label == "fs-debug":
                expect(f"{label}: read path kept", any("$read_file" in s for s in own) and
                       any(s.startswith(SYS + "$open_file") for s in own), f"{sorted(own)}")

    # 8. VG5: a program importing std::collection (ArrayList only, or a Map with an explicit
    # seed) loads no OS-layer random module, links no OS random code and (Windows) puts no
    # bcrypt on the link line; a default-keyed Map links the runtime's os_random member (its
    # own directive brings bcrypt) and draws a key.
    vg5 = {
        "vg5_list": "import std::collection::ArrayList;\n\nfn main(): i32 {\n"
                    "    var xs = ArrayList<i32>.new();\n    xs.push(3);\n    return (xs.len() as i32) - 1;\n}\n",
        "vg5_seed": "import std::collection::Map;\n\nfn main(): i32 {\n"
                    "    var m = Map<i32, i32>.with_seed(1, 2);\n    discard m.insert(1, 2);\n"
                    "    return (m.len() as i32) - 1;\n}\n",
        "vg5_default": "import std::collection::Map;\n\nfn main(): i32 {\n"
                       "    var m = Map<i32, i32>.new();\n    discard m.insert(1, 2);\n"
                       "    return (m.len() as i32) - 1;\n}\n",
    }
    for label, body in vg5.items():
        (work / f"{label}.cx").write_text(f"module {label};\n" + body, encoding="utf-8")
        built, vg_exe, vg_line, text = build(cruxc, work, label, "--release", source=f"{label}.cx")
        if not expect(f"{label}: builds", built.returncode == 0 and vg_exe.is_file(), built.stdout + built.stderr):
            continue
        expect(f"{label}: runs", subprocess.run([str(vg_exe)]).returncode == 0)
        symbols = surviving_symbols(text, None)
        reached = sorted(s for s in symbols if "random" in s.lower() or "bcrypt" in s.lower())
        libs = [arg for arg in vg_line if "bcrypt" in arg.lower()]
        if label == "vg5_default":
            expect(f"{label}: OS random source linked", "crux_rt_os_random" in symbols, f"{reached}")
        else:
            expect(f"{label}: no OS random code", not reached, f"{reached}")
            expect(f"{label}: no bcrypt on the link line", not libs, f"{libs}")

    # 3. Unused vendored function out, used one in (release + debug link).
    (work / "fixv.c").write_text(
        'const char* crux_fixture_used(void) { return "CRUX_MARKER_USED_6c"; }\n'
        'const char* crux_fixture_unused(void) { return "CRUX_MARKER_UNUSED_6c"; }\n', encoding="utf-8")
    (work / "caller.c").write_text(
        "const char* crux_fixture_used(void);\n"
        "int main(void) { return crux_fixture_used()[0] == 'C' ? 0 : 1; }\n", encoding="utf-8")
    debug_flags = ["/DEBUG"] if WINDOWS else []
    for label, extra in (("vendored", []), ("vendored-debug", debug_flags)):
        # The debug leg's objects carry debug info (-g: DWARF sections on Linux, CodeView on
        # Windows), so "GC stays on with debug info" is tested on both OS.
        cflags = ["-g"] if label.endswith("debug") else []
        fixv, caller = work / f"fixv-{label}.o", work / f"caller-{label}.o"
        compile_c(clang, work / "fixv.c", fixv, *vendor_c.SECTION_FLAGS, *cflags)
        archive = work / f"fixv-{label}" / "fixv-1.0.a"
        archive.parent.mkdir(exist_ok=True)
        subprocess.run([ar, "rcs", str(archive), str(fixv)], check=True)
        compile_c(clang, work / "caller.c", caller, *cflags)
        out = work / (label + EXE)
        linked = relink(line, work, [caller, archive], out, extra)
        if expect(f"{label}: links", linked.returncode == 0 and out.is_file(), linked.stdout + linked.stderr):
            data = out.read_bytes()
            expect(f"{label}: runs", subprocess.run([str(out)]).returncode == 0)
            expect(f"{label}: used vendored data present", b"CRUX_MARKER_USED_6c" in data)
            expect(f"{label}: unused vendored function absent", b"CRUX_MARKER_UNUSED_6c" not in data)
    return finish(work)


def finish(work):
    if failures:
        print(f"test_link_size: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_link_size: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
