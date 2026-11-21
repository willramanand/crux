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
**NEXT A:** R4a+ sp6d4 slice 2: chain units +5.0% @60 / +3.4% @120 vs old prune (gate <= +1%; runs equal, tables +146; borrow-sparse.md Notes `### sp6d4` Bench line + debt line `sp6d4 gate miss`), then R4a+ sp6d5 exit memo (Notes `### sp6d plan fix` slice sp6d5).
  sp6d4 slice 1 done (`r4ap-sp6d4`, Notes `### sp6d4`): D403 A-miss rerun full budget, index-only prune (sparse, not in A), CLOSE_CHECK adapted (load-proven); seam paths verdict-neutral (debt); --oracle hard 0 soft 0, vs base hard 0 soft 105, breaks units -40% @120. Lane A next free D404.
  sp6a + gate fix done (`r4ap-gatefix`: G8 clean to f4d38c7, ~32 newer lane B/C tidy errors -> debt; nested-loops cap 15 s D181 -> 10 s at sp7). Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`
  (vs it hard 0 per slice); base `C:\repos\tmp\r4ap\base\` kept to sp8. nloops3 14.65 debt to sp6i. User review: D151-D170, D181-D189, D400.
**NEXT B:** H1.2b enums / optionals / results debug types (variant parts, audit D289; debug-sanitizers.md H1.2 = `### 2` slice lines). H1.2a done (`h1-2a-vars`, Notes `- 2a`: DebugType in sink.hpp + lowering/debug_types.cpp, declare records for params + bindings at full, remap last-wins, PDB staged, artificial subprograms, post-pass verify; D295; debt `debug |` H1.2a lines). gdb + cdb absent = user installs (D290, G11 red until then). R3d step 8 DAP after H1.3 (D269). Lane B next free D296. User review: D292-D295.
  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls), D287-D291 (debug-sanitizers.md Calls).
**NEXT C:** C bench 5: D257 completion p95 74.9/40 ms miss (measure -> profile -> fix), docs/hardening-debt.md line 'C bench 3 D209 rows'. C bench 4 done (`c-bench-4`, ROADMAP T1.12: leased Win + Linux Release lsp_bench pair, completion p95 76.5 / 58.9 ms = only miss (editor-tooling-r3.md `### C bench 3` "C bench 4 pair"); lsp_bench republish guard + odd-edits restore; full conformance + lsp-incremental-full run (gate-speed-t1.md `### G2 load flake`); plain-text search summaries). Linux Release build: WSL `~/tmp/c4/src/build-linux-release`. C bench 1-3 (D336-D338) + C nits 1-3 done. Crux-doc step 4 (LSP docs) stays with lane B after R3d. M sign-offs pending (ROADMAP M). T1.5 Linux timed publish + T1 phase end -> HX1. Lane C next free D339. User review: D335-D338, D190-D199, D300-D306 (manual.md Calls), D307-D334 (crux-doc.md Calls)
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
