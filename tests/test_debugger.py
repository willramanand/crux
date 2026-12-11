"""H1.1 debug-info checks (docs/architecture/debug-sanitizers.md step 1).

  test_debugger.py CRUXC LLVM_BIN WORK MODE [DEBUGGER]

MODE:
  code      every CGU object's disassembly (all executable sections) is equal for --debug=none
            and --debug=lines, O0 and O2 (D78: object level; the PE layout shifts .rdata).
  corpus    every examples/*.cx builds at --debug=lines O0 + O2 under the sink check (LLVM verifier
            with debug info).
  remap     the same module built from two directories with --remap-path-prefix gives byte-equal
            objects.
  lldb-vars DEBUGGER = lldb: tests/debugger/vars.cx at --debug=full O0 prints each H1.2a kind
            (scalars, struct, alias, reference, params, shadowed local) as expected (D295);
            tests/debugger/atomics.cx prints Atomic<T> values around an atomic RMW (H4.2b).
  lldb-enums DEBUGGER = lldb: tests/debugger/enums.cx at --debug=full O0 prints C-like + payload
            enums, optionals, results, a recursive `own` list node, if-let / arm bindings (D296).
  lldb-arrays DEBUGGER = lldb: tests/debugger/arrays.cx at --debug=full O0 prints fixed arrays
            (nested, of structs), a view's len + elements via ptr, real fn signatures (H1.2c).
  lldb-async DEBUGGER = lldb: tests/debugger/async.cx at --debug=full O0: an async fn's frame
            locals (parameter, local, awaited result) print after its await resumes (R9).
  lldb-formatters DEBUGGER = lldb: runtime/debug/crux_lldb.py loaded, views / payload enums /
            optionals / results / i8 print formatted (H1.3b); ArrayList lists its elements and
            String shows its text (R5.4c / R5.5c, tests/debugger/lists.cx).
  natvis    runtime/debug/crux.natvis is well-formed natvis; Windows: the debug PDB embeds it +
            one entry per payload enum (D500).
  pdb       (Windows) the PDB is published with the executable under `<out>.pdb`, which the
            executable names; nothing staged is left; --debug=none retires it.
  lldb | gdb | cdb
            DEBUGGER (the tool path, or "" when CMake found none) breaks by file:line in
            tests/debugger/lines.cx, `bt` shows the Crux caller line, and a break on crux_panic
            shows the failing check's line. A missing debugger FAILS with an install hint (D77,
            D290, D292), never skips.
"""
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "debugger" / "lines.cx"
# lines.cx: twice's body, the call in the loop, the overflowing `+=`, the call to bump.
TWICE_LINE, CALL_LINE, PANIC_LINE, BUMP_CALL_LINE = 4, 16, 9, 18
INSTALL = {
    "gdb": "install gdb (WSL / Linux: sudo apt install gdb)",
    "cdb": "install the Windows SDK 'Debugging Tools for Windows' (cdb.exe)",
    "lldb": "lldb ships with LLVM 23 (Win: <LLVM>/bin/lldb.exe, Linux: lldb-23)",
}
EXE = ".exe" if os.name == "nt" else ""


def fail(message: str) -> int:
    print(f"test_debugger: FAIL: {message}", file=sys.stderr)
    return 1


BITFIELDS_SOURCE = """module bitfields;
import std::memory;

c struct Flags {
    @layout::bits(3) low: u32;
    @layout::bits(29) high: u32;
}

fn main(): i32 {
    let flags = memory::bitcast<Flags>(0x12345678 as u32);
    return 0;
}
"""


def build(cruxc: str, source: Path, output: Path, cache: Path, *flags: str) -> None:
    result = subprocess.run([cruxc, "build", str(source), "-o", str(output), "--cache-root", str(cache), *flags],
                            capture_output=True, text=True, timeout=300)
    if result.returncode != 0:
        raise RuntimeError(f"cruxc build {' '.join(flags)} failed: {result.stdout}{result.stderr}")


def objects(cache: Path) -> list[Path]:
    found = sorted(Path(p) for p in glob.glob(str(cache / "objects" / "**" / "*"), recursive=True)
                   if Path(p).is_file())
    if not found:
        raise RuntimeError(f"no objects under {cache}")
    return found


def disassembly(llvm_bin: Path, obj: Path) -> str:
    tool = llvm_bin / f"llvm-objdump{EXE}"
    if not tool.exists():
        tool = llvm_bin / f"llvm-objdump-23{EXE}"
    text = subprocess.run([str(tool), "-d", str(obj)], capture_output=True, text=True, check=True).stdout
    # The first lines name the file; the rest is every executable section, bytes + instructions.
    return "\n".join(line for line in text.splitlines() if str(obj) not in line)


def check_code(cruxc: str, llvm_bin: Path, work: Path) -> int:
    failures = 0
    # lines.cx (line tables), vars.cx (H1.2a: types + variable records at full), enums.cx (H1.2b).
    for source in (SOURCE, HERE / "debugger" / "vars.cx", HERE / "debugger" / "enums.cx",
                   HERE / "debugger" / "arrays.cx"):
        # O0 `--debug=full` always takes LLVM (fast_x64 emits line tables only, 0875e7359), so the
        # O0 default (fast_x64 where it applies) compares none vs lines and LLVM compares all three.
        for level, backend, levels in (("", "", ("none", "lines")),
                                       ("", "--backend=llvm", ("none", "lines", "full")),
                                       ("--release", "", ("none", "lines", "full"))):
            sets = {}
            for debug in levels:
                cache = work / f"code-{source.stem}-{debug}{level}{backend}"
                shutil.rmtree(cache, ignore_errors=True)
                flags = [f"--debug={debug}"] + [f for f in (level, backend) if f]
                build(cruxc, source, work / f"code-{debug}{EXE}", cache, *flags)
                sets[debug] = sorted(disassembly(llvm_bin, obj) for obj in objects(cache))
            name = f"{source.name} " + ("O2" if level else "O0") + (f" {backend}" if backend else "")
            if not any(sets["none"]):
                failures += fail(f"{name}: no disassembly")
            for debug in levels[1:]:
                if sets["none"] != sets[debug]:
                    failures += fail(f"{name}: executable sections differ between --debug=none and --debug={debug}")
            print(f"code {name}: {len(sets['none'])} objects compared " + " vs ".join(levels))
    return failures


def check_remap(cruxc: str, work: Path) -> int:
    digests = []
    for side in ("a", "b"):
        root = work / f"remap-{side}"
        shutil.rmtree(root, ignore_errors=True)
        root.mkdir(parents=True)
        shutil.copyfile(SOURCE, root / "lines.cx")
        build(cruxc, root / "lines.cx", root / f"lines{EXE}", root / "cache", "--debug=lines",
              f"--remap-path-prefix={root}=/src")
        digests.append(sorted(hashlib.sha256(obj.read_bytes()).hexdigest() for obj in objects(root / "cache")))
    if digests[0] != digests[1]:
        return fail("objects differ between build directories under --remap-path-prefix")
    print(f"remap: {len(digests[0])} objects byte-equal across directories")
    return 0


def check_pdb(cruxc: str, llvm_bin: Path, work: Path) -> int:
    # Windows: the PDB is linked beside the staged executable and published with it (H1.2a): the
    # executable names `<out>.pdb` (not the staged name), no staged file survives, and a later
    # --debug=none build retires the PDB.
    root = work / "pdb"
    shutil.rmtree(root, ignore_errors=True)
    root.mkdir(parents=True)
    exe, pdb = root / f"p{EXE}", root / "p.pdb"
    build(cruxc, SOURCE, exe, root / "cache", "--debug=lines")
    failures = 0
    if not pdb.exists():
        failures += fail("pdb: p.pdb missing after a --debug=lines build")
    leftovers = [p.name for p in root.iterdir() if "crux-staged" in p.name]
    if leftovers:
        failures += fail(f"pdb: staged files left: {leftovers}")
    tool = llvm_bin / f"llvm-readobj{EXE}"
    text = subprocess.run([str(tool), "--coff-debug-directory", str(exe)], capture_output=True, text=True,
                          check=True).stdout
    names = [line.split(":", 1)[1].strip() for line in text.splitlines() if "PDBFileName" in line]
    if names != ["p.pdb"]:
        failures += fail(f"pdb: executable names {names}, want ['p.pdb']")
    build(cruxc, SOURCE, exe, root / "cache", "--debug=none")
    if pdb.exists():
        failures += fail("pdb: p.pdb survives a --debug=none build")
    if not failures:
        print("pdb: published with the executable, named p.pdb, retired at --debug=none")
    return failures


def check_names(cruxc: str, llvm_bin: Path, work: Path) -> int:
    # D501: a nested optional is `Optional<Optional<i32>>`, never the mixed `Optional<i32?>`.
    root = work / "names"
    shutil.rmtree(root, ignore_errors=True)
    root.mkdir(parents=True)
    exe = root / f"nested{EXE}"
    build(cruxc, HERE / "debugger" / "nested.cx", exe, root / "cache", "--debug=full")
    if os.name == "nt":
        tool, args, target = llvm_bin / f"llvm-pdbutil{EXE}", ["dump", "-types"], exe.with_suffix(".pdb")
    else:
        tool, args, target = llvm_bin / "llvm-dwarfdump", ["--debug-info"], exe
        if not tool.exists():
            tool = llvm_bin / "llvm-dwarfdump-23"
    text = subprocess.run([str(tool), *args, str(target)], capture_output=True, text=True, check=True).stdout
    failures = 0
    if "Optional<Optional<i32>>" not in text:
        failures += fail("names: no Optional<Optional<i32>> type")
    if "Optional<i32?>" in text:
        failures += fail("names: mixed Optional<i32?> name")
    # H3.3a: bitfield members are bitfields in the debug info (bit size + bit offset), not
    # whole u32 members at a bit offset. The source is written here, not committed: the Crux
    # formatter's layout twin (tests/test_fmt_cx.py walks every .cx) has no `@` attributes yet.
    bits_source = root / "bitfields.cx"
    bits_source.write_text(BITFIELDS_SOURCE)
    bits_exe = root / f"bitfields{EXE}"
    build(cruxc, bits_source, bits_exe, root / "cache", "--debug=full")
    bits_target = bits_exe.with_suffix(".pdb") if os.name == "nt" else bits_exe
    bits = subprocess.run([str(tool), *args, str(bits_target)], capture_output=True, text=True,
                          check=True).stdout
    if os.name == "nt":
        found = True
        for name, offset, size in (("low", 0, 3), ("high", 3, 29)):
            member = re.search(r"LF_MEMBER \[name = `" + name + r"`, Type = (0x[0-9A-F]+)", bits)
            found = found and member is not None and re.search(
                member.group(1) + r" \| LF_BITFIELD [^\n]*\n\s*type = [^\n]*, bit offset = " +
                f"{offset}, # bits = {size}", bits) is not None
    else:
        found = (re.search(r"DW_AT_name\s+\(\"low\"\)(?:(?!DW_TAG).)*DW_AT_bit_size\s+\(0x0*3\)",
                           bits, re.S) is not None and
                 re.search(r"DW_AT_name\s+\(\"high\"\)(?:(?!DW_TAG).)*DW_AT_bit_size\s+\(0x0*1d\)",
                           bits, re.S) is not None)
    if not found:
        failures += fail("names: bitfield members lack their bit sizes")
    if not failures:
        print("names: nested optional named Optional<Optional<i32>>; bitfield bit sizes")
    return failures


def check_corpus(cruxc: str, work: Path) -> int:
    # Every examples/*.cx at --debug=lines, O0 + O2, with the sink check on: the driver's LLVM
    # verifier (debug info included) must accept each module, and the stripped module must still
    # equal the TextSink text.
    failures = built = 0
    environment = dict(os.environ, CRUX_INTERNAL_SINK_CHECK="1")
    for source in sorted((HERE.parent / "examples").glob("*.cx")):
        for level in ([], ["--release"]):
            result = subprocess.run([cruxc, "build", str(source), "-o", str(work / f"corpus{EXE}"), "--cache-root",
                                     str(work / "corpus-cache"), "--debug=full", *level],
                                    capture_output=True, text=True, timeout=300, env=environment)
            output = result.stdout + result.stderr
            # Examples that are meant to be rejected fail in the checker (E0xxx), never in codegen.
            if result.returncode != 0 and ("E9" in output or "sink" in output.lower()):
                failures += fail(f"{source.name} {level}: {output[-2000:]}")
            built += result.returncode == 0
    print(f"corpus: {built} debug builds verified")
    return failures if built else fail("corpus: nothing built")


def lldb_environment() -> dict:
    environment = dict(os.environ)
    if os.name != "nt":
        return environment
    # Windows lldb.exe loads python3.dll at start: find one and its home.
    # Store Python (WindowsApps) has one lldb may not load (access denied): installed ones first.
    candidates = []
    local = os.environ.get("LOCALAPPDATA")
    if local:
        candidates += sorted(Path(local, "Programs", "Python").glob("Python3*"), reverse=True)
    candidates += [Path(sys.executable).parent, Path(sys.base_prefix)]
    for directory in candidates:
        if "WindowsApps" not in str(directory) and (directory / "python3.dll").exists():
            environment["PATH"] = str(directory) + os.pathsep + environment.get("PATH", "")
            environment["PYTHONHOME"] = str(directory)
            break
    return environment


def session(kind: str, debugger: str, exe: Path, breakpoint: str) -> list[str]:
    if kind == "lldb":
        return [debugger, "-b", "-o", f"b {breakpoint}", "-o", "run", "-o", "bt", "-o", "kill", str(exe)]
    if kind == "gdb":
        return [debugger, "-batch", "-ex", f"break {breakpoint}", "-ex", "run", "-ex", "bt", str(exe)]
    # cdb: a source-line breakpoint is `bp `file:line``; a symbol one is `bp module!name`.
    # cdb names the module with `-` as `_` (lines-cdb.exe -> lines_cdb): `lines-cdb!x` only
    # resolved by chance, so the crux_panic case was flaky.
    target = f"`{breakpoint}`" if ":" in breakpoint else f"{exe.stem.replace('-', '_')}!{breakpoint}"
    return [debugger, "-lines", "-c", f"bp {target}; g; k; q", str(exe)]


def check_debugger(kind: str, debugger: str, cruxc: str, work: Path) -> int:
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"{kind} not found: {INSTALL[kind]}")
    exe = work / f"lines-{kind}{EXE}"
    build(cruxc, SOURCE, exe, work / f"cache-{kind}", "--debug=lines")
    environment = lldb_environment() if kind == "lldb" else dict(os.environ)
    failures = 0
    cases = [
        (f"lines.cx:{TWICE_LINE}", [f"lines.cx:{TWICE_LINE}", f"lines.cx:{CALL_LINE}"]),
        ("crux_panic", [f"lines.cx:{PANIC_LINE}", f"lines.cx:{BUMP_CALL_LINE}"]),
    ]
    for breakpoint, expected in cases:
        result = subprocess.run(session(kind, debugger, exe, breakpoint), capture_output=True, text=True,
                                timeout=180, env=environment, stdin=subprocess.DEVNULL)
        output = result.stdout + result.stderr
        if kind == "cdb":
            # cdb prints `lines.cx @ 9` style frames.
            expected = [e.replace(".cx:", ".cx @ ") for e in expected]
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"{kind} break {breakpoint}: missing {missing} in:\n{output[-3000:]}")
        else:
            print(f"{kind} break {breakpoint}: frames {expected}")
    return failures


VARS = HERE / "debugger" / "vars.cx"
# vars.cx: the inner-scope statement after `product`, and probe's body.
VARS_INNER_LINE, VARS_PROBE_LINE = 36, 17


def lldb_vars(debugger: str, exe: Path, line: int, expressions: list[str]) -> str:
    command = [debugger, "-b", "-o", f"b vars.cx:{line}", "-o", "run"]
    for expression in expressions:
        # `:<command>` = a raw lldb command; otherwise `frame variable <expression>`.
        raw = expression.startswith(":")
        command += ["-o", expression[1:] if raw else f"frame variable {expression}".strip()]
    command += ["-o", "kill", str(exe)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=180, env=lldb_environment(),
                            stdin=subprocess.DEVNULL)
    return result.stdout + result.stderr


def check_vars(debugger: str, cruxc: str, work: Path, llvm_bin: Path) -> int:
    # H1.2a: each kind prints as expected at O0 under --debug=full: integer widths, bool, u8,
    # f32 / f64, nested struct, alias name, reference target, parameters, a shadowed local in a
    # nested scope (the inner one wins).
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"lldb not found: {INSTALL['lldb']}")
    exe = work / f"vars{EXE}"
    build(cruxc, VARS, exe, work / "cache-vars", "--debug=full")
    # D295: CodeView has no 8-bit integer kind lldb prints as a number (it shows `'\xfb'`) and
    # keeps no typedef name for a scalar local, so Windows reads i8 / u8 with a format and sees
    # the alias's target type; DWARF keeps `Meters` (H1.3 formatters cover the rest).
    alias = "(int) length = 42" if os.name == "nt" else "(Meters) length = 42"
    # CodeView pointers carry no `&`: lldb shows `*` (the PDB record is checked below).
    view = "(vars::Holder *) view" if os.name == "nt" else "(vars::Holder &) view"
    # A DWARF reference is read with `.` (lldb refuses `->` on `T &`), a CodeView pointer with `->`.
    member = "view->corner.x" if os.name == "nt" else "view.corner.x"
    cases = [
        (VARS_INNER_LINE, [":frame variable --format d small", "half", "word", "big",
                           ":frame variable --format u byte boxed.tag", "flag", "single", "double", "length",
                           "boxed", "view", "shadow", member],
         ["small = -5", "half = 300", "word = 4000000000", "big = -9000000000", "byte = 200", "tag = 7",
          "flag = true", "single = 1.5", "double = 2.25", alias, "(vars::Holder) boxed",
          "corner = (x = 3, y = 4)", "ok = false", view, f"{member} = 3", "(int) shadow = 2"]),
        (VARS_PROBE_LINE, [""], ["scale = -9000000000", "x = 3", "y = 4"]),
    ]
    failures = 0
    if os.name == "nt":
        # `&T` / `&mut T` must be 64-bit pointers in the PDB: VS / cdb / WinDbg read the kind.
        dump = subprocess.run([str(llvm_bin / f"llvm-pdbutil{EXE}"), "dump", "--types", str(exe.with_suffix(".pdb"))],
                              capture_output=True, text=True, check=True).stdout
        # (the PDB also holds CRT pointer records: look only at pointers to vars::Holder.)
        box = re.search(r"(0x[0-9A-F]+) \| LF_STRUCTURE \[[^\]]*\] `vars::Holder`", dump)
        kinds = re.findall(r"referent = " + box.group(1) + r", mode = (\w+), opts = \w+, kind = (\w+)", dump) \
            if box else []
        if not kinds or any(kind != ("pointer", "ptr64") for kind in kinds):
            failures += fail(f"pdb: `&Holder` is not a 64-bit pointer record: {kinds}")
    for line, expressions, expected in cases:
        output = lldb_vars(debugger, exe, line, expressions)
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"lldb vars line {line}: missing {missing} in:\n{output[-4000:]}")
        else:
            print(f"lldb vars line {line}: {len(expected)} values")
    # H4.2b: an `Atomic<T>` (in a struct field and as a local) prints its value (InteriorMut
    # inside) before and after an atomic RMW, and a breakpoint on an atomic-op line binds.
    exe = work / f"atomics{EXE}"
    build(cruxc, ATOMICS, exe, work / "cache-atomics", "--debug=full")
    for line, expressions, expected in [
        (ATOMICS_RMW_LINE, ["c"], ["(atomics::Counter) c", "value = (value = 40)"]),
        (ATOMICS_RETURN_LINE, ["seen", "c", "flag"],
         ["seen = 42", "value = (value = 42)", "Atomic<bool>) flag", "value = (value = true)"]),
    ]:
        output = lldb_at(debugger, exe, "atomics.cx", line, expressions)
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"lldb atomics line {line}: missing {missing} in:\n{output[-4000:]}")
        else:
            print(f"lldb atomics line {line}: {len(expected)} values")
    return failures


ATOMICS = HERE / "debugger" / "atomics.cx"
# atomics.cx: the `fetch_add_wrapping` statement and the `if (!flag.load())` after the load.
ATOMICS_RMW_LINE, ATOMICS_RETURN_LINE = 13, 16
ENUMS = HERE / "debugger" / "enums.cx"
# enums.cx: the `if let` body, the `.circle` arm's match, and the final return.
ENUMS_IF_LET_LINE, ENUMS_RETURN_LINE = 37, 57
RESULTS = HERE / "debugger" / "results.cx"
# results.cx: both results bound (int + struct err payloads under natvis `{err,en}`).
RESULTS_BOUND_LINE = 25


def lldb_at(debugger: str, exe: Path, source: str, line: int, expressions: list[str]) -> str:
    command = [debugger, "-b", "-o", f"b {source}:{line}", "-o", "run"]
    for expression in expressions:
        command += ["-o", f"frame variable {expression}".strip()]
    command += ["-o", "kill", str(exe)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=180, env=lldb_environment(),
                            stdin=subprocess.DEVNULL)
    return result.stdout + result.stderr


def check_enums(debugger: str, cruxc: str, work: Path) -> int:
    # H1.2b (D296): a C-like enum prints its variant name; a payload enum, optional and result
    # print `tag = <variant>` plus the payloads at their real offsets; a recursive `own` list node
    # dereferences through its forward-declared type; `if let` / arm bindings are locals.
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"lldb not found: {INSTALL['lldb']}")
    exe = work / f"enums{EXE}"
    build(cruxc, ENUMS, exe, work / "cache-enums", "--debug=full")
    cases = [
        (ENUMS_IF_LET_LINE, ["found", "some"], ["found = 11", "tag = some", "value = 11"]),
        (ENUMS_RETURN_LINE,
         ["color", "shape", "round.tag", "round.circle", "none.tag", "good", "bad.tag", "list->value",
          "list->next.tag", "list->next.value->value", "list->next.value->next.tag"],
         ["color = green", "tag = rect", "rect = (width = 3, height = 9000000000)", "round.tag = circle",
          "radius = 5", "none.tag = none", "tag = ok", "ok = 7", "bad.tag = err", "list->value = 1",
          "list->next.tag = some", "list->next.value->value = 2", "list->next.value->next.tag = none"]),
    ]
    failures = 0
    for line, expressions, expected in cases:
        output = lldb_at(debugger, exe, "enums.cx", line, expressions)
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"lldb enums line {line}: missing {missing} in:\n{output[-4000:]}")
        else:
            print(f"lldb enums line {line}: {len(expected)} values")
    return failures


ARRAYS = HERE / "debugger" / "arrays.cx"
# arrays.cx: `total`'s return (a view parameter) and `main`'s return.
ARRAYS_TOTAL_LINE, ARRAYS_RETURN_LINE = 15, 25
# lists.cx (R5.4c / R5.5c): an ArrayList<i32> of three, an empty one and a String; break at line 14.
LISTS = HERE / "debugger" / "lists.cx"
LISTS_TOTAL_LINE = 14


ASYNC = HERE / "debugger" / "async.cx"
# async.cx: `after`'s binding (resumed past the await) and the return in `work`'s poll;
# `countdown`'s second `yield` (its `next` resumed past the first one).
ASYNC_AFTER_LINE, ASYNC_YIELD_LINE = 17, 24


def check_async(debugger: str, cruxc: str, work: Path) -> int:
    # R9 step 4 (H1 rule: new lowering emits debug info): an async fn's locals live in its
    # operation frame; at a line after the await, the poll's frame variables print the values
    # bound before the suspension (parameter, local, awaited result).
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"lldb not found: {INSTALL['lldb']}")
    exe = work / f"async{EXE}"
    build(cruxc, ASYNC, exe, work / "cache-async", "--debug=full")
    expected = ["base = 11", "before = 12", "got = 30", "after = 42"]
    output = lldb_at(debugger, exe, "async.cx", ASYNC_AFTER_LINE, ["base", "before", "got", "after"])
    missing = [e for e in expected if e not in output]
    if missing:
        return fail(f"lldb async line {ASYNC_AFTER_LINE}: missing {missing} in:\n{output[-4000:]}")
    print(f"lldb async line {ASYNC_AFTER_LINE}: {len(expected)} values")
    # R9 step 8: a gen fn's frame the same way, in its `next` after the first yield resumed.
    expected = ["from = 5", "start = 10", "later = 11"]
    output = lldb_at(debugger, exe, "async.cx", ASYNC_YIELD_LINE, ["from", "start", "later"])
    missing = [e for e in expected if e not in output]
    if missing:
        return fail(f"lldb gen line {ASYNC_YIELD_LINE}: missing {missing} in:\n{output[-4000:]}")
    print(f"lldb gen line {ASYNC_YIELD_LINE}: {len(expected)} values")
    return 0


def check_arrays(debugger: str, cruxc: str, work: Path) -> int:
    # H1.2c: fixed arrays (incl. nested + of structs) print every element; a view prints `len`
    # and its elements through `ptr`; subprograms carry their real signature (D293), so a
    # function's address has a function-pointer type with the parameter + return types.
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"lldb not found: {INSTALL['lldb']}")
    exe = work / f"arrays{EXE}"
    build(cruxc, ARRAYS, exe, work / "cache-arrays", "--debug=full")
    # lldb shows scalars as C kinds of the same width on both formats (CodeView: `int`,
    # `long long`; DWARF base types named `i32` / `i64` -> clang builtins `int`, `long`); struct
    # names (`Slice<i32>`) keep the Crux spelling.
    i32, i64 = ("int", "long long") if os.name == "nt" else ("int", "long")
    cases = [
        (ARRAYS_TOTAL_LINE, ["view", "view.ptr[0]", "view.ptr[1]", "scale"],
         ["(Slice<i32>) view", "len = 2", "view.ptr[0] = 20", "view.ptr[1] = 30", "scale = 2"]),
        (ARRAYS_RETURN_LINE, ["numbers", "pairs", "grid", "middle.len", "middle.ptr[0]"],
         [f"({i32}[4]) numbers = ([0] = 11, [1] = 20, [2] = 30, [3] = 40)", "[1] = (left = 3, right = 4)",
          "[2] = ([0] = 5, [1] = 6)", "middle.len = 2", "middle.ptr[0] = 20"]),
    ]
    failures = 0
    for line, expressions, expected in cases:
        output = lldb_at(debugger, exe, "arrays.cx", line, expressions)
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"lldb arrays line {line}: missing {missing} in:\n{output[-4000:]}")
        else:
            print(f"lldb arrays line {line}: {len(expected)} values")
    # (`&main` is ambiguous: the Crux fn + the C shim.) CodeView `&T` = a pointer (H1.2a).
    # Linux: lldb's expression evaluator cannot take `&total` of a PIE (`$` in the link name), so
    # the subprogram type is read from the symbol lookup instead.
    if os.name == "nt":
        commands = ["-o", "p &total", "-o", "p &reset"]
        expected = [f"({i64} (*)(Slice<i32>, {i64}))", "(void (*)(arrays::Pair *))"]
    else:
        commands = ["-o", "image lookup -v -n total", "-o", "image lookup -v -n reset"]
        expected = [f'"{i64} (struct Slice<i32>, {i64})"', '"void (struct arrays::Pair &)"']
    result = subprocess.run([debugger, "-b", *commands, str(exe)], capture_output=True,
                            text=True, timeout=180, env=lldb_environment(), stdin=subprocess.DEVNULL)
    output = result.stdout + result.stderr
    missing = [e for e in expected if e not in output]
    if missing:
        failures += fail(f"lldb fn types: missing {missing} in:\n{output[-4000:]}")
    else:
        print(f"lldb fn types: {len(expected)} signatures")
    return failures


FORMATTERS = HERE.parent / "runtime" / "debug"


def formatter_cases(kind: str) -> list[tuple[Path, str, int, list[str], list[str]]]:
    """(source, file, line, expressions, expected) per fixture, as `kind` prints them formatted
    (H1.3b): a view lists its elements, an enum only its active variant, optional / result
    read as some / none / ok / err, i8 / u8 as numbers (D295)."""
    if kind == "lldb":
        return [
            (ENUMS, "enums.cx", ENUMS_RETURN_LINE, ["shape", "round", "some", "none", "good", "bad"],
             ["shape = rect {\n  width = 3\n  height = 9000000000\n}", "round = circle {\n  radius = 5\n}",
              "(Optional<i32>) some = some(11)", "(Optional<i32>) none = none\n", "good = ok(7) {\n  ok = 7\n}",
              "bad = err(invalid) {\n  err = invalid\n}"]),
            (ARRAYS, "arrays.cx", ARRAYS_TOTAL_LINE, ["view"],
             ["(Slice<i32>) view = len=2 {\n  [0] = 20\n  [1] = 30\n}"]),
            (VARS, "vars.cx", VARS_INNER_LINE, ["small", "byte"], ["small = -5", "byte = 200"]),
            (LISTS, "lists.cx", LISTS_TOTAL_LINE, ["numbers", "empty", "text"],
             ["(std::collection::array_list::ArrayList<i32>) numbers = len=3 {\n  [0] = 10\n  [1] = 20\n  [2] = 30\n}",
              "empty = len=0", '(std::string::String) text = "hello list"']),
        ]
    if kind == "gdb":
        return [
            (ENUMS, "enums.cx", ENUMS_RETURN_LINE, ["shape", "round", "some", "none", "good", "bad"],
             ["rect", "width = 3", "height = 9000000000", "circle", "radius = 5", "some", "value = 11",
              "none", "ok = 7", "err = invalid"]),
            (ARRAYS, "arrays.cx", ARRAYS_TOTAL_LINE, ["view"], ["len=2", "20, 30"]),
            (VARS, "vars.cx", VARS_INNER_LINE, ["small", "byte"], ["= -5", "= 200"]),
            (LISTS, "lists.cx", LISTS_TOTAL_LINE, ["numbers", "empty", "text"],
             ["len=3", "10, 20, 30", "len=0", '"hello list"']),
        ]
    # cdb: natvis from the PDB (`dx` applies visualizers).
    return [
        (ENUMS, "enums.cx", ENUMS_RETURN_LINE, ["shape", "round", "some", "none", "good", "bad"],
         ["rect", "circle", "some(11)", "none", "ok(7)", "err(invalid)"]),
        (ARRAYS, "arrays.cx", ARRAYS_TOTAL_LINE, ["view"], ["[len]", "[0]", "20", "[1]", "30"]),
        (LISTS, "lists.cx", LISTS_TOTAL_LINE, ["numbers", "empty", "text"],
         ["{ len=0x3 } [Type: std::collection::array_list::ArrayList<i32>]", "[capacity]       : 0x4",
          "[0]              : 10 [Type: int]", "[2]              : 30 [Type: int]", "{ len=0x0 }",
          'text             : "hello list" [Type: std::string::String]']),
        # `,en` is a no-op on a non-enum err payload: an int prints its value, a struct `{...}`.
        (RESULTS, "results.cx", RESULTS_BOUND_LINE, ["number", "problem"],
         ["number           : err(42)", "err              : 42 [Type: int]",
          "problem          : err({...})", "err              [Type: results::Problem]"]),
    ]


def formatter_session(kind: str, debugger: str, exe: Path, file: str, line: int,
                      expressions: list[str]) -> list[str]:
    if kind == "lldb":
        command = [debugger, "-b", "-o", f"command script import {FORMATTERS / 'crux_lldb.py'}",
                   "-o", f"b {file}:{line}", "-o", "run"]
        for expression in expressions:
            command += ["-o", f"frame variable {expression}"]
        return command + ["-o", "kill", str(exe)]
    if kind == "gdb":
        command = [debugger, "-batch", "-ex", f"source {FORMATTERS / 'crux_gdb.py'}",
                   "-ex", f"break {file}:{line}", "-ex", "run"]
        for expression in expressions:
            command += ["-ex", f"print {expression}"]
        return command + [str(exe)]
    shown = "; ".join(f"dx -r1 {expression}" for expression in expressions)
    return [debugger, "-lines", "-c", f"bp `{file}:{line}`; g; {shown}; q", str(exe)]


def check_formatters(kind: str, debugger: str, cruxc: str, work: Path) -> int:
    # H1.3b: the shipped formatters (lldb / gdb scripts, natvis in the PDB) print each kind.
    if not debugger or not Path(debugger).exists() and shutil.which(debugger) is None:
        return fail(f"{kind} not found: {INSTALL[kind]}")
    environment = lldb_environment() if kind == "lldb" else dict(os.environ)
    failures = 0
    for source, file, line, expressions, expected in formatter_cases(kind):
        exe = work / f"formatted-{kind}-{source.stem}{EXE}"
        build(cruxc, source, exe, work / f"cache-formatted-{kind}-{source.stem}", "--debug=full")
        result = subprocess.run(formatter_session(kind, debugger, exe, file, line, expressions),
                                capture_output=True, text=True, timeout=180, env=environment,
                                stdin=subprocess.DEVNULL)
        output = (result.stdout + result.stderr).replace("\r\n", "\n")
        missing = [e for e in expected if e not in output]
        if missing:
            failures += fail(f"{kind} formatters {file}:{line}: missing {missing} in:\n{output[-4000:]}")
        else:
            print(f"{kind} formatters {file}:{line}: {len(expected)} values")
    return failures


NATVIS_ELEMENTS = {"AutoVisualizer", "Type", "DisplayString", "Expand", "Item", "ArrayItems", "Size",
                   "ValuePointer", "ExpandedItem"}


def natvis_errors(text: str, where: str) -> list[str]:
    """Well-formed + only the natvis 2010 elements cruxc uses, all in its namespace."""
    import xml.etree.ElementTree as ElementTree
    namespace = "{http://schemas.microsoft.com/vstudio/debugger/natvis/2010}"
    try:
        root = ElementTree.fromstring(text)
    except ElementTree.ParseError as error:
        return [f"{where}: not well-formed: {error}"]
    errors = []
    for element in root.iter():
        if not element.tag.startswith(namespace) or element.tag[len(namespace):] not in NATVIS_ELEMENTS:
            errors.append(f"{where}: unexpected element {element.tag}")
    if root.tag != namespace + "AutoVisualizer":
        errors.append(f"{where}: root is {root.tag}")
    for entry in root.iter(namespace + "Type"):
        if not entry.get("Name"):
            errors.append(f"{where}: Type without Name")
    return errors


def check_natvis(cruxc: str, llvm_bin: Path, work: Path) -> int:
    # H1.3b (D500): the shipped natvis is well-formed; on Windows a debug PDB carries it plus one
    # entry per payload enum (not per C-like enum / result shape), and debug off links no natvis.
    shipped = (FORMATTERS / "crux.natvis").read_text(encoding="utf-8")
    errors = natvis_errors(shipped, "crux.natvis")
    if os.name == "nt":
        exe = work / f"natvis{EXE}"
        build(cruxc, ENUMS, exe, work / "cache-natvis", "--debug=full")
        pdbutil = str(llvm_bin / "llvm-pdbutil")
        streams = subprocess.run([pdbutil, "dump", "-streams", str(exe.with_suffix(".pdb"))],
                                 capture_output=True, text=True, timeout=120).stdout
        found = re.search(r"Stream (\d+) .*Named Stream \"/src/files/[^\"]*crux\.natvis\"", streams)
        if not found:
            errors.append(f"PDB has no crux.natvis stream:\n{streams[-2000:]}")
        else:
            out = work / "linked.natvis"
            subprocess.run([pdbutil, "export", f"--stream={found.group(1)}", f"--out={out}",
                            str(exe.with_suffix(".pdb"))], capture_output=True, timeout=120, check=True)
            linked = out.read_text(encoding="utf-8")
            errors += natvis_errors(linked, "linked natvis")
            for want in ('<Type Name="enums::Shape">', '<ExpandedItem Condition="tag == 2">rect</ExpandedItem>',
                         '<DisplayString Condition="tag == 0">empty</DisplayString>', 'Name="Slice&lt;*&gt;"',
                         'Name="std::collection::array_list::ArrayList&lt;*&gt;"', 'Name="std::string::String"'):
                if want not in linked:
                    errors.append(f"linked natvis lacks {want}")
            for unwanted in ('Name="enums::Color"', 'Name="Result&lt;i32', "crux:enums"):
                if unwanted in linked:
                    errors.append(f"linked natvis has {unwanted}")
    for error in errors:
        fail(error)
    if not errors:
        print("natvis: shipped + linked well-formed, payload enum entries present")
    return len(errors)


def main() -> int:
    if len(sys.argv) < 5:
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, llvm_bin, work, mode = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4]
    work.mkdir(parents=True, exist_ok=True)
    if mode == "code":
        return check_code(cruxc, llvm_bin, work)
    if mode == "remap":
        return check_remap(cruxc, work)
    if mode == "corpus":
        return check_corpus(cruxc, work)
    if mode == "names":
        return check_names(cruxc, llvm_bin, work)
    if mode == "pdb":
        return check_pdb(cruxc, llvm_bin, work)
    if mode == "lldb-vars":
        return check_vars(sys.argv[5] if len(sys.argv) > 5 else "", cruxc, work, llvm_bin)
    if mode == "lldb-enums":
        return check_enums(sys.argv[5] if len(sys.argv) > 5 else "", cruxc, work)
    if mode == "lldb-arrays":
        return check_arrays(sys.argv[5] if len(sys.argv) > 5 else "", cruxc, work)
    if mode == "lldb-async":
        return check_async(sys.argv[5] if len(sys.argv) > 5 else "", cruxc, work)
    if mode == "lldb-formatters":
        return check_formatters("lldb", sys.argv[5] if len(sys.argv) > 5 else "", cruxc, work)
    if mode == "natvis":
        return check_natvis(cruxc, llvm_bin, work)
    if mode in INSTALL:
        # gdb / cdb (debugger-ext): frames, then the shipped formatters / natvis (H1.3b).
        debugger = sys.argv[5] if len(sys.argv) > 5 else ""
        failures = check_debugger(mode, debugger, cruxc, work)
        if mode != "lldb" and Path(debugger or "missing").exists():
            failures += check_formatters(mode, debugger, cruxc, work)
        return failures
    return fail(f"unknown mode {mode}")


if __name__ == "__main__":
    sys.exit(main())
