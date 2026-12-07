"""ctest vendor-clash (docs/architecture/vendored-c.md step 3): the clash gate.

Usage: python -I tests/vendor/test_vendor_clash.py <cruxc> <work_dir> <cache_dir>

One program links (a) the host's own unprefixed zlib-ng copy (same pin, built plain, its
`zlibng_version` patched to return "host-copy" as the marker), (b) the vendored prefixed archive and
(c) two separately compiled Crux units that each call the vendored copy. Crux has no `extern C`
yet (M3), so like D-C2 the calls are made at the IR level: each unit's stub functions become
declarations of the prefixed zlib-ng names, its entry functions become external. Checks, at -O0
and -O2: links with no duplicate symbol; the host reaches its copy ("host-copy"), each Crux unit
reaches the vendored copy (the pinned version string, compressBound through real arguments).
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
SCRIPT = REPO / "scripts" / "vendor_c.py"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

failures = []


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


# Stubs return 0 / their argument; the IR rewrite replaces them with the vendored functions.
UNIT = """module main;
noinline fn vendored_version(): u64 {{ return 0; }}
noinline fn vendored_bound(n: u64): u64 {{ return n; }}
noinline fn {unit}_version(): u64 {{ return vendored_version(); }}
noinline fn {unit}_bound(): u64 {{ return vendored_bound({size}); }}
fn main(): i32 {{ discard {unit}_version(); discard {unit}_bound(); return 0; }}
"""

HARNESS = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zlib-ng.h"  /* installed header: the host's own names stay unprefixed */
void crux_panic(void* a, void* b, int c, int d) { (void)a; (void)b; (void)c; (void)d; abort(); }
void* crux_allocate(long long n, long long m, void* a, void* b, int c, int d) {
    (void)n; (void)m; (void)a; (void)b; (void)c; (void)d; abort(); return 0; }
void crux_deallocate(void* a, long long n, long long m, void* b) {
    (void)a; (void)n; (void)m; (void)b; abort(); }
void crux_note_drop(void* a) { (void)a; }
unsigned long long unit_a_version(void) __asm__("crux_fn_main$unit_a_version");
unsigned long long unit_a_bound(void) __asm__("crux_fn_main$unit_a_bound");
unsigned long long unit_b_version(void) __asm__("crux_fn_main$unit_b_version");
unsigned long long unit_b_bound(void) __asm__("crux_fn_main$unit_b_bound");
/* The host's own copy, by its plain names (the installed header renames only for Crux callers;
   the host spells the plain symbols with __asm__ so the header's macros do not reach them). */
const char* host_version(void) __asm__("zlibng_version");
size_t host_bound(size_t n) __asm__("zng_compressBound");
int main(void) {
    const char* a = (const char*)(size_t)unit_a_version();
    const char* b = (const char*)(size_t)unit_b_version();
    printf("host %s\nunit_a %s %llu\nunit_b %s %llu\nbound %zu %zu\n", host_version(), a,
           unit_a_bound(), b, unit_b_bound(), host_bound(1000), host_bound(2000));
    printf("distinct %d\n", (void*)host_version != (void*)zlibng_version);
    return 0;
}
"""


def crux_ir(cruxc, folder, unit, size):
    source = folder / f"{unit}.crux"
    source.write_text(UNIT.format(unit=unit, size=size), encoding="utf-8")
    cache = folder / f"cache-{unit}"
    exe = folder / (f"{unit}.exe" if os.name == "nt" else unit)
    run = subprocess.run([str(cruxc), "build", str(source), "-o", str(exe), "--cache-root", str(cache),
                          "--emit-llvm"], capture_output=True, text=True, timeout=300, cwd=folder)
    if not expect(f"cruxc builds {unit}", run.returncode == 0, run.stdout + run.stderr):
        return None
    files = sorted(cache.rglob("ir/*.ll"), key=lambda path: (str(path.parent), int(path.stem)))
    if not expect(f"{unit} IR emitted", len(files) == 1, f"{files}"):
        return None
    ir = files[0].read_text(encoding="utf-8")
    for name in (f"{unit}_version", f"{unit}_bound"):
        ir, made = re.subn(r"^define internal ([^@\n]*@crux_fn_main\$" + name + r"\()", r"define \1", ir, flags=re.M)
        if not expect(f"{unit}: {name} made external", made == 1, ir):
            return None
    prefix = "crux_zlib_ng_2_2_"
    for stub, target in (("vendored_version", "zlibng_version"), ("vendored_bound", "zng_compressBound")):
        body = re.compile(r"^define internal ([^@\n]*)@crux_fn_main\$" + stub + r"\(([^)\n]*)\)[^\n]*\{\n.*?\n\}\n",
                          re.M | re.S)
        found = body.findall(ir)
        if not expect(f"{unit}: {stub} stub found", len(found) == 1, ir):
            return None
        result, params = found[0]
        types = re.sub(r"\s+%[-\w.$]+", "", params).strip()
        ir = body.sub(lambda m: f"declare {result}@{prefix}{target}({types})\n", ir)
        ir = ir.replace(f"@crux_fn_main${stub}(", f"@{prefix}{target}(")
    ir, made = re.subn(r"^define ([^@\n]*)@main\(\)", rf"define \1@crux_shim_main_{unit}()", ir, flags=re.M)
    expect(f"{unit}: main renamed", made == 1, ir)
    path = folder / f"{unit}.ll"
    path.write_text(ir, encoding="utf-8")
    return path


def main():
    cruxc, work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    windows = "windows" in target

    # Vendored (prefixed) archive through the pipeline; fetch is a cache hit after the first run.
    vendor_c.fetch("zlib-ng", str(cache), None, False)
    vendored = work / "vendored"
    archive = vendor_c.build("zlib-ng", vendored, str(cache))

    # Host's own copy: same sources, plain names, marker patched into zlibng_version.
    recipe = vendor_c.read_recipe(vendor_c.lib_dir("zlib-ng"))
    host_src = work / "host-src"
    shutil.copytree(vendored / "src", host_src)
    zutil = host_src / "zutil.c"
    text = zutil.read_text(encoding="utf-8")
    patched, count = re.subn(r"(zlibng_version\(void\)\s*\{\s*return\s+)ZLIBNG_VERSION;", r'\1"host-copy";', text)
    if not expect("host copy marker patched", count == 1, text[:2000]):
        return 1
    zutil.write_text(patched, encoding="utf-8")
    defines = list(recipe.get("defines", [])) + list(recipe.get("defines_windows" if windows else "defines_unix", []))
    objects = []
    for rel in sorted(recipe["sources"]):
        obj = work / "host-obj" / (rel.replace("/", "__")[:-2] + ".o")
        obj.parent.mkdir(exist_ok=True)
        run = subprocess.run([clang, "-x", "c", f"-std={recipe.get('std', 'c11')}", "-O2", "-I", str(host_src),
                              *[f"-D{d}" for d in defines], *([] if windows else ["-fPIC"]), "-c",
                              str(host_src / rel), "-o", str(obj)], capture_output=True, text=True, env=env)
        if not expect(f"host copy compiles {rel}", run.returncode == 0, run.stderr[-2000:]):
            return 1
        objects.append(str(obj))
    host_lib = work / "host-zlib-ng.a"
    subprocess.run([ar, "rcsD", str(host_lib), *objects], check=True, capture_output=True)
    plain = vendor_c.archive_symbols(vendor_c.find_tool(None, ["llvm-nm"]), host_lib, "--defined-only")
    expect("host copy is unprefixed", "zng_compressBound" in plain and "deflate_fast" in plain
           and not any(name.startswith("crux_") for name in plain))

    units = [crux_ir(cruxc, work, "unit_a", 1000), crux_ir(cruxc, work, "unit_b", 2000)]
    if None in units:
        return 1
    harness = work / "harness.c"
    harness.write_text(HARNESS, encoding="utf-8")
    version = vendor_c.read_manifest(vendor_c.lib_dir("zlib-ng"))["version"]
    for level in ("-O0", "-O2"):
        objs = []
        for source in (*units, harness):
            obj = work / f"{source.stem}{level}.o"
            run = subprocess.run([clang, level, "-Wno-override-module", "-I", str(vendored / "include"), "-c",
                                  str(source), "-o", str(obj)], capture_output=True, text=True, env=env)
            if not expect(f"{level} compiles {source.name}", run.returncode == 0, run.stderr[-3000:]):
                return 1
            objs.append(str(obj))
        program = work / (f"clash{level}" + (".exe" if windows else ""))
        link = subprocess.run([clang, *objs, str(archive), str(host_lib), "-o", str(program)],
                              capture_output=True, text=True, env=env)
        if not expect(f"{level} links with no duplicate symbol", link.returncode == 0, link.stdout + link.stderr):
            continue
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
        lines = run.stdout.splitlines()
        bound = lines[3].split()[1:] if len(lines) > 3 else ["?", "?"]
        expect(f"{level} each caller reaches its own copy", run.returncode == 0 and lines[:3] == [
            "host host-copy", f"unit_a {version} {bound[0]}", f"unit_b {version} {bound[1]}"]
            and lines[4:] == ["distinct 1"] and bound[0] != bound[1], f"rc {run.returncode}: {run.stdout}{run.stderr}")

    if failures:
        print(f"test_vendor_clash: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_clash: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
