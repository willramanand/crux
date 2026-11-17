# Coval status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Coval_Arrays_Text_Amendment.md`. Audit: `docs/audits/2026-11-16-project-audit.md`.

## Current

- R1 arrays/slices: done, verified, pushed.
- R1b: steps 1-8 done on `r1b-harness-frame` (c8e4461): aggregates in memory, Direct<=32 B / Indirect noalias+sret,
  cap 4096 -> 1 MiB, 1 MiB shapes compile+run < 0.5 s. Builder rebasing onto main + Linux gates -> fresh reviewer
  (high) -> verifier if fixes -> merge + push. Defaults picked: Windows exe /STACK 8 MiB; Direct limit 32 B.
  Review items: O2 frames above R1 (64 KiB optional 3x), commit B heredoc-edited. Audit #6 (typed IR builder) ->
  R1b step 9 after merge, before R1c-2.
- Q quality infra: done, reviewed, verified, pushed (29fad86 incl. pre-push build-first fix). User review: Windows publish retry
  (305038f), "waiting for lock" stderr line, new fast ctests `build-id`, `fuzz-formatter-self-check`.
- R1c: plan `docs/architecture/r1c-array-view.md`. Phase 1 (frontend steps 1-7) builder on branch `r1c`; steps
  1-2 done (const lengths, repeat literal check-only). Phase 2 (lowering 8-11) after R1b merge.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336. Requirements-doc status line skipped (hash-pinned).

## Next

1. R1b milestone review + merge. 2. R1b step 9 (typed IR builder). 3. R1c phase 2. 4. R2. 5. R3 step 0 (multi-error) + review/merge editors/LSP.

## Gotchas

- Crew: max 2 concurrent builders; reviewer/verifier only at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/covalc.exe` (locks lead rebuilds) -> private copies.
- main: values with arrays capped 4096 B until R1b merges (then 1 MiB).
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
