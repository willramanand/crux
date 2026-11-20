# R4a borrow engine security review 2026-11-20 (step a8, base 5142540)

Scope (r4-foundations.md `### R4a` a8 + "Format bump + security"): the borrow engine as an untrusted-input surface:
`src/borrow_cfg.*` (CFG + liveness worklist, a3), `src/borrowing.cpp` (forward loan worklist, CoW State, result
summaries, partial moves, results through owners / refs: a4-a7). Trust model: source text is untrusted (a cloned
package, an LSP buffer); the command line, environment (`CRUX_INTERNAL_*` hooks) and toolchain are trusted. Threats:
a crash or stack overflow, unbounded time / memory, an unsound accept. Verdicts must stay deterministic (the work
budget compares host-independent units).

RED = the row's check disabled or the old code, the named test run: it must fail.

| # | Area | Threat | Check | Test | RED | Verdict |
|---|---|---|---|---|---|---|
| 1 | partial-move bookkeeping (a6) | n moved fields x n accesses: every access scanned every moved field (a field-name string per entry), E0205 + reinitialise scans per assignment, all off the meter: 2000 fields ~10 s Debug, 4000 51 s, units linear (budget blind) | **fixed**: sorted list -> one binary search per prefix length, range erase; shifted entries on insert / erase charged (reverse-order moves -> E0002 at 4000 fields in ~1 s); equal-list joins update flags in place | `test_partial_move_bookkeeping_bounded` (2000 fields < 4 s CPU, reverse 4000 -> E0002 "work budget" < 10 s, reverse 400 accepted), probe `partialmoves` in `test_borrow_scaling` (units) + slow tier (CPU ratio <= 6) | old cruxc (5142540): 2000-field probe exceeds the 20 s invoke timeout; slow tier times out at 4000 | fixed |
| 2 | recursion depth | deep nesting overflows the stack in the CFG build / liveness / loan walk | parser depth guards (stack-derived, `stack.cpp`: 192 KiB / nesting level, 256 KiB / expression level, measured over parse, check, borrow, lower) bound every borrow recursion | `test_borrow_stage_at_depth_limits` (if / while / expression / result shapes with loans at every level, depths 10-30 on the 8 MiB stack: accepted or E0002, both seen); `test_nesting_and_malformed_smoke`; probe: at 256 MiB the limit is 680 levels, all six shapes accepted at 680 in <= 0.9 s Debug | inspection: the guard is shared with earlier stages (turning it off overflows the parser first) | ok |
| 3 | work budget | superlinear shapes (D142 chain / nloops2 / nloops3 / depth, borrower scans 8 n^2) spend unbounded time | per-body budget max(5.2e6, 7 x bytes) units (S2, D144), E0002 naming the function; deterministic | `test_borrow_work_budget`, `test_borrow_scaling` (+ slow; `borrow_growth` ceilings, D143), perf-gate `borrow_work` | S2 (borrow-stopgap.md): budget off -> refusal tests hang to the timeout | ok |
| 4 | meter coverage | work done off the meter defeats #3 | every State copy, unite, leaf compare, summary, prune, close and statement visit charges (a4 Notes); #1 added the moved-field shifts | #1, #3 | #1 is the RED for a site that was off the meter | ok; residual: a CoW leaf copy on write (`Locals::at`) is uncharged, but each copied leaf is united (charged by its facts) at the next join, so it is at most a constant factor (probe: 1000 moved fields x 1000 written branches = 2.0M units, 1.4 s Debug; refused at 2000) |
| 5 | id / count representation | loan ids (`int`), returned-borrow origins | E0002 at 2^31 - 1 loans, 2^62 origins | unreachable from source: a loan needs >= 2 source bytes and a file is < 2^31 bytes (`source_size_representation_limit`), one id per borrow site (loops reuse it) | inspection | ok |
| 6 | result positions | 2^depth result positions in nested aggregates | one summary per result-bearing type (D105); positions bounded by value storage (1 MiB, E0002) | `test_result_projection_budget` (8192 positions tracked, 2^17 -> E0002) | a4 | ok |
| 7 | soundness | an unsound accept (use after move, conflicting access, dangling ref, dropped result) | independent Python model (D108) differential on generated programs | `borrow-model` fast (300 seeds) + `borrow-model-slow` (20k): unsound 0 at a8 (slow: agree 7931 / 11970, imprecise 51, over-strict 48 = a7); seeds K / P / R recorded | a2: `access` ignoring exclusive loans -> fast unsound 7 | ok |
| 8 | close shortcut (a4) | the `loaned` shortcut in `close()` skips an escaping loan | full E0204 scan behind the hook `CRUX_INTERNAL_CLOSE_CHECK=1` (skipped loan -> E9000) | `test_close_shortcut_holds` (10 scope shapes) | a4: shortcut forced on + store's escape check off -> fails | ok |
| 9 | crash / internal errors | malformed but parseable input reaches an internal invariant | `std::logic_error` / `out_of_range` in the engine become E9000 diagnostics (main.cpp catch), never a crash; fuzzing | `fuzz-replay-borrow` (examples + regressions, fast ctest); libFuzzer `crux-fuzz-borrow` by run count (D151) | n/a (search, not a check) | 600000 runs, 0 findings (cov 23372) |
| 10 | E0902 conservatism | a limitation silently accepting | every unproven pattern is E0902 `unsupported` (results through multi-target refs, loop-carried reborrow identity, retained loans into owning temporaries, partial moves through refs / owners) | `test_result_indirection_rejections` (pins the shared message), `test_partial_move_rejections`, `test_conflict_messages` | a5 / a6 / a7 RED rows | ok |

## Notes
- libFuzzer (row 9): see r4-foundations.md Notes `### a8` for the run count, seeds and result.
- Out of scope, carried (ROADMAP R4 "Hardening debt (R4a phase end)"): `resolve_and_typecheck` quadratic on wide
  matches and wide structs (struct literal init and field access by name: 4000 -> 16000 fields 76 -> 972 ms
  and 251 -> 2696 ms Release; checker, not the borrow engine); D142 superlinear shapes -> R4a+ sparse engine.
