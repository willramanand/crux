# Coval status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Coval_Arrays_Text_Amendment.md`. Audit: `docs/audits/2026-11-16-project-audit.md`.

## Current

- R1 arrays/slices: committed on `r1-arrays` (3b5b1c0). Milestone review running. Blocker before merge: audit #1
  (`[N]` suffix depth crash) -> lead fixes with review findings, then merge to `main` (local, no push).
- R1b steps 1-2 (benchmark harness, `src/lowering/` split + Frame): builder running, own worktree.
- Q quality infra (fast suite, cache lock, bounded reads, sanitizers/fuzz, pre-push tests): builder running.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336. Requirements-doc status line skipped (hash-pinned).

## Next

1. R1 fix-up + merge. 2. Merge Q, R1b steps 3-8. 3. R1c. 4. R2. 5. R3 step 0 (multi-error) + review/merge editors/LSP.

## Gotchas

- Crew: max 2 concurrent builders; reviewer/verifier only at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/covalc.exe` (locks lead rebuilds) -> private copies.
- Values containing arrays capped at 4096 bytes (E0002) until R1b.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
