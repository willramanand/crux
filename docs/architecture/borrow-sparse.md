# R4a+ sparse borrow engine

ROADMAP.md:18-20 (lane A, right after R4a.8; lead D142). Data: r4-foundations.md Notes `### a4` (+ a3, a5). Seams cite
main @5142540 (sp1 re-greps: a8 may move lines). Calls D171-D180 (planner defaults, lead-accepted; user may overrule).
One builder per step, <= 2 commits; exit gate G1 G8 G2 G7 per commit, G3 G4 on step tip. Goal: every D106 shape
linear, verdicts equal.

## Problem
- a4 engine (RPO block worklist, CoW State, D105): whiles / seqloops / discards / widematch / borrowers linear
  (0.31-0.81 u/B). Four D106 shapes superlinear, held only by budget (D107) + growth pin `borrow_growth` (D142, D143):
  | shape   | u/B n=15 / 30 / 60 / 120  | Debug us/unit | cause                                                     |
  | nloops2 | 3.5 / 8.7 / 25.7 / 85.1   | 0.13          | dense live sets (head k holds k borrowers) + prune scans  |
  |         |                           |               | every live holder + close -> `outliving_loan` -> `active` |
  | nloops3 | 23.4 / 45.6 / 99.4 / 244  | 0.9           | liveness depth + 2 passes (visits 482 -> 7322) + nested   |
  |         |                           |               | head re-runs carrying n live holders                      |
  | chain   | 49.3 / 175 / 659 / 2515   | 0.6           | lattice height n: n + 1 rounds x n stmts (7883 steps @60) |
  | depth   | 4.5 / 7.6 / 13.5 / 25.2   | -             | one ref carries n per-site loans of `y`: sets size n x n  |
  Target D106: u/B <= 7 (k, D144), 4n / n <= 4.4. Block worklist can't skip unchanged statements -> needs sparse.
- Liveness (a3): chain d60 21174 transfers vs 924 instructions; output dense (`live_before` / `live_after` per AST
  node, crux.hpp:612 / :641 / :652) -> O(n^2) facts on nloops2 by itself.
- Unmetered whole-state walks: `active()` borrowing.cpp:1234 visits every local per access whose root has loans;
  `outliving_loan` :1420 per close of a loaned local; `check_results` :2607 per return. String roots (`Path::root`
  :119, "local:N" :1184) -> string compare / hash per overlap and root lookup.
- Budget fixtures (`budget_cases` test_compiler.py:2464) all are these shapes; live borrowers = 8 n^2 units.
- Must keep (a5-a7): E0202 certain / path message + related note, E0902 site identity (`identities` :732, D145);
  partial moves (`moved_fields`, certain / maybe joins, D146); borrowed `if let` (D147); result summaries
  (`every_result`, `discharge`, `narrow`, `reinstate`, `obligation_prefix`, D148-D150); deferred args, held
  temporaries, `close` shortcut + `CRUX_INTERNAL_CLOSE_CHECK`; returned-borrow origins; one recovery per body (D201).
- Biggest risk: writes through `&mut` already update target local's facts (`reinstate` :1164, called :2134 / :2360)
  -> hidden defs in a sparse engine; one missed -> unsound accept. D174 + sp4 / sp5 / sp6 checks guard it.

## Approach
Same rules, new representation + scheduler. Rule code (`evaluate` / `simple` / `places` ...) keeps its meaning.
1. Interning (sp2): `PlaceId` = root (kind + symbol int) + field-trie node; loans indexed per place node (overlap =
   ancestors + subtree + returned-origin rule of `overlaps` :139). Reference / permit sets hash-consed (`LoanSet` id:
   copy / == O(1), union memoized). Holder index (loan -> holders) + pending-result index replace whole-state walks.
2. Loop forest + versions + liveness (sp3): over a3 `Graph`: loop forest from structured heads (reducible by
   construction), SSA-like versions per local (D173), non-iterative loop-forest liveness (D175) -> per-symbol
   interval list on one linear point order + per prune site a death list; dense prune walks deaths only.
3. Seam (sp4): rule code reaches facts only via a view API (local find / at / set / erase, holders of loan, loans on
   place, pending at point, deferred, held); dense backend = today's State.
4. Sparse propagation (sp5-sp6): facts per version; phis at joins / loop heads; a statement re-runs only when an input
   version changed (min-heap on RPO point); a phi unites only the changed side. Indirect writes (`*r = v`, `&mut` args
   -> `reinstate`, returned-borrow stores, field writes through refs) = may-defs (D174). Local checks (E0201, E0206,
   E0301 overwrite ..) fire during propagation; global queries (`access` conflict, E0204, exit E0301, defer) run after
   the fixpoint in RPO against loan regions = union of live x reaching ranges of holder versions (+ statement-held
   temporaries, deferred pseudo-locals): O(log) point query.
5. Why verdicts hold: transfers monotone, facts only grow -> an intermediate error holds at the fixpoint; dense final
   runs see fixpoint states -> accept / reject identical; code + span identical for one-error bodies (D171). Argued +
   spot-checked, not proven -> sp5 / sp6 prove empirically (differential over suite, model tiers, fuzz).
6. Meter + budget kept (D107), sites remapped, F / k re-derived (sp7). Dense scheduler stays as oracle (D176).

## File map (main @5142540)
- `src/borrowing.cpp`: `Facts` :15, `Path` :118, `overlaps` :139, `Reference` :168, `Value` :202, `unite(Value)` :309,
  `MovedField` :329, `Local` :342, `Locals` :379, `Held` / `Deferred` / `State` :574-638, `unite(State)` :641, `Loan` /
  `Access` :702-715, tables :721-745 (`root_loans` :725, `identities` :732, `root_scopes` :734), `discharge` :1112,
  `reinstate` :1164, `active` :1234, `access` :1268, `conflict` :1310, `borrow` :1322, `prune` :1346, `close` :1366,
  `outliving_loan` :1420, `store` :1431, `places` / `place_paths` :1465 / :1526, `expression` :1748 (prune :1768),
  `evaluate` :1771 (call args + `reinstate` :2134), `simple` :2265 (Assign through refs :2340-2366), `transfer` :2397,
  `branch_if` / `branch_match` :2476 / :2511, `forward` :2547, `check_results` :2607, `run` :2624, `analyse` :2672,
  `check_borrow_functions` :2707.
- `src/borrow_cfg.hpp`: `Instruction` :15, `Graph` :38, `liveness` :51, `Step` :56, `ForwardBlock` :73, `Forward` :99;
  `borrow_cfg.cpp` `liveness` :303 (D141 charge :331). `src/crux.hpp` live sets :612 / :641 / :652 (borrow-only users).
- Tests: test_compiler.py `loan_chain` :2188, `liveness_depth_cases` :2247, `test_liveness_work_linear` :2258,
  `forward_work` :2294, `test_borrower_scans_linear` :2306, probes :2331-2375, `borrow_scaling` / `borrow_growth`
  :2385 / :2397, `test_borrow_scaling(_slow)` :2419 / :2426, `budget_cases` :2464, `test_borrow_work_budget` :2487,
  `test_close_shortcut_holds` :2594; test_borrow_model.py `compile_verdict` :43; fuzz_frontend.cpp stage 3 :80.
- Build: CMakeLists.txt:213 sources (append-only), :404 `borrow-scaling`, :487-492 `borrow-model(-slow)`, :268 fuzz
  replay; scripts/perf_gate.py:59 `borrow_work`.
- New: `src/borrow_place.{hpp,cpp}`, `src/borrow_ssa.{hpp,cpp}`, `src/borrow_view.hpp`, `src/borrow_sparse.{hpp,cpp}`,
  `tests/borrow_shapes.py`, `tests/borrow_diff.py`, `scripts/borrow_bench.py`.

## Calls (planner defaults, lead-accepted; user may overrule)
- D171: verdict equality = per body accept / reject (hard) + code + primary span (hard for one-error bodies) +
  message / related (diffs listed). First error = first raised: propagation order, then RPO check pass; a >= 2-error
  body may name another real error -> Notes with model class. Alt: dense re-run on rejected bodies for the old
  diagnostic (huge superlinear rejects then refuse E0002 instead).
- D172: loan identity stays per (site, place, mut); interning = places + hash-consed sets + per-place index. Merging
  same-place loans into classes is sound but turns join may-conflicts into accepts (verdict change) -> R4a+2. Alt:
  class merge now.
- D173: versions per local root: binding, assignment, field assignment (partial update of the root), move / partial
  move, if-let / arm binding, may-def; deferred action = pseudo-local of its scope; held temporaries + `held_results`
  stay statement-local. Alt: per-field versions.
- D174: indirect may-defs from a flow-insensitive Steensgaard pre-pass (union-find over borrows / reference copies),
  kept only for locals whose type carries tracked facts (`contains_borrow`, Optional tags, `contains_result`, moved
  fields). A may-def on a non-target copies its input -> pre-pass precision changes re-runs, never verdicts. Alt:
  syntactic address-taken set (quadratic on `indirect`); Andersen (cubic worst).
- D175: liveness = loop-forest two-pass on versions (Brandner et al. 2011: backward DAG pass, then head live-in down
  the forest), exact for strict SSA; irreducible CFG impossible (no goto) -> E9000 ICE. Symbol live = some version
  live. Alt: per-variable path exploration (output quadratic on nloops2).
- D176: dense scheduler kept test-only (`CRUX_INTERNAL_BORROW_DENSE=1`) as differential oracle through R4d (closures
  add indirect defs); ctest `borrow-diff` + libFuzzer differential use it; deleted at R4d end (ROADMAP row). Alt:
  delete at sp7.
- D177: budget kept (D107); units = sparse work sites; F / k by the D144 procedure; refusal fixtures = residual
  superlinear shapes, else test-only `CRUX_INTERNAL_BORROW_BUDGET=<units>`; borrow pass Release time on gen 10k / 100k
  <= base x 1.05 paired, else bodies with no loop head stay dense. Alt: delete budget.
- D178: linear gate = all 9 D106 shapes + new `breaks` / `indirect` / `reborrows` / `defers` in `borrow_scaling`
  (u/B <= 7, 4n / n <= 4.4; slow: Release CPU ratio <= 6); `borrow_growth` + D143 ceilings deleted at sp6. Alt: keep
  growth pins as a second guard.
- D179: speed only, no precision change. R4a+2 (model-gated precision): class merge (D172), D149 written-field
  summaries, R13 / R14 two-referent discharge, a7 match through ref param, slow over-strict 48 / imprecise 51. a5
  backlog `resolve_and_typecheck` wide-match quadratic -> P2 (frontend).
- D180: bump = next free patch at merge (D119, after R4a.8's). No cache-key bump (CGU key folds build id,
  build_cache.cpp:149). Timings schema unchanged; `borrow_work` re-recorded at sp2 / sp3 / sp7 (reason per commit);
  hook lines internal.
- D153 (sp1, builder call): the log key is (source BLAKE3, function name, function start byte): a function name
  may repeat in one source (several modules), the start byte makes the key unique per body. Soft / hard split as D171; units never a
  difference (a candidate engine changes them by design), only counted. `borrow_diff --logs A B` compares two log
  directories (full ctest runs with the variable set: it passes through ctest to every compiler call). New fast
  ctest `borrow-harness` (hook, compare rules, shapes + bench, same-compiler diff 0). A body checked under several
  flags (borrow-work scale: accept + E0002) keeps every record; per key the sides compare as multisets of verdicts
  (pid / file order irrelevant, a different repeat count soft, an unmatched verdict hard `missing`). ctest-log mode
  excludes `lsp` + `lsp-bench` (`ctest -L fast -E "^(lsp|lsp-bench)$"`): timing-driven, they analyse different
  document versions per run (base vs base shows ~5-54 missing bodies); the rest: 2 runs, 2652 bodies, 0 diffs.

## Steps
### R4a+ (sp1-sp8; branches `r4ap-<n>-<name>`)
- sp1 [S] Harness, no engine change. `CRUX_INTERNAL_BORROW_LOG=<dir>` in `check_borrow_functions` (:2707): one JSON
  line per body to `<dir>/<pid>.jsonl` (BLAKE3 of source, function, verdict, code, span, message, related, units).
  `tests/borrow_shapes.py`: probe builders moved by script from test_compiler.py (:2188, :2247, :2331-2375, :2464)
  + `breaks` (n refs live in a loop with n `if (c) { break; }`), `indirect` (n `var o: ?i32; let r = &mut o;
  *r = 1;`), `reborrows` (`r_i = &mut *r_{i-1}`), `defers` (n defers holding loans). `tests/borrow_diff.py`:
  `--reference <cruxc>` vs candidate over model fast / slow seeds, seeds.py K / P / R, examples/ + tests/**/*.cx,
  shapes at 15 / 60, budget cases; or two full-ctest logs. Key (hash, function); prints counts + 20 diffs.
  `scripts/borrow_bench.py`: shape x (n, 2n, 4n, 8n) -> units, bytes, u/B, ratio, CPU (Release, host_lease). Base =
  sp1 tip built in `C:\repos\tmp\r4ap\base\` (kept to sp8). Check: base vs base 0 diffs; a2 fail-on-old mutation
  -> diffs > 0 fast tier; bench units = `borrow_growth` values exactly; table in Notes.
- sp2 [O] Interning (D172): `PlaceId`, id-keyed `root_loans` / `root_scopes` / `parameter_roots` / `temporary_*`,
  per-place loan index, `LoanSet`, holder + pending indexes (CoW, metered); `active` / `outliving_loan` /
  `check_results` via indexes. Check: borrow_diff 0 (corpora + ctest logs); model = baseline exact; `depth` /
  `indirect` / `reborrows` pass `borrow_scaling`; rest under D143 pins; perf gate `borrow_work` re-recorded, others
  exact. Stop if depth > 7 u/B -> report data, depth gate moves to sp6. Reviewer high.
- sp3 [O] Loop forest + versions + liveness (D173, D175). Commit 1: forest / dominators / versions / phis / def-use
  from `borrow_cfg::Graph`, new liveness beside old, hook `CRUX_INTERNAL_LIVENESS_DIFF=1` (symbol sets at every
  record site, mismatch -> E9000). Commit 2: hook out; prune walks death lists; AST live sets + worklist `liveness`
  deleted; D141 site -> per interval. Check: hook 0 mismatches on full Win ctest + model slow (Notes, as a3);
  borrow_diff 0; `test_liveness_work_linear` chain `transfers <= 3 x instructions` (RED on base: 21174 > 2772);
  `nloops2` + `breaks` in `borrow_scaling`; `test_borrower_scans_linear` on deaths. Reviewer high.
- sp4 [O] Seam: inventory whole-state uses (`locals()`, `for_each`, `borrowers`, `held`, `deferred`; list in Notes),
  route through `borrow_view.hpp` (dense impl = State). Check: borrow_diff 0; perf gate exact incl. `borrow_work`;
  `test_borrow_seam` (grep: no State member use outside the view impl). Reviewer medium.
- sp5 [O] Sparse shadow (D173, D174): per-version facts, Steensgaard may-defs, def-use worklist, phi difference
  propagation, regions; dense decides. `CRUX_INTERNAL_SPARSE_CROSSCHECK=1`: per forward step, each live local of
  dense State == sparse view (refs of live locals only) else E9000; hook line `sparse-work` (runs, edges, updates,
  may-defs). Check: 0 E9000 on full Win ctest + model fast / slow + borrow_diff corpora; libFuzzer borrow stage with
  crosscheck (a8 run count), 0 crashes; `sparse-work` <= c x size, 4n / n <= 4.4 on every shape. Reviewer high.
- sp6 [O] Switch: sparse decides; global queries post-fixpoint from regions; error path picks the exact loan (min id,
  today's `active` map order) for message, note and E0902 identity; dense behind `CRUX_INTERNAL_BORROW_DENSE=1`
  (D176); borrow_diff `--oracle` (same binary) + ctest `borrow-diff` (fast; slow label = model slow). Check: vs base:
  accept / reject identical everywhere, code + span identical on one-error bodies, rest listed (D171); model =
  baseline exact; all shapes in `borrow_scaling`, `borrow_growth` gone (D178), RED on base (nloops2 / nloops3 /
  chain); libFuzzer differential 0 mismatches; Linux Debug. Reviewer high + verifier if review fixes.
- sp7 [O] Meter + budget + perf (D177): sites = version updates, edge visits, interval ops, hash-cons nodes, region
  queries; recalibrate (S1 probes in `C:\repos\tmp\r4ap\`), borrow-stopgap.md Notes `### R4a+.7` table; refusal
  fixtures replaced; `--borrow-work-scale 0` dropped where bodies fit; perf gate Win + Linux. Check: each refusal
  <= 10 s Debug CPU (D87); slow `borrow-scaling` CPU ratio <= 6 all shapes; paired A/B (A/A) vs base on gen 10k /
  100k borrow ms + RSS <= 1.05x; full Win + Linux Debug. Reviewer high.
- sp8 [S] Phase end: `scripts/phase_end.ps1` (G1-G8 + G3 G4 G10 G5 G6), model slow, borrow-scaling slow, borrow-diff
  slow vs base + oracle, fuzz replay, libFuzzer borrow (a8 count), security review below, IMPLEMENTATION.md engine
  text, fast-builds.md:767 note, ROADMAP ticks + sign-off, bump (D180), STATE.md; delete `C:\repos\tmp\r4ap\`.
  Check: all PASS; reviewer high.

## Verification
- Per step: targeted per edit, fast ctest per commit, full Win Debug on tip; borrow_diff vs base on all corpora + ctest
  logs; model fast 110 / 187 / 3 / 0 / 0, slow 7931 / 11970 / 51 / 48 / 0 exact, seeds RECORDED unchanged (no
  re-record in R4a+). borrow_bench table per step in Notes (units exact; CPU paired, host_lease).
- Cross-checks: liveness diff (sp3), sparse crosscheck (sp5), dense oracle + libFuzzer differential (sp6+).
- Perf gate: other counters exact; `borrow_work` only sp2 / sp3 / sp7; Release A/B only sp7 (perf claim).
- Linux Debug (WSL) at sp6 / sp7 tips + phase end.

## Format bump + security
- Bump: D180. No file format / cache key / diagnostics schema change.
- Security (untrusted source -> compiler DoS), reviewer high sp2 / sp5 / sp6 / sp7 + phase end: every new table
  (places, loan sets, versions, intervals, regions, may-defs, hash-cons memo) O(source), on the meter, freed per body;
  iterative builders (no recursion over nesting; ~700 nesting E0002 unchanged); each new probe at 8n refuses or fits
  <= 10 s Debug (test); libFuzzer borrow + differential. Each mitigation -> named test in Notes.

## Risks
- Seam leak / missed indirect def -> sparse misses a fact -> unsound. sp4 grep test, sp5 crosscheck, fuzz
  differential, model unsound 0. R4d closures must extend D174 (note in r4-foundations d-steps).
- Region vs prune granularity (sub-expression prune :1768, held temporaries) -> in-statement drift; crosscheck + span diff.
- First-error drift (D171) on tests pinning multi-error bodies -> listed, never silently re-recorded.
- Small-body constant factor / RSS -> sp7 A/B; fallback D177 (loop-free bodies dense).
- A shape stays superlinear after its step -> report data, gate moves to the next step, never loosened.

## Notes (filled per step)
### sp1 (branch `r4ap-1-harness`; nits 522e7fe, harness 55a82a9)
- Hook: `CRUX_INTERNAL_BORROW_LOG=<dir>` -> `<dir>/<pid>.jsonl`, one line per body in `check_borrow_functions` (normal
  and `Stop` paths): source BLAKE3, function, start, verdict, code, span, message, related, units. Log key is
  (hash, function, start), not (hash, function): same-named bodies (methods, impls) collide on the name (D153).
- Shapes: builders moved by script (`tests/borrow_shapes.py`), `test_compiler.py` calls `shapes.X`; new `breaks`,
  `indirect`, `reborrows`, `defers`. `scaling_probes(n)` = 14 shapes. No test value or pin changed; ctest
  `borrow-harness` added (fast ctest 38 -> 39).
- Corpora: fast 411 programs / 2168 bodies; slow 20111 programs / 127377 bodies (accept 112524, reject 14853).
- Checks: base vs base fast 0 hard / 0 soft, 0 unit diffs; slow 0 hard / 0 soft, 0 unit diffs. a2 fail-on-old
  mutation (E0202 related set) vs base, fast: hard 32 (code 4, span 19, verdict 9), soft 16, units differ 28 -> > 0.
  Bench units == `scaling_units` (what `borrow_scaling` / `borrow_growth` read): 56 rows, 0 mismatches.
- Base = sp1 tip 55a82a9 Debug build (its `REV.txt` names 2291c06, the pre-amend sha; the amend changed only
  `tests/borrow_diff.py` + `tests/test_borrow_harness.py`, so the binary is the tip's) in `C:\repos\tmp\r4ap\base\` (`cruxc.exe`, `crux.exe`), kept to sp8.
- Bench (base, units exact; CPU columns via `borrow_bench.py --cpu` under host lease, not recorded at sp1):

| shape | n | units n / 2n / 4n / 8n | u/B n / 2n / 4n / 8n | 4n/n |
|---|---|---|---|---|
| whiles | 2 | 57 / 103 / 195 / 379 | 0.10 / 0.17 / 0.29 / 0.49 | 3.42 |
| seqloops | 50 | 1754 / 3504 / 7004 / 14004 | 0.83 / 0.83 / 0.81 / 0.80 | 3.99 |
| discards | 3 | 31 / 52 / 94 / 178 | 0.05 / 0.08 / 0.13 / 0.20 | 3.03 |
| widematch | 200 | 2410 / 4810 / 9610 / 19210 | 0.43 / 0.42 / 0.42 / 0.40 | 3.99 |
| borrowers | 200 | 3208 / 6408 / 12808 / 25608 | 0.51 / 0.50 / 0.50 / 0.49 | 3.99 |
| partialmoves | 200 | 3006 / 6006 / 12006 / 24006 | 0.17 / 0.17 / 0.17 / 0.16 | 3.99 |
| nloops2 | 15 | 3539 / 17649 / 104594 / 702384 | 3.48 / 8.67 / 25.66 / 85.08 | 29.55 |
| nloops3 | 15 | 17917 / 65732 / 277462 / 1354322 | 23.36 / 45.58 / 99.38 / 243.80 | 15.49 |
| chain | 15 | 27575 / 174050 / 1229075 / 9222425 | 49.33 / 175.10 / 659.38 / 2514.98 | 44.57 |
| depth | 15 | 2938 / 8998 / 30568 / 111508 | 4.52 / 7.56 / 13.47 / 25.17 | 10.40 |
| breaks | 15 | 2536 / 9316 / 35701 / 139771 | 3.09 / 5.87 / 11.46 / 22.49 | 14.08 |
| indirect | 50 | 802 / 1602 / 3202 / 6402 | 0.31 / 0.31 / 0.30 / 0.29 | 3.99 |
| reborrows | 50 | 309 / 609 / 1209 / 2409 | 0.19 / 0.19 / 0.19 / 0.18 | 3.91 |
| defers | 50 | 208 / 408 / 808 / 1608 | 0.24 / 0.24 / 0.25 / 0.25 | 3.88 |

- Findings: `breaks` is superlinear on base (4n/n 14.08, u/B 22.49 at 8n) -> joins nloops2 / nloops3 / chain / depth as
  an sp3 target (its `borrow_scaling` gate lands with sp3, as the Steps line says). `indirect`, `reborrows`, `defers`
  are already linear on base (4n/n <= 4), so sp2 passing them is a no-regression guard, not a RED-on-base check.
  Gate placement unchanged.
- Also: R4a.8 review nits carried in 522e7fe (unite comment merge, `move_field` `replaces` charge, audit + D151 text,
  `test_project.py`).
