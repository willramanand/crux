# R4a+ sparse borrow engine security review 2026-11-21 (step sp8, base main b792be9)

Scope (borrow-sparse.md "Format bump + security" + Steps sp8): the R4a+ engine as an untrusted-input surface:
`src/borrowing.cpp` (sparse driver, region queries, meter + budget), `src/borrow_sparse.hpp` (regions, may-defs),
`src/borrow_view.hpp` (seam, dense oracle), `src/borrow_ssa.*` / `src/borrow_cfg.*` (forest, versions, liveness),
`borrow_undo.hpp`. Trust model as R4a (`2026-11-20-r4a-borrow-security.md`) and H1: source text is untrusted (a
cloned package, an LSP buffer); command line, environment (`CRUX_INTERNAL_*` hooks) and toolchain are trusted.
Threats: crash / stack overflow, unbounded time or memory (DoS), an unsound accept, a debug seam reachable from
source.

| # | Area | Threat | Check | Test | Verdict |
|---|---|---|---|---|---|
| 1 | meter = DoS bound | superlinear bodies spend unbounded CPU | per-body budget min(8e6, max(5.2e6, 32 x bytes)) units (D445, D449), E0002 naming the body; deterministic units | `test_borrow_work_budget` (per-case CPU caps: 10 s, DENSE nested loops 20 s), `test_borrow_work_ceiling` (fast pin, 266 KB body: budget 8000000, units < 1.01 x), `test_borrow_work_ceiling_slow` (1 MB body, same + < 10 s Debug), `borrow_calibrate.py --large` | per-body bound **fixed** at sp8 (D449); per-file total open: `check_borrow_functions` recovers and continues per body, so a file's total = sum of per-body budgets (many ~32 KB bodies each accepted just under the 5.2M floor: ~160 units/byte per file, no total cap; refusals stop at the 32-error limit, accepts do not) -> debt line, HX. Per body: k = 32 alone let a 1.3 MB body refuse after 41M units / 14.2 s, 5 MB 159M / 58.8 s; now 7.4 s / 19.8 s (~10 s of the 5 MB is frontend, debt) |
| 2 | meter coverage | work off the meter defeats #1 | sp7 per-site meter (version updates, edge visits, interval ops, hash-cons nodes, region queries; D440); CROSSCHECK reruns off the meter and undone (borrow_undo) | `test_sparse_crosscheck_meter` (units + budget point equal with the hook on / off), `test_borrow_scaling` (+ slow: CPU ratio <= 6 every shape, D445) | ok; residual: per-unit CPU grows ~4x in bodies with ~10^5 locals (linear setup / cache), debt line |
| 3 | tables bounded | places, loan sets, versions, intervals, regions, may-defs, memo grow past O(source) | every table fills only through charged work, owned by the body's checker and freed with it | `test_borrow_tables_bounded` (tables <= 2 x units, per body, 7 probes) | ok |
| 4 | recursion depth | deep nesting overflows the stack in forest / SSA / region builders | CFG builders follow the AST (recursion per nesting level, bounded by the parser's stack-derived guards, R4a #2); forest / version / region passes run over the built CFG, not the AST (not re-audited function by function here: debt) | `test_borrow_stage_at_depth_limits` (8 MiB stack, every shape accepted or E0002) | ok |
| 5 | soundness | sparse engine misses a fact -> unsound accept | seam grep (sp4), dense oracle (D176) + borrow_diff, CROSSCHECK fast-path == scan, model differential | `test_borrow_seam`, `borrow-diff` / `borrow-diff-slow` (`--oracle`), `borrow-model` + `borrow-model-slow` (unsound 0), libFuzzer `borrowdiff` 57035 runs / 120 s Linux ASan+UBSan, 0 crashes, 0 diffs (sp8) | ok |
| 6 | CROSSCHECK / DENSE / FAULT / LOG seams | a debug seam reachable from source changes a verdict or writes files | read only from the environment (`environment_value`), never from source, manifest or LSP input; FAULT values are fixed names (unknown = off); LOG writes `<dir>/<pid>.jsonl` under the trusted dir | `test_sparse_permit_fold_fault`, `test_sparse_holder_index_fault`, `fuzz-borrowdiff-fault` (each seam shown firing) | ok under the trust model; not compiled out of Release (D450) |
| 7 | crash / internal errors | malformed but parseable input reaches an invariant | `std::logic_error` (irreducible loop, region invariants) -> E9000 diagnostic, never a crash | `fuzz-replay-borrow`, `fuzz-replay-borrowdiff` (fast ctest), libFuzzer borrow 113338 + borrowdiff 57035 runs (120 s each, Linux) | ok: replay 12/12 fast ctests pass (borrowdiff replays 38 seeds), libFuzzer 0 crashes (borrowdiff aborts on any E9000 or verdict diff) |
| 8 | id representation | loan / place / version ids overflow | ids `int` / `uint32_t`, one per source site; a site needs >= 2 bytes and a file < 2^31 bytes | inspection (R4a #5) | ok |

## Notes
- D450 (sp8, builder call): the borrow hooks stay env-gated in Release (Release ctest runs the fault tests, and
  the environment is trusted: anyone who sets it already runs code as the user). Alt: compile them out under
  NDEBUG and skip those tests in Release.
- Fuzz counts (sp8 tip after rebase on main 3257e397): Windows `ctest -R ^fuzz-` 12/12 pass (borrowdiff replays 38 inputs: examples + regressions + text); Linux libFuzzer (`build-linux.sh --fuzz`, ASan + UBSan, 120 s each, seeds = the same 3 dirs, copied corpus): `crux-fuzz-borrow` 113338 runs (cov 29357), `crux-fuzz-borrowdiff` 57035 runs (cov 29615), 0 crashes / leaks / diffs. Short run only; the 600000-run borrowdiff campaign (sp6j) stays HX debt.
