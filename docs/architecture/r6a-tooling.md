# R6a tooling (lane C)

Problem: two R6a tooling items. (1) Audit #13 (`docs/audits/2026-11-16-project-audit.md`): `crux.lock`
entries were loaded (`package_at` reads the named directory's `crux.toml`) before the lock was checked for
reachability, so an untrusted lock could make `crux` open any directory. (2) bool across a C boundary
(step 6b `i8 zeroext` args / `zeroext i1` results) had no C caller / callee test, incl. MSVC's dirty upper bits.

## Lock entries (audit #13)

`src/project.cpp` `locked_selection`, two phases:
1. No package touched: top-level keys, per entry fields, `source = "path"`, id `p_` + 2..32 lowercase hex
   (`lock_fingerprint` spelling), declaration 2..32 hex, path rule (`check_locked_path`), duplicate path /
   id, root entry selects the project, every edge target exists, every entry reached from `root` over the
   lock edges. Each failure = PKG0007 with its own message (PKG0901 non-path source, as before).
2. Load from the root outward; a target opens only after its declaring manifest's requirement path +
   version match the target entry. Any mismatch -> stale (`return {}`: re-resolve, or `--locked` error).
   Final `data != locked_graph(graph)` check unchanged.

Test: `tests/test_project.py` `test_lock_entries_validated_before_loading`: unreachable entry, edge to a
missing id, malformed id, malformed declaration digest, absolute path, NUL in path, reachable entry at an
undeclared path. Decoy package with an invalid manifest; all 7 failed on the old code (PKG0001 = decoy read,
PKG0002, or "stale" without naming the rule), pass now; restoring the lock builds.

## bool C round trip

`tests/test_compiler.py` `test_bool_c_round_trip`. `extern C` / `export C` are not implemented
(`C_ABI_execution` unsupported), so the test works on the emitted IR: `take` / `give` / `run` made external,
`c_probe` turned into a declaration, `main` renamed; a header-free C harness defines `c_probe` + Crux's
runtime imports (stubs) and calls in; clang `-O0` / `-O2` compiles both, cruxc's captured link line
(`build/generated/config.hpp` `CRUX_LINK_ARGUMENTS`) links.

Observed (Windows x86_64-pc-windows-msvc, clang 23, lld-link):
- C->Crux `take(true/false)` = 1 / 0, `give(5/0)` = true / false.
- Crux->C: the C callee (reading a full `unsigned`) sees 0x1 / 0x0: Crux extends bool args to 32 bits.
- Dirty C caller (MSVC: only CL defined): `take(0x100)` = 0, `take(0xabcdef01)` = 1 -> Crux reads the low
  byte only. Dirty C callee (MSVC: only AL defined; returns 0xabcd00 for false): Crux reads false. No bug.
- Linux (x86_64-linux-gnu, WSL ext4 mirror, ld.lld): same output at -O0 / -O2, dirty cases included; they
  are not asserted there (SysV caller extends, so a dirty caller is outside the ABI).

## Calls

- D-C1: lock paths stay relative with `..` allowed (sibling path dependencies are legal and `portable`
  writes them so); absolute only on another root name (the one case `portable` writes absolute). No entry
  count cap: the lock is bounded by `metadata_size_limit()` bytes and every loaded entry must be declared by
  a loaded manifest (no-arbitrary-limits). Alt: confine paths to the project / workspace root (breaks
  sibling deps), or a count cap.
- D-C2: bool C test lives at the IR level until `extern C` / `export C` land (M3 C ABI imports/exports);
  then port it to real declarations. Alt: wait for M3 (no coverage meanwhile). Ported in R6a.1
  (`tests/interop_twins/test_c_scalars.py`, r6a-os-interop.md `### R6a.1`).

## Notes

- `[[[ not toml` (fixed, `c-r6a-vendor`): toml++ 3.4.0 `parse_table_header` calls `parse_key` on any
  character after `[` / `[[`; `parse_key` asserted (Debug: Windows CRT dialog, hang) / `__assume`d
  (Release: UB) a key start. Assumption dropped (`third_party/tomlplusplus/PATCHES.md` #1; the key loop
  already reports a parse_error). All toml++ includes go through `src/toml_include.hpp`: TOML_ASSERT ->
  one line + `_Exit(70)`, never a dialog. Replay corpus `tests/fuzz/toml/` (13 seeds) -> PKG0001 as
  manifest + lock (`test_malformed_toml_replay_is_a_named_diagnostic`). Byte cap already at the
  boundary (`metadata_size_limit()`, PKG0001).
- Lock paths: `check_locked_path` -> `locked_path` (returns the resolved dir). Windows root names compare
  ASCII-case-insensitively (`c:` = project `C:` -> refused as absolute); `weakly_canonical` / path
  conversion `std::system_error` -> PKG0007 "invalid locked package path" (40000-char segment test).
- bool C test: IR rewrites key on function names; ABI shape asserted with an expected-shape message.
