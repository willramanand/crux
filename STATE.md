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
**NEXT A:** DF.3b slice 9 `replace<ref T>` (dogfood-fixes.md DF.3 notes "Left (DF.3b slice 9)"), then ROADMAP "StringView to std source" (unblocks `&mut StringView` + S1.9b slice 3), then R6a.9e slice 2 / R6a.9f slice 3 (ex lane D), then next dogfood-fixes.md step after DF.3c.
  Done `df-3c4` DF.3c slice 4 (DF.3c ticked): split items at the caller (two live `it.next()` items, D124) + K16b/d E0204 at the impl (D774), P1b `bump_pair`, model seeds K16b-d, K16a E0206 review carry. Lane A next D775.
  User review lane A: D774 (lead call: split rule keys on field type kind / exclusive caller loan), D773 (lead call: restore may carry a split of the moved view), D772 (lead call: split anchor option (b)), D771, D770, D769, D768, D767, D766, D765, D764, D763, D762, D761, D760 + D-DF1-D-DF9 (dogfood-fixes.md Calls), D740-D757 (r4-foundations.md Calls).
**NEXT B:** R8.1 (docs/architecture/concurrency.md Steps R8.1; FIRST COMMIT = D859 AllocRef marker hole, hardening-debt "H4.1b SOUNDNESS"), then H4.2b (ROADMAP H4.2b, memory-model.md `## H4.2 implementation notes` Left).
  Done `h4-1b-cond` H4.1b: conditional marker statement `Mutex<T: Transfer> impl unsafe Share;` (D858), ArrayList opt-ins -> String / OsString / Path / DirEntry both, generic-body instances, H4.1 nits. AllocRef soundness debt row. Lane B next free D860.
  User review lane B: D859 (lead call: keep opt-ins, R8.1 closes AllocRef hole), D858, D857, D856 (memory-model.md Decisions), D855-D843 (r6a-os-interop.md Calls), D842-D840, D816-D839 (r5-alloc-collections.md Calls).
**NEXT C:** R5.10b slice 2 (`### R5.10b` Left: SWAR group probe D963, bench vs hashbrown/absl/unordered_map incl. Set rows (`### R5.10c` Left), iter_mut / retain / drain / extend / entry API), then R5c.1 (collections-r5c.md); L1 slice 6 (core-ergonomics.md `### L1 slice 5` Not done) when a lane frees.
  Done `r5-10c` R5.10c slice 1: std::collection::Set on Map<T, Present> (insert bool / take / get / subset / intersection + difference iters; differential + Failing + drop-log tests, manual ch19; `### R5.10c`, D-C289) + R5.10b review fixes (rebuild leak, try_reserve overflow, key drop test). No `Clone` -> owned set ops = friction carry. Lane C next free D-C290.
  User review lane C: D-C289, D-C287, D-C269 (r5-alloc-collections.md Calls), D-C268..D-C264 (core-ergonomics.md Calls), D-C263, D-C261, D-C260, D-C259 (crux-fmt-s1.md Calls).
**NEXT D:** lane D ends (user 2026-11-26 one-lane rule); open for lane A order: R6a.9e slice 2 (lock + `--locked` + `--vendor`, SDK sample project, hover marker, `system_include`, seeds; r6a-os-interop.md `### R6a.9e slice 1` Left), R6a.9f slice 3 `as_cstr` / `to_cstring` + D-C271 revisit (r6a-os-interop.md `### R6a.9f slice 2` Left), S1.9b slice 3 (crux-fmt-s1.md `### S1.9b slice 2` Left, blocked on D557).
  Done `r6a-9e` R6a.9e slice 1: `[c-import.<name>]` -> build-time bind-c into `.crux/c-import`, check / LSP from cache, D985 manifest rejects (ctest `c-import`); fmt-cx carry (non-Debug `--release`, `CRUX_FMT_ENGINE=crux`). User review D-C286, D-C287, D-C288 (r6a-os-interop.md Calls), D-C285, D-C284 (crux-fmt-s1.md Calls).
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
