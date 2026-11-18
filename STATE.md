# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1, R1b (incl. step 9 typed IR builder), Q: done, pushed.
- Rename to Crux: merged + pushed (ea4b7ed), GitHub repo `willramanand/crux`, remote updated. Script
  `scripts/rename_to_crux.py` (`--check` = 0 pending); apply to every old branch before merge.
  Follow-ups (verifier shoulds, verify at next milestone end): src/project.cpp:992 restore-fail message names
  wrong path; :892/:968 dangling symlink `.cx` replaced silently (use `symlink_status`).
- R1c: merged (9efb6c0, 0.3.10), review PASS + fixes verified. Linux Release not re-run after rename replay
  (tier = Win Release + Linux Debug, both green). Old branches archived as 7 `backup/*` tags, deleted.
- P1: design doc `docs/architecture/fast-builds.md` (22 steps, P1a-P1e).
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336.

## Next

1. P1a: steps 1, 1b merged (d297809, 2a45302; not pushed). Step 2 (`p1-step2-bench`) review FAIL fixed,
   rebasing onto main -> fresh reviewer -> merge. Next: 1c (deferred caps list in doc + `crux fmt` project
   input), then steps 3-6. Host shared w/ Vortex session: lease `scripts/host_lease.py` (memory `shared-bench-host`).
2. R2 text (std bar applies). 3. R3 step 0 + review/merge editors/LSP (rename script first).
Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.

## Gotchas

- Crew: max 2 builders at once; reviewer/verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/cruxc.exe` (locks lead rebuilds) -> private copies; short scratch/build dirs only under
  `C:\repos\tmp\<short>\` (MAX_PATH), never C:\ root (user rule, memory `scratch-dirs`).
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
