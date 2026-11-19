# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1-R1c done (0.3.10). Rename pushed (ea4b7ed); `scripts/rename_to_crux.py` on old branches before merge.
- P1a done (0.3.11). Follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- NOW: P1b done (0.3.12, 11d phase end; per-step notes `fast-builds-p1b-plan.md`). In-process LLVM C API codegen
  (`src/codegen/llvm_api.*` append to `.def` only, `emit.*`, `link.*`, `llvm_sink.*`, `sink_check.*`, `src/crash.*`);
  seam `lowering::lower()`; G5 ref = `p6-snap/snap-10a-d26`. A/B vs 0.3.11 (PERFORMANCE.md "P1b phase end"): O0
  0.69-0.80x, O2 0.89-0.94x, no-op 0.88-0.91x; D23 met. Debt: ROADMAP P1 "Hardening debt" (incl. D31, D32).
  `gates.ps1 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1` for the checked snapshot.
- R3 editors (`worktree-agent-a444167fd8d926c81`, Zed `rev` if 350116e rewritten) + LSP (`...a414fa39c8e133a83`,
  54c0b72) done, unreviewed. Merge: `Program` gains `resolutions` + `traits_final`; `case Type::Array` in
  `display_type`; IMPLEMENTATION.md "no LSP" l.45 + 336.

## Next
0. Autorun (memory `autorun-active`, target R6) paused at clean point for /clear; resume `/autorun through R6`.
1. NOW: P1c 12a merged on main 419f57b, unpushed (873c21b CGUs, 95328f8 perf-gate re-record, + link response file
   `staging/link.rsp` > 30000 chars, pulled from 12b; plan "Implementation notes" 12a). G5 ref = `p6-snap/snap-12a`
   (complete, 2362 files).
   NEXT: P1c 12b buckets (D36 only; rsp done in 12a): `fast-builds-p1c-plan.md` `### 12b` + "Calls" D36;
   then 13 -> 14a -> 14b -> 14c -> 15 -> 16. Into 12b brief (12a review nits): `link.hpp:15` + test_compiler.py:3316
   docstring say "12b" -> 12a; `link.cpp:70-73` strtoull skips spaces (" -1" wraps) -> reject non-digit first char;
   test_compiler.py:3326-3331 301-module case: assert rsp actually used (not only length estimate).
   Carry to 16: gates.ps1 `-GateEnv` help vs G4 (wsl.exe needs WSLENV) l.8-10 + Invoke-Step l.108.
2. After P1c: stopgap `docs/architecture/borrow-stopgap.md` (S1-S2, D52-D54) -> R1d `docs/architecture/int128.md`
   (D44-D51) -> R2 text (std bar) -> R3 step 0 + review / merge editors / LSP (rename script first; bar = best editor experience possible,
   memory `r3-best-editor`) -> R4 -> P2.
User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` = band reference); D15 (Calls 15:
timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate reparse
points only); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed -> steps 8-10); p1b-plan "Calls":
D19-D21 (runtime function table, vendored headers, no module.ll by default), D25 (no `.llvm_addrsig`), D26 (flat
leaf struct results), D29 (cache key = LLVM lib path + size + mtime + version), D30 (fatal exits 1, crash 70),
D31 (Win LLVM-C.dll abort / OOM uncontained), D32 (`test_type_aliases` best of 3, bound kept: fails under
sustained > 1.6x CPU load; scale-invariant bound?); D27 + D28 (capi-audit doc: literal-flag Refs, structured attrs); planner defaults D33-D43 (p1c-plan), D55 (p1c-plan: O2 CGU all internal, empty-module CGUs kept),
D44-D51 (int128.md), D52-D54 (borrow-stopgap.md).
Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.
## Gotchas
- Crew: max 2 builders; agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`.
- 0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
- WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
