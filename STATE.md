# Coval status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Coval_Arrays_Text_Amendment.md`. Audit: `docs/audits/2026-11-16-project-audit.md`.

## Current

- R1 arrays/slices: done, verified, merged to local `main` (75ee66b, not pushed).
- R1b: steps 1-2 done on `r1b-harness-frame` (bench harness, `ir_snapshot.py`, `src/lowering/` split, Frame).
  Steps 3-6 done (memory lowering, ABI flip, cap 4096 -> 1 MiB). Default picked: Windows exe /STACK 8 MiB.
  Builder on steps 7-8. Milestone end: review commit B (heredoc-edited), Linux frame path
  (`-stack-size-section`), baselines in `benchmarks/performance/2026-11-16/`.
- Q quality infra: done, reviewed, verified, merged + pushed (7ffcb09). User review: Windows publish retry
  (305038f), "waiting for lock" stderr line, new fast ctests `build-id`, `fuzz-formatter-self-check`.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336. Requirements-doc status line skipped (hash-pinned).

## Next

1. R1b steps 7-8 + milestone review. 2. R1c. 3. R2. 4. R3 step 0 (multi-error) + review/merge editors/LSP.

## Gotchas

- Crew: max 2 concurrent builders; reviewer/verifier only at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/covalc.exe` (locks lead rebuilds) -> private copies.
- Values containing arrays capped at 4096 bytes (E0002) until R1b.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
