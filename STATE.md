# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1, R1b, Q, R1c (9efb6c0, 0.3.10) done. Rename to Crux pushed (ea4b7ed); `scripts/rename_to_crux.py` on old
  branches before merge. Follow-ups (milestone end): src/project.cpp:992 restore-fail message names wrong path;
  :892/:968 dangling symlink `.cx` replaced silently (use `symlink_status`). R1c Linux Release not re-run.
- P1: design doc `docs/architecture/fast-builds.md` (22 steps, P1a-P1e).
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336.

## Next

1. P1a: steps 1, 1b, 1c, 2, 3 merged (d297809, 2a45302, 99ac20f, e47dee6, 788c2c0; not pushed; perf counters
   unchanged by 1c). Step 4 (`struct_step` sanity) done on branch `p1-step4-struct-step`, merge pending
   (result: fair, 1e8 calls both sides; C by-pointer = Crux; `PERFORMANCE.md` "`struct_step` sanity").
   Next: step 5 `[S]` direct lld-link / ld.lld + embedded runtime: fast-builds.md "### Runtime + link" (line 173)
   + "Steps" item 5 (line 279). Then 6, phase end. One lane only.
   User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` stays band reference).
   Pre-existing on main 3bb324d: conformance `test_package_integrity` fails - `docs/Crux_Language_Spec_v0.md`
   92313 B vs manifest 82561 (spec design pass 3c929fe..f66e7c8 did not update `design_extensions_manifest.json`).
   Step 3 follow-ups (non-blocking, `-o` same at base): `--timings`/`-o` overwrite unloaded `.cx` (protects_input
   = loaded units only, src/main.cpp:486); Win case-variant of absent legacy name (`CAIRN.TOML`) created ->
   PKG0003 later (same_path case-sensitive fallback, src/source.cpp:278).
   1c follow-ups recorded in ROADMAP P1d. WSL 1M deferred to phase end. WSL tools installed 2026-11-18: go 1.27.4 (/usr/local/go), rustc 1.100.0, c3c 0.8.6. Host shared w/ Vortex session: lease `scripts/host_lease.py` (memory `shared-bench-host`).
Spec design pass 2026-11-18 (commits 3c929fe..f66e7c8): destructors/linear/errdefer/field defaults, ref struct,
   generics+operators+const generics, closures, wrapping ops, R8/R9 split, statics, global allocator, error traces.
   Implementation items in ROADMAP R4/R6/R8.
2. R2 text (std bar applies). 3. R3 step 0 + review/merge editors/LSP (rename script first).
Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.

## Gotchas

- Crew: max 2 builders at once; reviewer/verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/cruxc.exe` (locks lead rebuilds) -> private copies; short scratch/build dirs only under
  `C:\repos\tmp\<short>\` (MAX_PATH), never C:\ root (user rule, memory `scratch-dirs`).
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
