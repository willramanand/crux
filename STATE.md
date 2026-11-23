# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md` (one file, D3 done; sources in `docs/archive/spec/`). Std bar: `docs/architecture/std-standards.md`.

## Current
**ROUTING (lead 2026-11-23, S1 critical path):** S1 left = slice 8 (fmt-cx CLI + fuzz diff, needs R6a.2-R6a.5 std I/O) + slice 9 (perf A/B vs C++, swap-in) + HX1. Lane B: R5.9a -> R6a.2 io -> R6a.3 args/env -> R6a.4 path/fs -> R6a.5 R6a-I end, then back to R5.9b. Lane C: AX -> S1 slice 8 once R6a.4 lands. Lane A: closures d3/d4/d5/d6. Merge: `fmt_check.sh <wt> && merge_lane.sh <branch> <A|B|C>`; regen diag index on conflict; Zed pin.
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
**NEXT A:** DF.1 views / fixed arrays of non-Copy elements (ROADMAP `## DF`; design doc from DF.0 planner, lead saves it).
  Done `r4d-d6-r4-end` d6: R4 closed, 0.4.0, seeds `tests/fuzz/r4`, carries -> DF / debt "R4 end carries" + 2 recheck ICE rows (notes `### d6`). Lane A next D758. User review lane A: D740-D757 (r4-foundations.md Calls), D710-D727 (interface-syntax-revert.md Calls); older: each doc's Calls + `git log -p -- STATE.md`.
**NEXT B:** R6a.4e slice 2: main `fails E` (error-print protocol), `io::BufWriter`, `Stdin.read_line`, perf println vs C printf, SIGPIPE / closed-stdout test, manual ch20 common tasks (r6a-os-interop.md `### R6a.4e slice 1` Left + `### R6a.4e design`); then R6a.5 R6a-I end (step 5 ~line 97: security review, perf, manual 'OS and files', version bump); 4d fault pass may go to lane C.
  Done `r6a-4e-io-dx` R6a.4e slice 1 D850: `io::print/println/eprint/eprintln` take `$".."` (checker `print_statement` -> hidden `io::Printer` local, 1 KiB stack, no heap), `Stdout/Stderr.write_str` + `io::write_str` (debt R6a.4e). Lane B next free D851.
  User review lane B: D850-D843 (r6a-os-interop.md Calls), D842-D840, D816-D839 (r5-alloc-collections.md Calls).
**NEXT C:** S1 slice 8 (fmt-cx CLI + fuzz diff; crux-fmt-s1.md Steps 8 line ~90) once lane B lands R6a.4a-4c; else R6a.9c bind-c manifest + skip report + cache key (r6a-os-interop.md step 9c).
  Done `r6a-9b-bind-c-kinds` R6a.9b: bind-c enums / unions / opaque / fn ptrs / macros (E0606) / bit-fields / handles as `distinct` (checker: distinct crosses C), per-target goldens + layout parity (notes `### R6a.9b`, debt R6a.9b). Lane C next free D-C254.
  User review lane C: D-C253 (r6a-os-interop.md `### R6a.9b`), D-C252, D-C251 (r6a-os-interop.md `### R6a.9a` Calls), D-C250 (crux-for-agents.md), D-C249 (crux-fmt-s1.md), D-C244-D-C248; older ids in each doc's Calls + `git log -p -- STATE.md`.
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
