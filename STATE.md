# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md` (one file, D3 done; sources in `docs/archive/spec/`). Std bar: `docs/architecture/std-standards.md`.

## Current
**IN FLIGHT (2026-11-22 session 837ae89b):** A R4d d1 `r4d-d1` (wf_cba59344-8c9), B R5.1a/b `r5-1-alloc` (wf_df8ceb18-51c), C R6a.1 `r6a-1-extern` (wf_899b4783-b87). Pushed 2e259ab8 (G1 G8 G2 G7 G3 green). Lane order (Rebalance 2, memory autorun-active): B R5.1 -> R5.2 -> R5.3a -> R6a.1 follow-ups; C R6a.1 -> R6a.6 -> R6a.7 -> R6a.8 -> R4-1 -> R4-14 -> R6a.9 -> L8 slice 3. Plans: r5-alloc-collections.md, r6a-os-interop.md, r4-rhift-spec-notes.md (D946-D949 user OK), G slices C:/repos/tmp/plan-g2/g-slices.md. Merge: `fmt_check.sh <wt> && merge_lane.sh <branch> <A|B|C>`; regen diag index on conflict; Zed pin check. D ranges: A D741+, B D816+, C D-C235+, R5 D950-D967, R6a D980-D989.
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
Autorun (memory `autorun-active`): target S1 fmt + G4 full Rhift (user 2026-11-21), 3 lanes, order = ROADMAP "Order" block. G0 Rhift design doc = lane C after vendored step 7, in worktree `C:/repos/rhift-wt/g0` branch `g0-crux-layout` (7ecd3d9: C3 tree -> `reference/c3/`; backup pushed: master = tag `c3-final`, h3a/h3j/h3k, `c3-stash-vk15a`). G0 brief: Crux-native design to flex/test language, C3 = goals/scenarios only (memory `rhift-ptah-paused`); on done -> walk user through doc, G1 blocked until user OK.
**NEXT A:** R4d d4 closure stage 4 (`[move x]`, `own Fn..`, FnOnce, all-owned rule; r4-foundations.md d4 row), then d3 slice 5 (generic-fn captures + recheck-instances, nested captures beyond the enclosing closure, bounded `&F` as `&Fn`, `&Fn` meets Fn bound, fn ptr as `&Fn` thunk, closure-loan model cases; r4-foundations.md d3 slice 5 row + `### d3 slice 4` Left) before d5, then d6. Done `r4d-d3d-closures` d3 slice 4: `&mut T` captures reborrow shared / exclusive by body, copyable ref struct captures, closures nested in closures (D749, notes `### d3 slice 4`; debt rows `R4d d3 s4`). Lane A next D750. User review: D749 (r4-foundations.md Calls). User review: D748 (r4-foundations.md Calls). User review: D747 (r4-foundations.md Calls). User review: D746 (r4-foundations.md Calls). User review: D745 (r4-foundations.md Calls). User review: D744 (r4-foundations.md Calls). User review: D742-D743 (r4-foundations.md Calls). User review: D741 (r4-foundations.md Calls). User review: D740 [user, decided] (r4-foundations.md Calls). User review: D739, D737-D738 (r4-foundations.md Calls), D736 [L], D735 [L], D732-D734 (r4-foundations.md Calls; D734 [L]), D728-D731 (r4-foundations.md Calls).
  User review: D727, D726, D725, D724, D719, D720, D721-D722, D723 (interface-syntax-revert.md Calls).
  User review: D710, D711-D714, D715-D716, D717-D718 (interface-syntax-revert.md Calls).
  User review: D151-D170, D181-D189, D400-D415, D416, D417, D418, D419, D420, D421-D423, D424-D425, D426, D427, D428, D430, D440, D441, D431-D433, D442, D443, D444, D445-D448, D452-D453, D454-D457, D458-D461, D462-D464, D465-D467, D468-D470, D471-D473, D474-D475, D476-D478, D479, D480, D484-D486 (r4-foundations.md Calls; D476 = spec §11 note).
**NEXT B:** R5.6b Arena std (r5-alloc-collections.md Steps R5.6b; replaces std/arena.cx stub), then R5.7 phase end. Done `r5-6a-fresh-loan`: R5.6a sealed fresh loans (D838; notes `### R5.6a`). Lane B next free D839. User review lane B: D816-D838 (r5-alloc-collections.md Calls), older ids in each doc's Calls.
**NEXT C:** R4-14 multi-source returned borrows `from a, b` (ROADMAP 'Rhift need R4-14', r4-rhift-spec-notes.md D949), then R6a.9, PK.0 planner, L8 slice 3..
  Done `r4-1b-static-iface` R4-1 slices 2-3 (R4-1 closed): cross-module test, D947 E0101 at the param, value-form two-bound E0416, LSP hover/def on `T.make`, spec 11 object-safety line (notes `### R4-1 slices 2-3`; debt rows `R4-1 s2`). Lane C next free D-C246.
  User review lane C: D-C245, D-C244 (r4-rhift-spec-notes.md `### R4-1 slices 2-3` / `### R4-1 slice 1` Calls); older ids live in each doc's Calls section (r6a-os-interop, core-ergonomics, vortex-rewrite, editor-r3d, crux-fmt-s1, vendored-c, layout-control, docs-consolidation, manual, crux-doc, r6a-tooling) + `git log -p -- STATE.md`.
Overnight lead calls (user 2026-11-19: decide, review in morning): R3a merged via merge commit not ff (Zed pin). Plans saved
as written by planners: `editor-tooling-r3.md` (D201-D221), `r4-foundations.md` (D102-D119; 4 sub-phases, R4d =
closures + `&Interface` added, D103). Range-`for` syntax unspecified (spec §7) -> std uses `while` + `next()`
until you decide.
User review (D text lives in each doc's Calls; ids only here): fast-builds D14-D18; p1b-plan D19-D21, D25-D32;
p1c-plan D33-D73 (D72 one-body/public 100k missed = frontend, budgets kept; D73 Win serial cold +6-9%, unmeasured);
D87 (refusal <= 10 s Debug CPU); D98-D99 (T1 twins/load); D127 (E0404/E0405); D140 (borrow model over-strict = E02xx);
D141 (liveness meter), D142-D143 (a4 pins, R4a+), D146-D147 (a6 partial-move scope + trace, optional `if let`), D227-D228 (syntax-errors), editor-tooling-r3 D222-D226 (recovery, poison, loader). Language docs: string-format D600-D614 D625-D626, variadics D615-D624, core-ergonomics D627-D652.
## Gotchas
- Crew: max 3 builders (lanes A B C); T1.4 carry: exclude Windows ancestor procs from D99 load (T1.1 nit); agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`. T1.3 done (D134-D136; baseline cache `C:\repos\tmp\baselines`).
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
