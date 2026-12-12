"""ctest vendor-cxx-check (vendored-c.md step 4, D-C24): the relaxed libssl C++ symbol check on small
real archives, COFF + ELF on any host (cross-target `clang -c`, no headers).

Usage: python -I tests/vendor/test_vendor_cxx_check.py <work_dir>

- a COFF object carrying MSVC STL linker directives (/DEFAULTLIB:libcpmt, /FAILIFMISMATCH RuntimeLibrary)
  is refused by check_symbols; strip_stl_directives clears exactly those and the check passes;
  an unknown directive is refused by the strip.
- the Itanium namespace matcher accepts names inside bssl::<prefix> (incl. vtable, guard, local static)
  and refuses a free function that only takes a bssl type parameter.
- check_symbols(..., cxx_namespace="bssl") refuses an out-of-namespace C++ definition and an
  undefined operator new, COFF and ELF.
"""
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

PREFIX = "crux_aws_lc_5_12_"
NS = "bssl"
failures = []


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


OWN = r"""namespace bssl { inline namespace crux_aws_lc_5_12 {
struct Bar { ~Bar(); int v; };
Bar::~Bar() {}
int tls_new(Bar* b) { static int calls = 0; return b->v + ++calls; }
} }
extern "C" int crux_aws_lc_5_12_SSL_new(void) { return 0; }
"""
# Out-of-namespace C++ definition + undefined operator new (the C++ runtime).
FOREIGN = r"""namespace bssl { inline namespace crux_aws_lc_5_12 { struct Bar { int v; }; } }
namespace other { int f(); }
int other::f() { return *new int(1); }
int free_function(bssl::Bar* b) { return b->v; }
namespace std { int not_header_only(int x) { return x; } }
"""
STL_PINS = r"""#pragma comment(lib, "libcpmt")
#pragma detect_mismatch("RuntimeLibrary", "MT_StaticRelease")
#pragma detect_mismatch("_ITERATOR_DEBUG_LEVEL", "0")
#pragma comment(linker, "/alternatename:_Avx2WmemEnabled=_Avx2WmemEnabledWeakValue")
extern "C" int crux_aws_lc_5_12_pinned(void) { return 1; }
"""
INCLUDE_FOREIGN = r"""#pragma comment(linker, "/INCLUDE:host_symbol")
extern "C" int crux_aws_lc_5_12_includer(void) { return 3; }
"""
CERTS = r"""extern "C" void* CertOpenSystemStoreA(void*, const char*);
extern "C" void* crux_aws_lc_5_12_store(void) { return CertOpenSystemStoreA(0, "ROOT"); }
"""
OTHER_DIRECTIVE = r"""#pragma comment(lib, "libcpmt")
#pragma comment(linker, "/EXPORT:crux_aws_lc_5_12_exported")
extern "C" int crux_aws_lc_5_12_exported(void) { return 2; }
"""


def archive(work, clang, ar, name, source, target):
    src = work / f"{name}.cc"
    src.write_text(source, encoding="utf-8")
    obj = work / f"{name}-{target}.o"
    # -O0: keeps `new int(1)` (C++14 allocation elision would drop it at -O1).
    run = subprocess.run([clang, f"--target={target}", "-x", "c++", "-std=c++17", "-O0", "-fno-exceptions",
                          "-fno-rtti", "-c", str(src), "-o", str(obj)], capture_output=True, text=True)
    if run.returncode != 0:
        raise vendor_c.Refused(f"compile {name} {target}: {run.stderr[-2000:]}")
    path = work / f"{name}-{target}.a"
    run = subprocess.run([ar, "rcsD", str(path), str(obj)], capture_output=True, text=True)
    if run.returncode != 0:
        raise vendor_c.Refused(f"llvm-ar: {run.stderr}")
    return obj, path


def main():
    work = Path(sys.argv[1]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    coff, elf = "x86_64-pc-windows-msvc", "x86_64-unknown-linux-gnu"

    # Linker directives (COFF).
    obj, path = archive(work, clang, ar, "pins", STL_PINS, coff)
    problems = vendor_c.check_symbols(path, PREFIX, None, NS)
    expect("STL directives refused", any("linker directive" in p and "libcpmt" in p and "RuntimeLibrary" in p
                                         for p in problems), "\n".join(problems))
    vendor_c.strip_stl_directives(obj)
    path.unlink()
    subprocess.run([ar, "rcsD", str(path), str(obj)], check=True)
    problems = vendor_c.check_symbols(path, PREFIX, None, NS)
    expect("stripped object passes", not problems, "\n".join(problems))
    left = next(iter(vendor_c.coff_directives(obj).values()), [])
    expect("CRT-neutral directive kept", left == ["/alternatename:_Avx2WmemEnabled=_Avx2WmemEnabledWeakValue"],
           str(left))
    _, path = archive(work, clang, ar, "include", INCLUDE_FOREIGN, coff)
    problems = vendor_c.check_symbols(path, PREFIX, None, NS)
    expect("/INCLUDE of a foreign symbol refused", any("/INCLUDE:host_symbol" in p for p in problems),
           "\n".join(problems))
    obj, _ = archive(work, clang, ar, "export", OTHER_DIRECTIVE, coff)
    try:
        vendor_c.strip_stl_directives(obj)
        expect("unknown directive refused by strip", False)
    except vendor_c.Refused as error:
        expect("unknown directive refused by strip", "/EXPORT" in str(error), str(error))

    # Fail closed: a corrupt archive (readobj rc != 0) is an error, not "no directives".
    bad = work / "corrupt.a"
    bad.write_bytes(b"!<arch>\ngarbage garbage garbage\n")
    try:
        vendor_c.coff_directives(bad)
        expect("corrupt archive refused by coff_directives", False)
    except vendor_c.Refused as error:
        expect("corrupt archive refused by coff_directives", "llvm-readobj" in str(error), str(error))

    # Itanium matcher: nested-name prefix, not any N in the encoding.
    own = vendor_c.cxx_namespace_matcher(NS, PREFIX)
    inner = "4bssl16crux_aws_lc_5_12"
    for name in (f"_ZN{inner}7tls_newEPNS0_3BarE", f"_ZTVN{inner}3BarE", f"_ZNK{inner}3Bar1vEv",
                 f"_ZZN{inner}7tls_newEPNS0_3BarEE5calls", f"_ZGVZN{inner}7tls_newEPNS0_3BarEE5calls",
                 f"_ZThn8_N{inner}3BarD1Ev", f"_ZZZN{inner}3fooEvENKUlvE_clEvE1x",
                 f"_ZGVZZN{inner}3fooEvENKUlvE_clEvE1x", f"_ZTCN{inner}3BarE0_N{inner}4BaseE",
                 f"_ZTch0_h8_N{inner}3Bar5cloneEv", f"_ZTcv0_n24_h0_N{inner}3Bar5cloneEv",
                 f"_ZTv0_n24_N{inner}3BarD0Ev", "?tls_new@crux_aws_lc_5_12@bssl@@YAHPEAUBar@12@@Z",
                 "??1Bar@crux_aws_lc_5_12@bssl@@QEAA@XZ",
                 "?calls@?1??tls_new@crux_aws_lc_5_12@bssl@@YAHPEAUBar@23@@Z@4HA"):
        expect(f"matcher own {name}", own(name))
    for name in (f"_Z13free_functionPN{inner}3BarE", f"_Z3fooN{inner}3BarE", "_ZN5other1fEv", "_Znwm",
                 "?free_function@@YAHPEAUBar@crux_aws_lc_5_12@bssl@@@Z", "??2@YAPEAX_K@Z"):
        expect(f"matcher foreign {name}", not own(name))

    # std:: allow-list (names from nm on the real libssl, D-C24 slice 3b).
    for name in ("?load@?$_Atomic_storage@H$03@std@@QEBAHW4memory_order@2@@Z",
                 f"_ZNSt10unique_ptrIN{inner}13SSL_HANDSHAKEENS1_8internal7DeleterEED2Ev",
                 f"_ZNSt10unique_ptrIN{inner}9ECHConfigENS1_8internal7DeleterEEaSEOS5_"):
        expect(f"std listed {name}", vendor_c.std_header_only(name, PREFIX))
    for name in ("_ZNSt6thread6detachEv", "?_Xlength_error@std@@YAXPEBD@Z",
                 "_ZNSt10unique_ptrIiSt14default_deleteIiEED2Ev",
                 f"_ZNSt10unique_ptrIN{inner}13SSL_HANDSHAKEENS1_8internal7DeleterEE7releaseEv",
                 # templated / nested bssl type: more than one <len><name> before the Deleter tail
                 f"_ZNSt10unique_ptrIN{inner}3FooIiEENS1_8internal7DeleterEED2Ev",
                 f"_ZNSt10unique_ptrIN{inner}3Foo3BarENS1_8internal7DeleterEED2Ev"):
        expect(f"std not listed {name}", not vendor_c.std_header_only(name, PREFIX))

    # Real archives, both formats.
    for target in (coff, elf):
        _, path = archive(work, clang, ar, "own", OWN, target)
        problems = vendor_c.check_symbols(path, PREFIX, None, NS)
        expect(f"in-namespace archive passes {target}", not problems, "\n".join(problems))
        _, path = archive(work, clang, ar, "foreign", FOREIGN, target)
        problems = vendor_c.check_symbols(path, PREFIX, None, NS)
        text = "\n".join(problems)
        new = "??2@YAPEAX_K@Z" if target == coff else "_Znwm"
        expect(f"foreign C++ definition refused {target}", any("other" in p and "C++ symbol" in p for p in problems),
               text)
        expect(f"free function with bssl param refused {target}",
               any("free_function" in p and "C++ symbol" in p for p in problems), text)
        expect(f"unlisted std:: definition refused {target}", any("not_header_only" in p for p in problems), text)
        expect(f"undefined operator new refused {target}", f"C++ symbol {new}" in problems, text)

    # Per-library undefined allow-list (recipe `allowed_undefined`, D-C31 review carry): a name curl
    # may import (crypt32 CertOpenSystemStoreA) is refused for zlib-ng, which never lists it.
    zlib_allowed = vendor_c.recipe_allowed_undefined(vendor_c.read_recipe(vendor_c.lib_dir("zlib-ng")))
    curl_allowed = vendor_c.recipe_allowed_undefined(vendor_c.read_recipe(vendor_c.lib_dir("curl")))
    expect("curl lists CertOpenSystemStoreA", "CertOpenSystemStoreA" in curl_allowed)
    expect("zlib-ng does not", "CertOpenSystemStoreA" not in zlib_allowed)
    expect("global list does not", "CertOpenSystemStoreA" not in vendor_c.ALLOWED_UNDEFINED)
    for target in (coff, elf):
        _, path = archive(work, clang, ar, "certs", CERTS, target)
        problems = vendor_c.check_symbols(path, PREFIX, None, None, (), zlib_allowed)
        expect(f"curl-only import refused for zlib-ng {target}",
               "undefined reference outside the allow-list CertOpenSystemStoreA" in problems, "\n".join(problems))
        problems = vendor_c.check_symbols(path, PREFIX, None, None, (), curl_allowed)
        expect(f"curl-only import passes for curl {target}", not problems, "\n".join(problems))

    # The standalone pass must select the archive's platform even when cross-compiling.
    # Neither the host nor a successful check of a different format authorizes these names.
    manifest = vendor_c.read_manifest(vendor_c.lib_dir("sqlite"))
    sqlite = work / f"sqlite-{manifest['version']}.a"
    prefix = vendor_c.symbol_prefix(manifest)
    for target in (coff, elf):
        for name, permitted in (("CreateFileW", coff), ("fsync", elf)):
            code = (f'extern "C" int {name}();\n'
                    f'extern "C" int {prefix}probe() {{ return {name}(); }}\n')
            _, path = archive(work, clang, ar, name, code, target)
            shutil.copyfile(path, sqlite)
            check = subprocess.run([sys.executable, "-I", vendor_c.__file__, "--check-symbols", str(sqlite)],
                                   capture_output=True, text=True)
            if target == permitted:
                expect(f"sqlite allows {name} on {target}", check.returncode == 0, check.stderr)
            else:
                expect(f"sqlite rejects {name} on {target}", check.returncode == 1 and
                       f"outside the allow-list {name}" in check.stderr, check.stderr)

    if failures:
        print(f"test_vendor_cxx_check: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_cxx_check: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
