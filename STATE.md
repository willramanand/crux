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
**NEXT A:** R4a+ sp6j slice 2: delete SPARSE env, Shadow, `sparse-work` (move its counters: shared_joins / pools / static_defs to forward-work), `copy_source` / `copy_hint`; dense stays only as D176 oracle (borrow-sparse.md Steps `- [ ] sp6j`, Calls D168 D176; Notes `### sp6j slice 1`). Then sp6k gates (Steps sp6k). CROSSCHECK full ctest on the flipped default still to run (slice 1 ran G3 plain only).
  sp6j slice 1 done (`r4ap-sp6j`, D424-D425): default = sparse, DENSE=1 oracle; fuzz stage `borrowdiff` (600000 runs 0 findings); vs base fast / slow hard 2 (`mix` missing, not engine) + 4 budget expected; sp6i2 nits + G8 PASS. Lane A next free D426.
  sp6a + gate fix done (`r4ap-gatefix`: G8 clean to f4d38c7, ~32 newer lane B/C tidy errors -> debt; nested-loops cap 15 s D181 -> 10 s at sp7). Baseline 735f079 `C:\repos\tmp\r4ap\sp6base\`
  (vs it hard 0 per slice; wrapping-operator files = 2 `missing` since b8a18a8, not engine); base `C:\repos\tmp\r4ap\base\` kept to sp8. User review: D151-D170, D181-D189, D400-D415, D416, D417, D418, D419, D420, D421-D423, D424-D425.
**NEXT B:** R2 step 4 stdlib package std + std::string::utf8 (`docs/architecture/r2-text.md` `## Steps` `- [ ] 4`). Step 3 done (`r2-3-strview`: literal -> static StringView `{ptr, len}`, `.bytes()` / `.byte_len()`, `import std::string::StringView` built-in, D544-D548, Notes `- 3`; step 2 carry: overlap lists every clash, `-'a'` E0003; conformance flake no repro 0/32; lane A follow-up: static provenance for `let b = s.bytes();` E0902, debt `strview |`). R1d done 0.3.21; R1d + H1 sign-off checklists pending user. Lane B next free D549. User review: D534-D538, D539-D543, D544-D548 (r2-text.md Calls), D292-D299, D500-D518, D519-D528, D529-D530, D531, D532, D533.  R3b + R3c sign-offs pending. User review: D227-D258, D259-D283 (editor-r3d.md Calls), D287-D291 (debug-sanitizers.md Calls).
**NEXT C:** vendored C step 4 slice 3b: AWS-LC asm (Windows NASM 3.02 at per-user `AppData\Local\bin\NASM` via `shutil.which` + fallback, pre-generated `generated-src/win-x86_64` `.asm` + Linux `.S` + s2n-bignum, asm prefix headers `boringssl_prefix_symbols_asm.h` / `_nasm.inc` from Python, perf A/B SHA-256 / AES-128-GCM / X25519 / ECDSA P-256 verify vs no-asm, D-C25; `docs/architecture/vendored-c.md` Steps 4, Notes `- Step 4 slice 3a`). Then R2 char follow-ups (`docs/architecture/r2-text.md` Lane split `C follow-ups` row: grammars, formatter fixture, LSP hover, manual 03-types char section, conformance), then vendored C step 5 curl + nghttp2 + c-ares (Steps 5). Done `c-vendor-4c` (slice 3a = slice 2 review carry): anchored bssl namespace match (Itanium + MSVC), MSVC STL `.drectve` CRT pins stripped at build + refused by `check_symbols`, ctest `vendor-cxx-check` (fast). Lane C next free D-C25. User review: D335-D377, D190-D199, D300-D306 (manual.md Calls), D307-D334 (crux-doc.md Calls), D378-D384 (docs-consolidation.md Calls), D385-D389 (docs-consolidation.md Calls), D390-D391 (docs-consolidation.md Calls), D392 (docs-consolidation.md Calls), D393 (docs-consolidation.md Calls), D394 (docs-consolidation.md Calls), D395 (docs-consolidation.md Calls), D396-D398 (docs-consolidation.md Calls), D399 (docs-consolidation.md Calls), D-C1-D-C2 (r6a-tooling.md Calls), D-C3-D-C9 (vendored-c.md Calls), D-C10-D-C12 (vendored-c.md Calls), D-C13-D-C15 (vendored-c.md Calls), D-C16-D-C17 (vendored-c.md Calls), D-C18-D-C23 (vendored-c.md Calls), D-C24 (vendored-c.md Calls)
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
