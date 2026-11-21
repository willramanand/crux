# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md` (one file, D3 done; sources in `docs/archive/spec/`). Std bar: `docs/architecture/std-standards.md`.

## Current
**IN FLIGHT (2026-11-21 handoff):** workflows A sp6f `r4ap-sp6f` (w1wsbzar7), B 6b `h1-6b-audit` (w1x2j862u), C batch 20 `c-batch-20` (woa9k933b); results in session `subagents/workflows/*/journal.jsonl` if notice lost. On done: merge snippet (autorun memory), lane A range fix, next step with should/nits first. B after 6b = H1.7 phase end -> push + notify.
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
**NEXT A:** R4a+ sp6g slice 3b dovetail + permits hook + bench (borrow-sparse.md Notes `### sp6g slices` sp6g3b; hardening-debt.md sp6g2b + sp6g3 lines).
  sp6g3 done (`r4ap-sp6g3`, D417, soundness carry only; 60 min box split): slow CLOSE_CHECK hard 4 = hook false alarm (phase 2 closes a sibling scope with the back-edge loan on a closed local, store E0204 later) -> `close_check_scan` skips dead roots, close_sibling_* tests; FAULT=note_<site> -> test_sparse_holder_index_fault (store/join_local/defer/retain; field/reinstate/join_deferred no shape -> debt); Fault::close first escaping store only. --oracle fast hard 0 soft 0 exp 4, slow hard 0 +- CLOSE_CHECK. Units unchanged (no engine change; sp6g2b: nloops2 4n/n 6.05, reborrows 14.15). Lane A next free D418.
  sp6a + gate fix done (`r4ap-gatefix`: G8 clean to f4d38c7, ~32 newer lane B/C tidy errors -> debt; nested-loops cap 15 s D181 -> 10 s at sp7). Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`
  (vs it hard 0 per slice); base `C:\repos\tmp\r4ap\base\` kept to sp8. nloops3 14.65 debt to sp6i. User review: D151-D170, D181-D189, D400-D415, D416, D417.
**NEXT B:** R1d step 3 lowering (int128.md `### 3 [O] Lowering`). Step 2 done (`r1d-2-helpers`): vendored compiler-rt builtins `third_party/compiler-rt` (MANIFEST, Apache-2.0 WITH LLVM-exception, 6dfe1677) -> embedded `int128.a` linked after panic.o (D531 archive, not unity), `crux-runtime-6`; i128 div / rem / float casts run O0 + O2 Windows; int128.md Notes `- 2`; debt R1d.2 lines (Linux leg, llvm-smoke part 3, A/B). R1d.1 nits: f32 threshold helper, pin debt resolved. H1 sign-off checklist pending user. Lane B next free D532. User review: D292-D299, D500-D518, D519-D528, D529-D530, D531.  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls), D287-D291 (debug-sanitizers.md Calls).
**NEXT C:** ROADMAP Order "Rebalance" lane C items (R6a tooling: lock-entry validation audit #13 first); D5 waits for phase ends. D4 done (`d-4-condense`: 6 done-phase docs -> `docs/archive/design/` + condensed copies at old paths, IMPLEMENTATION / PERFORMANCE pre-P1c history -> `docs/archive/history/`, 2969 -> 987 live lines; D3.7 carry: bare `l.N` refs -> `§n Heading`, `### Object safety` in spec §11, rule-links `§17` labels, D399 live spec unpinned). Crux-doc step 4 (LSP docs) stays with lane B after R3d. M sign-offs pending (ROADMAP M). T1.5 Linux timed publish + T1 phase end -> HX1. Lane C D-ids below D400 used up (D399 last) -> next calls D-C1, D-C2 ... User review: D335-D377, D190-D199, D300-D306 (manual.md Calls), D307-D334 (crux-doc.md Calls), D378-D384 (docs-consolidation.md Calls), D385-D389 (docs-consolidation.md Calls), D390-D391 (docs-consolidation.md Calls), D392 (docs-consolidation.md Calls), D393 (docs-consolidation.md Calls), D394 (docs-consolidation.md Calls), D395 (docs-consolidation.md Calls), D396-D398 (docs-consolidation.md Calls), D399 (docs-consolidation.md Calls)
Overnight lead calls (user 2026-11-19: decide, review in morning): R3a merged via merge commit not ff (Zed pin). Plans saved
as written by planners: `editor-tooling-r3.md` (D201-D221), `r4-foundations.md` (D102-D119; 4 sub-phases, R4d =
closures + `&Interface` added, D103). Range-`for` syntax unspecified (spec §7) -> std uses `while` + `next()`
until you decide.
Old list (superseded by Order block): H1 debug+san (amend §4) -> R1d `int128.md` -> R2 -> R3 (rename 1st; `r3-best-editor`) -> R4 -> H2-H7
   (rawmem layout atomics cond codegen SIMD) -> P2 -> R5 -> R6 -> H8 -> H9 -> G/S.
User review (D text lives in each doc's Calls; ids only here): fast-builds D14-D18; p1b-plan D19-D21, D25-D32;
p1c-plan D33-D73 (D72 one-body/public 100k missed = frontend, budgets kept; D73 Win serial cold +6-9%, unmeasured);
D87 (refusal <= 10 s Debug CPU); D98-D99 (T1 twins/load); D127 (E0404/E0405); D140 (borrow model over-strict = E02xx);
D141 (liveness meter), D142-D143 (a4 pins, R4a+), D146-D147 (a6 partial-move scope + trace, optional `if let`), D227-D228 (syntax-errors), editor-tooling-r3 D222-D226 (recovery, poison, loader). Language docs: string-format D600-D614 D625-D626, variadics D615-D624, core-ergonomics D627-D652.
## Gotchas
- Crew: max 3 builders (lanes A B C); T1.4 carry: exclude Windows ancestor procs from D99 load (T1.1 nit); agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`. T1.3 done (D134-D136; baseline cache `C:\repos\tmp\baselines`).
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
