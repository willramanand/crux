# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1-R1c done (0.3.10). Rename pushed (ea4b7ed); `scripts/rename_to_crux.py` on old branches before merge.
- P1a done (0.3.11), gates green (Win + Linux, Release + Debug, `perf-gate-timed`). A/B vs 0.3.10: O0 0.71-0.80x,
  O2 0.93-0.98x (`docs/PERFORMANCE.md` "P1a phase end"); security `docs/audits/2026-11-18-p1a-security.md`;
  debt: ROADMAP P1 "Hardening debt". Follow-ups: `src/project.cpp:992` wrong path; `:892`/`:968` dangling `.cx`.
- NOW: P1b 7 + 8 + 9a + 9b done. 7: `llvm_ir` 0.84x, D18 open (<= 0.70 needs steps 8-10). 8: `third_party/llvm` @6dfe1677,
  `src/codegen/llvm_api.*` (append to `.def` only), timings `llvm_loaded`; `emit_object` (`src/codegen/emit.*`, cruxc
  calls it in step 11), `src/codegen/link.*`; parity vs `clang -c` diff 0 Win + Linux, O0 + O2. WSL `/mnt/c`:
  `project-tool` migrate-uninspectable fails (drvfs). 9a (`p1b-9a-detext`): no text reads outside
  `builder.cpp`, escapes `value` 0. 9b (`p1b-9b-init`): `Init` (5 kinds) + `init_text`, `ModuleBuilder::global` takes
  `Init`, `llvm_bytes` gone (builder escapes Bytes), `constant_text` -> `constant_init`. G5 ref =
  `p6-snap/snap-main-8c` (`snap-e` predates step 6b `zeroext`).
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge: `Program` gains both
  `resolutions` + `traits_final`; `case Type::Array` in `display_type`; IMPLEMENTATION.md "no LSP" l.45 + 336.

## Next
1. P1b 9c "`Ref` + `Sink` + `TextSink`": `docs/architecture/fast-builds-p1b-plan.md` `### 9c` (l.175).
2. R2 text (std bar applies); R3 step 0 + review / merge editors / LSP (rename script first).

User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` stays band reference); D15
(Calls 15: timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate
reparse points only, cloud placeholders allowed); D18 (Calls 18: step 7 `llvm_ir` 0.83-0.84x, target 0.70 missed,
rest ~80% text -> in-process LLVM, steps 8-10); D19-D21 (p1b-plan "Calls": LLVM via runtime function table,
vendored headers, no module.ll by default / `--emit-llvm`); D25 (Calls 25: no `.llvm_addrsig`, inert, safe-ICF off).

Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.

## Gotchas

- Crew: max 2 builders at once; reviewer / verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents never run `build/cruxc.exe` (locks lead rebuilds); scratch only `C:\repos\tmp\<short>\`.
- 0.3.10 refuses >128-module projects: A/B baselines before step 1b need its caps lifted (PERFORMANCE.md "P1a").
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; no reuse
  of its native scalar routines; re-implement `type` alias per amendment.
