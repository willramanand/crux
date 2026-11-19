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
1. NOW: P1c 14b done, branch `p1c-14b-cgu-cache` (`src/build_cache.*` keys / manifest v4 / store; notes
   `### 14b (branch`; G9 -jN 993 ms, margin 7). 12a..14b unpushed. NEXT: P1c 14c security review: fast-builds-p1c-plan.md
   `### 14c` + fast-builds.md "Security review points" step 14 + Into 14c (14a review, unfixed): hash.cpp:383-415 /
   :417-430 key file / `crux` dir reused w/o mode/owner check (0644 / 0755 accepted); :523-526 + :616-617 Win
   ERROR_ACCESS_DENIED (MoveFileExW) = lost race, lasting denial loops 16x; ObjectStore::put rename-fail path. Then
   15 -> 16. Carry to 16: 12b nits cgu.cpp:41-42 formula, :63-65 erase; gates.ps1 `-GateEnv` help vs G4 (WSLENV)
   l.8-10 + Invoke-Step l.108; 13 nits: crash.cpp:84-97/:290-293 re-fault while reporter parks forever;
   build-linux.sh:51-56 grep on missing LastTest.log passes; project_main.cpp:231-236 `-j 0|x` PKG0001 untested; pool.cpp:57-60 default workers ignore affinity/cgroup quota.
2. After P1c: `borrow-stopgap.md` (D52-D54) -> H1 debug + sanitizers (amendment §4) -> R1d `int128.md` -> R2 -> R3
   (rename script first; `r3-best-editor`) -> R4 -> H2 raw mem -> H3 layout -> H4 atomics -> H5 conditions -> H6
   codegen -> H7 SIMD -> P2 -> R5 -> R6 (autorun end) -> H8 freestanding -> H9 native interop -> G / S.
User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` = band reference); D15 (Calls 15:
timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate reparse
points only); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed -> steps 8-10); p1b-plan "Calls":
D19-D21 (runtime function table, vendored headers, no module.ll by default), D25 (no `.llvm_addrsig`), D26 (flat
leaf struct results), D29 (cache key = LLVM lib path + size + mtime + version), D30 (fatal exits 1, crash 70),
D31 (Win LLVM-C.dll abort / OOM uncontained), D32 (`test_type_aliases` best of 3, bound kept: fails under sustained
> 1.6x CPU load; scale-invariant bound?); D27 + D28 (capi-audit doc: literal-flag Refs, structured attrs); p1c-plan: D33-D43, D55 (O2 CGU all internal, empty-module CGUs kept), D56 (crash containment per thread,
`-j 1` on calling thread, `-j 0` / non-digits rejected, no -j cap), D57 (fingerprint = BLAKE3-256, 64 hex), D58
(cache key owner-only: 0600 / protected DACL), D59 (--emit-llvm builds bypass store), D60 (manifest retention); D44-D51 (int128.md), D52-D54 (borrow-stopgap.md).
Cleanup (user OK needed): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.
## Gotchas
- Crew: max 2 builders; agents never run `build/cruxc.exe`; scratch only `C:\repos\tmp\<short>\`. Tiers: `test-tiers`.
  0.3.10 refuses >128-module projects (A/B baselines need caps lifted). Fail-on-old swap: touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
