# Coval status

Roadmap: `ROADMAP.md`. Spec gaps resolved 2026-11-16: `docs/Coval_Arrays_Text_Amendment.md`.

## Current

- R1 arrays/slices: done on branch `r1-arrays` (Windows Debug/Release + Linux Debug ctest 8/8, check-cpp clean).
  Milestone review pending, then merge to `main` (local, no push).
- R1b aggregate memory: planner running -> save as `docs/architecture/aggregate-memory.md` -> builder.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` (tree-sitter, Zed, VS Code) done, unreviewed. After merge
  bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: builder running (`coval lsp`).
- Project audit: reviewer running -> findings into ROADMAP.

## Next

1. R1 review -> merge. 2. R1b build. 3. R1c (repeat literal, const lengths, SliceMut/slice(), type aliases).
4. R2 text (minimal unsafe retype). 5. R3 review + merge editors/LSP.

## Gotchas

- Crew: max 2 concurrent builders; reviewer/verifier only at milestone end.
- Values containing arrays capped at 4096 bytes (E0002) until R1b.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines. Its `type` alias is now spec-approved but re-implement per amendment.
