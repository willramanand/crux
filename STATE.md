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
**NEXT A:** R4a+ sp6 (borrow-sparse.md `## Steps` sp6); first sp5 slice 4 = nloops3 phi collapse (14.65, still n^2) +
  Steensgaard may-defs D174 + static versions D173 (Notes `### sp5` "Slice 4"). sp5 slices 1-3 done (branches `r4ap-5-shadow`,
  `r4ap-5b-shadow`, `r4ap-5c-regions`; `src/borrow_sparse.hpp`). Base `C:\repos\tmp\r4ap\base\` kept to sp8. User review: D151-D159.
**NEXT B:** R3c step 7 latency pass vs D209 (editor-tooling-r3.md `## Steps: R3c` step 7). Done: R3c.1-6 (6 slice 2:
  E0204 action, auto-import completion, callHierarchy; branch `r3c-6b-hierarchy`), bug carry R3c.3-6. R3b sign-off pending (ROADMAP R3b checklist, Zed + VS Code). User review:
  D227-D236, D237 (hover `::` vs diag `lib.Point`), D238, D239-D244 (worker, root recheck), D245-D249 (workspace refs), D250 (rename), D251 (tokens), D252 (hints), D253 (actions), D254 (from / auto-import / hierarchy).
**NEXT C:** M step 2 slice 2: chapters 05-13 (ownership, borrowing + `from`, cleanup, optionals/enums/`match`, `fails`/`try`, modules, arrays/views, `@target`, diagnostics) per `manual.md` `## Chapter map`; each block green under `manual-doctest`. Slice 1 done (branch `m-2-chapters-1`: 01-04 written, file= group bug carry). Gotcha: `spawn` etc. reserved keywords (E0003); fmt check blocks via `crux fmt --check` on runner work dir. T1 code done (c3a90dc); T1.5 Linux timed publish + T1 phase end -> HX1 (hardening-debt.md Tooling). Lane C D-range D300+. User review: D190-D199, D300-D306 (manual.md Calls)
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
