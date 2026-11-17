# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1, R1b (incl. step 9 typed IR builder), Q: done, pushed.
- Rename to Crux: merged + pushed (ea4b7ed), GitHub repo `willramanand/crux`, remote updated. Script
  `scripts/rename_to_crux.py` (`--check` = 0 pending); apply to every old branch before merge.
  Follow-ups (verifier shoulds, verify at next milestone end): src/project.cpp:992 restore-fail message names
  wrong path; :892/:968 dangling symlink `.cx` replaced silently (use `symlink_status`).
- R1c: merged (9efb6c0, 0.3.10), review PASS + fixes verified. Linux Release not re-run after rename replay
  (green before). Backups `r1c-phase2-pre-crux`, `r1c-pre-step9-rebase`, `r1c-pre-squash` -> delete.
- P1: design doc `docs/architecture/fast-builds.md` (22 steps, P1a-P1e). Planner scratch `C:\p1` -> delete.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336.

## Next

1. P1a step 1 (generator) + rename follow-ups (parallel builders); doc "Steps" section.
2. R2 text (std bar applies). 3. R3 step 0 + review/merge editors/LSP (rename script first).
Cleanup: branches `rename-crux` (superseded), r1c/r1b backups, `q-prepush-fix`, old worktrees, `build-step9/`,
WSL `~/crux-rename*`, `C:\r1c2`, `C:\v1c`, `C:\vrn`.

## Gotchas

- Crew: max 2 builders at once; reviewer/verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/cruxc.exe` (locks lead rebuilds) -> private copies; short build dirs (MAX_PATH).
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
