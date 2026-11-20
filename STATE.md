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
- R3 editors (`worktree-agent-a444167fd8d926c81`, Zed `rev` if 350116e rewritten) + LSP (`...a414fa39c8e133a83`,
  54c0b72) unreviewed. Merge: `Program` + `resolutions`, `traits_final`; `display_type` Array; IMPL.md l.45 + 336.
## Next
Autorun (memory `autorun-active`): target S1 fmt + G1 Rhift, 2 lanes, order = ROADMAP "Order" block.
**NEXT A:** stopgap S1 DONE (`borrow_work` meter, F 5.2e6 / k 9, doc `## Notes` `### S1`) -> T1 (ROADMAP T1 row,
  plan `docs/architecture/gate-speed-t1.md` (D88-D97, steps 1-5)) -> stopgap S2 (`borrow-stopgap.md` `### S2`, D52-D54, D87).
**NEXT B:** R3a merge-prep in flight (`r3a-editors-lsp`: editors ported, LSP cherry-pick series mid-way) -> review
  -> H1 (`docs/architecture/debug-sanitizers.md`).
Old list (superseded by Order block): H1 debug+san (amend §4) -> R1d `int128.md` -> R2 -> R3 (rename 1st; `r3-best-editor`) -> R4 -> H2-H7
   (rawmem layout atomics cond codegen SIMD) -> P2 -> R5 -> R6 -> H8 -> H9 -> G/S.
User review: fast-builds.md "Calls" D14 (speed claims quote `c_byptr`), D15 (timings schema 0.2), D17 (link guard
name-surrogate only), D18 (step 7 `llvm_ir` 0.83x, target 0.70 missed); p1b-plan "Calls" D19-D21, D25, D26, D29,
D30 (fatal 1, crash 70), D31 (Win LLVM-C.dll abort / OOM uncontained), D32 (`test_type_aliases` best of 3, fails
> 1.6x CPU load); D27 + D28 (capi-audit); p1c-plan: D33-D43, D55 (O2 CGU internal), D56 (crash per thread, `-j 0`
rejected), D57 (BLAKE3-256), D58 (key 0600 / DACL), D59 (--emit-llvm bypasses store), D60 (retention), D61
(manifest bound), D62 (key/dir owner+mode; drvfs -> XDG_CACHE_HOME), D63 (key regen race: 1 rebuild), D64-D69
(input manifest: bound, request slot, context, reads via units, skip cases, plan before entry), D70 (resolved a:
no-op check in crux.exe, cruxc spawned on miss), D71 (context names cruxc by path/size/mtime), D72 (one-body /
public totals missed at 100k, frontend; budgets kept), D73 (Win serial cold +6-9% wall, cause unmeasured, accepted
for 0.3.13, measure next); D44-D54; D87 (stopgap: refusal <= 10 s Debug CPU, not 3 s).
Cleanup (user OK needed): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.
## Gotchas
- Crew: max 2 builders; agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`.
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
