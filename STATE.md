# Crux status

Roadmap: `ROADMAP.md`. Spec gaps: `docs/Crux_Arrays_Text_Amendment.md`. Std bar: `docs/architecture/std-standards.md`.

## Current

- R1, R1b, Q, R1c (9efb6c0, 0.3.10) done. Rename to Crux pushed (ea4b7ed); `scripts/rename_to_crux.py` on old
  branches before merge.
- P1a done (0.3.11), branch `p1a-phase-end`, merge + push by lead:
  - gates green: Win Release + Debug, Linux Release + Debug; `perf-gate-timed` passed (Win Release, lease).
  - A/B vs 0.3.10: O0 edit / cold 0.71-0.80x, O2 0.93-0.98x (`docs/PERFORMANCE.md` "P1a phase end").
  - security review: `docs/audits/2026-11-18-p1a-security.md`; fixes: RLIMIT_STACK fallback budget; build dirs
    (`.crux` / cache root -> staging / `.crux/build`) reached through a link refused (`require_no_links`).
  - debt: ROADMAP P1 "Hardening debt" line.
- Milestone-end follow-ups: `src/project.cpp:992` restore-fail message names the wrong path; `:892` / `:968`
  dangling symlink `.cx` replaced silently (use `symlink_status`).
- R3 editors: branch `worktree-agent-a444167fd8d926c81` done, unreviewed. Bump Zed grammar `rev` if 350116e rewritten.
- R3 LSP: branch `worktree-agent-a414fa39c8e133a83` (54c0b72) done, unreviewed. Merge: `Program` gains both
  `resolutions` + `traits_final`; `case Type::Array` in `display_type` (`src/resolution.cpp`); IMPLEMENTATION.md
  "no LSP" lines 45 + 336.

## Next

1. P1b step 7: `docs/architecture/fast-builds.md` "### In-process LLVM (C API)" (lines 154-171) + "## Steps"
   step 7 (line 288): profile `llvm_ir` (WPR / `perf`, 100k project), fix non-printing hotspots, record the
   printing share. Check: `llvm_ir` <= 70 % baseline; snapshot diff 0. One lane.
2. R2 text (std bar applies).
3. R3 step 0 + review / merge editors / LSP (rename script first).

User review: D14 (fast-builds.md "Calls" 14: speed claims quote `c_byptr`, `c` stays band reference); D15
(Calls 15: timings JSON drops runtime cache stages, schema 0.2); D17 (Calls 17: link guard refuses name-surrogate
reparse points only, cloud placeholders allowed).

Cleanup (user OK needed, top-level dirs): `C:\r1c2`, `C:\v1c`, `C:\vrn`, `C:\p1`; WSL `~/crux-rename*`; `build-step9/`.

## Gotchas

- Crew: max 2 builders at once; reviewer / verifier at milestone end. Test tiers: memory `test-tiers`.
- Agents never run `build/cruxc.exe` (locks lead rebuilds); scratch only `C:\repos\tmp\<short>\`.
- 0.3.10 refuses >128-module projects: A/B baselines before step 1b need its caps lifted (PERFORMANCE.md "P1a").
- Stale obj after fail-on-old source swap (older mtime) -> touch + rebuild.
- Stash `659cf830860a62874c3042baff7de083be069f0c` = old text prototype, local only. Never apply unchanged; don't
  reuse its native scalar routines; re-implement `type` alias per amendment.
