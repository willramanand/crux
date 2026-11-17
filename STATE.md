# Coval status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Coval_Arrays_Text_Amendment.md`. Audit: `docs/audits/2026-11-16-project-audit.md`.

## Current

- R1 arrays/slices: done, verified, pushed.
- R1b: steps 1-8 + review fixes merged to main (d742482), verified, pushed: aggregates in memory, Direct<=32 B /
  Indirect noalias+sret, cap 1 MiB, scratch + statement-slot pools. Defaults: Windows exe /STACK 8 MiB; Direct 32 B.
  Verifier nits: N large temps in one statement = N slots (doc'd); `release_statement_slots` guard ignores
  field ptrs derived from slot.
  Open: slot pool keyed by IR type (size-class pool = open item in aggregate-memory.md). Audit #6 (typed IR
  builder) -> R1b step 9 after merge, before R1c-2.
- Q quality infra: done, reviewed, verified, pushed (29fad86 incl. pre-push build-first fix). User review: Windows publish retry
  (305038f), "waiting for lock" stderr line, new fast ctests `build-id`, `fuzz-formatter-self-check`.
- R1c: plan `docs/architecture/r1c-array-view.md`. Phase 1 (frontend steps 1-7) done on `r1c` (34c0e35):
  review FAIL -> fixed -> re-review PASS -> follow-ups done. Backup `r1c-pre-squash`. Phase 2 (lowering 8-11):
  rebase onto main after R1b merge. Milestone-end review covers follow-ups + Linux/Release.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge note: `Program` gains both
  `resolutions` and `traits_final`; add `case Type::Array` to `display_type` in `src/resolution.cpp`; then fix
  IMPLEMENTATION.md "no LSP" lines 45 + 336. Requirements-doc status line skipped (hash-pinned).

## Next

1. R1b step 9 on `r1b-ir-builder` (b64efe1, worktree agent-a9c32585e96c43f81; design
`docs/architecture/typed-ir-builder.md`). Review FAIL (no blocker) -> fixes 1-3,5-7 committed; stopped by user before
gates + nit 4 (squash 8206b7c into 17e5e18 via cherry-pick replay, backup branch). Then: gates (snapshot 0 Win+Linux,
llvm-as, ctest, perf) -> fresh verifier -> merge + push. r1c rebased bb881c6, waits. 2. R1c phase 2 (typed API). 3. R1c milestone review + push. 4. R2. 5. R3 step 0 (multi-error) + review/merge editors/LSP.

## Gotchas

- Crew: ONE subagent at a time (user 2026-11-17, tokens); reviewer/verifier only at milestone end. Test tiers: memory `test-tiers`.
- Agents must not run `build/covalc.exe` (locks lead rebuilds) -> private copies.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
