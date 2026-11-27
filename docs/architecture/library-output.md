# Library output (RF2.a / RF2.b)

Status: implemented (RF2.a1-RF2.b2, branch rf2-ab, 2026-11-26); per-step notes below.

## Problem

G4 ships Rhift as a C ABI library that Ptah / Vortex (C, C++ and Crux hosts) load. cruxc links only
executables today: `build` writes an exe (entry shim `main(argc, argv)` + runtime members), `--emit-obj`
writes loose objects. `export C fn` already gets external linkage, default visibility and a stable
unmangled name, and the O2 CGU keeps every `export C fn` as a root (D-C376), but:

- no DLL / .so / static archive, no import library, no soname;
- no `dllexport`, so a Windows DLL would export nothing;
- the entry shim and `std::env::args` assume an executable;
- hosts hand-write the C header, which drifts from the Crux declarations (the G2 friction rows show
  bind-c catches drift on the import side only).

## Approach

### Library kinds (RF2.a)

- CLI: `cruxc build --lib shared|static <root.cx> -o <out>`. Package form: manifest `[lib]` table with
  `kind = "shared" | "static"`, optional `name` (default: package name) and `header` (RF2.b). A package
  with `[lib]` builds the library; `[lib]` + a root `main` = new error (one root, one artifact kind).
- Outputs per target:
  - windows-x64 shared: `<name>.dll` + import library `<name>.lib` (lld-link `/DLL /IMPLIB`) + `<name>.pdb`
    under debug; static: `<name>.lib` (COFF archive).
  - linux-x64 shared: `lib<name>.so` (`-shared -Wl,-soname,lib<name>.so`), DWARF in the file;
    static: `lib<name>.a`.
- Exports: every `export C fn` of the program, nothing else. Windows shared: LLVM DLL storage class
  `dllexport` on those functions (lld-link builds the export table and import lib from it; no .def
  file). Linux: they already have default visibility and everything else is hidden (llvm_sink.cpp), so the
  dynamic symbol table holds exactly the exports. Static kind: no `dllexport` (host links the objects in).
- Link lines: configure captures two more driver lines next to the exe one in scripts/link_command.cmake:
  `clang -### -shared` (Windows: `_DllMainCRTStartup` CRT entry, `/DLL`; Linux: `-shared`, no crt1.o) and
  the archiver (`llvm-lib` / `llvm-ar rcsD`, from the clang install). New config.hpp.in arrays; the
  response-file path (link.cpp) covers them. Objects are PIC already (emit.cpp), so no codegen mode change.
- Entry: a library has no entry shim. Runtime members (panic, stdout, math, args) link in as for an exe;
  `std::env::args()` in a library returns the empty list (no argv; documented, not a trap).
- Panics: a Crux panic in an exported function aborts the process after printing (no unwinding into C,
  as today); the manual states it next to `export C fn`.
- Static archives bundle the program objects plus the runtime members the program uses. Two Crux static
  libraries in one host would define the runtime symbols twice: v1 = one Crux static library per host
  (documented, link error names it); shared kind has no such limit (runtime hidden per DLL / .so).
- Debug info: same `-g` / PDB rules as exes (`/DEBUG`, PDB beside the DLL); build cache + no-op manifest
  key on the library kind and outputs (DLL + import lib + PDB all vouched).

### C header emit (RF2.b)

- `cruxc build --lib .. --emit-header <path>` / manifest `[lib] header = "include/<name>.h"`: one C11
  header for the exported API, written beside the library (deterministic bytes, LF, `// generated` first).
- Contents, in dependency order (a type before its first use, otherwise declaration order):
  - include guard, `<stdint.h> <stddef.h> <stdbool.h>`, `extern "C"` block under `__cplusplus`;
  - API macro `<NAME>_API` = `__declspec(dllimport)` on Windows for shared kind, empty for static / Linux;
  - every `c struct` / `c union` / `c enum` reachable from an exported signature, laid out from layout.cpp
    (explicit padding members where Crux pads; `_Static_assert` on `sizeof` / `_Alignof` / `offsetof` for
    each record so a C compiler disagreeing with Crux fails the host build);
  - non-`c` types reachable only by pointer = opaque `typedef struct <Name> <Name>;` (handles);
  - `Simd` fields as aligned byte-exact structs (`typedef struct { _Alignas(16) float v[4]; }`), with the
    clang vector form behind `__clang__` (D-C377 linalg types reach headers this way);
  - function pointers (callbacks) as typedefs; doc comments `///` copied as `//` lines;
  - one prototype per `export C fn`, parameter names kept.
- Rejected in an exported signature (error, names the type + fix): by-value non-`c` records, generics,
  `own` / borrowed references other than raw pointers, slices (pass `T*` + length), `fails` results.
- Round-trip twin: emit header -> bind-c the header -> the bound declarations equal the Crux source
  declarations (signatures, record layouts, enum values); a C host compiled by clang with the header calls
  the library and checks results.

## File map

- src/main.cpp: `--lib`, `--emit-header` flags; library link path; refuse `main` + library.
- src/project.cpp, src/project.hpp: `[lib]` table (bounded like every manifest table, H5.5), outputs.
- scripts/link_command.cmake, src/config.hpp.in: shared + archive captures.
- src/codegen/link.cpp, src/codegen/link.hpp: `shared_link_command`, `archive_command`.
- src/codegen/llvm_sink.cpp: `dllexport` on exports for the shared Windows kind.
- src/lowering/module.cpp: no entry shim for a library root.
- new src/c_header.cpp + .hpp: header emit (layout.cpp facts, deterministic writer).
- tests/test_compiler.py, tests/test_project.py: library + header cases; new C host twin under tests/.
- docs/manual: interop chapter section "Building a C library"; docs/diagnostics.schema.json untouched
  (new codes via the diagnostic index only).

## Verification

- Win + WSL, O0 + O2: shared lib from a fixture with scalar / `c struct` by value + pointer / callback /
  opaque handle exports; a clang-built C host links the import lib (`-l`) and runs; a second host loads it
  with `LoadLibrary` / `dlopen`; a Crux host loads it through `std::dylib`.
- Export list exact: `llvm-readobj --coff-exports` / `llvm-nm -D --defined-only` = the `export C fn` names,
  nothing else (no runtime, no std symbols).
- Static kind: C host links `<name>.lib` / `lib<name>.a`, runs; second Crux static lib = named link error.
- Header: compiles under clang `-std=c11 -Wall -Wextra -Werror -pedantic` and as C++17; `_Static_assert`s
  hold; mutating a Crux record without re-emitting fails the host build (regression guard shown failing).
- Round trip: header -> bind-c -> declarations equal the source (signature + layout table compare).
- Determinism: two builds = identical DLL / .so / .lib / header bytes (`/Brepro`, no timestamps).
- Size: hello `--release` exe unchanged (156672 B); a library exporting one `i32` fn reported in Notes.
- Panic inside an exported fn: host process exits non-zero with the Crux panic text.
- Debug: PDB / DWARF present; lldb breaks inside an exported fn called from the C host (manual check).

## Decisions (default taken; user may overrule)

- D-C379 Library kind is a build mode (`--lib` / `[lib]`), not a new command; one artifact per package.
  Alt: `cruxc lib` command (more surface, same code path).
- D-C380 Exports = exactly the `export C fn`s; no `pub` -> export mapping, no `.def` files. Windows uses
  `dllexport` storage class. Alt: export every `pub fn` with mangled names (no stable C ABI).
- D-C381 v1 allows one Crux static library per host (runtime defined once); shared libraries carry their
  own hidden runtime. Alt: separate `crux_runtime.lib` the host links once (later, with PK packages).
- D-C382 The header is generated, never hand-kept, and carries `_Static_assert` layout checks.
  Alt: layout comments only (drift found at run time).
- D-C387 (RF2.d.5, F-038) Library C API = the root package's `export C fn`s (`pub` not required:
  `export` is already the C visibility marker; requiring `pub` would break every existing library).
  A dependency's `export C fn` keeps its C symbol + convention (C code in the program links it) but
  is no DLL / .so export and is not in the header. A callback with no C linker name at all = the
  existing body form `extern C fn f(..) {..}` (H6.1). Alt: root `pub export C fn` only.
- D-C388 (F-039) Shared header `<P>_API` = `#if defined(_WIN32)` dllimport / `#elif __GNUC__`
  default visibility / `#else` empty: one header for every target. Static = empty macro.
- D-C389 (F-040) Panic allowlist lines take an `@target::os(windows, linux, ..)` prefix (applies on
  those OSes, skipped elsewhere) and a `name?` optional marker (absent function = no E0005).
- D-C390 (F-040) `crux check|build|run --deny-panic-from=.. --panic-allowlist=FILE` and root
  `[lib] deny-panic-from = [..]` / `panic-allowlist = "file"`: the flags replace the fields (no
  merge); test / fuzz runners never gate. Bounds: 4096 entries, C identifiers <= 255 bytes,
  contained allowlist path. Alt: merge flags + fields.
- D1094 (RF2.d.6 F-043) the panic gate lowers without the P0008 unsafe-precondition checks (dev
  debugging aid, off in release): dev `crux check` judges the panics the release library keeps;
  the dev binary still has them. Alt: `--unsafe-checks` CLI + `[profile] unsafe-checks` switch.
- D1095 (F-043) gate names in project builds: a root-package module by its source path
  (`types::decode_handle`, also `<package>::types::decode_handle`), a dependency's as
  `<package>::<module>::name` (module names are stored `p_<identity>.<module>`; old: E0005).
- D1096 (F-043) `crux check --release` / `--profile release` checks as the release build lowers
  (cruxc check --release); `x & C`, unsigned `x % C` / `x >> k` bound the operand of an `as` so a
  cast whose target holds `[0, bound]` has no P0004 guard (`((raw >> 60) & 0xF) as u8`).

## Steps

- RF2.a1 Link captures + `--lib shared|static` + `dllexport` + no entry shim; Win + WSL fixtures, export
  list exact, C host twin, determinism, size row.
- RF2.a2 Manifest `[lib]` + `crux build` + cache / no-op keys + debug info + manual section.
- RF2.b1 Header emit (records, enums, opaque handles, callbacks, Simd fields, asserts, rejections).
- RF2.b2 Round-trip twin (bind-c + clang) + C++17 compile + regression guard + manual.

## Notes (filled per step)

### RF2.a1 (branch rf2-ab)

- `cruxc build <root.cx> --lib shared|static [-o out]`: build only; refuses `--emit-obj`, `--test`,
  `--sanitize`, `run`; a root with `fn main` = E0005 (no new code). Default outputs
  `.crux/build/<module>.dll|.lib` / `lib<module>.so|.a`.
- Link: scripts/link_command.cmake captures the driver's `-shared` line whole (`CRUX_LINK_SHARED_ARGUMENTS`;
  the driver's `-implib:` dropped) and the archiver (`CRUX_ARCHIVER_PATH`: lld-link itself on Windows, run
  as `/lib`; `llvm-ar qcsDL` on Linux, archive inputs flattened). src/codegen/link.cpp
  `shared_link_command` / `archive_command` share link_command's response-file path.
- Windows shared: `LoweringOptions::dll_export` -> linkage `dllexport` (llvm_sink + text sink) on every
  `export C fn`; the DLL links under its staged name, so a name-only `.def` (`LIBRARY "<name>.dll"`, no
  EXPORTS) makes the export table + import lib name the published file; `/IMPLIB:` staged + published as
  `<name>.lib`. Linux shared: `-soname=<file>` + a version script listing exactly the `export C fn`s
  (`local: *`), so runtime / std symbols stay out of `.dynsym`.
- Static: objects + runtime object + vendored archives + int128 helpers into one archive; no PDB (objects
  keep their CodeView / DWARF).
- Keys: CGU key context `library=<kind>` (dllexport changes objects), link identity `library=<kind>`; the
  input-manifest fast path stayed off until RF2.a2.
- Debug: `--debug=full` shared on Windows writes `<name>.pdb` beside the DLL (same H1.1 path as exes).
- Size (Windows, O2, fixture with 6 exports): DLL 147456 B, static lib 762632 B (runtime + helpers
  members); hello `--release` exe path unchanged (dll_export off = IR byte-identical).
- ctest `library-output` (tests/interop_twins/test_library_output.py): shared + static, O0 + O2, export
  list exact, clang C host (scalar, `c struct` by value in / out, callback, pointer), panic in an export
  ends the host non-zero with the panic text, two builds byte-identical, `main` + bad kind refused.

### RF2.a2 (branch rf2-ab)

- Manifest `[lib]` (src/project.cpp): keys `kind` (required, `shared` | `static`), `name` (1-64 of
  `[A-Za-z0-9_-]`), `header` (RF2.b; `.h`, inside the package, <= 4096 B path); other keys / types =
  PKG0001. Root package only drives the build; `crux run` / `crux fuzz` on a `[lib]` package = PKG0001;
  `crux test` builds the normal test executable.
- `crux build`: forwards `--lib <kind>`; output `.crux/build/<profile>/(lib)<name>.(dll|lib|so|a)`.
- No-op keys: `library=<kind>` appended to the sanitize key on both sides (cruxc + the driver's in-process
  check), so slot, CGU keys and the input manifest differ per kind. `NoopRequest::library` +
  `library_products_missing` (src/noop.cpp): a Windows DLL is current only with its import library + PDB
  (deleted implib -> relink, in the input-manifest and the CGU-hit paths); a static archive never needs a
  PDB (no link PDB exists, so the H1.3a check would have missed forever). The input fast path is on.
- Tests: tests/test_project.py `test_lib_table_builds_a_library` (shared + static: product, no-op hit,
  implib relink, PDB, run refused, bad kind / name refused); Win + WSL.
- Manual: docs/manual/17-c-interop.md "Building a C library".

### RF2.b1 (branch rf2-ab)

- `cruxc build --lib <kind> --emit-header <path>` (src/c_header.cpp); `--emit-header` without `--lib` =
  E0005. `crux build` forwards `[lib] header` (absolute, under the package). Written after either build
  path (full or no-op) only when the bytes differ; a missing header defeats the input fast path.
- Macro prefix = header stem upper-cased (`api.h` -> `API_API`, `API_STATIC_ASSERT`, `API_ALIGNOF`,
  `API_ALIGNAS`: C11 vs C++ spellings). `API_API` = `__declspec(dllimport)` only for Windows shared.
- Layout: new `record_layout()` (src/checker.cpp, shared with `layout_report`) gives offsets; the header
  emits no padding members (C's natural layout = Crux `c struct` layout) and instead `_Static_assert`s
  `sizeof` / `_Alignof` / every `offsetof`; a raised alignment goes on the record (`_ALIGNAS`).
- Deviations: callbacks spelled inline as `ret (*name)(args)` declarators, not typedefs (no invented
  names); `Simd` = `ext_vector_type` typedef under `__clang__`, `_Alignas` struct of lanes otherwise;
  enum constants `<Enum>_<member>` (C has one enum namespace), values outside `int` as `#define`;
  C / C++ reserved names get a `_` suffix; `distinct` = typedef of its repr.
- New code E0614 "the C header cannot spell this export": bitfield or packed records, two types with one
  C name, a type with no C spelling. Other non-C types in signatures stay E0609 (checker, unchanged).
- Doc comments: `///` lines above records and exports copied as `//`.
- Tests: ctest `c-header` (tests/interop_twins/test_c_header.py): shared + static, C11 strict host links
  + runs, C++17 `-fsyntax-only`, LF + no paths, deleted header rewritten by the no-op build, another dir =
  same bytes, E0614 / E0005 rows; tests/test_project.py lib_table asserts the `[lib] header` prototype +
  rewrite. Win + WSL.

### RF2.b2 (branch rf2-ab)

- Round trip needed one bind-c change: clang / gcc vector types (`ext_vector_type`, `vector_size`)
  of 64-512 bits with C size = alignment = lanes x lane bind as the Crux `TxN` alias
  (`vector_alias`, src/bind_c/bind_c.cpp); before, the header's `crux_f32x4` stayed unbound and took
  every record / export using it along. bind-c generator 4 -> 5 (output can change; goldens' line).
- ctest `c-header-roundtrip` (tests/interop_twins/test_c_header_roundtrip.py, needs libclang):
  shared + static header -> `crux bind-c` -> only the header's own macros skipped; every export's
  signature (names, types, result) and every record's field types equal the source after
  normalising what C cannot carry (`c enum` / `distinct` -> repr, `T*?` -> `T*`, `c_int` -> `i32`);
  size / align / offsets equal three ways (cruxc source, cruxc bound module, clang manifest); enum
  constants equal. Regression guard shown failing on the old bind-c (12 rows: Shape + `api_area`).
- Guard against drift: `-fpack-struct=1` host and a hand-edited header (`float x` -> `double x`)
  both fail at `_Static_assert`. Deviation: a header left stale after a Crux record change is
  self-consistent, so asserts cannot see it; the build rewrites the header beside the library
  (RF2.b1), so the shipped pair is consistent. No ABI-hash link symbol (debt row).
- ABI tie (h7-rest, closes the debt row): the header ends with `extern const unsigned char
  <PREFIX>_CRUX_ABI_<16 hex of BLAKE3 of the header above>` plus a reference (`/include:` pragma
  under `_MSC_VER`, `__imp_` for a DLL; else a `static ... __attribute__((used))` pointer). The
  entry CGU defines the 1-byte constant (`LoweringOptions::abi_symbol`, dllexport for a Windows
  DLL, in the Linux version script); the symbol is in the CGU keys (`library` field). Test: ctest
  `c-header` "stale header -> link error naming .." + "regenerated header links" (shared +
  static, Win + WSL). bind-c skips the two variables (round trip ignores them).
- C++17: covered by RF2.b1's `-x c++ -std=c++17` host compile. Manual: "The generated C header"
  round-trip paragraph + bind-c vector row.

### RF2.d.5 (branch rf2d-5)

- F-038: `library_export()` (src/crux.hpp) = `export C fn` in a unit of units[0]'s package, not
  shipped std, not an instance. Used by lowering linkage (`dllexport`), the Linux version script
  (src/main.cpp) and the header writer (src/c_header.cpp). Test: tests/test_project.py
  `test_lib_exports_root_package_only_and_panic_gate` (header + `llvm-readobj --coff-exports` /
  `llvm-nm -D`).
- F-039: `CHeaderOptions::shared` replaces `dll_import`; the `/include:__imp_` pragma stays under
  `_MSC_VER`. ctest `c-header`: guarded macro rows + an inline copy of a small shared header that
  Win and WSL both compare byte for byte (cross builds have no native link, so no same-host diff).
- F-040: constant shift counts in `[0, bits)` emit no P0003 guard (lowering/expressions.cpp);
  allowlist syntax D-C389 (codegen/panic_gate.cpp); crux forwarding D-C390 (project_main.cpp,
  project.cpp `[lib]`). Tests: test_compiler.py
  `test_deny_panic_from_constant_shift_and_guarded_allowlist`, the test_project.py test above.
  `(x & 0xF) as u8` still has a P0004 cast guard (mask range not folded; debt).

### RF2.d.6 slice 2 (branch rf2e2)

- F-043: D1094 (codegen/panic_gate.cpp `lowering.unsafe_checks = false`), D1095 (`display_name`
  of the unit's module + `aliases` for `<package>::` spellings), D1096 (project_main.cpp option
  gate; lowering/expressions.cpp `known_bound` -> `Backend::cast(.., bound)`). Test:
  test_project.py `test_lib_panic_gate_project_names_and_dev_unsafe` (fails on the old pair).
