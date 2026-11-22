# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md` (one file, D3 done; sources in `docs/archive/spec/`). Std bar: `docs/architecture/std-standards.md`.

## Current
**IN FLIGHT (2026-11-21 handoff 2):** workflows A sp8 phase end `r4ap-sp8`, B R2 step 7 phase end `r2-7-end`, C 6c slice 2 `c-vendor-6d` (session 5315ffcd `subagents/workflows/wf_*/journal.jsonl` if notice lost; else check branch tips vs main). On done: `merge_lane.sh <branch> <A|B|C>`; A + B = phase ends -> push (pre-push ~10 min, no merges meanwhile, verify ls-remote) + notify; then A -> R4c c2, B -> next per ROADMAP Order, C -> vendored step 7. Carry review shoulds/nits as first commits. Disk was low: 177 merged worktrees removed 2026-11-21; agents delete own scratch.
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
**NEXT A:** R4a+ perf carry (D451, ROADMAP R4a+ item: Release A/B vs Release base 55a82a9, fix if > 1.05x), then R4c c2 per ROADMAP R4c split note, D-ids from D452. sp8 phase end done (`r4ap-sp8`, gates + fuzz counts in borrow-sparse.md Notes `### sp8`; G4 editor-manifests WSL-mirror debt -> lane C); R4a+ sign-off checklist pending user.
  sp7 slice 3c done (`r4ap-sp7g`): permit_fold fault seam (CROSSCHECK E9000 shown), `scripts/borrow_calibrate.py`, k 7 -> 32 F kept (D445, stopgap `### R4a+.7`), fixtures + scale-0 drops (D446), 580 defer / if pin (D447), chain pools n log n gate (D448), slow ratios every shape. Lane A next free D449.
  Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`; base `C:\repos\tmp\r4ap\base\` (2291c06) kept to sp8. User review: D151-D170, D181-D189, D400-D415, D416, D417, D418, D419, D420, D421-D423, D424-D425, D426, D427, D428, D430, D440, D441, D431-D433, D442, D443, D444, D445-D448.
**NEXT B:** R4c c3 (docs/architecture/r4-foundations.md R4c steps after c2) - lead confirms in brief; c2 slice 2 open first (foreign-type impl in interface module, crux-deep-3, fixtures to impl form; r4-foundations.md Notes `### c2 slice 1`). c2 slice 1 done (`r4c-c2`): interface / impl on concrete structs, Self / Self.Name, coherence, completeness, signature match, one impl per (I, T); codes E0101/E0102/E0111 for now (D568). Lane C ask: manual ch. 13 rows for the interface codes (D568 proposes E0411-E0418), then lane B swaps them in. R2 step 7 phase end done (`r2-7-end`): step 6 carry (paren const `+` fold, hole comments, real-offset text diagnostics), audit `docs/audits/2026-11-21-r2-security.md` (nesting bound + linear nested scan), `crux-fuzz-utf8` + text seeds; R2 sign-off checklist (ROADMAP R2) pending user; text consts kept as debt. Lane A ask: StringView values carry loans -> lift D557 + D558; tidy `src/borrowing.cpp:2785`. Lane C ask: raw / `$"` grammars / LSP hover (opener-only nested tokens) / manual (debt `text | lane C`). R1d + H1 sign-off checklists pending user. Lane B next free D569. User review: D564-D568 (r4-foundations.md Calls), D563 (r2-text.md Calls), D561-D562 (r2-text.md Calls), D559-D560 (r4-foundations.md Calls), D554-D558 (D549 lead override, D556 spec-over-plan), D549-D553, D534-D538, D539-D543, D544-D548 (r2-text.md Calls), D292-D299, D500-D518, D519-D528, D529-D530, D531, D532, D533.  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls), D287-D291 (debug-sanitizers.md Calls).
**NEXT C:** vendored C step 7 targets + reproducibility (docs/architecture/vendored-c.md Steps 7). Done `c-vendor-6d`: 6c slice 1 carry (vendored inputs in link identity, link-size -g) + 6c slice 2 (D-C40: one section per Crux fn, COFF nodeduplicate COMDAT / ELF .text.<fn>; multi-std O0 debug keeps only reachable fns; addrsig / data sections / reachable-only emission -> debt). Lane C next free D-C41. User review: D335-D377, D190-D199, D300-D306 (manual.md Calls), D307-D334 (crux-doc.md Calls), D378-D384 (docs-consolidation.md Calls), D385-D389 (docs-consolidation.md Calls), D390-D391 (docs-consolidation.md Calls), D392 (docs-consolidation.md Calls), D393 (docs-consolidation.md Calls), D394 (docs-consolidation.md Calls), D395 (docs-consolidation.md Calls), D396-D398 (docs-consolidation.md Calls), D399 (docs-consolidation.md Calls), D-C1-D-C2 (r6a-tooling.md Calls), D-C3-D-C9 (vendored-c.md Calls), D-C10-D-C12 (vendored-c.md Calls), D-C13-D-C15 (vendored-c.md Calls), D-C16-D-C17 (vendored-c.md Calls), D-C18-D-C23 (vendored-c.md Calls), D-C24 (vendored-c.md Calls), D-C25 (vendored-c.md Calls), D-C26-D-C30 (vendored-c.md Calls), D-C31-D-C32 (vendored-c.md Calls), D-C33-D-C35 (vendored-c.md Calls), D-C36-D-C37 (vendored-c.md Calls), D-C38-D-C39 (vendored-c.md Calls), D-C40 (vendored-c.md Calls)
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
