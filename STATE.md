# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1-R1c done (0.3.10), rename pushed (ea4b7ed; `scripts/rename_to_crux.py` on old branches before merge). P1a done
  (0.3.11); follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- P1b done (0.3.12; notes `fast-builds-p1b-plan.md`): in-process LLVM C API codegen (`src/codegen/llvm_api.*`
  append to `.def` only, `emit.*`, `link.*`, `llvm_sink.*`, `sink_check.*`, `src/crash.*`), seam `lowering::lower()`.
  O0 0.69-0.80x, O2 0.89-0.94x (PERFORMANCE.md). Debt: ROADMAP P1 "Hardening debt". Checked snapshot:
  `gates.ps1 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1`.
- R3 editors (`worktree-agent-a444167fd8d926c81`, Zed `rev` if 350116e rewritten) + LSP (`...a414fa39c8e133a83`,
  54c0b72) done, unreviewed. Merge: `Program` gains `resolutions` + `traits_final`; `case Type::Array` in
  `display_type`; IMPLEMENTATION.md "no LSP" l.45 + 336.

## Next
0. Autorun (memory `autorun-active`, target R6) paused at clean point for /clear; resume `/autorun through R6`.
1. NOW: P1c 13 parallel built on branch `p1c-13-parallel` (crash ThreadScope + N threads, pool + driver, TSan
   G10 + bench args, perf-gate -j1 fix, docs); unmerged. G9 `-j1` CPU 1.072 PASS; `-jN` wall 976 <= 1000 ms
   after `_Exit` teardown fix (plan notes `### 13 (branch`; margin 24 ms, re-check at 14a). 12a + 12b + 13 unpushed.
   NEXT: P1c 14a BLAKE3 + keyed MAC + deep interface hash: fast-builds-p1c-plan.md `### 14a` (l.109-120) + Calls
   D39; then 14b -> 14c -> 15 -> 16. Carry to 16: 12b nits cgu.cpp:41-42 formula readability, :63-65 erase;
   gates.ps1 `-GateEnv` help vs G4 (WSLENV) l.8-10 + Invoke-Step l.108.
2. After P1c: `borrow-stopgap.md` (S1-S2, D52-D54) -> R1d `int128.md` (D44-D51) -> R2 text -> R3 step 0 + review /
   merge editors / LSP (rename script first; memory `r3-best-editor`) -> R4 -> P2.
User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` = band reference); D15 (Calls 15:
timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate reparse
points only); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed -> steps 8-10); p1b-plan "Calls":
D19-D21 (runtime function table, vendored headers, no module.ll by default), D25 (no `.llvm_addrsig`), D26 (flat
leaf struct results), D29 (cache key = LLVM lib path + size + mtime + version), D30 (fatal exits 1, crash 70),
D31 (Win LLVM-C.dll abort / OOM uncontained), D32 (`test_type_aliases` best of 3, bound kept: fails under
sustained > 1.6x CPU load; scale-invariant bound?); D27 + D28 (capi-audit doc: literal-flag Refs, structured attrs);
planner defaults D33-D43 (p1c-plan), D55 (p1c-plan: O2 CGU all internal, empty-module CGUs kept), D56 (p1c-plan:
crash containment per thread, `-j 1` on calling thread, `-j 0` / non-digits rejected, no -j cap),
D44-D51 (int128.md), D52-D54 (borrow-stopgap.md).
Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.
## Gotchas
- Crew: max 2 builders; agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`.
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules). WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
