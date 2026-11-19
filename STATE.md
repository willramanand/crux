# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- R1-R1c done (0.3.10), rename pushed (ea4b7ed; `scripts/rename_to_crux.py` on old branches before merge). P1a done
  (0.3.11); follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- P1b done (0.3.12; `fast-builds-p1b-plan.md`): in-process LLVM C API codegen (`src/codegen/llvm_api.*` append to
  `.def` only, `emit.*`, `link.*`, `llvm_sink.*`, `sink_check.*`, `src/crash.*`), seam `lowering::lower()`. O0 0.69-0.80x,
  O2 0.89-0.94x. Debt: ROADMAP P1 "Hardening debt". Checked: `gates.ps1 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1`.
- R3 editors (`worktree-agent-a444167fd8d926c81`, Zed `rev` if 350116e rewritten) + LSP (`...a414fa39c8e133a83`,
  54c0b72) unreviewed. Merge: `Program` + `resolutions`, `traits_final`; `display_type` Array; IMPL.md l.45 + 336.
## Next
0. Autorun (memory `autorun-active`, target R6) paused at clean point for /clear; resume `/autorun through R6`.
1. NOW: P1c 14c done, branch `p1c-14c-security` (audit `docs/audits/2026-11-19-p1c-cache-security.md`; D61, D62;
   fuzz 0 findings; notes `### 14c (branch`; G9 976 ms, margin 24). 12a..14c unpushed. NEXT: P1c 15 no-op input manifest
   (fast-builds-p1c-plan.md `### 15`) -> 16 phase end. Carry to 16: cgu.cpp:41-42 formula, :63-65 erase; gates.ps1
   `-GateEnv` help vs G4 l.8-10 + l.108; crash.cpp:84-97/:290-293 re-fault parks; build-linux.sh:51-56 no
   LastTest.log passes; project_main.cpp:231-236 `-j 0|x` untested; pool.cpp:57-60 affinity; `program_inputs` dead
   (modules.cpp:418-426, crux.hpp:843); crux.hpp:786 `input_identity`; test_compiler.py:2658 `manifest` naming;
   hash.cpp `check_key_owner` uid / SID untested w/o root / admin.
2. After P1c: `borrow-stopgap.md` (D52-D54) -> H1 debug+san (amend §4) -> R1d `int128.md` -> R2 -> R3 (rename 1st;
   `r3-best-editor`) -> R4 -> H2-H7 (rawmem layout atomics cond codegen SIMD) -> P2 -> R5 -> R6 -> H8 -> H9 -> G/S.
User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` = band reference); D15 (Calls 15:
timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate reparse
points only); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed -> steps 8-10); p1b-plan "Calls":
D19-D21 (runtime function table, vendored headers, no module.ll by default), D25 (no `.llvm_addrsig`), D26 (flat
leaf struct results), D29 (cache key = LLVM lib path + size + mtime + version), D30 (fatal exits 1, crash 70),
D31 (Win LLVM-C.dll abort / OOM uncontained), D32 (`test_type_aliases` best of 3, bound kept: fails under sustained
> 1.6x CPU load; scale-invariant bound?); D27 + D28 (capi-audit: literal-flag Refs, structured attrs); p1c-plan:
D33-D43, D55 (O2 CGU all internal, empty-module CGUs kept), D56 (crash per thread, `-j 1` calling thread, `-j 0`
rejected, no cap), D57 (BLAKE3-256), D58 (key 0600 / protected DACL), D59 (--emit-llvm bypasses store), D60
(retention), D61 (manifest read bound min(2^20, max(2 x CGUs, 100000)) entries; > 2^20 CGUs no manifest), D62 (key
/ dir owner + mode refused with error, never regenerated; drvfs home -> XDG_CACHE_HOME); D44-D51 int128, D52-D54.
Cleanup (user OK needed): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.
## Gotchas
- Crew: max 2 builders; agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`.
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
