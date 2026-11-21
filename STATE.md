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
**NEXT A:** R4a+ sp7 slice 4 nloops2 O(1) loan-liveness seam + chain pool bound (design from lead, D431+), then sp8.. Before / with it: sp7 slice 3b = D441 k / F recal (legit gen 100k now 1.47 u/B -> D52 k 24 vs scaling ceiling 7) + nloops3 into borrow_scaling (RED on base) + refusal fixtures + scale-0 drops + 580 defer/if plain-default pin + refusal <= 10 s Debug + slow CPU ratio <= 6 + A/B vs base (shared host) + perf gate Win/Linux (borrow-sparse.md Steps `- [ ] sp7`, Calls D440-D441, Notes `### sp7 slice 3`).
  sp7 slice 3 done (`r4ap-sp7c`): literal_views soundness note + shadow / reassign tests; per-site meter on the forward-work line (sum = units, perf gate unchanged). Split: nloops2 superlinear in version + cut, chain in region (pool). Lane A next free D442 (D431-D439 reserved for the seam).
  Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`; base `C:\repos\tmp\r4ap\base\` (2291c06) kept to sp8. User review: D151-D170, D181-D189, D400-D415, D416, D417, D418, D419, D420, D421-D423, D424-D425, D426, D427, D428, D430, D440, D441.
**NEXT B:** R2 step 6 F0 text syntax (`docs/architecture/r2-text.md` Steps `- [ ] 6`; `string-format.md` F0). Step 5 done (`r2-5-view`: std root reserved E0116 (D554), StringView borrowed-type storage ban (D555), `unsafe fn` / `unsafe { }` + E0830 + std-only `StringView.from_utf8_unchecked` (D556), `utf8::view` transient until StringView loans (D557, E0902), Notes `- 5`; debt `view |` `unsafe |`). Lane A ask: StringView values carry loans -> lift D557 + D558 (`&mut` of a view-holding type = E0901). R1d done 0.3.21; R1d + H1 sign-off checklists pending user. Lane B next free D559. User review: D554-D558 (D549 lead override, D556 spec-over-plan), D549-D553, D534-D538, D539-D543, D544-D548 (r2-text.md Calls), D292-D299, D500-D518, D519-D528, D529-D530, D531, D532, D533.  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls), D287-D291 (debug-sanitizers.md Calls).
**NEXT C:** vendored C step 5 curl + nghttp2 + c-ares (`docs/architecture/vendored-c.md` Steps 5). Done `c-r2-follow`: vendor 3b nits (rsp try/finally, std allow-list one source-name, bench calibrated >= 200 ms samples) + R2 lane C follow-ups (grammars char / StringView / value patterns + wrapping ops, fmt tight `..=` + pattern signs, literal hover, manual ch 3 char / StringView / utf8 + ch 8 value patterns, conformance; r2-text.md Notes `- C`). Zed `rev` still pins the old grammar (bump at next release). Lane C next free D-C26. User review: D335-D377, D190-D199, D300-D306 (manual.md Calls), D307-D334 (crux-doc.md Calls), D378-D384 (docs-consolidation.md Calls), D385-D389 (docs-consolidation.md Calls), D390-D391 (docs-consolidation.md Calls), D392 (docs-consolidation.md Calls), D393 (docs-consolidation.md Calls), D394 (docs-consolidation.md Calls), D395 (docs-consolidation.md Calls), D396-D398 (docs-consolidation.md Calls), D399 (docs-consolidation.md Calls), D-C1-D-C2 (r6a-tooling.md Calls), D-C3-D-C9 (vendored-c.md Calls), D-C10-D-C12 (vendored-c.md Calls), D-C13-D-C15 (vendored-c.md Calls), D-C16-D-C17 (vendored-c.md Calls), D-C18-D-C23 (vendored-c.md Calls), D-C24 (vendored-c.md Calls), D-C25 (vendored-c.md Calls)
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
