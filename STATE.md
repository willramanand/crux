# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- R1-R1c done (0.3.10), rename pushed (ea4b7ed; `scripts/rename_to_crux.py` on old branches before merge). P1a done
  (0.3.11); follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- P1b done (0.3.12; `fast-builds-p1b-plan.md`): in-process LLVM C API codegen (`src/codegen/llvm_api.*` append to
  `.def` only, `emit.*`, `link.*`, `llvm_sink.*`, `sink_check.*`, `src/crash.*`), seam `lowering::lower()`. O0 0.69-0.80x,
  O2 0.89-0.94x. Debt: ROADMAP P1 "Hardening debt". Checked: `gates.ps1 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1`.
- P1c done (0.3.13; `fast-builds-p1c-plan.md`, notes `### 16 (branch`): per-module CGUs + buckets, parallel
  codegen, per-CGU cache (keyed BLAKE3), input-manifest no-op in crux.exe, differential fuzz (500 seq, 0 fail).
  G9 `PERFORMANCE.md` "P1c phase end": D43 met; one-body / public 100k miss = frontend (D72 -> P2). Sign-off
  pending (ROADMAP P1c). Debt: ROADMAP P1 "Hardening debt (P1c phase end)". 12a..16 unpushed.
- R3a merged 3426906 (merge commit: Zed `rev` a65061d must survive): grammars, Zed + VS Code, overlays,
  resolution index, `crux lsp` (bounded, backpressure, cancel ids), diagnostics/symbols/hover/def/format.
## Next
Autorun (memory `autorun-active`): target S1 fmt + G1 Rhift, 3 lanes, order = ROADMAP "Order" block.
**NEXT A:** R4a+ sp6 BLOCKED -> planner: sparse driver, State lists from versions, query->region per site, static versions, may-def placement (+nit 2); nit a392014 `r4ap-6-switch`. sp5 done (slice 6 = D174 `MayDefs` in borrowing.cpp, Notes
  `### sp5` "Slice 6"; sp6 places may-defs from the slot class). nloops3 sparse-work 14.65 > 4.4 kept (cause + sharing condition in
  Notes "Slice 5"; debt line; sp6 decides if it blocks the switch). `src/borrow_sparse.hpp`. Base `C:\repos\tmp\r4ap\base\` kept to sp8. Review: D151-D159.
**NEXT B:** R3c step 8 phase end (editor-tooling-r3.md `## Steps: R3c` step 8; phaseEnd gates + fuzz_lsp, push). R3c.7 done (branch
  `r3c-7b-probes`, notes `### R3c.7 slice 2`): probe recheck D256, completion/signature still over D209 -> D257; leftovers in
  hardening-debt.md (import-set rows, leased Win+Linux run). R3b sign-off pending. User review: D227-D257 (editor-tooling-r3.md Calls).
**NEXT C:** M step 4: `crux doc` design doc `docs/architecture/crux-doc.md` (ROADMAP `## M` `crux doc` line: `///` + Javadoc-style tags, checks, HTML site, JSON for LSP hover). M step 3 done (branch `m-3-site`): manual rule ACTIVE in ROADMAP header, `scripts/build_manual.py` static site (`python scripts/build_manual.py`, ctest `manual-site`), ch. 13 code-index drift test in `manual-doctest-selftest`. M1 chapters 01-13 done (75 doctest blocks); friction log has 2 entries (defer loan, nested `fails`). Gotcha: fmt check blocks via `crux fmt --check` on runner work dir (invalid `@target` blocks = FMT0003 by design). T1 code done (c3a90dc); T1.5 Linux timed publish + T1 phase end -> HX1 (hardening-debt.md Tooling). Lane C D-range D307+. User review: D190-D199, D300-D306 (manual.md Calls)
Overnight lead calls (user 2026-11-19: decide, review in morning): R3a merged via merge commit not ff (Zed pin). Plans saved
as written by planners: `editor-tooling-r3.md` (D201-D221), `r4-foundations.md` (D102-D119; 4 sub-phases, R4d =
closures + `&Interface` added, D103). Range-`for` syntax unspecified (spec l.252) -> std uses `while` + `next()`
until you decide.
Old list (superseded by Order block): H1 debug+san (amend §4) -> R1d `int128.md` -> R2 -> R3 (rename 1st; `r3-best-editor`) -> R4 -> H2-H7
   (rawmem layout atomics cond codegen SIMD) -> P2 -> R5 -> R6 -> H8 -> H9 -> G/S.
User review (D text lives in each doc's Calls; ids only here): fast-builds D14-D18; p1b-plan D19-D21, D25-D32;
p1c-plan D33-D73 (D72 one-body/public 100k missed = frontend, budgets kept; D73 Win serial cold +6-9%, unmeasured);
D87 (refusal <= 10 s Debug CPU); D98-D99 (T1 twins/load); D127 (E0404/E0405); D140 (borrow model over-strict = E02xx);
D141 (liveness meter), D142-D143 (a4 pins, R4a+), D146-D147 (a6 partial-move scope + trace, optional `if let`), D227-D228 (syntax-errors), editor-tooling-r3 D222-D226 (recovery, poison, loader).
## Gotchas
- Crew: max 3 builders (lanes A B C); T1.4 carry: exclude Windows ancestor procs from D99 load (T1.1 nit); agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`. T1.3 done (D134-D136; baseline cache `C:\repos\tmp\baselines`).
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
