# Coval status (renaming to Crux)

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Coval_Arrays_Text_Amendment.md`. Audit: `docs/audits/2026-11-16-project-audit.md`.

## Current

- R1 arrays/slices: done, pushed. R1b steps 1-8: merged (d742482), pushed.
- R1b step 9 typed IR builder: merged to main (design `docs/architecture/typed-ir-builder.md`), reviewed + verified.
  Escapes pinned: assume 5, constant 0, raw 0, value 4. ctests `ir-builder`, `ir-failure`, `lowering-escapes`.
- Q quality infra: done, pushed.
- Rename Coval -> Crux (`.cx`, `cruxc`, `crux`): branch `rename-crux` (86433cc) done on old main; script
  `scripts/rename_to_crux.py`; defaults `docs/Crux_Rename_Update.md` §2. Re-apply on new main as `rename-crux-2`.
- R1c: plan `docs/architecture/r1c-array-view.md`. Phase 1 done on `r1c` (bb881c6, rebased on R1b). Phase 2 next.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336. Requirements-doc status line skipped (hash-pinned).

## Next

1. `rename-crux-2` from main: cherry-pick script, run, re-apply hand fixes, add file-count cap to `crux migrate`
   (unbounded source collection), gates, security review, merge, push, `gh repo rename crux` + remote URL.
2. Apply rename script to `r1c`, then R1c phase 2 (steps 8-11, typed builder API). 3. R1c milestone review + push. 3b. P1 fast builds (design doc first).
4. R2 text. 5. R3 step 0 (multi-error) + review/merge editors/LSP (rename script applied first).
Cleanup: branches `r1b-ir-builder-backup*`, r1c/r1b backups, `q-prepush-fix`, old worktrees, `build-step9/`.

## Gotchas

- Crew: max 2 builders at once; reviewer/verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/covalc.exe` (locks lead rebuilds) -> private copies.
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
