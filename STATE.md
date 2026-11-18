# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1-R1c done (0.3.10). Rename pushed (ea4b7ed); `scripts/rename_to_crux.py` on old branches before merge.
- P1a done (0.3.11): A/B O0 0.71-0.80x, O2 0.93-0.98x (PERFORMANCE.md "P1a phase end"); debt ROADMAP P1
  "Hardening debt". Follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- NOW: P1b 7-11a done (per-step notes: `fast-builds-p1b-plan.md`). `src/codegen/llvm_api.*` (append to `.def`
  only), `emit.*`, `link.*`, `llvm_sink.*`, `sink_check.*`; seam `lowering::lower()`; G5 ref = `p6-snap/snap-10a-d26`.
  WSL `/mnt/c`: `project-tool` migrate-uninspectable fails (drvfs). `CRUX_INTERNAL_SINK_CHECK=1` = sink + count check.
  11a: cruxc codegen in-process (LlvmSink -> verify -> `emit_object`), no clang spawn; `--emit-llvm` for module.ll;
  key crux-cache-4 (D29); builder `IrCounts`; perf-gate re-recorded. A/B: plan notes `### 11a`.
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed (Zed grammar `rev` if 350116e rewritten).
  R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge: `Program` gains both
  `resolutions` + `traits_final`; `case Type::Array` in `display_type`; IMPLEMENTATION.md "no LSP" l.45 + 336.

## Next
1. P1b 11b "Fatal + crash (D24)": `docs/architecture/fast-builds-p1b-plan.md` `### 11b` (l.~320); then 11c audit,
   11d phase end. Autorun (memory `autorun-active`): crew-step workflow `.claude/workflows/crux-step.js`, gates via
   `scripts/gates.ps1` (pwsh 7). Main local, unpushed since 080eb07; push at 11d (pre-push hook).
   Carry into 11b brief: drop dead `IrFault::Verify` branch `src/ir_failure.cpp:66-73` + crux.hpp comment;
   `builder.hpp:~294` comment `lowering::IrCounts`. Into 11d: TOOLCHAIN.md l.86-87,93 + IMPLEMENTATION.md item 1
   (clang -> in-process LLVM); `benchmark_compile.py:412-418` unchecked rc; gates.ps1 per-gate env (G5 + SINK_CHECK)
   + pwsh-5 clear error; Linux `test_type_aliases` CPU-ratio flake under load.
   D18 lead call: stage split moved (verify now in `llvm_ir`) -> judge on llvm_ir+object 0.59x/0.62x <= 0.70 = met.
2. After P1b: P1c per ROADMAP P1 -> borrow-check stopgap (ROADMAP P1 "Stopgap") -> R1d i128/u128 (ROADMAP R1d)
   -> R2 text (std bar) -> R3 step 0 + review / merge editors / LSP (rename script first) -> R4 -> P2.

User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` = band reference); D15 (Calls 15:
timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate reparse
points only); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed -> steps 8-10); D19-D21 (p1b-plan
"Calls": runtime function table, vendored headers, no module.ll by default); D25 (no `.llvm_addrsig`); D26 (flat
leaf struct results, G7 +0.33% IR instr); D27 + D28 (capi-audit doc: literal-flag Refs, structured attributes); D29 (p1b-plan Calls: cache key = LLVM
library path + size + mtime + configured version, no `LLVMGetVersion`).

Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.

## Gotchas
- Crew: max 2 builders at once; reviewer / verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents never run `build/cruxc.exe` (locks lead rebuilds); scratch only `C:\repos\tmp\<short>\`.
- 0.3.10 refuses >128-module projects: A/B baselines before step 1b need its caps lifted (PERFORMANCE.md "P1a").
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype; never apply unchanged (amendment rules).
