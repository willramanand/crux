"""ctest std-dylib (H9.2a, native-interop.md `### std::dylib`, D-C68 / D-C70): load / call / close a
test shared library built by this test (Windows DLL, Linux .so) through `std::dylib`, O0 + O2, and the
search-path mitigations, one row each.

Usage: python -I tests/interop_twins/test_dylib.py <cruxc> <work_dir>

- load: `Library.open(<absolute path>)`, an `extern C fn` symbol and a data symbol (`c_int*`) called /
  read; a missing symbol is `missing` with the OS text; `open_beside_exe` finds a copy next to the exe.
- close: after the `Library` drops, the program deletes its copy of the library (Windows refuses to
  delete a loaded DLL, so this proves FreeLibrary ran) and loads it again.
- N13: `./x`, `sub/x` (and `C:x.dll` on Windows) are `relative_path`, before any OS call.
- N14: the library planted in the current directory (and on Windows also in PATH) under a bare name
  is not loaded: `missing` (Windows: System32 only; Linux: ld.so never reads the cwd by itself).
- N15 (Linux): `LD_LIBRARY_PATH` with an empty (`:/opt`, `/opt:`, `a::b`) or relative (`lib`,
  `$ORIGIN/x`) element makes a bare name `unsafe_search_path`; all-absolute stays `missing`.
- N18: an interior NUL in a library or symbol name, an empty name, `open_beside_exe("../x")` are
  `invalid_name` (no truncated lookup).
- CI.3: `require_abi` accepts the library's version, refuses another (`abi_mismatch` with both numbers)
  and a missing version function (`missing`); table fields are called in place (`t.dl_add(..)`).
Compile-time rows (E0872 N17, the loan N16) live in tests/test_compiler.py test_std_dylib.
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

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
LIB = "cdl.dll" if WINDOWS else "libcdl.so"
PLANTED = "crux_planted.dll" if WINDOWS else "libcrux_planted.so"

C_LIBRARY = r"""
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
int _fltused = 0; /* no CRT: the marker MSVC float code references */
#else
#define EXPORT __attribute__((visibility("default")))
#endif
EXPORT int dl_add(int a, int b) { return a + b; }
/* CI.3: the ABI handshake `require_abi` calls. */
EXPORT unsigned dl_abi_version(void) { return 3; }
EXPORT int dl_counter = 41;
EXPORT double dl_scale(double x, int n) { return x * n; }
/* H9.2b: a Vulkan-loader-shaped resolver (names -> addresses, null when unknown). */
static int vk_create(int x) { return x * 2; }
static int vk_destroy(int x) { return x + 1; }
static int same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
EXPORT void* vkGetInstanceProcAddr(void* instance, const char* name) {
    if (instance) return 0;
    if (same(name, "vkCreateThing")) return (void*)vk_create;
    if (same(name, "vkDestroyThing")) return (void*)vk_destroy;
    return 0;
}
"""

CRUX_SOURCE = r"""module app;

import std::collection::ArrayList;
import std::dylib::DylibError;
import std::dylib::DylibErrorKind;
import std::dylib::Library;
import std::dylib;
import std::env;
import std::fs;
import std::io;
import std::path::PathView;
import std::string::StringView;

fn kind(e: &DylibError): StringView {
    return match (e.kind) {
        .relative_path => "relative_path",
        .unsafe_search_path => "unsafe_search_path",
        .invalid_name => "invalid_name",
        .missing => "missing",
        .out_of_memory => "out_of_memory",
        .abi_mismatch => "abi_mismatch",
    };
}

// CI.3 (D-CI3-3): `require_abi` calls the version function and compares; a mismatch carries
// both numbers, a missing symbol is `missing`.
fn abi_mode(path: Slice<u8>) {
    // SAFETY: the test library exports `unsigned dl_abi_version(void)`, no initializers.
    unsafe {
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                match lib.require_abi("dl_abi_version", 3) {
                    ok() => {
                        discard io::println("abi ok");
                    },
                    err(e) => {
                        discard io::println($"abi {kind(&e)}");
                    },
                }
                match lib.require_abi("dl_abi_version", 4) {
                    ok() => {
                        discard io::println("abi-newer ok");
                    },
                    err(e) => {
                        discard io::println($"abi-newer {kind(&e)} {e.name} expected={e.expected} found={e.found}");
                    },
                }
                match lib.require_abi("dl_no_version", 3) {
                    ok() => {
                        discard io::println("abi-absent ok");
                    },
                    err(e) => {
                        discard io::println($"abi-absent {kind(&e)} {e.name}");
                    },
                }
            },
            err(e) => {
                discard io::println($"open {kind(&e)}");
            },
        }
    }
}

// Opens `path`, prints `<label> <kind>` (or `<label> loaded`).
fn try_open(label: StringView, path: Slice<u8>) {
    // SAFETY: only the test library (no initializers) or nothing loads.
    unsafe {
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                discard io::println($"{label} loaded");
            },
            err(e) => {
                discard io::println($"{label} {kind(&e)}");
            },
        }
    }
}

// Calls through the library: dl_add(40, 2) + dl_counter + dl_scale(0.5, 4).
fn use_library(lib: &Library): i32 fails DylibError {
    var total: i32 = 0;
    // SAFETY: the test library exports these with exactly these C types.
    unsafe {
        let add = try lib.symbol<extern C fn(c_int, c_int): c_int>("dl_add");
        let counter = try lib.symbol<c_int*>("dl_counter");
        let scale = try lib.symbol<extern C fn(f64, c_int): f64>("dl_scale");
        let f = add.get();
        let g = scale.get();
        total = f(40, 2) + *counter.get() + g(0.5, 4) as i32;
    }
    return ok(total);
}

fn main_mode(path: Slice<u8>, copy: Slice<u8>) {
    // SAFETY: the test library has no initializers.
    unsafe {
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                match use_library(&lib) {
                    ok(v) => {
                        discard io::println($"sum {v}");
                    },
                    err(e) => {
                        discard io::println($"sum {kind(&e)}");
                    },
                }
                match lib.symbol<extern C fn(): c_int>("no_such_symbol") {
                    ok(s) => {
                        discard io::println("absent found");
                    },
                    err(e) => {
                        let told = e.os_message.view().bytes().len() > 0;
                        discard io::println($"absent {kind(&e)} {e.name} told={told}");
                    },
                }
                match lib.symbol<c_int*>("dl_counter\0x") {
                    ok(s) => {
                        discard io::println("nul-symbol found");
                    },
                    err(e) => {
                        discard io::println($"nul-symbol {kind(&e)}");
                    },
                }
                match lib.symbol<c_int*>("") {
                    ok(s) => {
                        discard io::println("empty-symbol found");
                    },
                    err(e) => {
                        discard io::println($"empty-symbol {kind(&e)}");
                    },
                }
            },
            err(e) => {
                discard io::println($"open {kind(&e)} {e.os_message}");
            },
        }
        // The Library above is dropped: its copy can go, and a fresh load works again.
        match Library.open(PathView.from_bytes(copy)) {
            ok(lib) => {
                match use_library(&lib) {
                    ok(v) => {
                        discard io::println($"copy {v}");
                    },
                    err(e) => {
                        discard io::println($"copy {kind(&e)}");
                    },
                }
            },
            err(e) => {
                discard io::println($"copy {kind(&e)}");
            },
        }
        let removed = match fs::remove_file(PathView.from_bytes(copy)) { ok() => true, err(e) => false, };
        discard io::println($"closed removed={removed}");
        match Library.open_beside_exe("LIBNAME") {
            ok(lib) => {
                match use_library(&lib) {
                    ok(v) => {
                        discard io::println($"beside {v}");
                    },
                    err(e) => {
                        discard io::println($"beside {kind(&e)}");
                    },
                }
            },
            err(e) => {
                discard io::println($"beside {kind(&e)} {e.os_message}");
            },
        }
        match Library.open_beside_exe("../LIBNAME") {
            ok(lib) => {
                discard io::println("beside-path loaded");
            },
            err(e) => {
                discard io::println($"beside-path {kind(&e)}");
            },
        }
    }
    try_open("dot-relative", "./LIBNAME".bytes());
    try_open("sub-relative", "sub/LIBNAME".bytes());
    try_open("nul-name", "LIBNAME\0.x".bytes());
    try_open("empty-name", "".bytes());
}

// H9.2b, L-7 slice 2: symbol tables (`reflect c struct`, pub fields). A field resolves by its
// name or `@link::name`.
reflect c struct Table {
    pub dl_add: extern C fn(c_int, c_int): c_int;
    @link::name("dl_counter")
    pub counter: c_int*;
    pub dl_absent: (extern C fn(): c_int)?;
}

reflect c struct Broken {
    pub dl_add: extern C fn(c_int, c_int): c_int;
    pub dl_absent: extern C fn(): c_int;
}

reflect c struct VkLoader {
    pub vkGetInstanceProcAddr: extern C fn(void*?, const c_char*): void*?;
}

reflect c struct VkTable {
    @link::name("vkCreateThing")
    pub create: extern C fn(c_int): c_int;
    pub vkDestroyThing: extern C fn(c_int): c_int;
    pub vkOptional: (extern C fn(): void)?;
}

reflect c struct VkBroken {
    pub vkCreateThing: extern C fn(c_int): c_int;
    pub vkNope: extern C fn(): void;
}

fn table_mode(path: Slice<u8>) {
    // SAFETY: the test library exports these with exactly these C types, no initializers.
    unsafe {
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                match (move lib).load_table<Table>() {
                    ok(loaded) => {
                        let t = loaded.fns();
                        // CI.3 (D-CI3-2): a table field is called in place.
                        let v = t.dl_add(20, 1) + loaded.fns().dl_add(20, 1) + *t.counter;
                        let absent = t.dl_absent == null;
                        discard io::println($"table {v} optional-null={absent}");
                    },
                    err(e) => {
                        discard io::println($"table {kind(&e)} {e.name}");
                    },
                }
            },
            err(e) => {
                discard io::println($"open {kind(&e)}");
            },
        }
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                match (move lib).load_table<Broken>() {
                    ok(loaded) => {
                        discard io::println("broken loaded");
                    },
                    err(e) => {
                        let told = e.os_message.view().bytes().len() > 0;
                        discard io::println($"broken {kind(&e)} {e.name} told={told}");
                    },
                }
            },
            err(e) => {
                discard io::println($"open {kind(&e)}");
            },
        }
        match Library.open(PathView.from_bytes(path)) {
            ok(lib) => {
                match (move lib).load_table<VkLoader>() {
                    ok(loaded) => {
                        let gipa = loaded.fns().vkGetInstanceProcAddr;
                        var lookup = fn(name: const c_char*): void*? {
                            // SAFETY: the loader takes any NUL-terminated name.
                            unsafe {
                                return gipa(null, name);
                            }
                        };
                        match dylib::resolve_table<VkTable>(&mut lookup) {
                            ok(vk) => {
                                let create = vk.create;
                                let v = create(20) + vk.vkDestroyThing(1);
                                let absent = vk.vkOptional == null;
                                discard io::println($"vk {v} optional-null={absent}");
                            },
                            err(e) => {
                                discard io::println($"vk {kind(&e)} {e.name}");
                            },
                        }
                        match dylib::resolve_table<VkBroken>(&mut lookup) {
                            ok(vk) => {
                                discard io::println("vk-broken resolved");
                            },
                            err(e) => {
                                discard io::println($"vk-broken {kind(&e)} {e.name}");
                            },
                        }
                    },
                    err(e) => {
                        discard io::println($"loader {kind(&e)} {e.name}");
                    },
                }
            },
            err(e) => {
                discard io::println($"open {kind(&e)}");
            },
        }
    }
}

fn main() {
    let argv = env::args();
    let mode = argv[1].as_bytes();
    if (mode[0] == 116) { // t
        table_mode(argv[2].as_bytes());
    } else if (mode[0] == 97) { // a
        abi_mode(argv[2].as_bytes());
    } else if (mode[0] == 109) { // m
        main_mode(argv[2].as_bytes(), argv[3].as_bytes());
    } else if (mode[0] == 100) { // d: a drive-relative Windows name
        try_open("drive-relative", "C:PLANTED".bytes());
    } else { // b: a bare name
        try_open("bare", "PLANTED".bytes());
    }
}
""".replace("LIBNAME", LIB).replace("PLANTED", PLANTED)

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


def build_library(work):
    clang = vendor_c.find_tool(None, ["clang"])
    source = work / "cdl.c"
    source.write_text(C_LIBRARY, encoding="utf-8")
    out = work / "lib" / LIB
    out.parent.mkdir()
    if WINDOWS:
        # No CRT: the library only computes, so no entry point and no runtime imports.
        command = [clang, "--target=x86_64-pc-windows-msvc", "-shared", "-nostdlib",
                   "-fuse-ld=lld", "-Wl,-noentry", "-O1", "-o", str(out), str(source)]
    else:
        command = [clang, "-shared", "-fPIC", "-nostdlib", "-O1", "-o", str(out), str(source)]
    built = subprocess.run(command, capture_output=True, text=True, timeout=120)
    expect("test library builds", built.returncode == 0, built.stdout + built.stderr)
    return out


def main():
    cruxc = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    library = build_library(work)
    if failures:
        return
    (work / "main.cx").write_text(CRUX_SOURCE, encoding="utf-8")
    plant = work / "plant"
    plant.mkdir()
    shutil.copy(library, plant / PLANTED)
    clean = {k: v for k, v in os.environ.items() if k != "LD_LIBRARY_PATH"}
    for level, flags in (("O0", []), ("O2", ["--release"])):
        bin_dir = work / f"bin-{level}"
        bin_dir.mkdir()
        exe = bin_dir / f"dl{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        shutil.copy(library, bin_dir / LIB)
        copy = work / f"copy-{level}{Path(LIB).suffix}"
        shutil.copy(library, copy)

        def run(args, cwd, env=None):
            ran = subprocess.run([str(exe)] + args, capture_output=True, timeout=60, cwd=cwd,
                                 env=env or clean)
            return ran.returncode, ran.stdout.decode(errors="replace").replace("\r\n", "\n")

        code, out = run(["m", str(library), str(copy)], work)
        want = [
            "sum 85",
            f"absent missing no_such_symbol told=true",
            "nul-symbol invalid_name",
            "empty-symbol invalid_name",
            "copy 85",
            "closed removed=true",
            "beside 85",
            "beside-path invalid_name",
            "dot-relative relative_path",
            "sub-relative relative_path",
            "nul-name invalid_name",
            "empty-name invalid_name",
        ]
        expect(f"{level} load / call / close / N13 / N18", code == 0 and out.split("\n")[:-1] == want,
               f"exit {code}\n{out}")
        # H9.2b (N19): load_table / resolve_table fill required, optional and @link::name fields.
        code, out = run(["t", str(library)], work)
        want = [
            "table 83 optional-null=true",
            "broken missing dl_absent told=true",
            "vk 42 optional-null=true",
            "vk-broken missing vkNope",
        ]
        expect(f"{level} load_table / resolve_table (N19)",
               code == 0 and out.split("\n")[:-1] == want, f"exit {code}\n{out}")
        # CI.3 (D-CI3-3): require_abi accepts the library's version, refuses another with both
        # numbers, and reports a library without the version function as `missing`.
        code, out = run(["a", str(library)], work)
        want = [
            "abi ok",
            "abi-newer abi_mismatch dl_abi_version expected=4 found=3",
            "abi-absent missing dl_no_version",
        ]
        expect(f"{level} require_abi", code == 0 and out.split("\n")[:-1] == want,
               f"exit {code}\n{out}")
        # N14: planted in the cwd (Windows: PATH too) under a bare name -> not loaded.
        env = dict(clean)
        env["PATH"] = str(plant) + os.pathsep + env.get("PATH", "")
        code, out = run(["b"], plant, env)
        expect(f"{level} N14 planted bare name not loaded", code == 0 and out == "bare missing\n",
               f"exit {code}\n{out}")
        if WINDOWS:
            code, out = run(["d"], plant, env)
            expect(f"{level} N13 drive-relative name refused",
                   code == 0 and out == "drive-relative relative_path\n", f"exit {code}\n{out}")
        else:
            for value in (":/opt", "/opt:", "/a::/b", "lib", "$ORIGIN/x", ";/opt"):
                env = dict(clean)
                env["LD_LIBRARY_PATH"] = value
                code, out = run(["b"], plant, env)
                expect(f"{level} N15 LD_LIBRARY_PATH={value!r} refused",
                       code == 0 and out == "bare unsafe_search_path\n", f"exit {code}\n{out}")
            for value in ("/opt:/usr/lib", ""):
                env = dict(clean)
                env["LD_LIBRARY_PATH"] = value
                code, out = run(["b"], plant, env)
                expect(f"{level} N15 LD_LIBRARY_PATH={value!r} searched, planted not loaded",
                       code == 0 and out == "bare missing\n", f"exit {code}\n{out}")


if __name__ == "__main__":
    main()
    if failures:
        print(f"{len(failures)} failure(s)")
        sys.exit(1)
    print("all std::dylib checks pass")
