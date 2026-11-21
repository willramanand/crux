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
**NEXT A:** R4a+ sp6d slice 2: index-only prune + `point_` + exit lists once (borrow-sparse.md Notes `### sp6d` GAP: planner picks how `unite` merges `point_` (options 1-3) first; then `### sp6 engine design` §5, slice sp6d).
  sp6d slice 1 done (`r4ap-sp6d`): review carry only (replay shares budget D184, fault text names hook, `Replay::done` dropped); --oracle hard 0 soft 0; breaks cause measured (k+1 exit targets x m full syms x 2 phases). sp6c done (Notes `### sp6c`, D182 replay, D183 hook). Next free D185.
  sp6a + gate fix done (`r4ap-gatefix`: G8 clean to f4d38c7, ~32 newer lane B/C tidy errors -> debt; nested-loops cap 15 s D181 -> 10 s at sp7). Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`
  (vs it hard 0 per slice); base `C:\repos\tmp\r4ap\base\` kept to sp8. nloops3 14.65 debt to sp6i. User review: D151-D170, D181-D184.
**NEXT B:** R3d step 7 run/test + polish + R3d phase end (`docs/architecture/editor-r3d.md` `## Steps: R3d` step 7, D265, D268). Step 6 done (`r3d-6-owner`: `moved` hints, loan-region highlight, `LoanFact.live` = holder reads, D282-D283; sp6 hook list now has (8) `record_loan_use` in Notes `### R3d.6`, lane A must keep it, `FactsTests` enforces).
  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls). Lane B next free D284.
**NEXT C:** bench / docs nits batch 3 (lead picks from `docs/hardening-debt.md` doc/manual/perf lines not tagged HX1/HX2). C nits 1 done (`c-nits-1`: runner panic anchor / counts / contradictory attrs, markdown link scan linear, device page stems, render_site ids, `doc` usage). C nits 2 done (`c-nits-2`: BOM-first-line module doc fix, doc check source order + method / link / two-module tests, site anchors unique per page, W0711 `@example` without fence D333, link scan memory; no example / block caps by design). Crux-doc step 4 (LSP docs) stays with lane B after R3d. M phase end done (branch `m-phase-end`, crux-doc.md notes `### Phase end`: D332 `--std-root`, site check, security fixes); sign-offs pending (ROADMAP M). T1.5 Linux timed publish + T1 phase end -> HX1. Lane C next free D334. User review: D190-D199, D300-D306 (manual.md Calls), D307-D333 (crux-doc.md Calls)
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
