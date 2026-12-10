# Project link inputs: a package's own prebuilt libraries (CI.2)

Extends R6a.8 (`[target.<alias>] libraries`, system names only, D988). User decision 2026-12-09:
a project may link a library it builds or ships itself (a Rust `staticlib`, a C archive, a DLL's
import library) instead of loading it at run time through `std::dylib`.

## Problem

`libraries = ["thoth_native"]` reaches the linker as `thoth_native.lib` / `-lthoth_native`,
found on the SDK / toolchain search paths only. A library under the package (say
`native/target/release/thoth_native.lib`) cannot be named: a path is refused (`PKG0001`) so a
manifest never smuggles a linker option or an outside file onto the link line. The only way in
was `std::dylib` (run-time load, symbol tables by name, no type check at link time).

## Manifest shape

```toml
[target.windows-x64]
library-dirs = ["native/target/release"]
libraries = ["thoth_native", "ws2_32", "userenv", "ntdll", "bcrypt"]
```

- `library-dirs`: package-relative directories, `/`-separated segments of
  `[A-Za-z0-9_.+-]`, no `.` / `..` segment, no leading `-`, no absolute / drive / UNC form,
  at most 16 per target, each at most 256 bytes, no repeats. Syntax only at manifest parse
  (so `check` passes before the library is built).
- `libraries`: unchanged names. At build time each name is looked up in the package's own dirs,
  in order: `<name>.lib` (Windows: a static library or a DLL's import library) or `lib<name>.a`
  (Linux / macOS). The first hit is a *project library*; a miss stays a system library
  (`--link-lib`, as before). Linux / macOS: a `lib<name>.so` / `.dylib` there with no `.a` is
  PKG0001 (a shared library linked by path would record that path as its run-time name; D-CI2-2).
- Each package resolves against its own root; a dependency contributes its own dirs and files.
  A name several packages use links once and must resolve the same way in each: one system
  library, or one canonical file. Two different files, or a file in one package and a system
  library in another, is PKG0001 naming both uses (package + index), never the name (D-CI2-6).

## Trust boundary (untrusted manifest -> linker command line + file reads)

- A project library reaches cruxc as `--link-archive=<canonical absolute path>` (the VG G3a
  channel): never a `/LIBPATH:` / `-L` search path (D-CI2-1). The file digested is the file
  linked; the link's working directory or an SDK copy of the same name can never shadow it.
  A canonical path starts with a drive letter, `\\` or `/` (ELF): never `-` or `@`, so it is
  never parsed as a linker flag or a response file; spaces / quotes are the linker command's
  quoting (link_command / response file), as for every other input. cruxc refuses a relative
  `--link-archive` (E0005), and on a Windows host also one starting with `/` (`//srv/x` is
  absolute there, but lld-link reads a leading `/` as an option; crux passes `\\srv\x`). A
  cross-host COFF link of a POSIX `/path` relies on lld-link's own file fallback.
- Confinement: package root and each dir are `fs::canonical` (symlinks, junctions and 8.3 short
  names resolve: Windows `GetFinalPathNameByHandleW` returns the long final path) and the dir
  must lie inside the root component-wise; the resolved file is canonicalized again and must
  lie inside the root too (a symlinked `.lib` pointing out is refused), be a regular file and
  at most 1 GiB. A candidate that cannot be canonicalized (a dangling link) is its own error.
  Errors are PKG0001 naming the package, target and index, never the value; cruxc is never
  spawned. Hard links pass component-wise confinement (one inode, a name inside the root):
  harmless here (the file is only digested and linked, never followed further; a git checkout
  cannot create one), and a writer who can make one already controls the package's files.
- Bounded reads: the digest streams at most the size cap (BLAKE3); a file that grows past it
  while read is refused.
- TOCTOU: the path checked is the path passed; a local writer who swaps a directory for a
  junction between the check and the link already controls the package's files (out of the
  threat model). Git dependency checkouts refuse links and special files (PK.1), so a fetched
  package cannot plant one.

## Cache / lock

- The archive digest joins cruxc's link identity and the no-op manifest (`archive=path:digest`,
  existing G3a keying), not the CGU slot: a rebuilt library relinks from cached objects; a
  revert relinks to the earlier bytes (D-CI2-4).
- `clynx.lock` gains `[[link_library]]` rows `{ target, package, name, digest }` (`package` =
  the owning package's lock id, BLAKE3 digest, 64 hex), one per package of the graph that names
  a resolved file (D-CI2-7), written by build / run / test (never check / fetch). `--locked`: a
  missing row (target, package, name) or another digest -> PKG0007 `[target.<t>] libraries
  <name> drifted` / `has no ... row`; a row of the selected target that a graph package still
  names with no resolved file now (the file vanished; the name would fall back to a system
  library) -> PKG0007 `... is locked to a library-dirs file`. An unlocked build owns exactly the
  rows of its graph's packages: those of the selected target come from this build (a library
  the package now resolves as a system library loses its row), those of other targets stay
  while the package still names the library there. Rows of packages outside the graph (another
  workspace member's, one shared lock, D-B20) stay untouched (D-CI2-3). A lock rewrite (fetch,
  stale lock, add, update) prunes rows whose package the new lock no longer holds (a removed member or
  dependency, a new version = a new id). Lock reader: bounded count (256 per lock), exactly
  four string keys, a known target, `package` at most 64 bytes and one of the lock's package
  ids, a bare name, 64 lower-case hex, no repeated (target, package, name): PKG0007 naming the
  row index, never the value.
- `library-dirs` joins the package's declaration digest (like `libraries`): only users move.
- No-op cost (review, measured 2026-12-09, Release, Windows, 15 runs): every linking build
  digests each project library before cruxc. Re-hashing in full (+ the CRT scan) took a no-op
  with a 150 MB `.lib` (junk member) from 27 ms (tiny lib) to 220 ms median. Now crux keys the
  digest on file metadata through its own `StatIndex` (`<cache root>/link-libraries.stat-index.v1`:
  MAC'd, device + file id + size + mtime + ctime, 2 s racily-clean guard, bypassed by
  `--verify-incremental` / `CRUX_INTERNAL_NO_STAT_CACHE`, as cruxc's archive fingerprints) and
  the CRT scan on the digest (`link-libraries-crt.v2`, `<hex> <0|1>` lines, newest first, at
  most 256; advisory: a damaged file is ignored, it only picks a warning). Result: 27 ms with
  the 150 MB lib, same as the tiny one. A changed file (any stat field) is re-read once.

## CRT

cairn links the static CRT on Windows (`libcmt` / `libucrt` / `libvcruntime`, clang-driver
default; only `--dev-shared-deps` switches to `msvcrt`); a plain program imports KERNEL32 only.
Measured (lld-link, 2026-12-09): a C archive built `/MD` (its objects carry
`/DEFAULTLIB:MSVCRT`) links **without an error** and the exe then also imports
`VCRUNTIME140.dll` + `api-ms-win-crt-*` (two CRTs, two heaps). A Rust 1.99 `staticlib` carries
no `/DEFAULTLIB` directive at all (rustc only prints `native-static-libs`, ending in
`/defaultlib:msvcrt` by default) and linked + ran both with and without
`-C target-feature=+crt-static`; the flag is still the documented recipe so C code its build
scripts compile (cc-rs) uses `/MT` too. D-CI2-5: `resolve_link_inputs` detects dynamic CRT on
Windows/COFF targets during the digest read in two ways and warns once per library (not refused;
mixing works when each side frees its own memory):

1. Raw archive byte scan (across read chunks) for `defaultlib:msvcrt` / `defaultlib:"msvcrt`
   (ASCII case-folded), catching `/DEFAULTLIB:MSVCRT[D]` directives from `/MD` C/C++ objects.
2. Bounded COFF `!<arch>\n` member scan (within `max_project_library_bytes`, stopping cleanly on
   any malformed header/size/offset/string table): skips special linker members (`/`, `//`,
   `/<ECSYMBOLS>/`, `/SYM64/`) and import-library short import entries (`IMPORT_OBJECT_HEADER`,
   `Machine == 0, Sig2 == 0xFFFF, Version == 0`), parses regular COFF (`AMD64`/`ARM64`/`I386`) and
   BigObj (`ANON_OBJECT_HEADER_BIGOBJ`) object symbol tables, and matches undefined external
   (`IMAGE_SYM_CLASS_EXTERNAL`, `IMAGE_SYM_UNDEFINED` / `SectionNumber == 0`, `Value == 0`)
   `__imp_` imports against UCRT / vcruntime runtime symbols. Heuristic & scope: after stripping
   `__imp_` (plus an optional leading `_` on I386), matches internal CRT prefixes (`__acrt_`,
   `__vcrt_`, `__stdio_common_`, `__conio_common_`, `__C_specific_handler*`, `__Cxx*`/`_Cxx*`,
   `__std_exception_`, `__std_type_info_`, `__std_terminate`, `__p___`/`__p__`, `___lc_`,
   `___mb_cur_max`, `__scrt_`, `__telemetry_main_`) and a curated sorted table of UCRT / vcruntime
   runtime exports (`_calloc_base`, `malloc`, `free`, `calloc`, `realloc`, `abort`, `_errno`,
   `_initterm`, stdio/string/math/thread/EH runtime symbols). Normal Win32 DLL import libraries
   and non-CRT `__imp_` Win32/user imports (`__imp_CreateFileW`, `__imp_GetLastError`,
   `__imp_foo`) as well as `/MT` static-CRT archives never match. Cached in `link-libraries-crt.v2`
   (`crux-link-crt-2` header) so pre-existing `.v1` `0` entries re-scan cleanly.

## Calls

- D-CI2-1 file path on the link line (`--link-archive`), not `/LIBPATH:` / `-L` + name: what is
  digested is what links; no cwd / SDK shadowing. cruxc now refuses a relative `--link-archive`.
- D-CI2-2 Linux / macOS static archives only from `library-dirs` (a `.so` by path records an
  absolute / build-tree DT_NEEDED unless it has a SONAME; rpath policy is its own step).
- D-CI2-3 digests in `clynx.lock` (`--locked` reproducibility, like `[[c_import]]`). Cost: a
  locally built library moves the lock on every byte change (CI building its own copy runs
  without `--locked` or commits the binary). Alt: lock only dependency libraries.
- D-CI2-4 digest keys link identity + no-op manifest, not the CGU slot (no recompiles).
- D-CI2-5 dynamic-CRT library: warn, not refuse.
- D-CI2-6 a name resolved differently by two packages of one graph: refuse, not "first use
  wins" (the winner would hang on package-id order; the linker sees one name per link).
- D-CI2-7 lock rows keyed by owning package `{ target, package, name, digest }`, not
  `{ target, name }`: a build owns exactly its graph's packages' rows (replace or drop), keeps
  other members' rows, and a lock rewrite prunes rows of packages it no longer holds. Before,
  a workspace could never drop a row (it might be another member's): a member switching its
  own file for the system library left `--locked` failing for good, and rows piled up to the
  256 cap. Also removes the "two members, two files, one row" limit.

## Tests (test_project `test_project_link_libraries*`)

1. C static lib built in the test with the configured `clang -c` (`-target` x86_64 msvc /
   linux-gnu, `-fPIC` on Linux) + `llvm-ar rcsD` under `native/`, linked by name; the
   program's exit code comes from it.
2. Windows: a DLL's import library linked by name, DLL beside the exe, runs.
3. Rejections: absolute, drive, UNC, `..`, junction / symlink escaping the root (dir and file),
   too many, overlong, repeats, bad charset, missing dir: PKG0001, value not echoed, no cruxc.
4. Rebuilt `.lib` -> no-op miss + new exit code; revert -> old exit code; then a no-op hit.
5. `--locked` after a rebuilt `.lib` -> PKG0007, lock untouched.
6. A dependency's `library-dirs` resolve against the dependency root.
7. Two packages naming one library: two files / file vs system -> PKG0001; same system name links.
8. Workspace (rows per package, D-CI2-7): build A, B, A -> `--locked` A and B both pass (both
   rows kept); one name a file in B and a system library in A -> both `--locked` pass; B
   deletes that file (switches to the system library) -> B's unlocked build drops its row, both
   `--locked` pass; B removed from the workspace -> A's build prunes B's rows.
9. Review: `--locked` with a file but no row -> PKG0007 `has no`; a locked file moved away ->
   PKG0007 `is locked to a library-dirs file`; switching a package's own file for the system
   library (single package) -> `--locked` PKG0007 until an unlocked build drops the row; after
   2 s the stat index holds the archive and (Windows) a known `/MD` digest still warns without
   rewriting the CRT cache; a damaged CRT cache is ignored; Linux (non-root) a mode-000 dir ->
   PKG0001 `cannot be resolved`.
10. Tampered `[[link_library]]` rows (digest, target, name, package: unknown / overlong /
    non-string / missing, keys, repeats, count) -> PKG0007, value not echoed.
11. test_compiler `test_link_archive_absolute_only`: relative / `@x` / `-x` (Windows: `//srv`)
    `--link-archive` -> E0005.
RED: confinement off fails the escape rows; digest out of the key fails (4); first use wins
fails (7); dropping all same-target rows fails (8). Review fixes, run on the f3a0cb6ce binary:
the moved-file `--locked` gave no diagnostic (link error, IndexError in the test) and the
file-vs-system workspace rows were `['nat_wa', 'nat_wb']` (B's row dropped); both pass now.
D-CI2-7, run on the 440b72ca0 binary (test 8 with name-only rows): after B's switch to the
system library the rows stayed `['nat_wa', 'nat_wb', 'user32']` (the stuck row); passes now.
Linux (WSL Ubuntu, LLVM 23, non-root, 2026-12-09): `-k link_librar` 7 pass + 1 COFF-only
skip, including the `.so` refusal and the mode-000 dir; the tests need `llvm-ar` on PATH
(`/usr/lib/llvm-23/bin`).

## Implementation notes

- `resolve_link_inputs` (project.cpp): per package in graph order, confines dirs, looks names
  up, records each name's first resolution (`seen`) and refuses a different one; a name already
  resolved to the same file is not digested twice.
- `record_link_library_lock` (project.cpp): `--locked` compares only; otherwise the per-package
  ownership rule above (D-CI2-7); the lock file is rewritten only when rows change.
- `with_c_import_rows` (project.cpp): carries the build rows across a lock rewrite and prunes
  `[[link_library]]` rows whose package the new lock lacks (malformed rows are carried as they
  are so the reader still reports them).
- `link_library_rows` (project.cpp): the untrusted reader; runs on every linking build, so a
  tampered row fails even an unlocked build.
- A `library-dirs` candidate that cannot be queried (EACCES, not "not found") is PKG0001
  `libraries[i] cannot be resolved`, never a silent system library.
