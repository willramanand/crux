# Dynamic-library interop gaps (CI.3)

Follows CI.2 (`project-link-inputs.md`). Four gaps a program hits when it loads a C library at
run time through `std::dylib` instead of linking it: the function table is written by hand, a
table field cannot be called in place, a version handshake is hand-rolled, and a missing
dependent DLL is reported as the library itself missing.

## Problem

- A `reflect c struct` table for `load_table` / `resolve_table` repeats every prototype the C
  header already states; nothing ties the two, so they drift silently.
- `tbl.foo(x)` on an `extern C fn` field was E0102 "field is not callable": the call had to be
  `(tbl.foo)(x)` or go through a local.
- Every consumer writes the same "call `x_abi_version()`, compare, fail" code with its own error.
- `LoadLibraryExW` fails with ERROR_MOD_NOT_FOUND both when the DLL is absent and when one of
  its imports is; the `missing` error names the DLL that was opened.

## Decisions

- **D-CI3-1 (table from a header):** opt-in `bind-c --dylib-table NAME` / `[c-import]
  dylib_table = "NAME"` appends `pub reflect c struct NAME` to the generated module: one field
  per bound function, declaration order, type `extern <abi> fn(<param types>)<result>` (the
  same mapping as the `extern` declaration), `@link::name("sym")` when the Crux name differs
  (keyword escape `type_`, `--strip-prefix`). Every field is required: optional entry points
  are a per-library judgement the header does not state, so the user copies the struct and
  marks them. The `extern` declarations stay (one module serves static and dynamic use; an
  unused extern links nothing). The table name is claimed before the header's declarations,
  so a clash is E0611. Not a std helper: `load_table` already fills a table by symbol name and
  names a missing one (`missing`, `name` = symbol); the gap was only the type.
- **D-CI3-2 (field call):** in `v.f(x)` method lookup runs first; only when no method named
  `f` exists and `f` is a field whose type is a fn pointer (native or `extern`) is the call
  `(v.f)(x)`. No ambiguity is possible: a field and a method of one type cannot share a name
  (E0101), so the order only decides which diagnostic a miss gets. A non-fn field stays E0102,
  now naming its type; an optional fn pointer says to unwrap it first. Closure-typed fields
  (`&Fn`, `own Fn`) are left out: calling one moves / borrows differently and keeps needing
  `(v.f)(x)` until a user need shows up.
- **D-CI3-3 (ABI handshake):** `Library.require_abi(symbol, expected: u32)` resolves
  `extern C fn(): u32`, calls it, and fails with DylibError `abi_mismatch` carrying the
  numbers (`expected`, `found`, `name` = symbol); an absent symbol is `missing`. Numbers, not
  strings: comparable, no parsing of library-controlled text. Function form only (a data
  symbol version is one `symbol<u32*>` away). `u32` covers every scheme seen (single counter,
  packed major/minor). Unsafe like `symbol`: it calls into the library. `reload.cx`'s own
  version check keeps its `missing` kind (separate contract, unchanged).
- **D-CI3-4 (missing dependency):** documentation only. Windows has no documented, cheap way
  to name the import that failed: `LoadLibraryExW` returns ERROR_MOD_NOT_FOUND for both cases;
  loader snaps (`gflags +sls`) are a debugging switch, not an API; walking the PE import table
  ourselves (and recursing, with delay-load and API-set rules) is a loader re-implementation
  that would still guess. ch17 documents the search rules (`open` with a path and
  `open_beside_exe`: the library's directory + System32 only; Linux `dlopen` with an absolute
  path, the loader's search for dependencies) and the diagnosis (`dumpbin /dependents`,
  `llvm-readobj --coff-imports`, `llvm-objdump -p`, Linux `ldd` / `os_message`).

## Security

- The header is untrusted-ish input to the table: names are ASCII C identifiers (bind-c binds
  nothing else), at most 65,536 fields (bind-c fails past that), a symbol over 1,024 bytes is
  left out and listed in the skip report, and the table name is an ASCII identifier of at most
  255 bytes, not a keyword / built-in type name, given once (bind-c and `[c-import]` both
  check). The cache key and options digest gain the option only when set: existing caches and
  vendored digests are unchanged, and adding it after vendoring is options drift (PKG0007).
- Symbol lookup stays name-only: the table states the types the header declared, nothing
  checks them against the library. `require_abi` is the check that can be made: a number the
  library reports, compared before any other call.

## Tests

- test_compiler `test_fn_pointer_field_call`: native run (debug + release, plus the
  instance re-check) of native and `extern` fn-pointer fields called in place, through a
  reference, generic struct, chained; rejects: no `unsafe` for an extern field (E0830), a
  non-fn field (E0102 naming its type), an optional fn field (E0102 "unwrap it first"), wrong
  arity, type arguments, argument type mismatch, unknown member (E0100), field + method of one
  name (E0101). RED: the main binary gives E0102 "field 'double' is not callable" on the
  positive case.
- interop_twins/test_dylib.py `a` mode (clang-built library, O0 + O2): `require_abi` accepts
  the matching number, fails `abi_mismatch ... expected=4 found=3`, and `missing` for an absent
  symbol; table mode calls fields in place.
- bind_c/test_bind_c.py `dylib_table_cases`: exact table text (`@link::name("type")` on
  `type_`, `f64`, a `void` result); no option -> no table; an app built against the generated
  module loads it from a clang-built library (`table 146`) and from one lacking a symbol
  (`missing dt_absent`); refusals: `u8`, `match`, `9lives`, `a-b`, 256 bytes, given twice, a
  name the header binds (E0611). RED: the main `crux bind-c` exits 2 "unknown bind-c option".
- bind_c/test_c_import.py: `dylib_table` produces the table in the cache module (build + run),
  2 PKG0001 rejects, adding it after `bind-c --vendor` is PKG0007 `(options)`.
- ch17 doctests: the generated-table block compiles; the safe-wrapper example (`Encoder`)
  compiles.

## Implementation notes

- `checker.cpp`: `method_or_field` probes `find_method` with `callable_field_probe` set; the
  field loop in `check_target` reports the fn-pointer field instead of E0102. The MethodCall
  instance branch rewrites `v.f(args)` to `Call` with a checked `Member` callee and reuses
  `fn_pointer_call` (`callee_checked`), so arity, argument coercion, `unsafe` for `extern` and
  codegen are the existing `(e)(x)` path. Both `hint()` sites use the same lookup.
- `bind_c.cpp`: `Options::dylib_table`, `Generator::table_field` (bounds), rendered after the
  items; `cache_key` / `options_digest` add it only when set.
- `project.cpp` / `project.hpp` / `project_main.cpp`: `CImport::dylib_table`, parsed and passed
  as `--dylib-table`.
- `stdlib/std/dylib.cx`: `DylibErrorKind.abi_mismatch`, `DylibError.expected` / `found` (0
  for every other kind), `Library.require_abi`.
