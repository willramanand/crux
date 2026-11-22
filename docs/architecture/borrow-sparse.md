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
- D154 (sp2, builder call): holder index = `State::borrowers` (CoW id set, superset of the locals holding a
  reference) + `State::pending` (superset of the locals with pending results), not a loan -> holders map: `active`
  walks holders, a per-loan reverse map would need a CoW update per reference copy. The place index keeps loan
  counts per place-trie node (all / exclusive, subtree, returned-origin children) only, as `access`'s exact "no
  overlapping loan" early exit; the conflict walk stays `active - permits` in loan-id order (verdict + first-error
  order unchanged). Pool meter: a memo miss = 1 unit (it adds one memo entry + at most one node; hits are O(1) and
  reached only from a charged miss or caller), a leaf = 1 + its items' words; branch nodes uncharged (one per miss).
  Alt: charge every probe + node (reborrows 4n / n 4.49 > 4.4: log-depth inserts into growing permit sets).
- D155 (sp3, builder call): liveness = per-symbol backward search over blocks from uses to defs, plus D175's loop
  shortcut (a head reached live with no def in its loop -> whole loop one interval, inner blocks not visited), not
  the literal Brandner two-pass (its head live-in sets are per loop x symbol: chain quadratic). Point order = forest
  layout (each loop contiguous), point entry+1+i = after instruction i (the a3 record semantics). Versions: whole-
  symbol defs only (Kill, arm bindings); D173 partial / move / may-defs land in sp5. Deaths per target block of a
  branching block's edge, plus per-loop `full` lists (symbols live through the loop) named by the loop's exits, so a
  loop with k exits and m such symbols is k + m entries; prune walks a block's rows + `touched` (reads / stores since
  the last prune) and filters by `live`. Dominators: one RPO pass over earlier preds (reducible) with Myers jump
  pointers for the LCA (walk-up was n x n on n returns / breaks; binary lifting cost log n units per block). Liveness
  charges its passes / tables (`liveness-work units`); retain / store now charge one unit per reference (a chain
  copies n references per store, unmetered before: cubic CPU under quadratic units once a3's charges were gone).
- D156 (sp4, builder call): the seam = `borrow_view::Dense<Traits>` in `src/borrow_view.hpp`, State's fields as its
  private members; borrowing.cpp has `using State = borrow_view::Dense<StateTraits>` (element types, meter,
  value-level joins `join_local` / `join_deferred`). Compiler enforces the seam (private), the grep test guards it.
  Named mutators (`set_local`, `local_mut`, `erase_local`, `add_borrower`, `drop_borrowers`, `hold`, `defer`, ...)
  are the def sites sp5 hooks. Alt: abstract base / virtual view (indirect call per access on the hot path).
- D157 (sp5 slice 1, builder call): shadow versions = per (forward block run, out edge, symbol written), the
  symbols the seam mutators report (`Traits::wrote`), not borrow_ssa's static instruction versions (whole-symbol
  Kill / arm defs only, D155); entry phis join the predecessors' reaching versions in predecessor order (dense
  join order, loop heads previous phi first). Crosscheck runs after each step with a record point (Enter = Before,
  Simple / Prune = After), live locals only, written-in-block locals skipped (their version is that state).
  Shadow off the meter (`MeterPause`). Alt: static statement-level versions now (needs D173 partial / move /
  may-def defs in borrow_ssa first = slice 2).
- D158: sp5 slice 2 version maps = persistent 16-way trie per block entry / out edge (path copy per def, leaves
  shared); an entry phi starts from the first reachable operand and joins only identity-differing leaves; a def
  equal to its phi / previous def keeps that leaf. Delta re-join (diff operand then vs now) tried: worse (nloops3
  11.4 vs 9.2), dropped. chain / nloops3 / breaks stay quadratic: r_k's loan set gains one loan per iteration
  (k changes each, n^2 total) -> no version scheme over explicit loan sets is linear there; slice 3 = loan regions
  (subset edges r_k >= r_{k-1}, sets materialized only at queries). Alt: hash-consed Local leaves (identity ==
  value), same asymptotics.
- D159 (sp5 slice 3, builder call): a version = (local minus references, loan region). Region = base (dense set)
  or phi node per (block, symbol) with subset edges (loop head: keeps every operand ever seen, = dense
  `unite(entry, joined)`; other blocks: this run's operands). Whole-local `x = y` gives x y's region (hint
  `copied`, checked: x's set after the store == y's set before the right side, `snapshot` taken before y's read
  can drop it). Dead drops (`died`) and erasures keep the old version (no path reads it before a new def).
  Regions hold the fixpoint early (a chain's r_k region reaches every loan in round 1), so per-step checks
  compare the non-reference facts only and `verify` after the fixpoint compares every block entry's live locals
  incl. materialized references. Entry phis re-join only symbols an operand changed since the block's last run
  (same reachable edges). Alt: per-step reference checks (impossible with regions mid-iteration).
- D181 (gate fix, builder call): `test_borrow_work_budget` nested-loops case CPU cap 15 s (other cases keep 10 s)
  until sp7 recalibrates forward units. Debug, alone, paired: sp3 7.11-8.80 / 735f079 7.12-9.17 / main f4d38c7
  7.61-8.81 s (sp1 / sp2 refuse the sp3-enlarged 480-level shape in ~0.7 s: cheap a3 liveness units); no
  regression after sp3, shadow already behind `CRUX_INTERNAL_SPARSE_CROSSCHECK`. Lifted (scale 0) 8.2 s vs refused
  7.1 s: refusal lands near the floor F, ~1.1 us / unit. Inside G3 it measures 11.9-12.8 s (contention). D87
  (refusal <= 10 s Debug CPU) holds alone. Alt: shrink the shape (must stay over F, so CPU barely moves).
- D182 (sp6c, lead call): sparse engine decides accept / reject; a rejected body is replayed with the dense engine,
  whose first error is the diagnostic (exact diagnostics: D161 phase 1 meets rest-fact errors before dense's
  P2-class first on multi-error bodies). Not replayed: E0002 (own refusal; replay doubles the largest bodies' cost),
  E9000, an error in another source. Dense accepts a sparse reject -> sparse diagnostics kept (oracle hard verdict).
  Sparse's own first error stays observable: borrow log `replay` {code, span, units, us}; `borrow_diff` `info:` line
  counts replays + "sparse first error differs" (informational, neither hard nor soft). Revisit at sp6j flip
  (debt). Alts: soft `order` class in `--oracle` (loosens D171); D161 alt P1 silent (still not dense order).
- D183 (sp6c review fix, builder call): `CRUX_INTERNAL_BORROW_SPARSE_FAULT=replay` = the `=1` fault (E9000 on
  every body analyse() accepted) but `check_body` replays it dense like a real reject, so a harness test reaches
  the "dense accepts a sparse reject -> sparse diagnostics kept" branch. Test-only hook. Alt: a new fault code
  (needs a diagnostic index entry for a test hook).
- D184 (sp6d review carry, builder call): the D182 replay continues the sparse run's meter (one budget per body);
  a replay that runs out keeps the sparse diagnostics (reject either way, sparse error real) instead of E0002.
  Alt: replay gets its own budget (2x worst case) or raises E0002 (loses the real error).
- D400 (sp6d2, builder call): the D187 canonical points are not charged on their own: each block's instructions
  are scanned at most twice (purity prefix, whole-block purity, memoized chase), bounded by the instructions +
  blocks liveness already charges; the A-split second full table skips its row charge. Keeps forward-work units
  == sp6d slice 1 (0 diffs gate). Alt: charge 1 per chased block / scanned instruction (units shift, re-record).
- D401 (sp6d3, builder call): A (D186) widened to every loan root the checker takes implicitly: projected
  assignment targets (owner-handle reservation), `Index` bases (held while the index runs), reference parameters
  (reborrows through signature loans). The plan's A gave 45 misses on the fast corpus (all reran dense, verdicts
  unchanged); now 0. Signature loans themselves + global roots skip the guard. Alt: keep plan A, accept the
  dense reruns (no sp6d4 gain on those bodies).
- D402 (sp6d3, builder call): the D186 mask is a thread-local flag set for the sparse run (RAII in `run()`), read
  by StateTraits::masked(); the mask's index lookups are uncharged (only on locals with references; units ==
  the sp6d2 tip). Alt: an engine bit per state (bigger copy / ==) or charge 1 per lookup (units shift).
- D403 (sp6d4 review carry, builder call): the D188 dense rerun after an A miss gets the full per-body budget
  once (fresh meter); D184's shared meter stays for the D182 replay. A miss is the engine's fault, not the body's:
  a body dense alone accepts is never refused (old: spurious E0002 near budget). Total <= 2 budgets; the log
  sums both runs. Alt: shared meter (D184; total <= 1 budget, spurious E0002).
- D404 (sp6d4 slice 2, builder call): `prune` visit skips a stale holder (sparse, outside A, not in the
  holder index): nothing to drop, as after the old clear. One uncharged index `contains` per visited holder
  with references (O(trie depth), like the D402 mask lookups). Alt: clear stale refs on the next visit
  (unshares the trie, loses part of the breaks gain) or charge 1 per lookup (units shift).
- D405 (sp6d5, builder call): the exit memo serves the sparse engine only; dense (clears each dead holder) and an
  operand prune (`prune_log` lists its drops per id) keep the per-id walk of full_plain(h). D(h, c) joins the
  prune's `dropped` set (one index minus, as before; a separate minus per exit cost nloops2 +0.2% units), and an
  empty full_plain(h) makes no entry (miss = max(ids, 1) units otherwise). Alt: memo in dense too (DENSE units
  != sp6base) or a minus per exit.
- D406 (sp6e slices, builder call): slice e2 makes RefSet a region handle before keyed joins (e3), so its `==` =
  same handle or equal materialized sets (charged); unnormalized pair unions would churn loop-head handles and the
  fixpoint would not converge. e3 drops it (handle `==` only, I1). Alt: land e2 + e3 as one slice (> 1 h).
- D407 (sp6e2, builder call): a phi-free region (base, or union of phi-free ones) keeps its loans (`fixed`, set
  when made: never changes), so materialize of it is O(1) and uncharged (like an eager set copy); a walk charges
  1 per region visited and stops at fixed ones. Union of two fixed sides where one holds the other's loans = that
  side (memo entry, 1 unit, `aliases` in footprint): loop-head joins of unchanged sets make no region. Measured
  first without it: chain(15) units 8950 -> 319391, (30) 33402 -> 5943267 (DAG re-walk per Def / `==`). Phis
  (e3) stay walked. Alt: plan text as written (uncached walk, chain x35-x180) or base(merged) per join (= eager).
- D408 (sp6e3, builder call): materialize of a region under a phi is memoized per table version (bumped whenever a
  phi's subs change; hit = 1 unit, entries <= regions, in `footprint`); a non-head phi whose run operands equal its
  subs is left as is (no charge, no bump). Without it keyed joins walked the phi DAG per Def / Check site: depth(8n)
  43159 -> 2448563, nloops3(8n) 428918 -> 2767959, chain(8n) 918471 -> 1312150. Global version = coarse (one
  growth anywhere drops every entry): depth / nloops3 still above sp6e2 (slice 2: per-region / SCC-local
  invalidation). Alt: walk uncached (as above) or incremental per-phi loan sets with super edges (exact replace
  needs un-propagation; D186 masking can shrink operands).
- D409 (sp6e3 slice 2, lead call): "dense E0002 budget refusal -> sparse accept" is an engine-cost difference,
  not a verdict bug: `borrow_diff` counts it as class `expected budget` (printed, neither hard nor soft), only
  when the reference's diagnostic is E0002; a body only the candidate checked in that file joins it (the
  reference's check stopped). Sparse E0002 -> dense accept stays hard. Deviation from the call's "grow the budget
  corpus case": 1920 links refuse under both (sparse 240: 186K units, 960: 2.5M, 1920: over 5.2M), but the
  sp5 Shadow (DENSE + CROSSCHECK, inherited by borrow_diff's reference side) takes > 90 s per run on 960 /
  1920 (per-step compare O(locals)), timing out borrow-diff / borrow-harness under CROSSCHECK; the chain
  stays 240 (expected class), the budget path stays exercised under both engines by `nested loops` +
  `live borrowers` (both refuse). Alt: keep it hard and re-record the corpus per engine (sp7).
- D410 (sp6e3 slice 2, lead call; sp6e5's crosscheck part pulled in): under SPARSE, CROSSCHECK is oracle-first:
  `forward` runs the dense engine first in the same checker (eager copy of the start state, shared loans /
  identities so loan ids match; counters, diagnostics, move / use facts restored; on the meter with the body's
  budget, units taken back), then the sparse fixpoint compares each block both reached: same live entry locals
  (record point as `shadow_verify`), references materialized. Dense reject / budget / A miss -> no oracle. The
  sp5 Shadow (per-step compare, broke on in-place keyed phis) runs only in a dense body (DENSE / default +
  CROSSCHECK; not in the oracle pass, where its unmetered cost made the budget cases > 5 min). The slice-1
  RefSet invariant check walks to the first loan (`Regions::holds_loans`, positive results cached) instead of a
  full `peek` per `==` (budget nested loops SPARSE + CROSSCHECK > 300 s -> 18 s; plain SPARSE 9.7 s). Open:
  oracle_verify materializes every live entry local uncached by SCC (nloops3(120) 2.5 -> 19.6 s; fine at
  the corpus' n <= 60; slice 3's SCC memo serves it). The place index (access() skip filter) is restored to
  before the oracle pass; an oracle loan re-enters it when the sparse pass first takes it (`oracle_indexed`),
  so CROSSCHECK units stay within a few % below plain SPARSE (tables the oracle already interned: nloops3(30)
  38815 vs 39097, chain(60) 18259 vs 19453; without the restore nloops3(30) 39097 -> 163482 and near-budget bodies hit
  E0002 only under CROSSCHECK). An A miss in the oracle pass is rethrown after the restore, its units kept as
  the D403 partial (check_body reruns dense; a sparse pass over the oracle's partial state broke a vector
  index). Alt: separate checker (loan ids differ: canonical loan compare) or P2-only shadow compare.
- D411 (sp6e3 slice 3, builder call; replaces D408's global version): (a) n-ary non-head joins: `forward`
  brackets a block's entry join with `Regions::begin_join` / `end_join`; a non-head phi gathers every
  predecessor pair's operands (`pending`) and takes them once at end_join (no replace + regrow per pair).
  (b) SCC memo: materialize of an unmemoized region runs Tarjan over the unmemoized regions under it (fixed /
  valid-memo regions are leaves) and memoizes every member of each finished SCC with the SCC's loans
  (members of a loop's phi cycle hold each other's loans); a walk memoized only its root before (depth(8n)
  hits 14880 + walks 14640 = n^2). (c) A phi change walks super edges (`supers`, kept on mutable regions;
  stale after a replace = over-invalidation only) up, dropping the entries above and charging 1 per region
  marked; it stops at a region `unseen` since its last mark (every memo entry above it was made by a walk
  through it, which clears the flag). (d) A valid memo hit is uncharged, like a fixed set (D407: O(1)
  lookup + set copy). Measured per step (8n): (a) alone 0 change on the probes (no >= 3-pred non-head
  block in them); + (b)(c) depth 72099 -> 57722, nloops3 922921 -> 318423, chain 56876 -> 42314; + (d)
  depth 42963, nloops3 325318, chain 34689 (4n/n 4.57: the rest is per-reference store / retain units,
  sp6e4, regions are linear there: 965 of 34185 units at 120). Alt: keep hits charged (depth 57722 =
  +34% vs sp6e2) or SCC condensation kept incrementally (merge on back edges).
- D412 (sp6e3 slice 3 review, builder call): (a) `walk` (peek / fixed) leaves `unseen` alone: only
  the SCC memo makes entries, so an off-meter CROSSCHECK peek no longer re-arms a change walk (units
  equal with / without it). (b) `changed` drops every memo entry of its walk first and charges the
  marked count once at the end: a budget throw leaves no valid stale entry. (c) super edges dedup per
  (super, sub) pair (set `linked_`); each entry pairs with a sub edge charged when made, so no extra
  unit. Alt: charge per mark inside the walk after the drop (same units, throw mid-walk = rest
  unmarked but their entries still valid -> stale).
- D413 (sp6e4, builder call; D165 built): under SPARSE `retain` holds one `Held` per value, 1 unit,
  with a trimmed copy of the value (RefSet handle + absences + tags + terminal: what
  `certain_reference` reads); `active` reads its references and computes `certain` there (only a
  lone reference can be certain). DENSE / default keep one Held per reference (forward-work equal).
  The nested-loops budget case (480 levels) now fits the sparse budget too: D409 expected class,
  test_borrow_work_budget accepts it under SPARSE. Alt: hold the handle only + a per-ref certain
  bitmap made at retain (keeps the per-ref work this removes).
- D414 (sp6f1, builder call; §6 H side): under SPARSE phase 2 `access` / `outliving_loan` ask the H query
  (`active_h`): per holder the permit union of its region, memoized per handle and valid while the
  region's `generation` (bumped by every `changed` mark, D411) is unchanged; no `certain` set. An access
  hit replays `access_explicit` (today's explicit `active` + certain) on the same step state: the step
  state is still in hand at the check, so the replay needs no saved step-start state; it raises the exact
  dense diagnostic or E9000. Close E0204 needs no wording -> H `all` directly, no replay. CROSSCHECK: H ==
  explicit `all` per query. Alt: §6's saved step-start state + step re-run (needed once a query runs
  after rule code has mutated the state, e.g. store summaries in sp6f2).
- D415 (sp6f2, builder call; §6 store summaries): the escape summary (deepest root scope, temporary
  resource / root flags) is memoized per region handle, valid while its `generation` and a checker
  `scope_version` (bumped when `root_scopes` / the temporary sets change) are unchanged; a miss
  materializes through `Regions::closure` (the D411 iterative Tarjan SCC memo) and scans once, so no
  second SCC pass. Store / match / defer checks run before rule code mutates the state and the value is
  still in hand -> replay = the per-reference scan on it (no saved step-start state, D414 Alt not needed);
  raising nothing = E9000. CROSSCHECK: summary == per-reference scan per query. Alt: a frozen summary pass
  over the region graph at P2 start (needs root scopes frozen too; summaries recomputed per stale P2).
- D416 (sp6g2b, builder call; C holders): the region -> holders index is filled off the meter (as the
  `add_borrower` / `touch` holder index the same writes feed: O(1) per already-charged write), pairs in
  `footprint` (tables bound sees them). Charging 1 unit per new pair cost chain / depth / nloops3 8n
  +1.7-2.7% (over the +1% slice bound) for no query change. Alt: charge it (honest O(writes) term).
- D417 (sp6g3, builder call; CLOSE_CHECK hook): the no-loan shortcut's hook scan skips a loan whose
  root local closed earlier (not in the state, not closing now: an escape the store rejects in the
  same pass) and is off the meter (the old scan charged 1 per loan through `outliving_loan`, which
  also ran close C + crosscheck). H's real close scan is unchanged (it can meet such a loan only with
  a loaned closing local, which needs an escaping store in that scope, raised first). Alt: filter
  dead roots in H too (H == C then holds even under FAULT=close shapes); kept as the hook-only fix.
- D418 (sp6g3b, builder call; dovetail): "interleaved step for step" is built as turns under a
  doubling per-attempt cap (H then C, cap 16, 32, ...; `dovetail_limit` + `DovetailCap` thrown from
  `charge`), so a query costs <= ~4x the cheaper side + the first cap, not a coroutine pair. A cut
  attempt's units stay charged (honest work) and its answer is dropped; H / C are pure but for memo /
  index fills that stay valid when cut. First cap 16 (64: nloops2 4n/n 4.57, 16: 4.34; others equal).
  Reborrows' dead listed holder keys are not pruned: H decides there now (4n/n 4.02), and a per-state
  prune of the shared index is unsound across states (another path may still hold the region). Alt:
  cap 64 / per-side budgets carried across queries; prune at a join point where every state is known.
- D419 (sp6h, builder call; static defs): M of a step also holds the pointee closure of a borrowed
  match scrutinee and of a reference-typed if-let condition (binding `ok(n)` through `&r` writes the
  referent's slots; seeds R3 / R12 raised the hook without it). Carry: memo / index fills made under
  `MeterPause` (and by CROSSCHECK reruns / the oracle pass) are undone at scope exit by a journal
  (`borrow_undo.hpp`), so a later charged query never finds a free hit; a nested dovetail caps at
  min(own, outer) and rethrows the outer cut. Alt: charge paused fills (meter then differs from the
  plain run anyway); M as a full Steensgaard pointee closure of every operand (bigger rows, same hook).
- D420 (sp6i, builder call; tables test): `test_borrow_tables_bounded` checks the sparse run's
  `tables >= pools + regions` from one run (`sparse-work pools=`, CROSSCHECK only, so forward-work
  lines are unchanged), not `>= dense tables + regions`: sparse pools need not contain dense's
  (sp6g3b dovetail; nloops2(30) 500 < 464 + 90). No size bound changed (tables <= 2 x units holds).
  Alt: print pools on forward-work (every forward-work diff vs older binaries changes).
- D421 (sp6i slice 2, builder call; tables test): `test_borrow_tables_bounded` bounds the sparse
  run's tables by 4 x the dense run's on the same body (measured 1.08-2.98 on indirect / reborrows /
  nloops2 / borrowers; nloops3(30) before shared phis 7.27), replacing slice 1's `tables >= pools +
  regions` (true by construction). Alt: an absolute per-shape budget.
- D422 (sp6i slice 2, builder call; share): owner(s, h) = link_top(h) when h's loop holds as many
  static defs of s as h's top-level loop, else h; link(h) = h's normal exit runs straight (one
  successor per block, blocks of the parent only) to the parent's only latch. Guard per join: the
  head's entry edge brings the owner's phi or the owner's entry handle. Anticipation: per symbol
  and top-level loop, the owner of the innermost loop holding all its defs makes the phi on its
  first run (also when nothing inner shares). Static defs = sp6h rows (reads count as defs:
  conservative, fewer shares). Forest built only for >= 2 loop heads, charged blocks + preds +
  def entries. Alt: owners by a per-symbol virtual tree (shares across partial-def loops too).
- D423 (sp6i slice 2, builder call): under the sparse engine `Locals::merge` keeps an equal leaf's
  node (charged as `equal` charges a leaf), so loop states keep sharing nodes and head joins
  visit only changed locals (nloops3 joins were n^2 before). Dense / default untouched. Alt:
  compare at the persistent-node level only (no change: nodes diverge after the first join).
- D424 (sp6j slice 1, builder call; fuzz differential): `set_borrow_engine_for_testing` (crux.hpp,
  thread-local override over the env choice) + fuzz stage 5 `crux-fuzz-borrowdiff`: each input
  through the frontend twice (sparse, then dense), crash on a different borrow diagnostic list
  (code + primary span start) or E9000 on either side; E0002 on either side skipped (D169).
  `run-libfuzzer.sh N borrowdiff <seeds>`; ctest `fuzz-replay-borrowdiff` + `fuzz-borrowdiff-fault`.
  Alt: CROSSCHECK under the borrow stage (state compare, not verdict).
- D425 (sp6j slice 1, builder call): `test_borrower_scans_linear` keeps the dense prune constants
  (3 / 5 per n) under DENSE=1; the sparse default (index-only prune) scans live_borrowers 8 per n
  (1998 / 7998, ratio 4.0), gated at ratio <= 4.4 + 2 x the dense constant until sp6k / sp7.
  Alt: pin the test to DENSE=1 only.
- D426 (sp6j slice 2, builder call): the counters that outlive the sp5 shadow move to the
  `forward-work` line (`static_defs` (0 without CROSSCHECK), `pools`, `dovetail_h` / `_c` /
  `_cut_units`, reset per printed body, `shared_joins`); `sparse-work` is gone with the shadow's
  own counters (runs / edges / updates / may_defs / checks) and the D174 may_defs stat. The
  shadow-only tests go too (regions_linear, may_defs, off_by_default); CROSSCHECK on the sparse
  default = the D410 oracle pass + the consistency hooks. Alt: keep `sparse-work` as an alias.
- D427 (sp6k, builder call; lane B D547 gap): `view.bytes()` (the checker's Cast from StringView to
  Slice<u8>) takes a shared loan on one interned global root `static text` (no link name has a
  space): dense + sparse share `evaluate`, so both engines see it. Program lifetime -> the return
  check (`verify_return` + the escape summary's `foreign`) skips that root; writes stay E0104 in
  the checker; local views keep their own loans. Sound only while every StringView is a static
  literal (D544: the type carries no borrow facts); a non-static view (String::as_view) must give
  the type borrow facts and narrow this rule. Alt: a dedicated Root kind (more code, same effect).
- D428 (sp6k, builder call; D178 not fully met): breaks / defers / depth join `borrow_scaling`;
  nloops2 + chain (still superlinear) and nloops3 (7.06 u/B > k 7) keep `borrow_growth`, re-pinned
  at 1.5 x the sparse u/B (fast 6 / 11 / 10 at 60, slow 7 / 11 / 11 at 120); fix or recalibrate
  k at sp7. Alt: raise k (loosening, refused) or delete the pins (no guard).
- D429 (sp7 D427 audit, builder call; soundness): the static-text root is keyed on the operand's
  ORIGIN, not the StringView type: only a text-literal operand (`"x".bytes()`) gets it. Any other
  view place (bound local, parameter, `*r`, temporary) borrows that place (scoped like `&v`, so a
  returned `v.bytes()` is E0204 even for `let v = "abc"`); a non-place view (`g().bytes()`) is E0902
  "bind the view first". Lane B (utf8::view over borrowed bytes) must still give the view itself
  borrow facts: the view local's loan does not tie it to the bytes it was made from, so lane B
  tests `var a: u8[3] = ...; let v = utf8::view(a.slice(0, 3)); a[0] = 5; discard v.byte_len();`
  -> E0202 and `return utf8::view(local)` -> E0204. Alt: track literal-only locals (accept
  `let v = "abc"; return v.bytes();`; more code, precision only).
- D430 (sp7 slice 2, builder call; precision, D429 alt taken): an immutable `let` bound directly to
  a text literal keeps the literal origin (`literal_views`, recorded at the binding; `let` is never
  reassigned and takes no `&mut`), so `let v = "abc"; return v.bytes();` accepts; `var`, parameters,
  `*r` and temporaries keep D429. Parens are a flag on the literal node, so `("abc").bytes()` was
  already static. Alt: keep D429 strict (E0204, precision loss).
- D440 (sp7 slice 3, builder call; meter): per-site split = a thread-local "current site" set by
  a scope guard at function entry (innermost wins), not a site argument at each of the ~70 charge
  calls: version = store / store_value / retain / prune / close / move_field; edge = State unite,
  entry `==`, liveness build; interval = active_c / conflicting / outliving_c / index_bases; region
  = permits_of / escape_* / c_holders / held_now / live_c / share forest; rest = other. Hash-cons
  = node count (id + loan pools), not units (interning charges nothing). Alt: tag every call.
- D441 (sp7 slice 3, lead / user; closed by D445 at slice 3c): legit corpus u/B rose 0.276 (R4a.5) -> 1.47
  (gen 100k, 5347703 units / 3628455 B, sparse engine) -> the D52 rule gives k = 16 x 1.47 = 24,
  while borrow_scaling gates u/B <= 7 (D144) and nloops3 sits at 7.07. Default when 3b starts: keep
  the scaling ceiling a linearity check, re-derive k by D52 on the full legit corpus (mix 100 KB /
  1 MB too), move nloops3 into borrow_scaling at the new ceiling. Alt: cut legit units first.
- D431 (sp7 slice 4, planner default; meter): cut-attempt clamp. `charge` past an attempt's
  `dovetail_limit` (<= budget) books exactly the limit and throws DovetailCap, so a cut attempt
  pays its cap, not its whole lump; `dovetail` computes `own = start + cap < outer limit` before
  each attempt and rethrows a cap it does not own. Alt: split every lump into per-step charges
  (6 sites).
- D432 (sp7 slice 4, planner default; perf): region fold. `closure` -> one generic Tarjan
  `fold<V>` shared by `materialize`, `escape_of` and `permits_of` misses (memo per visited region,
  `unseen` cleared so generations keep bumping). Alt: one walker per summary.
- D433 (sp7 slice 4, planner default; perf): loan-liveness seam (HeldPool + held_ / dirty_ +
  aggregate query) = follow-up sp7e, only if the `repoint` probe is still superlinear after D432.
  Alt: build it now.
- D442 (sp7 slice 4, builder call; harness): `repoint(n)` lives in borrow_shapes as its own
  function, not in `scaling_probes` (adding it there changes borrow-diff shapes / model counts and
  the bench SIZES tables); measured only, D433 trigger. test_sparse_dovetail pins cut units = 176
  (sum of caps), not the design's 2*16. Alt: probe in scaling_probes + re-pin model counts.
- D443 (sp7 slice 4b, builder call; gate): the design's chain `pools 4n/n <= 4.4` gate is not
  added: pools grow n log n (4.90 at 30 -> 120, 5.46 at 60 -> 240) from materialize's prefix
  LoanSets, not from the fold (units linear: 3.84). Recorded in Notes; the pools gate moves to
  slice 3b (or a pools-side fix). Alt: gate at the measured ratio (4.9).
- D444 (sp7 slice 3b, builder call; gate, D441 default part 1): `borrow_scaling`'s u/B ceiling is a
  per-call linearity bound (default 7 = D144 k), decoupled from the budget's k; nloops3 joins the
  D106 gate at ceiling 8 (1.13 x its 7.1 u/B at 120), `borrow_growth` deleted (no users left). k / F
  recal on the legit corpus stays the D441 call (slice 3c). Alt: wait for the new k, gate at k.
- D445 (sp7 slice 3c, builder call; budget, closes D441): k = 7 -> 32 by D52 on the full legit corpus (max
  u/B 1.966 lowering_mix 100 KB; gen 100k 1.47), F stays 5.2e6 (largest legit body 3227 units; only live
  borrowers refuses, 1.7 s Debug). Table: borrow-stopgap.md Notes `### R4a+.7`. Slow borrow-scaling gets a ratio
  <= 6 on every shape: process CPU, or the borrow pass's own `reference_loans` time for widematch /
  partialmoves (whole compile resolve-dominated). Alt: keep k = 7 (D52 rule broken: legit 1.97 x 16 > 7).
- D446 (sp7 slice 3c, builder call; tests): budget_cases' nested loops (157988 units) becomes an accept pin
  under SPARSE (refusal under DENSE), D181 cap dropped; scale 0 dropped where the body fits (4097-param
  forward 208965, accepted 260-chain 41131). Alt: grow the fixture until it refuses (impossible: linear, u/B 7
  < k).
- D447 (sp7 slice 3c, builder call; pin): 580 defer x 580 if stays E0002 at the plain default (defers x joins
  quadratic, 5.76M lifted; dense ~3.4M accepted), accepted at scale 2; pinned without hooks. Alt: make the
  defer-join cost linear first (R4b+ debt).
- D448 (sp7 slice 3c, builder call; gate, D443 follow-up): no cheap pools fix (pools = id / loan / place
  Patricia nodes of materialize's prefix sets, path-shared already); gate chain pools 60 -> 240 at an
  n log n bound (4.4 x log2(240) / log2(60) = 5.89; measured 5.46). Alt: intern prefix sets (rework), or 4.4.
- D449 (sp8, builder call; budget, sp7g review DoS should): the per-body budget is min(C, max(F, k x bytes)) with
  ceiling C = 8e6 units, so a large superlinear body no longer scales its refusal work with its size (k = 32:
  live borrowers 1.3 MB refused at 41M units in 14.2 s Debug CPU, 5 MB at 159M in 58.8 s). With C: 330 KB
  3.6 s, 1.3 MB 7.4 s, 5 MB 19.8 s total of which ~10 s is the frontend (lex + parse + typecheck of 5 MB,
  measured on a linear twin; out of the borrow budget's reach -> hardening-debt). A unit costs more CPU in a body
  with ~10^5 locals (0.36 -> ~1.3 us), hence 8M not 16M (16M: 1.3 MB 8.4 s). Legit corpus: largest body 3227
  units (F / it = 1611x); a body at the corpus's 1.97 u/B keeps 2x headroom up to ~2 MB. `--borrow-work-scale`
  still multiplies the capped value. Tests: `test_borrow_work_ceiling` (fast pin, 266 KB body: budget
  8000000, units < 1.01 x it) + `test_borrow_work_ceiling_slow` (1 MB body, same + < 10 s; borrow-scaling ctest). Alt: C = F (k dead), or C = 16M.
- D450 (sp8, builder call; security): borrow hooks (DENSE, CROSSCHECK, FAULT, LOG, CLOSE_CHECK, LIVENESS_WORK)
  stay env-gated in Release: env is trusted (R4a / H1 trust model), no source / manifest / LSP path reaches
  them, Release ctest runs the fault tests. Alt: compile out under NDEBUG, skip those tests in Release.
- D451 (sp8, builder call; perf gate, lead / user review): A/B vs base borrow ms Debug 1.63x (10k) / 1.49x (100k),
  peak commit 1.09x / 0.97x, gate 1.05x missed; R4a+ phase end proceeds with the miss recorded and a perf carry
  (Release A/B vs a Release base first, then D177 fallback or setup cost). Alt: hold R4a+ open (blocks R4c c2).
- D452 (perf carry slice 1, builder call; D177 fallback): a body of <= 2048 source bytes is checked by the dense
  engine (the D176 oracle) in the shipped default; the sparse engine keeps every larger body. Profile (Release,
  gen 10k, 361 bodies, ~1 KB each): sparse forward 16.5 ms = 2x dense (phase 2 re-runs every block) on bodies
  where linearity buys nothing. Dense on a small body is bounded by its size + the same budget; a dense E0002
  reruns the body sparse on a fresh budget (total <= 2 budgets). Off under CROSSCHECK / SPARSE_FAULT / a forced
  engine; `CRUX_INTERNAL_BORROW_SMALL=<bytes>` (0 = off). Tests pin the sparse engine (test_compiler.py,
  test_borrow_harness.py default SMALL=0; borrow_diff --oracle candidate SMALL=0) + SmallBodyTests cover the
  default. perf-gate borrow_work 524746 -> 384329 (cold), 524764 -> 384341 (one-body). Alt: loop-free-only
  cutoff (65 / 361 gen bodies, ~1.3 ms of 14 ms gap), cutoff 4096 (all gen bodies; same time), no fallback.
- D453 (perf carry, lead / user review): after D452 Release borrow ms 1.47x (10k) / 1.37x (100k) vs base, Debug
  1.14x / 1.00x; gate 1.05x still missed in Release. Residual = per-body setup the tip pays on both engines
  (richer liveness, checker tables): slice 2. Alt: accept the residual (whole cold build CPU is dominated by
  frontend / codegen; borrow = ~3-4% of it) and start R4c c2.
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

### sp2 (branch `r4ap-2-intern`)
- Code: `src/borrow_place.hpp/.cpp` (new): `SetPool` = hash-consed big-endian Patricia sets (Okasaki-Gill), interned
  nodes in a deque (stable refs while recursion interns), memoized union / difference; `Root` = interned place root
  (symbol << 2 | local / parameter / global, globals by link name); `PlaceIndex` = per-root field trie with loan counts.
  `borrowing.cpp`: `IdSet` (permits, borrowers, pending, holders) + `LoanSet` (`Value.references`) over per-body pools
  (BorrowChecker members, installed thread-local by an RAII guard in `run()`); root-keyed `root_scopes` /
  `parameter_roots` / `temporary_*`; `root_loans` -> `place_index`; `active` -> `Live{all, certain}` from holders;
  `access` = index early exit, then `all.minus(permits)` ascending; `outliving_loan` / `check_results` / `close` /
  `prune` / `reinstate` / `store` via the indexes. `CRUX_INTERNAL_CLOSE_CHECK=1` also verifies both holder supersets
  (walks every local; ICE on a miss). D154 above.
- Checks: borrow_diff vs base: fast 2168 bodies, slow 127377: hard 0, soft 3 (message: the E0002 text quotes the
  units, `budget/nested-loops` 5200001 -> 5200003, `budget/live-borrowers` 5201504 -> 5200192, `budget/loan-chain`
  5200105 -> 5200036; refusals unchanged); fast with `CRUX_INTERNAL_CLOSE_CHECK=1` the same; ctest logs (fast, no lsp)
  2653 bodies hard 0 / soft 0. Model fast 110 / 187 / 3 / 0 / 0, slow 7931 / 11970 / 51 / 48 / 0 (exact). `borrow_scaling` gains depth 15 /
  indirect 50 / reborrows 50 (slow: 30 / 200 / 200); depth left `borrow_growth`. Perf gate: only `borrow_work`
  changed, 98507 -> 141483 (cold), 98511 -> 141489 (one-body), Windows re-recorded (Linux at the next G4 run).
- Security: `test_borrow_tables_bounded`: forward-work `tables` (pool nodes + memo entries + place-index nodes) <= 2 x
  units on 6 shapes (metered -> O(source) under the budget); `g` after 8 other bodies about its own size (per-body
  tables; shared static pools fail it: 2169 vs 836 x 2 = 1672). 8n rows below <= 2.4 s Debug CPU (chain 120).
- Bench (sp2, units exact; base table in sp1):

| shape | n | units n / 2n / 4n / 8n | u/B n / 2n / 4n / 8n | 4n/n |
|---|---|---|---|---|
| whiles | 2 | 65 / 111 / 203 / 387 | 0.11 / 0.18 / 0.30 / 0.50 | 3.12 |
| seqloops | 50 | 2108 / 4208 / 8408 / 16808 | 0.99 / 1.00 / 0.97 / 0.96 | 3.99 |
| discards | 3 | 38 / 62 / 110 / 206 | 0.06 / 0.09 / 0.15 / 0.23 | 2.89 |
| widematch | 200 | 3015 / 6015 / 12015 / 24015 | 0.54 / 0.53 / 0.52 / 0.50 | 3.99 |
| borrowers | 200 | 5213 / 10413 / 20813 / 41613 | 0.82 / 0.82 / 0.81 / 0.80 | 3.99 |
| partialmoves | 200 | 4210 / 8410 / 16810 / 33610 | 0.24 / 0.24 / 0.23 / 0.23 | 3.99 |
| nloops2 | 15 | 3884 / 18602 / 107484 / 711939 | 3.82 / 9.14 / 26.37 / 86.23 | 27.67 |
| nloops3 | 15 | 13818 / 52654 / 232277 / 1188253 | 18.02 / 36.51 / 83.19 / 213.91 | 16.81 |
| chain | 15 | 18497 / 110552 / 758305 / 5609919 | 33.09 / 111.22 / 406.82 / 1529.84 | 41.00 |
| depth | 15 | 1602 / 3196 / 6414 / 12910 | 2.46 / 2.69 / 2.83 / 2.91 | 4.00 |
| breaks | 15 | 3366 / 12338 / 47164 / 184346 | 4.10 / 7.78 / 15.14 / 29.66 | 14.01 |
| indirect | 50 | 1554 / 3104 / 6204 / 12404 | 0.60 / 0.60 / 0.57 / 0.56 | 3.99 |
| reborrows | 50 | 1047 / 2130 / 4346 / 8878 | 0.66 / 0.68 / 0.67 / 0.68 | 4.15 |
| defers | 50 | 620 / 1220 / 2420 / 4820 | 0.71 / 0.73 / 0.74 / 0.74 | 3.90 |

- Findings: depth linear (u/B at 60 13.47 -> 2.83). nloops3 / chain fell (99 -> 83, 659 -> 407 at 60); nloops2 +3 %
  (25.66 -> 26.37) and breaks +32 % (11.46 -> 15.14), both sp3 targets (their loop re-runs grow with the fact sets
  the pools now meter per leaf); linear shapes' constant up 1.2-1.6x (pool leaves + misses on the meter), all far
  under 7 u/B; sp7 recalibrates. indirect / reborrows were linear on base: no-regression guards.

### sp3 (branch `r4ap-3-liveness`; d9c1422 sparse liveness + diff hook, befd1ec prune on deaths)
- Code: `src/borrow_ssa.hpp/.cpp` (new): loop forest (union-find, heads by decreasing index, `preds[0]` = entry
  edge, entry absorbed -> irreducible ICE), forest layout (loops contiguous), points, record maps (last write per
  AST node, block-index order, instructions reversed = a3 record order), per-symbol liveness search + loop shortcut
  -> merged intervals, death rows per target block + per-loop `full` lists / exit rows, dominators (RPO + jump
  pointers), pruned phis (IDF where live-in), dom-tree renaming (def-use), `check()` (deaths complete per edge, use /
  phi-operand dominance, phis only where live). Everything iterative, CSR by counting placement, charged.
  `borrowing.cpp`: `compute_liveness` builds `borrow_cfg::Graph` + `Liveness`; prune walks `for_each_death(point)` +
  `State::touched` (place_paths reads, store / field-write holders; joined by unite, ignored by `==`), `none` point =
  old every-holder rule; CLOSE_CHECK adds `check()` + a dead-holder scan. a3 worklist (`borrow_cfg` liveness /
  transfer) + `Expr::live_after` / `Stmt::live_before|after` / `MatchArm::live_before` deleted. D155 above.
- Checks: hook (`CRUX_INTERNAL_LIVENESS_DIFF=1`, commit 1) full Win ctest 0 E9000 (only hook failure: conformance
  `many_returns` E0002 from the n x n walk-up dominators under the hook's charge -> jump pointers); model slow under
  the hook pass, baseline exact. borrow_diff vs base: fast 2167 bodies, slow 127376: hard 0, soft 2 (E0002 message
  units: loan-chain 5200007 -> 5200052, live-borrowers 5201504 -> 5200003). `test_liveness_work_linear` chain
  transfers <= 3 x size (base 21174 > 2772: RED). `test_borrower_scans_linear` + live_borrowers (sp1 base 437500 at
  250; now 999 / 3999 at 250 / 1000). Perf gate: only `borrow_work`, 141483 -> 377764 (cold), 141489 -> 377776
  (one-body), Windows re-recorded (Linux at the next G4 run). gen 10k: liveness = 62 % of borrow units (3.8 / IR
  instruction; per-point death rows were 5.8 -> per block).
- Review round 1 (prune equivalence; the hook above compares live sets only, borrow_diff missed both): two
  false rejects vs base, both "holder kept too long". (1) `if let` body: the forward graph emits no Enter for
  the body block, but a3 keys the then-edge deaths (and a `break`'s loop-exit lists) to Before(body):
  `branch_if` now prunes there after the payload store (one charge, like an Enter). (2) right operand of `&&` /
  `||` / `??`: no block in the a3 graph, so no edge-death row at the join; `unite` restores the left state's
  holders the operand's prune had dropped. `prune_log` records the drops during the operand, they join the
  state's `touched`, the prune after the operator re-checks them (live check, so only the dead go).
  Regression: `test_if_let_edge_deaths`, `test_short_circuit_deaths` (accept, plain + CLOSE_CHECK) and both
  lists in `test_close_shortcut_holds`; all RED on cc9a6fb (E0202, E9000 "prune kept a dead holder").
  Evidence with CRUX_INTERNAL_CLOSE_CHECK=1 on the fixed tip: full Win ctest 0 "prune kept a dead holder" / liveness
  E9000 (borrow-model fast + slow pass baseline exact, borrow-harness, lsp, loop-rounds pass); conformance run
  test by test 228 tests, 0 E9000 (fails only: `test_borrow_scaling` depth and `test_borrow_work_budget` loan chain
  CPU, both hook cost, plus `test_package_integrity` 94972 != 94940, fails without the hook too: a package byte-size
  manifest, no borrow code involved); borrow_diff base vs tip (candidate env CLOSE_CHECK=1) fast 2167 bodies, slow
  127376: hard 0, soft 3 (E0002 message units), no exit outside {0, 1}. Dynamic only: a prune point missing from
  the forward pass shows as a kept dead holder under the hook, not statically.
- Meter hole found: store / retain visit every reference of a value, uncharged. a3's liveness units had hidden it;
  without them the loan chain was cubic CPU under quadratic units (240 links: 1.0M units, 10 s Debug, accepted;
  400: 40 s). Now one unit per reference: 240 links 10.5M lifted, refused at the default in ~3 s. Budget fixtures
  re-sized (comments say why): loan chain 160 -> 240, nested loops 240 -> 480 levels (~7 s Debug to refuse: its
  forward units cost ~2 us Debug each, sp7 recalibrates), floor fixtures nested borrows 260 / 240 -> live borrowers
  820 / 720 (nested borrows 300 now 196K units).
- Bench (sp3, units; base table in sp1):

| shape | n | units n / 2n / 4n / 8n | u/B n / 2n / 4n / 8n | 4n/n |
|---|---|---|---|---|
| whiles | 2 | 204 / 340 / 612 / 1156 | 0.35 / 0.55 / 0.91 / 1.50 | 3.00 |
| seqloops | 50 | 5898 / 11748 / 23448 / 46848 | 2.77 / 2.78 / 2.72 / 2.69 | 3.98 |
| discards | 3 | 138 / 189 / 291 / 495 | 0.23 / 0.29 / 0.39 / 0.55 | 2.11 |
| widematch | 200 | 10881 / 21681 / 43281 / 86481 | 1.96 / 1.91 / 1.89 / 1.80 | 3.98 |
| borrowers | 200 | 15665 / 31265 / 62465 / 124865 | 2.47 / 2.45 / 2.44 / 2.41 | 3.99 |
| partialmoves | 200 | 13262 / 26462 / 52862 / 105662 | 0.76 / 0.74 / 0.74 / 0.71 | 3.99 |
| nloops2 | 15 | 2810 / 6298 / 15345 / 41630 | 2.77 / 3.09 / 3.76 / 5.04 | 5.46 |
| nloops3 | 15 | 11315 / 34451 / 116524 / 423800 | 14.75 / 23.89 / 41.73 / 76.29 | 10.30 |
| chain | 15 | 9830 / 42422 / 230342 / 1475861 | 17.58 / 42.68 / 123.57 / 402.47 | 23.43 |
| depth | 15 | 3201 / 6535 / 13908 / 31414 | 4.92 / 5.49 / 6.13 / 7.09 | 4.34 |
| breaks | 15 | 3384 / 8959 / 26987 / 90279 | 4.12 / 5.65 / 8.66 / 14.52 | 7.97 |
| indirect | 50 | 4044 / 8044 / 16044 / 32044 | 1.56 / 1.55 / 1.49 / 1.46 | 3.97 |
| reborrows | 50 | 2211 / 4394 / 8810 / 17742 | 1.39 / 1.40 / 1.37 / 1.36 | 3.98 |
| defers | 50 | 1494 / 2894 / 5694 / 11294 | 1.71 / 1.73 / 1.74 / 1.74 | 3.81 |

- Findings: prune is linear (death lists): nloops2 107484 -> 15345 at 60, breaks 47164 -> 26987, chain 758305 ->
  230342, nloops3 232277 -> 116524. Not linear yet, gate moved (Risks: "gate moves to the next step, never
  loosened") to sp6 with D143-style pins 1.5 x sp3 u/B: nloops2 (`active` visits every live holder per access, n x n
  with n nested holders), breaks (n exits each clear n dead holders and join them: dense per-block state), depth slow
  tier (r holds one reference per level's loan; the new per-reference charge meters that n x n work, Debug wall
  120 / 240 / 480 = 0.06 / 0.15 / 0.40 s; fast tier 15 -> 60 still passes, 4.34). Linear shapes' constant up 2-3x
  (liveness tables + per-reference charges), all <= 2.8 u/B. Under CLOSE_CHECK the units include hook work (depth
  scaling fails there: test hook only, no gate runs it).

### sp4 (branch `r4ap-4-seam`)
- Code: `src/borrow_view.hpp` (new, D156): `Dense<Traits>` = the old State (fields private, CoW copy charge, `==`,
  `unite` with Traits joins). borrowing.cpp: `StateTraits` + `using State`; every rule access rewritten by script
  (`locals().find` -> `local`, `.at` -> `local_mut` / `local_at`, field reads -> getters, writes -> named mutators).
  Same calls in the same order -> same charges.
- Whole-state inventory (what sp5 must answer beyond per-local facts):
  - `active` (loan checks): `borrowers()` walk + `deferred()` args + `held()` prefix; CLOSE_CHECK
    `for_each_local` (holder-index cover scan, hook only).
  - `prune`: `borrowers()` (none point) or death rows + `touched()`; `drop_borrowers`.
  - `close`: `drop_deferred_if`, `erase_local`, `borrowers()` / `pending()` membership, `clear_held`.
  - `check_results` (exits): `held_results()`, `pending()` walk; hook `for_each_local` (pending-index cover).
  - Statement stack: `held()` / `hold` / `truncate_held` / `set_held` / `held_results` in expression, branches,
    `&&` / `||` / `??`, calls (argument_start), defers.
  - Per-path flags: `reachable()` / `set_reachable`; joins `unite`, fixpoint `==`.
- Checks: `test_borrow_seam` (borrow-harness: no State member pattern in borrowing.cpp, members private in the
  view). borrow_diff vs base fast: 2167 bodies, hard 0, soft 2 = sp3's two E0002 message units (5200052 /
  5200003, unchanged). Perf gate Windows exact (`borrow_work` = sp3 pin).

### sp5 (branch `r4ap-5-shadow`; slices 1-6, done)
- Code: `src/borrow_sparse.hpp` (new): `Shadow<State, Local, Join>` = per-block entry phis + per (block, out edge)
  defs, `borrow_sparse::writes()` thread-local log fed by `Dense::set_local` / `local_mut` / `erase_local`
  (`Traits::wrote`). borrowing.cpp: `forward` builds the shadow under `CRUX_INTERNAL_SPARSE_CROSSCHECK=1`
  (`enter` before each transfer, `finish` after), `shadow_check` per step, `MeterPause` keeps units / budget
  untouched, `sparse-work` line (runs, edges, updates, may_defs = 0 this slice, checks) beside `forward-work`.
  D157 above.
- Checks (fast mode): fast ctest with the crosscheck on: 46 tests, 0 E9000 (borrow-model fast inside). borrow_diff
  fast vs base (candidate env crosscheck): 2167 bodies, hard 0, soft 2 (the sp3 E0002 message units). Tip vs tip
  with the hook: units differ in 0. `ShadowTests` (borrow-harness): samples + all 14 shapes at 3 agree, no E9000.
- sparse-work (runs + edges + updates) n = 15 / 60, ratio: whiles 137 / 542 3.96, widematch 3.92, depth 3.97,
  one-block shapes constant; seqloops 12.39, borrowers 13.76, nloops2 13.31, nloops3 13.04, chain 12.25, breaks
  13.86 (each block run joins every dense local: slice 2 difference propagation).
- Slice 2 (branch `r4ap-5b-shadow`, D158): `Facts<Local>` persistent trie + `diff` in borrow_sparse.hpp; `enter`
  merges identity-differing leaves only, `finish` reuses phi / previous-def leaves. ShadowTests now sum `checks=`
  (> 0 per shape). sparse-work n = 15 / 60: whiles 3.93, seqloops 3.94 (was 12.39), widematch 3.92, borrowers
  3.88 (13.76), nloops2 4.00 (13.31), depth 3.93, one-block shapes 1.00; nloops3 9.22 (13.04), chain 12.88
  (12.25), breaks 13.79 (13.86) = loan-set growth (D158). Checks: fast ctest with crosscheck 46/46, 0 E9000; borrow_diff fast
  vs base (candidate crosscheck): 2167 bodies, hard 0, soft 2 (sp3 E0002 message units).
- Slice 3 (branch `r4ap-5c-regions`, D159): `Shadow<State, Ops>` with `Region` / `Fact` in borrow_sparse.hpp,
  write log (symbol, source / -2 snapshot / -3 died); borrowing.cpp `SparseOps`, `copy_source` / `copy_hint` in
  `Stmt::Assign`, `died` in the dead-reference drop, `shadow_verify` after the worklist. Cleanups: `Facts::find`
  shared by get / leaf, `enter` lost its unused State param. sparse-work n = 15 / 60: chain 262 / 982 3.75 (was
  12.88), breaks 99 / 369 3.73 (13.79), borrowers 3.74, nloops2 3.95, whiles / seqloops / widematch / depth
  3.93-3.94, one-block shapes 1.00; nloops3 3167 / 46412 14.65 (9.22: n nested heads each re-join the n - j
  symbols their inner loops define = n^2/2 phis, dead versions kept now differ per head). Checks: fast ctest with crosscheck 46/46, 0 E9000; borrow_diff
  fast vs base (candidate crosscheck): 2167 bodies, hard 0, soft 2 (budget message units); ShadowTests incl.
  `test_regions_linear` (chain / breaks <= 4.4) + `parameter` sample (initial versions keep references).
- Slice 4 (branch `r4ap-5d-maydefs`): slice 3 review nits only. Dead per-block `sparse_work` copy dropped;
  `finish` evaluates `keeps(phi)` once; non-head phi region among its own operands (flowed back round a loop)
  now grows its subs instead of replacing them (own = own + rest; a replace drops the old operands' loans).
  Other in-place subs rewrites safe: dense monotone -> a run's operands cover every earlier run's, regions read
  only at the fixpoint. Dynamic phi collapse tried + dropped: at a re-run head, take an operand version whose
  phi region already holds every other joined region as itself or a direct sub (nloops3: head j's back-edge
  r_k = head j+1's phi, whose preheader sub is head j's version). Collapses fire, work does not fall (nloops3
  3167 / 46412 -> 4261 / 64246, 15.08): every block re-run still sees ~n changed symbols (n = 8: 7-9 per run
  of every body block), because each (head, symbol) version changes at least once as rounds discover the phis
  (pre-only leaf -> phi / collapsed leaf) = n^2/2 transitions under any forward-discovered scheme. Minimal and
  pruned SSA also hold n^2/2 phis here (r_k live + defined under every head j <= k). Linear needs versions
  fixed before the worklist: static placement over the loop forest where a head whose preheader version flows
  into the inner head's phi shares that phi (one region per (symbol, outermost such loop)) = slice 5.
  sparse-work n = 15 / 60 unchanged from slice 3 (nloops3 3167 / 46412 14.65, rest <= 3.95). Checks: fast ctest
  with crosscheck 47/47, 0 E9000; borrow_diff fast vs base (candidate crosscheck): 2167 bodies, hard 0, soft 2
  (budget message units); ShadowTests 3/3 incl. `test_regions_linear`.
- Slice 5 (branch `r4ap-5e-static`, docs only; lead rule: miss -> numbers + cause + debt, on to sp6): static
  versions not built in the step's box, nloops3 stays 14.65. Breakdown n = 15 / 60 (runs, edges, updates):
  149 / 599, 191 / 776 (both linear, ~10n / 13n), updates 2827 / 45037 (quadratic) = the (head, symbol) leaf
  transitions slice 4 named. Cause = two missing pieces, neither in the tree today:
  (1) a static def set on the Forward graph: borrow_ssa's versions live on `borrow_cfg::Graph` (private,
  whole-symbol Kill / arm defs only, D155), the shadow sees only `Forward` blocks + the dynamic write log, so a
  loop head's first run cannot know which symbols its loop will define (anticipated phi = the only way the
  leaf never changes; O(symbols) total if only the outermost owning head creates it, inner heads inherit it
  by identity through the preheader);
  (2) the exactness condition for sharing. Inner phi = outer phi + inner back edges, so sharing is exact only
  if the inner head's version reaches an outer latch unkilled. Counterexample to naive sharing:
  `while (c) { discard s; while (c) { s = &a; } discard s; s = &b; }`: inner {pre, b, a}, dense outer
  {pre, b}; a shared region over-approximates the outer head -> verify E9000 (and an unsound reject once
  sparse decides, sp6). `discard s` is a use, not a kill (`Stmt::Discard` only evaluates `s`): the sets
  hold because the read after the inner loop keeps s live at the inner head (without it every path from
  the inner head redefines s first -> s dead there, both versions pruned, no mismatch).
  Breaks carry body versions that bypass the inner head; a `return` after the inner loop makes the outer
  latch unreachable from it. Condition to build: share (s, outer L) with inner head h only when every def of s
  in L lies inside h's loop and h's exit reaches every latch of L without a def of s (per-symbol reach over
  the loop forest, charged as `sparse-work`).
  Steensgaard may-defs (D174) not built either (may_defs = 0): own short slice. Shape there: union-find over
  `&x` / reference copies / reference-typed subexpressions per body, `*r = v` / `r.f = v` may-define pts(r);
  crosscheck per Assign step = written - (symbols named in the statement) - died subset of pts(root) else
  E9000. Both open lines: hardening-debt.md Borrow (lane A).
- Slice 6 (branch `r4ap-5f-maydefs`, D174 built): `MayDefs` in borrowing.cpp (built with the shadow): two-level
  Steensgaard union-find per body, field-insensitive (struct / array / owner payload = its local's storage),
  class -> pointee class; `&x`, reference copies, bindings, `if let` / match binds unify; a call conflates its
  arguments with their pointees (returned borrows, `&mut` argument writes). An Assign through a reference
  (`*r = v`, member / index of a reference base) records its place's slot class; `may_defs` += that class's
  local count. Check per Assign: each dense write minus named symbols minus died lies in storage reachable
  (pointee closure) from some symbol the statement names, else E9000 `sparse may-defs miss`. Deviation from
  the slice 5 shape: closure of every named symbol, not pts(root) only (a right side `f(&mut *q)` writes
  pts(q)). The shadow already takes these writes as defs from the dense log; sp6 (sparse decides) places them
  from the slot class instead. Refs to reference-containing storage are E0902 today, so may-defs only carry
  Optional / result / moved-field facts. Check failing on a stub (`reaches` always false) shown by hand
  (sample `g` -> E9000). sparse-work n = 15 / 60 unchanged (nloops3 14.65, rest <= 3.95); may_defs:
  indirect 15 / 60, reborrows 1 / 1, other shapes 0. Checker temporaries (`Expr::Temporary`) count as named:
  the first crosscheck run missed them (conformance-smoke `test_aggregate_scratch_reuse`, rvalue receivers /
  scrutinees). Checks: fast ctest with crosscheck 48/48 after that fix, 0 E9000; borrow_diff fast vs base
  (candidate crosscheck): 2167 bodies, hard 0, soft 2 (budget message units); ShadowTests incl.
  `test_may_defs` (m / w = 2, d = 0).

### sp6 engine design (planner 2026-11-21; replaces Approach §4 driver text + Steps sp6 line)
Blocked because sp5 shadow only observes: every def comes from dense `outs[i]` (`Shadow::finish` borrow_sparse.hpp:274),
no transfer, no queries. A version-driven transfer = rule code (`evaluate` :2365 / `simple` :2871 + ~32 whole-state
sites) rewritten as 2nd checker -> D160 instead: **region-dense**. Keep `forward` :3284 worklist, Dense State
(borrow_view.hpp), rule code. Change what State holds + when checks run.
1. Symbolic refs: `Value.references` :367 LoanSet -> `RefSet` = handle into per-body `Regions` (borrow_sparse.hpp; moved
   from Shadow `Region` :157, `phi` :373, `materialize` :447). null = empty; base = hash-consed by LoanSet id; union =
   memo per pair (in-statement); phi = mutable, keyed (join block | share owner, slot), slot = symbol | (defer site, arg).
   Copy = handle copy -> chain `r_k = r_{k-1}` shares, head phi gains subs in place -> entry identity stable, 2 runs.
2. Keyed joins: `Locals::merge` :738 passes id; `StateTraits::join_local` :822 + `join_deferred` :789 -> `Regions::phi`,
   ctx (block, loop_head) thread-local, set by `forward` before `unite`. Head keeps all operands (= dense
   unite(entry, joined)); non-head = this run's operands; self-sub grows (slice 4); operand == phi or a sub -> no-op.
3. `.references` uses (53) tagged by script: Copy/Join -> symbolic; Def (place_paths through refs, reinstate :1649,
   reborrow permits, `at` projection, field writes) -> `materialize` (phase 1 snapshot, phase 2 memo); Check (store
   :2008, active :1769) -> phase-2 queries; Message (`certain_reference`) -> replay only. `retain` :1739: 1 Held/value.
4. Two phases (D161, D162). P1 = worklist, Check-tagged checks off (access conflict, close E0204, store per-ref);
   rest-fact errors raise (snapshot ⊆ fixpoint, monotone -> real). P2 = one RPO pass, each reachable block re-run on its
   fixpoint entry, regions frozen, all checks on, outs == P1 outs (persistent ==); else stale snapshot -> take outs,
   enqueue succs, resume P1, P2 again (metered). Accept only after clean P2 -> lfp w.r.t. frozen regions = dense lfp.
5. Index-only prune (D163): `prune` :1884 drops borrowers ids, never `local_mut` (no version churn; `died` no-op,
   `prune_log` :1221 inert). Dead holder stale refs never read (dead at p -> dead to redef). Path field `point_` = last
   prune point (outside ==, like touched). Loop `full` lists (D155) walked once at exit join target, not per break
   path; holder walks filter `live(id, point_)` or touched -> breaks k*m -> k+m.
6. Queries, P2 (D164). Frozen per-region summaries (iterative Tarjan SCC, memo, charged): max root scope, temp-resource /
   temp-root flags, permit union (IdSet). `store` checks = summaries. `access` :1800 + `outliving_loan` :1992 = dovetail
   of 2 exact searches, first done decides: (H) today's `active` :1753 over filtered borrowers + deferred + held, memo
   permit union per holder; (C) candidates = conflict-capable loans overlapping place, not in permits (PlaceIndex
   borrow_place.hpp:429 gains id lists; close: per-root list from `add_loan` :1206) + child-loan edges (`borrow` :1856:
   new loan -> loans of refs dereferenced) -> loan->base index -> reverse sub BFS -> region->holders index -> holder in
   borrowers + filter. nloops2 close: C O(1); reborrows access: H O(1); chain end close: C O(n) once. Hit -> replay:
   step-start State (saved per step, `transfer` :3122) materialized, eager mode, step re-run -> exact dense diagnostic
   (min loan id, certain / may text, note, E0902). Replay raises nothing -> E9000.
7. Static defs + may-defs ((d), D166): per-step CSR = named (incl. `Expr::Temporary`) + M(step) + Close scope list +
   arm / if-let symbols; M = slot class of each indirect place (`MayDefs::statement` :1119 `slots`) + pointee closure
   of call args. `may_def_check` :3087 tightened: every step kind, writes - died ⊆ static defs (replaces `reaches` :880).
   Weak update stays dynamic: rule code writes materialized targets; unwritten class members keep their leaf.
8. Static versions = share ((c), D167). Loop forest over `Forward` (copy borrow_ssa.cpp:35 union-find + :94 layout).
   owner(s,h) = owner(s,parent) iff every def of s in parent lies in h (2 binary searches, def blocks sorted by
   layout) and link(h) (h's exit edge reaches every parent latch def-free; per-loop flag) = Notes slice 5 condition.
   Owners via per-symbol virtual tree of def loops (O(defs log), never per (head, symbol)); owned CSR per head,
   restricted to live-in. Owner head 1st run: phi P(owner,s) replaces preheader handle. Inner head: back-edge diff on s ->
   sub into P iff entry handle == P (guard) else keyed (h,s) fallback. nloops3: 1 phi per r_k, ~2 runs per head.

Site map (b): active / access / outliving -> 6; CLOSE_CHECK holder scan :1776 + "kept dead holder" :1925 -> P2
crosscheck; prune -> 5; close :1937 drop_deferred / erase / pending / clear_held unchanged, E0204 -> 6; store -> 6;
held stack (:2172-2178 :2227-2236 :2257 :2346-2357 :2390-2439 :2631 :2790-2807 :2897, clear_held) unchanged,
statement-local; defer :2721 args = RefSets, keyed join; check_results :3381 (held_results, pending: rest facts) +
reachable (34 sites) unchanged, both phases; sub-expression prune `expression` :2362 sets `point_`.

Invariants: I1 same inputs -> same handle (base by set id, union memo, phi keyed) -> dense `==` converges. I2 regions
only grow (non-head replace = superset operands) -> P1 errors real. I3 accept needs clean P2 (I3 + I2 -> = dense lfp).
I4 index prune drops exactly dense's ids. I5 H, C exact; replay must raise. I6 static defs ⊇ writes - died; miss ->
over-approx (spurious reject), never unsound accept. I7 permits = own + parents' permits (child edges exact). I8 new
tables O(source), charged, iterative, freed per body.

Oracle: `CRUX_INTERNAL_BORROW_DENSE=1` = eager RefSet + dense prune + 1 phase + no share = today's path, units == 735f079
build. `borrow_diff --oracle <cruxc>` = same binary, reference env DENSE=1 (uses existing --reference-env). CROSSCHECK=1:
eager forward first in-process, then sparse; per block entry live locals rest + materialized refs equal (port
`shadow_verify` :3067); per P2 query H == C == explicit active; static-defs + permits hooks. Dense deleted R4d (D176).
Residual: rest-fact copy chains in loops (`o_k = o_{k-1}` tags / moved / pending): height n -> n block re-runs =
dense-equal. `restchain` probe (D170); 4n/n > 4.4 -> R4a+3 statement driver.

Alternatives (honest call):
| route | soundness risk | work | perf ceiling |
| bitset dense | low | low | none: chain needs n+1 rounds any encoding (D158), copy O(loans/64) -> n^3/64, breaks k*m |
| incremental dense, explicit sets | med | med | none: chain / nloops3 every stmt input changes every round |
| region-dense (D160) | med: rule code / State / lists kept, ~6 sites + tags | 11 slices | 13 shapes linear (shadow block-granular regions <= 3.95 on 12; nloops3 needs share in any route); rest chains dense-equal |
| full sparse | high: new driver, State from versions, read-set completeness, 32 sites | region-dense + ~6 | + rest chains |
-> region-dense now. Full sparse reuses all of it (regions, queries, share, static defs) -> prefix, not throwaway.

Slices (Opus, check each; "bench" = borrow_bench units under SPARSE=1, 4n/n <= 4.4; diff vs base = fast, hard 0):
- [x] sp6a [O] RefSet wrapper, eager only; script tags 53 sites (table in Notes). Check: unit diffs 0 vs 735f079 build
  (`C:\repos\tmp\r4ap\sp6base`), perf gate exact, fast ctest + CROSSCHECK 0 E9000.
- [x] sp6b [S] env `CRUX_INTERNAL_BORROW_SPARSE=1` (opt-in, dies sp6j) + DENSE=1; `borrow_diff --oracle`; ctest
  `borrow-diff` (fast; slow label = model slow). Check: harness test oracle 0 diffs + forced-diff env > 0.
- [x] sp6c [O] 2 phases + validation (SPARSE=1, eager). Check: --oracle hard 0, one-error code + span 0; fast ctest
  SPARSE=1 (allowed: E0002 message units); `forward-work` gains `phase2=` `validations=` (eager: 0, asserted).
- [ ] sp6d [O] index-only prune, `point_`, exit lists once. Check: --oracle hard 0; CLOSE_CHECK index == dense set;
  bench breaks.
- [ ] sp6e [O] regions on: keyed joins, Def materialize, Held/value, oracle-first crosscheck. Check: CROSSCHECK fast
  ctest 0 E9000; --oracle + diff vs base hard 0; bench chain, depth; stale-snapshot sample -> validations > 0.
- [ ] sp6f [O] summaries, store checks, H side, replay. Check: H == explicit 0 E9000; --oracle fast + slow hard 0
  (messages listed); tests: E0202 certain / may, E0902 site, E0204 close via replay.
- [ ] sp6g [O] C side, child edges, permits hook, dovetail. Check: H == C 0 E9000; bench nloops2, reborrows, defers,
  indirect; --oracle hard 0.
- [x] sp6h [O] static-defs CSR + tightened hook. Check: CROSSCHECK fast ctest 0 E9000; `test_may_defs` + 1 case per
  step kind; stub M = {} -> E9000 on `indirect` (by hand, Notes).
- [x] sp6i [O] Forward forest, owners, anticipated phis, guard. Check: bench nloops3; Notes counterexample sample = no
  share, 0 E9000, verdict == oracle; CROSSCHECK fast ctest 0 E9000; --oracle hard 0.
- [x] sp6j [O] FLIP, sparse decides here: default sparse; delete SPARSE env, Shadow, `sparse-work`, `copy_source` /
  `copy_hint`; D169. Check: full Win ctest + CROSSCHECK 0 E9000; model fast / slow exact; vs base fast + slow hard 0
  (D169 list only); --oracle fast + slow hard 0; libFuzzer borrow differential vs oracle (a8 count) 0.
- [x] sp6k [O] gates: `borrow_scaling` :2344 all 14 shapes + restchain measured; `borrow_growth` :2358 + D143 pins
  deleted (D178); RED on base nloops2 / nloops3 / chain / breaks; Linux Debug; bench table. Reviewer high + verifier.
Part 1 = sp6a-f (engine opt-in, oracle-equal), part 2 = sp6g-k (C, share, flip, gates). e / f / g biggest: split at
the commit boundary if over 1 h. Security: reviewer high e f g i j, `test_borrow_tables_bounded` extended to the new
tables. Bump: D180 unchanged (no format / cache change). nloops3 / nloops2 linear = predictions from sp5 shadow
numbers + code reading, not measured yet.

Calls (planner defaults, lead-accepted 2026-11-21; user may overrule):
- D160 region-dense now; full sparse = R4a+3 only if restchain > 4.4. Alt: full sparse now.
- D161 P1 raises rest-fact errors (monotone), region checks P2 only. Alt: P1 silent, every error in P2 RPO order.
- D162 validation = P2 recompute + outs compare. Alt: push notification on every region growth.
- D163 index-only prune + full lists once at exit join. Alt: dense prune (breaks stays k*m).
- D164 dovetail H/C + eager replay for diagnostics. Alt: per-loan point intervals (build n^2 on chain closes).
- D165 one Held per value; `certain` computed only at replay (message only). Alt: Held per ref (chain n^2 retains).
- D166 static defs conservative (named + M + scope + bindings). Alt: precise syntactic writes (mirrors rule code).
- D167 share = Notes slice 5 strong form (every latch). Alt: one latch reachable (more shares, exactness unproven).
- D168 oracle-first in-process crosscheck replaces Shadow, deleted at flip. Alt: keep Shadow to sp8.
- D169 flip: only allowed hard diffs = `budget/*` verdicts by name; `test_borrow_work_budget` :2510 under DENSE=1
  until sp7. Alt: `CRUX_INTERNAL_BORROW_BUDGET` now.
- D170 restchain measured, not gated, in sp6. Alt: gate it (needs full sparse).

### sp6a (branch `r4ap-6a-refset`)
- `RefSet` (borrowing.cpp, after `LoanSet`): eager wrapper, holds the LoanSet; no region handle field yet (Regions
  move out of Shadow at sp6e, the handle comes with them). Accessors = tags: Copy/Join `= == empty clear join`;
  Def `add def()`; Check `check()`; Message `message()`; shadow bridge `eager()` (dies sp6j). `SparseOps::Refs`
  stays LoanSet (via `eager()`).
- Tags by script (`.references` uses, lines of main 26fb563 before the RefSet insert; 53 = 14 + 31 + 7 + 1; gate fix moved the two CLOSE_CHECK hooks Check -> Copy/Join: they test `empty()`, never read loans):
| tag | sites (line: what) |
| --- | --- |
| Copy/Join (14) | 473 unite merge; 839 842 SparseOps::refs (shadow); 1734 require_ready empty; 1777 CLOSE_CHECK holder index empty; 1897 1898 prune empty / clear; 1927 CLOSE_CHECK kept dead holder empty; 2030 store empty -> add_borrower; 2239 subslice inherit copy; 2514 move clear; 2991 field write empty -> add_borrower; 3054 copy_source, 3061 copy_hint == (shadow) |
| Def (31) | 1401 1406 projection `at` strip + add; 1462 1464 embed (field write); 1478 available; 1601 1606 discharge; 1617 1620 borrowed_referent; 1740 1741 retain (1 Held/value sp6e); 2152 2156 place_paths; 2214 2215 2244 subslice; 2260 2262 2265 scrutinee_value reborrow; 2285 2287 2289 borrowed_payload; 2482 Expr::Borrow; 2637 2640 2643 call reborrow permits; 2656 call arg places -> access; 2737 2741 2757 returned_input; 3505 analyse parameter |
| Check (7) | 1541 verify_return E0204; 1769 active holders; 1785 active deferred args; 2007 2008 store; 2426 match result E0204 arm-local; 2696 defer capture E0902 |
| Message (1) | 420 certain_reference |
- Check vs 735f079 Debug build (`C:\repos\tmp\r4ap\sp6base\`, `cruxc.exe` + `crux.exe`): borrow_diff fast 411 programs /
  2170 bodies, hard 0 soft 0, units differ 0; forward-work counters (LIVENESS_WORK, 32 shape programs n = 15 / 60,
  68 lines) 0 diffs; perf gate (G7) exact; fast ctest + CROSSCHECK=1 0 E9000.

### sp6b (branch `r4ap-sp6b`)
- `borrow_engine()` (borrowing.cpp, before `BorrowChecker`): `CRUX_INTERNAL_BORROW_SPARSE=1` -> sparse, `CRUX_INTERNAL_BORROW_DENSE=1`
  -> dense and wins; default dense. Both run the same eager path until sp6c gives sparse its phases. Borrow log gains
  `"engine"` (never compared). `CRUX_INTERNAL_BORROW_SPARSE_FAULT=1` (sparse only): E9000 raised once `analyse()` returns, i.e. on
  every body `analyse()` raised nothing on; a rejected body (E0002 included) keeps its first error; the cross-function
  E0210 destructor pass still runs afterwards (raising before `analyse()` breaks it: `replaces_parameters` unsized ->
  Debug assert hang).
- `borrow_diff --oracle <cruxc>`: one binary, reference DENSE=1 + SPARSE="", candidate SPARSE=1 + DENSE=""; a record from
  the wrong engine = hard `engine` diff. ctest `borrow-diff` (fast) + `borrow-diff-slow` (slow model tier).
- Check: --oracle fast 414 programs / 2175 bodies hard 0 soft 0, units differ 0; forced (SPARSE_FAULT=1) hard 1918 =
  every accepted body; vs 735f079 (`sp6base`) hard 0 soft 0, units differ 0; harness `test_engine_switch`,
  `test_oracle_*` (3).

### sp6c (branch `r4ap-sp6c`)
- `region_checks` member: off in phase 1 (sparse only) at access, close E0204 (+ CLOSE_CHECK hook), store per-ref,
  verify_return, match result, defer capture. `forward` `validate()` = phase 2 in the `while` condition (no code moved):
  RPO over ranked blocks, shadow off, outs compare -> stale = new outs + enqueue succs + `validations++`, resume P1.
  forward-work `phase2=` `validations=`; harness `test_two_phases` (validations 0, runs == dense, E0202 code/span == dense).
- First-error order (was the blocker): without replay --oracle fast hard 52 = 26 multi-error bodies, ref P2-class
  first (E0202 x24, E0204 x2) vs cand P1 rest-fact (E0201 x16, E0203 x6, E0902 x4); verdicts 2175/2175 equal.
  Lead call D182 = replay. `check_body` (before `BorrowLog`): sparse run; on a local reject (not E0002 / E9000)
  cut its diagnostics + facts (`borrow_facts_sink` moves / loans back to their sizes), run `BorrowChecker(...,
  Engine::dense)`; units = sparse + replay (timings counter too). `BorrowChecker` takes its `Engine` (phased +
  fault hook read the member, not the env). Log `replay` {code, span, units, us}; `borrow_diff.replay_info`.
  `borrow_diff` masks an E0002 message's spent units (`units_masked`, plan's allowed E0002 message class).
- Check (Debug, fast): --oracle hard 0 soft 0; info replays 254 (315 ms, 374280 units = 2.2% of the
  candidate's 17.29M), sparse first error differs 26 (= the old hard 52). Vs `sp6base` (SPARSE=1) hard 0, soft 105
  = all `related` `moved here` (lane B R3d.5 note, base predates it). Harness `test_replay_on_reject`, FactsTests
  facts under SPARSE=1 on the two-error body == dense; 7 facts hook points kept.
- Rebase on R3d.6 (f71d8ef) + review fixes: no `borrowing.cpp` conflict, 8 hook points kept (`record_loan_use`).
  `FactsMark` also cuts `BorrowFacts::uses` (sparse holder reads past dense's first error leaked into `live`;
  `test_replay_drops_sparse_uses` fails on old: live 1 vs 0). Region-check ternaries bind `no_loans()` (static
  empty set) not a `LoanSet{}` prvalue: units equal on nloops2/3, depth, chain; nested-loops budget case 6.98 vs
  6.91 s Debug CPU vs sp6base (min of 3, noise). D183 `SPARSE_FAULT=replay` -> `test_dense_accepts_a_sparse_reject`.
  Check: --oracle fast hard 0 soft 0 (replays 254); vs sp6base hard 0 soft 105 (all `moved here`).

### sp6d (branch `r4ap-sp6d`; slice 1 = review carry only, prune slice stopped on a plan gap)
- Review carry: `BorrowChecker(..., spent)` -> `run()` starts the meter at `spent`; replay passes the sparse units
  (D184; `test_replay_shares_the_budget` fails on old: 6.6M units vs 5.2M budget). E9000 fault text names
  `=replay` / `=1`. `Replay::done` dropped (`sparse_first` set iff replayed). Check: --oracle fast hard 0 soft 0
  (replays 254, 374280 units = sp6c); vs sp6base hard 0 soft 105 (`moved here`); CROSSCHECK fast ctest 0 E9000.
- Measured (SPARSE=1, Debug, before any prune change): bench breaks units 5302 / 15467 / 50775 / 181027, x4 9.58 /
  11.70. Cause confirmed: forward-work breaks(30) prune_scans 2160, breaks(60) 7920 = (k+1) exit targets x m full
  symbols x 2 phases. Each `if (c) { break; }` then-block lies outside the natural loop (cannot reach the latch),
  so every break block is its own exit target (`exits[h]`) and walks the loop's full list (borrow_ssa.hpp
  `for_each_death`).
- GAP (planner): §5 "`point_` = last prune point, holder walks filter `live(id, point_)` or touched" is exact on
  one path (CLOSE_CHECK invariant: dense index at p = live at p + touched since), but `Dense::unite` must merge
  two `point_`s and the plan does not say how. Break block t (deferred full list, dead holders still indexed)
  joins J with the loop's condition block b (no deferral; its holders live at b via the body edge, dense keeps
  them until J's first record point). One joined `point_` cannot filter both: J-entry point drops b's (dense
  keeps them), t's point keeps nothing right. Per-side filtering at unite = m per break pred -> k*m again.
  Options to decide: (1) defer only into J whose first step is its first record point (prove no `active()` /
  close between block entry and first record point; `forward` + borrow_cfg step order) and filter only ids
  from pending sides via a pending-loop set (`full(h)` membership, revived = touched or live at `point_`);
  (2) J-entry filter + per-pred `point_` kept as a small vector (k entries, unioned) and filter = live at any;
  (3) drop deferral, cut the cost in liveness instead: the exit list for a break block that funnels into J with
  a single successor is emitted at J only (dense too: same drops, one point later; needs the dense oracle to
  accept the shift = DENSE=1 path changes, against the plan's "DENSE=1 = today's path").
  Index-only prune (no `local_mut`, stale refs) also leaves field-write `empty -> add_borrower` (borrowing.cpp
  ~2991) re-indexing a dead holder with stale refs: needs a site audit; plan says "never read".

### sp6d plan fix (planner 2026-11-21; replaces §5 `point_` + "full lists walked once at exit join", D163 mechanism)
- Code facts. (a) J has no step-free window. The forward exit block runs `close()` of the loop level first, then
  `Prune(after while)` (borrow_cfg.cpp:421-423). Break block t_j = Enter(body) prune p_t, Enter(break), ClearHeld,
  Close x2 (`jump` :293-297). Close -> `outliving_loan` borrowing.cpp:2111 -> `active` :1869 walks the index (P2 if
  `loaned`; the CLOSE_CHECK hook always). At J's Close, dense still holds b-side holders that are dead at J (they drop
  only at after(while)) -> any filter must work per side. (b) prune_scans 2160 = 4% of 50775 units at breaks(30).
  Inferred bulk: per-break clears (`local_mut` :2014 CoW) + J joining k tries with m distinct leaves (merge :697;
  test_compiler.py:2405-2407). Index-only prune removes the bulk; the scans need their own fix.
- Why the gap options lose. (1) Premise false per (a): deferral still needs `point_` + a per-side filter. (2) k
  points per state -> each walk at J's Close costs O(k) per holder = k*m; a vector in State breaks O(1) copy / ==.
  (3) Dense drops later -> DENSE=1 != sp6base; t_j's Close steps see dead holders -> new E0204 possible.
- Chosen (D185): no deferral, no `point_`. After every step the sparse index == dense index (I4 strict). Exit drops
  are memoized per (loop h, canonical point c) as one hash-consed IdSet `minus` (memo hit O(1)). Canonical point
  (D187): c(s) = first_record(s), unless every instr up to it is pure (no Evaluate read, no Kill) -> c_entry(s);
  c_entry(b) = b wholly pure, 1 successor (not exit) ? c_entry(succ) : entry(b) (iterative, stamped). Exact: in a
  pure block, live after any instr = live-out = live-in(succ). breaks: t_1..t_k and J share c = entry(J) -> full(h)
  walked once (m), each break = 1 hit -> k + m. Nested loops: inner exit target re-runs hit the memo.
- Stale refs (D186). Index-only drop leaves refs in storage; eff(x) = x indexed ? refs : {} == dense (dense index ⊇
  holders with refs, hook :1890-1897). Masked at 3 choke points: (i) `Dense::unite` borrow_view.hpp:166: merge
  callback gets the key (Locals::merge :697 / :797), a side not indexing x adds no refs. (ii) `local_mut` :60
  revives: x not indexed + refs non-empty -> clear first (dense had {}). (iii) sparse `==` :159 adds the `borrowers_`
  id (D189). Loan roots keep the dense clear: A = place roots under `&` (through Member / Index / Deref) + every
  `Expr::Temporary` + borrowed if-let / match scrutinees, from the a3 Builder (borrow_cfg.cpp:75-82). Loan-path reads
  only reach A. Guard: `add_loan` :1300 with root not in A (sparse) = miss (D188).
- Site audit (the :2991 question; now :3111-3127). Writers via `local_at` :1672 -> `local_mut` -> revive: field-write
  embed :3111 -> add_borrower :3125 (new refs only = dense), reinstate, move_field :2449, consume :1691, pending
  :2605, move clear :2644-2647. Whole writes via `set_local`: store :2157, params :3707 -> nothing stale. Readers: by
  name -> live -> indexed (dead x re-read only after Kill / revive); index walks (active :1880, close :2074) ->
  indexed; through loans -> A -> dense clear. CLOSE_CHECK :1892 adapted (stale allowed iff sparse + not in A);
  :2043 unchanged. Shadow :901-904 :3188 :3196 = live-only (dies sp6j). `prune_log` :2036 unchanged (assert operand
  prunes never hit exit rows).
- Slices (Opus; "fast" = Debug fast tier; vs base = `C:\repos\tmp\r4ap\sp6base`):
- [x] sp6d2 [O] (branch `r4ap-sp6d2`; done, notes below) Liveness only, engine unchanged. Graph `addressed` list; `Liveness::addressed(sym)`; c per exit row
  (borrow_ssa.cpp:359-373, charged); split `for_each_death` (borrow_ssa.hpp:51) -> `for_each_edge_death` +
  `for_each_exit(point, f(h, c))`; `full` CSR split into plain / addressed by A; `check()`: per row, full(h) live at
  first_record == live at c. Check: forward-work on the 32 shape programs 0 diffs vs slice-1 tip (DENSE + SPARSE);
  CLOSE_CHECK fast ctest 0 E9000; harness `test_exit_canon` (breaks(5): 6 rows, 1 c; `{ discard b0; break; }` own c).
- [x] sp6d3 [O] (branch `r4ap-sp6d3`; done, notes below) Seam, prune still dense: key-aware merge, masked unite, revive, sparse ==, A guard -> D188 rerun in
  `check_body` :3742 (reuse :3787 + D184 meter). Test fault `SPARSE_FAULT=addressed` (A = {}). Check: --oracle fast
  hard 0 soft 0; vs base hard 0 soft 105 (`moved here`); DENSE=1 forward-work 0 diffs; `addressed_misses=0` on the
  fast corpus; harness `test_addressed_miss_runs_dense` (fault -> verdicts == dense, misses > 0).
- [ ] sp6d4 [O] Index-only prune, sparse only (:2013-2019): not in A -> index drop only; in A -> today's clear. Tests:
  `test_dead_holder_field_write` (s.p = &x; s dropped; `s.q = &y;` = last stmt before the inner Close -> spurious
  E0204 without revive; show fail with revive off, Notes); `test_masked_join` (holder dropped on one arm, leaves
  differ). Check: --oracle fast hard 0 soft 0; vs base hard 0; CROSSCHECK + CLOSE_CHECK fast ctest 0 E9000; bench
  breaks units logged; nloops2 / nloops3 / chain / depth units <= sp6c +1%.
- [x] sp6d5 [O] (branch `r4ap-sp6d5`; done, notes below) Exit memo: per-body map (h, c) -> IdSet D (miss = walk full_plain(h), 1 unit per id; hit = 1 unit);
  full_addressed(h) per id. CLOSE_CHECK: D == explicit filter at the point. forward-work gains `exit_hits=`
  `exit_misses=` `revives=` `addressed_misses=`. Check: breaks(30) prune_scans <= 400 (now 2160); (60)/(30) <= 2.2;
  bench breaks 4n/n <= 4.4 (now 9.58 / 11.70); nloops2 / nloops3 prune_scans + units <= sp6c; D181 nested-loops case
  CPU <= sp6c (min of 3, paired, shared-host rule); --oracle fast hard 0 soft 0; vs base hard 0; CROSSCHECK fast
  ctest 0 E9000; `test_borrow_tables_bounded` covers the memo.
- [x] sp6d6 [O] not needed (sp6d5: breaks 4n/n 3.92 / 4.02). Only if breaks 4n/n > 4.4 after sp6d5: count join_local pairs at J first. Sparse-only merge adoption:
  value-equal leaf -> take b's pointer; all children shared -> take b's node, so k equal break tries join in O(1).
  Check: bench breaks <= 4.4; chain / nloops3 / depth <= sp6c; --oracle fast hard 0 soft 0.
- Calls (planner defaults; user may overrule):
  - D185 exact index + exit memo; no deferral, no `point_` (D163 index-only kept, its mechanism replaced). Alt:
    deferral with per-side filter (options 1-3 above).
  - D186 stale refs masked at unite / local_mut / ==; A members keep the dense clear. Alt: mask every loan-path root
    read (~20 Def sites, sp6a table).
  - D187 c = pure single-successor chase. Alt: read / Kill-adjusted funnels (D(h, succ) ± the block's reads / Kills)
    for `{ use; break; }`.
  - D188 A miss -> rerun the body dense and take its result whole (verdict, diagnostics, facts), units shared (D184);
    CLOSE_CHECK -> E9000. Alt: E9000 always.
  - D189 sparse == = raw storage (stale included) + index id. Stricter than dense -> extra runs only; listed via
    forward_runs vs DENSE on the 32 shapes. Alt: eff-masked compare (key-aware `equal` :722).
- Residual: loop-defined holders live at every break -> edge death rows per target (liveness builds k*m pairs).
  Probe `breaks2` measured in sp6k; fix = c-shared rows (open). Bump: none (D180). Security: per-body tables (A,
  c, memo) O(source), charged, freed per body; reviewer high on sp6d3 + sp6d4. Edits: §5 points here; slice
  list sp6d -> sp6d2-6.

### sp6d2 (branch `r4ap-sp6d2`; liveness only, engine unchanged)
- Review carry first: replay catch swallows only an E0002 in this source (log `replay.out:true`), any other Stop
  (incl. one that added nothing here) propagates; replay timed once. `test_replay_shares_the_budget` asserts `out`.
- `Graph::addressed` (borrow_cfg Builder `address_root`: `&` operand roots through Member / Index / Dereference,
  every `Expr::Temporary`, `match` / `if let` scrutinee roots of reference type), sorted unique;
  `Liveness::addressed` = binary search. Full CSR -> `full_plain(h)` / `full_addressed(h)`; exit rows carry
  `{loop, point}` (canonical c, D187; Arm with bindings = impure); `for_each_death` -> `for_each_edge_death` +
  `for_each_exit(point, f(h, c))`; prune walks plain then addressed (same walked count). `check()`: A split +
  per exit row live(full(h), record point) == live(c). liveness-work gains `exit_rows=` `exit_points=`.
- Check: forward-work 32 shape programs (n 15 / 60 + lw nested / chain, 136 lines DENSE + SPARSE) 0 diffs vs
  slice-1 tip (units equal, D400); `test_exit_canon` breaks(5) rows 6 / points 1, `{ discard b0; break; }` 6 / 2;
  --oracle fast hard 0 soft 0 (replays 254, 374280 units); vs sp6base hard 0 soft 105 (all `moved here`, units
  differ 0); CLOSE_CHECK fast ctest 0 E9000.

### sp6d3 (branch `r4ap-sp6d3`; seam, prune still dense)
- Review carry first: a dense replay throwing a Stop that adds nothing in this source restores the sparse
  diagnostics (test hook `SPARSE_FAULT=replay_stop`; test fails without the restore: 0 E9000 != 2);
  `test_exit_canon_shapes` checks canonical points directly, CLOSE_CHECK on + off (pure chain under nested
  `if`s, exit-successor stop with impure / branching tails, impure `let` + own read in a break, nested loops).
- Seam: `Locals::merge` passes the symbol to the join; mask flag `stale_masked()` on for the sparse run (D402);
  `Dense::unite` drops a side's refs for a local that side does not index; `local_mut` clears refs of an
  unindexed local before the write (revive); sparse `==` also compares the `borrowers_` id (D189). With prune
  still dense no stale refs exist, so all three are no-ops here (sp6d4 makes them live).
- A guard (D188): `add_loan` with a local / parameter root outside A (sparse) throws `AddressedMiss` (CLOSE_CHECK:
  E9000 first); `check_body` erases the body's diagnostics, cuts its facts, reruns dense on the shared meter and
  takes that result whole. Borrow log `"miss":true`; `borrow_diff` info line `addressed misses N`. Fault
  `SPARSE_FAULT=addressed` = A {} (no E9000). A widened per D401 (plan A: 45 misses -> 0).
- Check: --oracle fast hard 0 soft 0 (replays 254, 374280 units = sp6d2, addressed misses 0); vs sp6base SPARSE
  hard 0 soft 105 (all `moved here`), DENSE hard 0 soft 105 units differ 0; forward-work shapes corpus (36
  programs, 74 lines per engine) DENSE 0 diffs and SPARSE 0 diffs vs main tip (so D189 cost no extra runs
  there); `test_addressed_miss_runs_dense` (fault: misses f / bad / g, diagnostics + verdicts == dense; real A:
  0 misses).

### sp6d4 (branch `r4ap-sp6d4`; index-only prune, sparse only)
- Review carry first: D403 (A-miss dense rerun gets a fresh full budget; `test_addressed_miss_full_budget` =
  580 loan-free defers x 580 joins, ~3.4M dense units, fails on old with E0002 5200319 > 5200000); D401 comment.
- `prune` visit: holder with references dead at the point -> sparse + not in A: index drop only (references
  stay stale); dense or in A: today's clear. `died()` + `dropped` unchanged. CLOSE_CHECK holder hook in
  `active` allows an unindexed holder iff sparse + not in A; prune's own hook (walks the index) unchanged.
- Seam paths (reviewer nit): with I4 strict (index == dense index after every step) a join's two sides agree on
  which holders are live, so a side indexing x while the other holds stale x only arises at short-circuit joins
  (`&&` / `||` / `??`, the right operand's prunes), where the stale side's refs == the pre-operand refs (no Kill
  inside an operand). Revive needs a partial write to a dead holder: struct / enum fields cannot hold references
  (E0204), generic structs are E0901, projected targets and `&mut` receivers are in A (D401). So unite mask,
  revive and the `==` index compare change storage only, never a verdict: `test_dead_holder_field_write` /
  `test_masked_join` (7 shapes, CLOSE_CHECK on, sparse == dense incl. real E0202) pass with all three paths off
  too, chain(60) units unchanged (164246; recorded, not a gate; debt line). The CLOSE_CHECK adaptation is
  load-proven: with it off both tests fail ("holder missing from the holder index").
- Check (Debug, fast): --oracle hard 0 soft 0 (replays 254, misses 0); vs sp6base SPARSE hard 0 soft 105 (all
  `moved here`); SPARSE + CLOSE_CHECK and CROSSCHECK + CLOSE_CHECK fast ctest: only E9000 = the two A-fault
  harness tests (CLOSE_CHECK turns a miss into E9000 by design; they now pin CLOSE_CHECK=0), else 0.
- Bench units (SPARSE, old prune -> index-only, same tree): breaks 15/30/60/120 5302/15467/50775/181027 ->
  4177/10967/32775/109027 (4n/n 9.58 -> 7.85 @60); depth + nloops2 equal; nloops3 120 429613 -> 430058 (+0.1%); MISS:
  chain 60 156466 -> 164270 (+5.0%), 120 888825 -> 918829 (+3.4%) > +1% gate (runs 126 equal, tables 7646 ->
  7792; not the seam paths: units equal with them off) -> slice 2.

### sp6d4 slice 2 (branch `r4ap-sp6d4b`; chain gate miss)
- Review carry first: `check_body` adds the sparse partial on every exit of the A-miss dense rerun (RAII
  carry), a rejecting rerun (Stop, E0002 incl.) too; `test_addressed_miss_reject_keeps_partial` (`ok` / `bad`
  share the prefix to the miss; bad's fault - dense == ok's partial ~3.4M, +-100 pre-pass units; old: 0).
- Cause (temp per-site counters, source_location per `charge`, pool units tagged with the last site): chain(60)
  all +7804 units = id-pool ops after prune's walk. A stale holder (refs kept, unindexed) visited by a later prune
  (edge death, exit walk, touched) passed `!references.empty()` again: died() + IdSet insert into `dropped` +
  index minus per visit (old clear: refs empty -> skipped). Fix D404: visit skips a stale holder (sparse, not in
  A, not indexed). Not inherent to index-only prune.
- Bench units (SPARSE, slice 1 -> slice 2): chain 15/30/60/120 9579/35530/164270/918829 -> 8974/33426/156466/888825
  (== old prune); nloops3 12144/36047/119669/430058 -> 12046/35857/119280/429256 (old prune 429613: -0.1%);
  nloops2 + depth + breaks equal (breaks 109027 @120, -40% vs old prune kept).

### sp6d5 (branch `r4ap-sp6d5`; exit memo)
- Carry first: borrow log records the sparse units at an A miss (`"partial"`), so
  `test_addressed_miss_reject_keeps_partial` checks fault - dense == partial exactly per body (+-100 cross-body
  check kept).
- `exit_drop` (sparse, no `prune_log`): memo `(h << 32 | c) -> IdSet D` = full_plain(h) dead at c; miss walks the
  list (max(ids, 1) units), hit 1 unit; D merged into prune's `dropped` (one minus); empty full_plain = no entry;
  shadow `died` per indexed holder with refs on a hit (CROSSCHECK only, uncharged). full_addressed(h) per id.
  CLOSE_CHECK: D == {full_plain(h) dead at the point}. D405. forward-work: `exit_hits` `exit_misses` `revives`
  (local_mut revive, `Traits::revived`) `addressed_misses` (1 on the D188 dense rerun); `tables` += memo entries.
- Check (Debug, fast): breaks(30) prune_scans 2160 -> 391, (60)/(30) 781/391 = 2.0 (`test_exit_memo_scans_linear`);
  bench SPARSE breaks 15/30/60/120 4177/10967/32775/109027 -> 2744/5390/10760/21674 (4n/n 3.92 / 4.02 -> sp6d6
  not needed); nloops2 30 units 7747 (sp6c) -> 7687, nloops3 30 35920 -> 35717, 60 119433 -> 119020, prune_scans
  equal; chain / depth unchanged (no exits / == slice 2). `test_borrow_tables_bounded`: breaks(30) sparse 1 miss
  61 hits, tables <= 2 units, after 8 other breaks bodies still 1 miss (memo per body). --oracle (candidate
  CLOSE_CHECK) hard 0 soft 0 (replays 254, misses 0); vs sp6base SPARSE hard 0 soft 105 (`moved here`);
  SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 0 E9000 (the exact partial check now pins both hooks off on both
  sides: CLOSE_CHECK charges units). D181 nested loops (Debug CPU, SPARSE, paired, host quiet): new 7.20 = main
  tip 7.20 (min of 5, memo neutral), sp6c 6.97 (min of 3) -> MISS +3%, inherited from sp6d2-sp6d4 (debt line).

### sp6e slices (builder 2026-11-21; from sp6 §1-§3 + Steps sp6e; each < 1 h)
Always: --oracle fast hard 0 soft 0; vs sp6base hard 0 (soft 105 `moved here`); SPARSE + CROSSCHECK + CLOSE_CHECK
fast ctest 0 E9000; bench chain / depth / breaks / nloops2 / nloops3 units <= sp6d5 +1% unless the slice line says.
- [x] sp6e1 `Regions` (borrow_sparse.hpp) out of Shadow: base hash-consed by `Ops::key` (LoanSet id), pair union
  memo (null / equal identity), keyed phi `(block, slot)` with Shadow's keep / replace / self-grow rule, materialize;
  Shadow runs on it (behaviour equal, equal bases now one region). Check: `crux-borrow-regions-tests` (base dedupe,
  union memo, phi keep / replace / self, materialize); engine unchanged -> bench units == sp6d5.
  Done (`r4ap-sp6e1`): unit test ok (fast label, `borrow-regions`); bench SPARSE chain / depth / breaks / nloops2 /
  nloops3 units == sp6d5 tip build exactly (nloops2 30 7711, nloops3 30 35741; the sp6d5 note's 7687 / 35717 predate
  its last commits); --oracle (candidate CLOSE_CHECK) hard 0 soft 0 (418 programs / 2185 bodies, replays 254); vs
  sp6base SPARSE hard 0 soft 105; SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 0 E9000. Carry: `tables` counts memo
  ids (`exit_memo_ids`, empty entry 1), exit_drop binds full_plain(h) once. Regions not charged / not in `tables`
  yet (shadow only, CROSSCHECK): e2 charges + counts them when the engine owns one.
- [x] sp6e2 RefSet handle (SPARSE=1 only; DENSE / default stay eager): per-body `Regions` owned by the checker
  (thread-local pointer like `writes()`), RefSet = handle; Copy/Join symbolic (`= empty clear`, `join` = union memo,
  `add` = base(materialize + ref)); Def / Check / Message sites materialize (P1 snapshot, uncached). D406: until
  keyed joins land, RefSet `==` = same handle or equal materialized sets (charged), so the dense fixpoint converges
  as today (unnormalized unions would make loop-head handles churn). `tables` += regions. Check: always-list;
  bench units logged (materialize cost, chain unchanged until e3).
  Done (`r4ap-sp6e2`): carry first (Regions charged: 1 per region / sub edge / alias, `footprint` in `tables`,
  hash_combine PairHash). `ref_regions()` thread-local installed by `run` when sparse; RefSet = `LoanSet loans_`
  (eager) + `region_` handle (symbolic); def / check / message / eager return a LoanSet by value (snapshot), 8
  loops that asked `def().size()` per reference hoist one snapshot; shadow Ops `refs` by value + `clear_refs`.
  D407 fixed-loans memo + subset absorb. `test_borrow_tables_bounded` + SPARSE probes (indirect, reborrows,
  nloops2, borrowers: tables <= 2 units). Bench SPARSE units sp6e1 -> e2 (n, 2n, 4n, 8n): chain 8974 / 33426 /
  156466 / 888825 -> 9535 / 35442 / 164092 / 918471 (+6.2..3.3%), depth 3845 / 8004 / 17702 / 42558 -> 3921 / 8155 /
  18003 / 43159 (+2.0..1.4%), breaks +0.6%, nloops2 7711 -> 7741 (30), nloops3 35741 -> 35789 (30): the growth
  is region / edge charges (bases per `add`, unions per join), logged per the slice line. --oracle (candidate
  CLOSE_CHECK) hard 0 soft 0 (2185 bodies, replays 254); vs sp6base SPARSE hard 0 soft 105; DENSE=1
  forward-work 0 diffs on 28 probe programs (14 shapes x 15 / 60) vs sp6e1; SPARSE + CROSSCHECK + CLOSE_CHECK
  fast ctest 69/69, 0 E9000; clang-tidy borrowing.cpp + borrow_regions.cpp clean.
- [ ] sp6e3 keyed joins (§2): `Locals::merge` passes id; `join_local` / `join_deferred` -> `Regions::phi`, ctx
  (block, loop_head) thread-local set by `forward` before `unite`; head keeps all operands, non-head = this run's,
  self-sub grows, operand == phi or a sub -> no-op; drop D406's materialize `==` (handle only, I1). Check: bench
  chain + depth 4n/n <= 4.4 (expected drop, logged); always-list.
  Slice 1 (`r4ap-sp6e3`, PARTIAL): review carry (forward-work `regions=`, tables probe vs DENSE tables + regions
  fails with footprint dropped: indirect 702 < 902; RefSet verify() under CROSSCHECK; Ops comment). Keyed joins:
  `JoinKey` thread-local (block, head) set by `forward` around its unites, `JoinSlot` per local (symbol) / defer
  argument (negative slot per (site, arg)), RefSet::join -> `Regions::phi`; `==` handle only. D408 materialize memo.
  Bench SPARSE (n, 2n, 4n, 8n) sp6e2 -> e3: chain 9535 / 35442 / 164092 / 918471 -> 3435 / 7670 / 19477 / 56900
  (runs(15) 36 -> 6; 4n/n 17.2 -> 5.67, miss 4.4), depth 3921 / 8155 / 18003 / 43159 -> 4414 / 10026 / 25315 / 72123
  (+13..67%, 4n/n 5.7), nloops3 12023 / 35789 / 119122 / 428918 -> 11538 / 39121 / 169919 / 922945 (+115% 8n);
  breaks, nloops2 equal. --oracle (CLOSE_CHECK) + vs sp6base: hard 2, both budget/loan-chain (dense E0002 -> sparse
  accepts: chain now under the budget; gate expects hard 0 -> lead call), soft 0 / 105; DENSE=1 forward-work 0
  diffs (18 probe programs). CROSSCHECK under SPARSE: E9000 "sparse shadow differs from the dense state" (chain(60),
  nloops3(30); sp6e2 clean): the per-step shadow compare reads in-place-grown phis mid-fixpoint, so it needs sp6e5's
  oracle-first crosscheck (or a P2-only compare); fast ctest SPARSE + CROSSCHECK: borrow-diff failed, run stopped.
  Slice 2 (`r4ap-sp6e3`, green; lead calls D409 / D410): `borrow_diff` class `expected budget` (D409; loan chain
  kept 240: 1920 times out CROSSCHECK); oracle-first CROSSCHECK under SPARSE (D410: dense pass
  first in the same checker, compare at the sparse fixpoint; sp5 Shadow with the dense engine only). Engine
  unchanged: bench SPARSE units (n, 2n, 4n, 8n) = slice 1 - 24 each (rebase onto main): chain 3411 / 7646 /
  19453 / 56876 (4n/n 5.70), depth 4390 / 10002 / 25291 / 72099, breaks 2735 / 5396 / 10796 / 21770, nloops2
  3509 / 7717 / 18204 / 47369, nloops3 11514 / 39097 / 169895 / 922921. Checks: see the slice 2 commit report.
  GAP3 (n-ary joins at >= 3-pred non-head blocks + per-region / SCC memo invalidation; chain 4n/n <= 4.4, depth
  / nloops3 <= sp6e2 +1% at 8n) did not fit the slice -> slice 3.
- [x] sp6e3 slice 3 perf: n-ary joins (one phi per block per key at non-head blocks with >= 3 preds, not
  pairwise unite churn) + per-region / SCC invalidation replacing D408's global-version memo. Check: chain 4n/n
  <= 4.4; depth + nloops3 units <= sp6e2 +1% at 8n (43159 / 428918); always-list.
  Done (`r4ap-sp6e3c`, D411): review carry (loan chain accepted under SPARSE in test_borrow_work_budget;
  oracle_pass restores returned_origins + checks the exit memo untouched; borrow_diff D409 only for bodies
  after the refusal). Units SPARSE (n, 2n, 4n, 8n): depth 3919 / 8136 / 17935 / 42963 (<= 43159 met),
  nloops3 10066 / 28759 / 92502 / 325318 (<= 428918 met), chain 3011 / 6159 / 13766 / 34689 (4n/n 4.57,
  miss 4.4: per-reference store / retain units -> sp6e4), breaks / nloops2 equal. nloops3(120) SPARSE +
  CROSSCHECK 19.6 -> 1.1 s (oracle_verify materialize memoized). --oracle (CLOSE_CHECK) hard 0 soft 0
  expected 2; vs sp6base hard 0 soft 105 expected 4; DENSE=1 forward-work 0 diffs (28 probe programs) vs
  slice 2; SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 74/74, 0 E9000.
- [x] sp6e4 Held/value (D165): `retain` :1739 keeps one Held per value carrying the RefSet handle (not per ref);
  `certain` only at message time. Check: chain retains linear (units logged); always-list.
  Done (`r4ap-sp6e4`, D412 / D413): review nits first (peek keeps `unseen`, changed() drops entries before its
  charge, super edges dedup per pair; regions unit test, each fails on the old header). Units SPARSE (n, 2n, 4n,
  8n): chain 2754 / 5451 / 11482 / 26554 (4n/n 4.17, was 4.60), depth 3578 / 7013 / 13883 / 27623 (3.88; 8n <=
  42963 met), nloops3 9884 / 28427 / 91870 / 324086 (8n <= 325318 met), breaks / nloops2 equal. SPARSE
  conformance test_borrow_scaling passes (depth 4.58 debt closed). --oracle hard 0 soft 0 expected 4 (loan chain +
  nested loops, D409; with CLOSE_CHECK expected 2: nested loops refused again, near the budget); vs sp6base
  hard 0 soft 105 expected 4; DENSE=1 forward-work 0 diffs (28 probe programs) vs main;
  test_sparse_retains_linear (chain / depth 4n/n <= 4.4).
- [x] sp6e5 (done in sp6f2: test_sparse_stale_snapshot; renumbered: the oracle-first crosscheck itself landed in sp6e3 slice 2, D410) stale-snapshot
  sample (P2 finds a changed out) -> `validations > 0` test. Check: CROSSCHECK fast ctest 0 E9000; sample test; always-list.

### sp6f slices (builder 2026-11-21; from sp6 §6 + Steps sp6f; each < 1 h)
Always: --oracle fast hard 0 soft 0 (expected <= 4, D409); vs sp6base hard 0 (soft <= 105); SPARSE + CROSSCHECK +
CLOSE_CHECK fast ctest 0 E9000; DENSE=1 forward-work 0 diffs; SPARSE 8n chain / depth / nloops3 <= sp6e4 +1%.
- [x] sp6f1 H side + replay (D414): P2 `active` = H query (per-holder permit union memo per region handle,
  no `certain`); access hit -> replay = the explicit dense query on the same step state raises the exact
  diagnostic (certain / may, E0902), replay raising nothing -> E9000; close E0204 = H `all` (no wording).
  CROSSCHECK: H == explicit per query. Tests: E0202 certain / may, E0902 site, E0204 close under SPARSE.
  Done (`r4ap-sp6f`): carry first (nested-loops budget 4,666,374 / 5.2M under SPARSE, either verdict until
  sp7; held `refs.size() == 1` dropped). `Region::generation` bumped per `changed` mark; `permits_of` /
  `active_h` / `access_explicit` / `conflicting` in borrowing.cpp. test_sparse_h_side_replay: the sparse
  engine's own first error == dense on the may / E0902 / certain-read cases (the table's certain case meets
  the P1 rest-fact E0205 first, D161). No source reaches close E0204 past store (debt; CLOSE_CHECK covers
  it). SPARSE units == main tip (8n chain 26578 / depth 27647 / nloops3 324110; sp6e4 numbers were
  pre-rebase, -24). --oracle fast hard 0 soft 0 expected 4 (CLOSE_CHECK: expected 2); slow hard 0 soft 0
  expected 4 (20120 programs, replays 14849); vs sp6base hard 0 soft 105; DENSE=1 forward-work 0 diffs (28
  probes); SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 75/75, 0 E9000.
- [x] sp6f2 summaries + store checks: frozen per-region summaries (iterative SCC, charged): max root scope,
  temp-resource / temp-root flags; `store` :2447 + return / defer / match per-ref checks read them; hit ->
  replay (per-ref scan). CROSSCHECK: summary verdict == per-ref scan. sp6e5 stale-snapshot sample rides here.
  Done (`r4ap-sp6f2`, D415): `EscapeSummary` / `escape_of` / `escape_explicit` + `store_scan` /
  `defer_scan` / `store_value` split in borrowing.cpp; return checks = store (no separate per-ref site).
  Tests: test_sparse_escape_summaries (store E0204, store through a cyclic inner-loop phi E0204, store
  E0902 temp, match arm-local E0204, defer E0902 temp: sparse first error == dense code + span; cyclic
  accept), test_sparse_stale_snapshot (sp6e5: phi grows in place on the 3rd head run -> validations 1,
  accept == dense). SPARSE units (8n) chain 26820 (+0.9% vs 26578), depth 27768 (+0.4%), nloops3 324352
  (+0.1%): memo miss = 1 + refs vs refs before. Checks: see the commit report.

### sp6g slices (builder 2026-11-21; from sp6 §6 (C) + Steps sp6g; each < 1 h)
Always: as sp6f slices (--oracle fast hard 0, vs sp6base hard 0, SPARSE + CROSSCHECK + CLOSE_CHECK fast
ctest 0 E9000, DENSE=1 forward-work 0 diffs, SPARSE 8n chain / depth / nloops3 <= sp6f2 +1%).
- [x] sp6g1 C query + H == C hook (access only, CROSSCHECK only, off the meter; verdicts unchanged).
  Reverse indexes: `loans_by_root` (add_loan), `loan_children` (borrow: every permit -> new loan, so
  "permits L" = loan in {L} + children(L), no closure), `loan_bases` (loan -> base regions, from
  `Regions::made_bases()`), `Region::ups` (every super edge, fixed subs too; stale phi edges kept =
  over-approx). `active_c`: candidates (root list, conflicting, not permitted) -> bases of L + children
  -> up-walk -> holder region (borrowers / deferred / held under limit) -> exact permits check; value-less
  held entries direct. CROSSCHECK: `active_c` == explicit conflicting set per access (E9000 on diff).
- [x] sp6g2 direct-parent child edges (Access carries the dereferenced refs' loans; query BFS closure),
  edges recorded under SPARSE always (n not n^2 on chain), C charged; close: per-root list (roots with
  scope >= level) = C for `outliving_loan`, H == C there too. Maintained region -> holders index split
  to sp6g2b. Notes: `Access::parents` (6 deref sites + the Assign handle reservation) = the loans whose
  permits make `permits`, so permits(k) = {k} + permits(parents) and "a reference can permit L" iff its
  loan is L or a BFS descendant of L. Edges in every sparse-body pass (oracle-first dense pass too: extra
  edges only widen candidates; exact check filters), 1 unit per parent; `loans_by_root` sparse only
  (review carry; regions table already sparse only); `Access::parents` filled only in sparse bodies
  (IdSet is interned + charged: dense forward-work was +2n units on indirect / reborrows before the
  guard). C runs charged beside H (H decides until sp6g3); one joint walk per query (all candidates'
  closure + regions once; per-candidate walks made reborrows n^3: phase 2 sees later loans of the
  root as candidates); holders scanned only when a candidate survives (per-query scan = debt ->
  sp6g2b). Close C candidates
  = `close`'s scope-list roots with root_scopes >= level (a4: only these can sit at `level`), lowest
  live id; CROSSCHECK H == C at every sparse close. CROSSCHECK access: C set == explicit and C empty
  iff H misses. test_sparse_c_side: + grandchild (needs closure), close cases (store raises E0204
  first: user code found no reachable close E0204, so close C is H == C on null both sides; debt);
  stubbed `active_c` (return {}) -> E9000 on the rejects (shown in scratch). SPARSE units (n..8n) vs
  sp6g1: chain 26820 / depth 27768 / nloops3 324352 / breaks 21914 unchanged; nloops2 55606 (+16.7%,
  4n/n 5.45 was 5.15), indirect 50048 (+10.6%, 3.98), defers 18110 (+9.7%, 3.86), reborrows 429556
  (was 24958; 4n/n 11.5, C alone is O(n) per access there, sp6 §6 "reborrows access: H O(1)") ->
  sp6g bench target (4n/n <= 4.4) met on indirect / defers, missed on reborrows + nloops2 until the
  sp6g3 dovetail (first done decides: reborrows -> H). DENSE forward-work 28 shape programs 0 diffs.
- [x] sp6g2b maintained region -> holders index (no per-query holder scan): every write that gives a
  local a region (store_value, keyed phi slot, local_mut sites that edit references) audited; CROSSCHECK
  index ⊇ live holders.
  Done (`r4ap-sp6g2b`, D416): `Region::holders` + `Regions::note_holder` (pair set, sparse table only:
  dense / default pay nothing, forward-work 0 diffs default + DENSE on 28 probe programs vs sp6g2).
  Writes audited: store_value, field write (`local_at` + embed), reinstate (embed of unknown: narrower
  region), `join_local(id)` (keyed phi / union), `join_deferred` + defer site (key kDeferred), sparse
  `retain` (kHeld); `local_mut` sites that only clear references / move need none (null region; stale
  entries are filtered). Query `held_now(at)`: listed locals first (still in borrowers, not ignored /
  moved, handle == at), then the deferred / held list only for a region listed under that key.
  CROSSCHECK `check_holder_index`: every live holder listed under its current region (E9000 else).
  Close C: no user shape reaches a close with a live outliving loan (any escape to a shallower scope
  is a store first, E0204 there); `CRUX_INTERNAL_BORROW_SPARSE_FAULT=close` skips the sparse store's
  escape-only E0204 so the close raises it, and test_sparse_c_side reruns the close cases under it:
  close H == C on a non-null loan (stubbed close C -> E9000 on `close_fault`, shown in scratch).
  SPARSE units 8n vs sp6g2: chain 26820 / depth 27768 / nloops3 324352 / breaks 21914 unchanged,
  nloops2 48585 (-12.6%, 4n/n 6.05), indirect 50448 (+0.8%, 3.99), defers 18110 (0, 3.93), reborrows
  669356 (+56%, 14.15: its holders die early, so the old scan saw few live borrowers while the walk's
  O(n) regions now each check 1-2 dead listed keys + the held list; the walk itself is the O(n) per
  access -> sp6g3 dovetail, H decides reborrows). Bench target (4n/n <= 4.4): indirect / defers met,
  nloops2 / reborrows missed -> sp6g3. Checks: SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 80/80, 0
  E9000; --oracle fast hard 0 soft 0 expected 4, slow hard 0 soft 0 expected 4 (slow with candidate
  CLOSE_CHECK: hard 4 = 2 bodies' E9000 close hook, pre-existing at sp6g2, debt); vs sp6base hard 0 soft
  105 expected 4; G8 borrow files clean (lane B project_symbolize.cpp errors pre-existing).
- [x] sp6g3 soundness carry (split: 60 min box; dovetail / permits / bench -> sp6g3b).
  Done (`r4ap-sp6g3`, D417): slow CLOSE_CHECK hard 4 (model_s1463 / model_s10685 E9000 'scope close
  skipped a loan') = hook false alarm: sparse phase 2 enters the loop body with the fixpoint's
  back-edge loan on a local of a sibling scope at the same depth (else-branch / inner-loop body),
  closes the then-branch / earlier sibling before reaching the store that raises E0204; the hook's
  depth scan (root scope >= level) took the dead-root loan for a skipped close. Verdict was right
  (store E0204). Fix: `close_check_scan` skips loans whose root local is gone and not closing now
  (D417). Reduced programs = test_sparse_c_side `close_sibling_branch` / `close_sibling_loop` (E9000
  on old). Index completeness: FAULT=note_<site> (`NoteSite`, one per note_holder call site) ->
  test_sparse_holder_index_fault shows CROSSCHECK E9000 for store / join_local / defer / retain;
  field / reinstate / join_deferred: no user shape found (struct fields cannot hold references,
  E0204; deferred join regions equal) -> debt. Fault::close skips only the body's first escaping
  store (span start), not every sparse store.
- [x] sp6g3b dovetail: H / C interleaved step for step on one meter, first done decides (access +
  close); permits hook (CROSSCHECK: I7 permits == own + parents' permits per new reference); bench
  nloops2 (4n/n 6.05) / reborrows (14.15: prune dead listed keys) / defers / indirect under SPARSE
  (4n/n <= 4.4 where §6 predicts linear); --oracle fast + slow hard 0.
  Done (`r4ap-sp6g3b`, D418): review nits first (close no-loan branch: CROSSCHECK compares the
  shortcut's none with close C again; `close_fault_store` span-start key documented). `dovetail(h, c)`
  in `access` and `outliving_loan` (D418: doubling-cap turns, first done decides, CROSSCHECK runs both
  in full off the meter: H == C == answer). I7 hook `check_permits_closure` (CROSSCHECK, per borrow):
  each permit of a new reference is its loan or an ancestor in `loan_children`, the form C relies on
  (exact equality with parents' permits fails on reused loop loan ids, whose permits grow);
  FAULT=edges (no child edge) -> test_sparse_permits_hook E9000. SPARSE units 8n vs sp6g2b: chain
  26820 / depth 27768 / nloops3 324352 / breaks 21914 / defers 18110 unchanged, nloops2 48585 ->
  34213 (4n/n 6.05 -> 4.34), reborrows 669356 -> 27356 (14.15 -> 4.02), indirect 50448 -> 46848
  (3.99). Bench target 4n/n <= 4.4 met on nloops2 / reborrows / defers / indirect (nloops3 11.38 =
  sp6i debt). Checks: SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 80/80, 0 E9000; --oracle fast hard 0 soft 0
  expected 4; slow hard 0 soft 0 expected 4; slow + CLOSE_CHECK hard 0 soft 0 expected 2; vs sp6base hard 0 soft 105 expected 4;
  forward-work DENSE + default 0 diffs (28 probe programs x 2 envs vs sp6g3 tip). Units only (no
  CPU A/B: deterministic meter, debt).

### sp6h (branch `r4ap-sp6h`; static-defs CSR + every-step hook, D419)

- Carry (sp6g3b review): `borrow_undo::MemoUndoScope` journal; `MeterPause` owns one, the oracle pass
  opens one, the explicit H / C compare in `active_h` runs paused. Fills undone: SetPool unions /
  differences, Regions closure memo + `unseen`, permit / escape / exit memos, `index_bases` loan bases.
  Proof: `test_sparse_crosscheck_meter` (units plain == CROSSCHECK on 4 shapes; E0002 budget point on
  live_borrowers(752) + pads refuses at the same pad both ways; old code: chain 15 2810 vs 2616, budget
  CROSSCHECK accepts pad 240 the plain run refuses). Dovetail: nested limit = min(own, outer), outer
  cut rethrown, `DovetailCounts` on the sparse-work line; `test_sparse_dovetail` C-first (h, c) =
  (0, 2) with cut units >= 32 charged, H-first (1, 0, 0).
- `StaticDefs` (CSR, CROSSCHECK only, built off the meter in `forward`): one row per step + one branch
  row per non-Goto block. Simple = named symbols of the statement (temporaries incl.) + reach of call /
  method args + slot class members of an indirect Assign target + D419 reach; Close = scope list;
  ArmExpr / Return = expr symbols. Hook `static_defs_check` after every step and branch: WriteLog
  writes minus died must be in the row (replaces `MayDefs::reaches`); the hook's own log takes no
  charged eager copy (`copy_source` guard on `shadow`).
- Checks: `test_static_defs` (simple / indirect / call / close / arms / branches, dense + sparse
  CROSSCHECK, static_defs > 0) + FAULT=static_m (M stubbed {}) -> "static defs miss" on indirect; by
  hand on bench indirect n=50: E9000 "static defs miss symbol 0 (block 0, step 5)", clean without
  the fault. SPARSE 8n units == sp6g3b (chain 26820 / depth 27768 / nloops3 324352 / breaks 21914 /
  nloops2 34213 / reborrows 27356 / defers 18110 / indirect 46848), same under CROSSCHECK; 4n/n
  chain 4.14 / depth 3.93 / nloops3 11.38 / breaks 4.02 / nloops2 4.34 / reborrows 4.02 / defers
  3.93 / indirect 3.99. forward-work DENSE + default 0 diffs (28 programs vs sp6g3b).
- Slice checks: SPARSE + CROSSCHECK + CLOSE_CHECK fast ctest 80/80, 0 E9000; CROSSCHECK fast ctest
  80/80, 0 E9000; --oracle fast hard 0 soft 0 expected 4; slow hard 0 soft 0 expected 4; slow +
  CLOSE_CHECK hard 0 soft 0 expected 2; vs sp6base hard 0 soft 105 expected 4.

### sp6i slice 1 (branch `r4ap-sp6i`; sp6h carry only, forest / owners / phis / guard = slice 2)

- Carry: `test_borrow_tables_bounded` (full conformance) fixed by D420 (cause: the dense-sum
  composition check, not a table growth; tables <= 2 x units held). `borrow_undo` replay
  non-allocating (records captured at note time, replay = erase / truncate / move assign,
  `noexcept` dtor, lifetime rule in the header); `note_append` for `loan_bases` (length + truncate:
  O(1) per note, was a vector copy per base pushed under a pause). `test_sparse_crosscheck_meter`
  pad walk capped at 16 (fails with base / step). `transfer` Step::Return runs the static-defs hook
  before returning on a diverging expression (no FAULT test: no user shape, debt).
- SPARSE 8n units == sp6h (chain 26820 / depth 27768 / nloops3 324352 / breaks 21914 / nloops2
  34213 / reborrows 27356 / defers 18110 / indirect 46848), plain == CROSSCHECK; nloops3 4n/n 11.38
  unchanged (slice 2 target <= 4.4).

### sp6i slice 2 (branch `r4ap-sp6i2`; forest, owners, anticipated phis, guard: D421-D423)

- Carry first: `test_borrow_tables_bounded` sparse tables <= 4 x dense (D421); `note_append`
  replay with an erased key documented in borrow_undo.hpp.
- `ShareForest` (borrowing.cpp, after `StaticDefs`): forest + layout copied from borrow_ssa.cpp
  (Forward graph), per-symbol def positions from the sp6h rows, `owner` / `owned` per D422.
  `JoinKey::owner` redirects a head's local-slot phi key to (owner, slot) after the guard;
  `Regions::anticipate` makes a one-operand phi; `forward` anticipates `owned(at)` on a head's
  first run (holder index noted). D423 merge identity. `CRUX_INTERNAL_BORROW_SHARE=0` = off (A/B);
  `shared_joins` on the sparse-work line.
- Cause found on the way: sharing alone left phis n^2/2 (heads below a symbol's def loop
  accumulate its changing handle: r_1 = r_0 copies r_0's handle, which changed when r_0's phi was
  made) -> anticipation at the def-LCA owner, also when nothing inner shares (r_0: a read in loop
  1 counts as a def). Then joins were n^2 (every head join visited all locals: copied leaves) -> D423.
- SPARSE 8n units vs sp6h: chain 26820 -> 26578, depth 27768 -> 29295 (+5.5%, forest build),
  nloops3 324352 -> 39306, breaks 21914 =, nloops2 34213 -> 36379 (+6%, forest build),
  reborrows 27356 =, defers 18110 =, indirect 46848 =; plain == CROSSCHECK. 4n/n chain 4.14 /
  depth 3.89 / nloops3 3.91 (was 11.38) / breaks 3.92 / nloops2 4.31 / reborrows 3.98 / defers 3.86 /
  indirect 3.98. Counterexample sample (`test_sparse_shared_phis`): shared_joins 0, 0 E9000,
  codes == dense (accept + a conflicting-write reject); nloops3 15 vs 60 <= 4.4, SHARE=0 > 2x.
- Checks: see STATE / report (fast ctest SPARSE + CROSSCHECK + CLOSE_CHECK, --oracle fast / slow,
  vs sp6base, forward-work DENSE + default 0 diffs on 28 probes vs main tip binary).
  vs sp6base fast: hard 2 = `mix` bodies of tests/formatter/wrapping.*.cx only in candidate
  (wrapping operators b8a18a8 are E0003 in the sp6base binary; not an engine diff), soft 105.

### sp6j slice 1 (branch `r4ap-sp6j`; flip + checks; deletion = slice 2)

- Carry first: G8 on main tip + sp6i2 nits = PASS (no lane-A tidy errors); `JoinKey::owner` = function
  pointer + context (no std::function per slot join); tables test keeps `tables >= pools + regions`.
- Flip: `borrow_engine()` default sparse, DENSE=1 = oracle (D176); SPARSE=1 a no-op until slice 2.
  `set_borrow_engine_for_testing` + fuzz stage 5 `borrowdiff` (D424). Tests that meant dense via an
  unset env now name DENSE=1 (harness references, Shadow tests); budget test D409 expectations by
  default; scans test D425.
- Checks on the flipped default: vs `C:\repos\tmp\r4ap\base` (2291c06) fast: hard 2 (both `missing`
  `mix` = tests/formatter/wrapping.*.cx, E0003 in the base binary, not engine), soft 105 (related:
  extra "moved here" notes), expected 4 (budget: g model/s30 E0002 -> accept + its file's bodies);
  slow: 127398 bodies, hard 2 (same two `mix`), soft 6480 (related), expected 4 (budget); replays
  14849, sparse first error differs 1627 (info). libFuzzer `run-libfuzzer.sh 600000 borrowdiff
  C:\repos\tmp\r4a8\snap\corpus` (8 jobs x 75000, WSL, ~25 min, ~50 exec/s/job): 0 findings, cov
  34956 -> 35691, corpus 1257 -> 2943. Full Win ctest (G3) + --oracle / model: see report.

### sp6j slice 2 (branch `r4ap-sp6j2`; deletion + slice 1 carry)

- Carry first: fuzz-borrowdiff-fault now proves the dense side ran (equal outcomes = E9000 on
  both sides print `both engines raise E9000`, so an ignored override fails the PASS regex;
  shown failing with the override forced sparse). `JoinKey::owner` gets the key (the
  shared_owner lambda no longer captures `join_keys`, declared before it). gen-project cgu
  digests = the pre-existing afed3b0 failure (lane B / C G3 logs too), not the engine.
- Deleted: sp5 `Shadow` + `Facts` + `Work` (borrow_sparse.hpp keeps the write log + `Regions`),
  `SparseOps`, `copy_source` / `copy_hint` (+ log entries -2 / copies), `shadow_verify` /
  `shadow_check`, `RefSet::eager`, MayDefs' may_defs stat, the dead SPARSE env (tests, borrow_diff
  --oracle candidate = default). Dense stays the D176 oracle (DENSE=1,
  `set_borrow_engine_for_testing`). D426: counters to `forward-work`.
- Checks after the deletion (8067f42): slice 1 binary vs slice 2 fast hard 0 / soft 0 / units
  differ 0; --oracle fast hard 0 (expected 4 budget), slow 127400 bodies hard 0 / soft 0
  (expected 4; replays 14849, first error differs 1627 info); vs base 2291c06 fast hard 2 (same
  two `missing` `mix` as slice 1), soft 105, expected 4; borrow-model + borrow-model-slow pass;
  perf-gate borrow_work unchanged vs 418b2c2; libFuzzer `run-libfuzzer.sh 100000 borrowdiff`
  (32 jobs x 3125, WSL ext4) 0 findings.
- First full Win ctest under CROSSCHECK on the sparse default (the unrun slice 1 check): 99/103;
  one real E9000 `static defs miss symbol 0` on `let s = *q;` of a Result (reading through q
  observes r's result obligation; both engines, slice 1 binary too) -> 24e5c5e: a dereference of
  a reference reaches its operand's classes (rows widen; 42 fast-tier bodies' units move through
  the share forest, verdicts unchanged: vs slice 1 hard 0 / soft 0, --oracle fast hard 0,
  perf-gate pass). Rest = not engine: gen-project (afed3b0), borrow-scaling seqloops CPU ratio
  7.7 > 6 and test_reference_analysis_limits 34 s timeout (CROSSCHECK oracle cost), one
  emit_llvm_cache_slot flake (passes alone); debt lines.

### sp6k (branch `r4ap-sp6k`; gates + D427 static text + sp6j2 carry)

- Carry: forward-work prints `oracle_runs` (D410 passes); CrosscheckTests (was ShadowTests)
  asserts each case ran the oracle; static-defs cases `q.r` / `(*q).r`; debt shas -> 24e5c5e.
- D427 static-text root for literal `.bytes()` views (lane B D547 gap): index / len / bound
  view / view returned beside a `&` input accept O0 + O2 run, CROSSCHECK + DENSE accept; writes
  E0104, local array views keep E0202 / E0204 (also mixed with a literal view through an `if`).
  --oracle fast: hard 0 / soft 0, expected 4 budget (replays 254, first error differs 25 info).
- Units (Debug, deterministic; `borrow_bench.py` fast tier, tip vs base 2291c06), u/B at 4n and
  4n / n:

  | shape | n -> 4n | tip u/B | tip 4n/n | base u/B | base 4n/n | gate |
  |---|---|---|---|---|---|---|
  | whiles / seqloops / discards / widematch / borrowers / partialmoves | (sp4 sizes) | <= 3.8 | <= 3.99 | - | - | scaling (was) |
  | depth | 15 -> 60 | 6.48 | 3.89 | 13.47 | 10.40 | scaling (fast was, slow new) |
  | breaks | 15 -> 60 | 3.49 | 3.92 | 11.46 | 14.08 | scaling (new) |
  | defers | 50 -> 200 | 2.78 | 3.86 | 0.25 | 3.88 | scaling (new) |
  | indirect / reborrows | 50 -> 200 | 2.17 / 2.11 | 3.98 | - | - | scaling (was) |
  | nloops2 | 15 -> 60 (30 -> 120) | 4.00 (4.41) | 4.31 (4.73) | 25.66 (85.1) | 29.55 (39.8) | growth pin 6 (7) |
  | nloops3 | 15 -> 60 (30 -> 120) | 7.06 (7.08) | 3.91 (3.97) | 99.38 (243.8) | 15.49 (20.6) | growth pin 11 (11) |
  | chain | 15 -> 60 (30 -> 120) | 6.17 (7.25) | 4.14 (4.85) | 659 (2515) | 44.6 (53.0) | growth pin 10 (11) |
  | restchain (D170, measured) | 15 -> 60 (30 -> 120) | 1.83 (1.78) | 3.41 (3.67) | 0.46 | 3.51 | none |

  restchain probe = `o_k = o_(k-1)` for optionals in a loop, reverse order (one link per round;
  scratch script, not in borrow_shapes): linear, so D160's R4a+3 trigger (> 4.4) is not hit;
  sparse units ~4 x dense there (constant). defers: dense 0.25 u/B vs sparse 2.78 (constant,
  sp7 meter recalibration).
- Not met (D428): `borrow_growth` stays for nloops2 / chain (x2 per doubling 2.03 / 2.12 / 2.23
  and 1.97 / 2.10 / 2.31: superlinear, the "linear" prediction was wrong) and nloops3 (linear,
  u/B 7.06 > D144 k = 7). Pins re-pinned tighter at 1.5 x sparse u/B; RED on base: all three
  pins and breaks / depth fail on 2291c06. Cause search = sp7 (perf).
- CROSSCHECK cost (sp6j2 debt): scale probes (`scaling_units`) and test_reference_analysis_limits
  run with `SHIPPED_ENGINE` (oracle off: many_returns took > 60 s under the oracle), hang guards
  x 3 (`ORACLE_FACTOR`) under CROSSCHECK; under CROSSCHECK both now pass (7.7 s / 8.4 s).

### sp7 slice 1 (branch `r4ap-sp7`; debt nit + D427 audit + D428 cause; meter / budget = slice 2)

- D429 (D427 audit): the static root was keyed on the StringView TYPE -> now on literal origin
  (Calls D429); test_string_view_static_provenance adds a parameter view and a returned bound view
  (both E0204; both accepted on the slice-0 binary).
- D428 cause (`CRUX_INTERNAL_LIVENESS_WORK=1`, fast probes, units at 15 / 30 / 60 / 120):
  - nloops2: total 3763 / 7674 / 16295 / 36355; `dovetail_cut_units` 204 / 549 / 2039 / 7778
    (x4 per doubling = quadratic); total minus cut = 3559 / 7125 / 14256 / 28577 (x2.00 exact).
    Cause = the access query (`access` -> dovetail of `active_h` loop vs `active_c`): each
    conflict-candidate access at loop depth k pays O(k) on both sides (H walks every live loan
    minus permits, C walks holders) while only one loan overlaps the place (`place_index` counts,
    holds no ids). Fix (slice 2): per-node loan ids in `PlaceIndex` so H iterates only loans
    overlapping the place (O(overlap), not O(live)); re-record perf-gate borrow_work Win + Linux.
  - chain: runs 6 / steps linear, dovetail 0; `pools` (hash-cons nodes) 462 / 1147 / 2435 / 5640
    tracks units (2754 / 5451 / 11482 / 26554) -> superlinear part = hash-cons growth of the
    reverse-chain ref sets; per-site meter (slice 2) splits it before a fix.
  - nloops3: linear (x2 1.97 / 1.99 / 2.00), u/B 7.06 > k 7 = constant -> F / k recalibration.

### sp7 slice 2 (branch `r4ap-sp7b`; slice 1 carry only, PARTIAL at the time box)

- Carry: D430 (literal-bound `let` keeps the literal origin); test_string_view_static_provenance
  adds `g().bytes()` -> E0902 "bind the view first" (default + dense; with the branch removed the
  generic "place provenance" E0902 fires, so the test checks the message) and `(("abc")).bytes()`
  (parens = `Expr::parenthesized` flag, no wrapper node: no unwrap needed).
- nloops2 design gap (slice 3 needs a planner call): loan ids in `PlaceIndex` cut only the
  candidate side. H still builds `active_h` (charges 1 + borrowers + deferred, merges
  `permits_of` per holder) and C still builds `c_holders`, both O(live) per access, so "H iterates
  only loans overlapping the place" also needs an O(1) "is loan id live in this state" test
  (e.g. per-state loan -> holder refcount, or region membership by loan id). Pick that seam first.

### sp7 slice 3 (branch `r4ap-sp7c`; slice 2 nit + per-site meter; recal / fixtures / perf = 3b)

- Carry: `simple()` comment states why lazy `literal_views` is sound (grows only, fresh per-body
  ids, immutable binding); tests: inner-block shadow `let v = s` -> E0204, `v = "de"` -> E0104.
- Meter (D440): forward-work line + `site_other / site_version / site_edge / site_interval /
  site_region` (sum = `units`, MeterPause + oracle restore the split) + `site_hashcons_nodes`.
  `test_forward_work_site_split`. Units unchanged -> perf gate exact, no re-record.
- Split at 15 / 30 / 60 / 120 (Debug, `--borrow-work-scale 0`; other version edge interval region
  nodes):
  - nloops2: version 673 / 1568 / 4125 / 12059 (x2.3 / 2.6 / 2.9: superlinear), region 424 / 799
    / 1581 / 3145 (linear), edge / other linear, interval 25 -> 240; cut 204 -> 7778. -> the
    seam (slice 4) must also cover the version side (store / retain / prune under nested loops).
  - chain: region 297 / 834 / 2599 / 8860 (x3.1 / 3.4: the superlinear part), nodes 460 -> 5638,
    version / edge / other linear, interval 0 -> pool bound (slice 4) = region materialize.
  - nloops3: all sites linear; u/B 6.53 / 6.86 / 7.05 / 7.07 -> constant only (D441).
- Legit corpus: gen 100k (Debug crux build) 5347703 units / 3628455 B = 1.47 u/B (D441).

### sp7 slice 4 design (planner 2026-11-21; D431-D433; line numbers predate sp7c)


#### Problem
nloops2 / chain miss D106 linear gate: 4n/n units 4.74 / 4.87 (30->120, Notes sp7 slice 1 table).
Slice-2 premise wrong: C not O(live) — `c_holders` (borrowing.cpp:2820) only scans under CROSSCHECK; C decides
nloops2 within first cap.
- nloops2: `active_h` charges `1 + borrowers + deferred` in one lump (:2764) before any work. Lump crosses cap (16)
  -> `charge` (:160) throws with whole lump on meter -> `dovetail` (:205) books it as cut. Each level books ~k units
  for work never done. Fit: sum k=16..119 (k+1) + 8 shallow levels x 16 = ~7.3k vs 7.8k measured at 120.
  Real work linear; only units quadratic.
- chain: units ~ 161 n + 0.50 n^2 (exact fit at 60/120; 30 within 3%). 0.5 n^2 = sum |loans(r_i)|. Each phase-2
  store `r_i = r_{i-1}` (:3498) misses `escape_of` (:2741) -> `escape_explicit` scans materialized head phi (:2748)
  1 unit per ref. Pool growth (~n log n) = `closure` (borrow_sparse.hpp:346) building nested prefix LoanSets.

#### Approach
1. D431 cut-attempt clamp. In `charge`: if total > dovetail_limit <= budget -> total = limit, throw DovetailCap;
   else budget test as today. Cut attempt pays exactly its cap -> restores dovetail "<= ~4x cheaper side + first cap".
   `dovetail` (:191) computes `own = start + cap < restore.limit` before each attempt; catch with `!own` rethrows
   (outer cap binds). Old `borrow_work() > restore.limit` test loops forever after clamp (work == limit).
   Answers unchanged -> dense-exact by construction.
2. D432 region fold. `closure` -> generic Tarjan `fold<V>(Handle, Memo&, leaf(base refs), join)`;
   `materialize` = `fold<Refs>` on `memo_`.
   - Every non-fixed region visited sets `unseen = false` (`note_value`) so `changed` (:475) keeps bumping generations.
   - Fixed unions recurse into `subs`, never their `fixed` set.
   - `escape_of` miss = fold over EscapeSummary (OR / OR / OR / max). `permits_of` miss (:2703) = fold over IdSet union.
   - Memo entries per visited region: (generation [, scope_version]).
   Exact: summaries = semilattice joins of per-ref leaf; loans(R) = union of base sets via subs. CROSSCHECK
   compares stay: :2752 (escape), :2796 (H vs dense `active`).
3. D433 loan-liveness seam (follow-up sp7e, only if new `repoint` probe RED after step 2). `repoint` today O(n)
   per access both sides.
   - Data: per-body `HeldPool` (borrow_place::SetPool, key holder symbol, item region ordinal) + `held_` id in
     `Dense` (borrow_view.hpp:244). I1: `held_` = {(h, ord(region(h)))} for h in borrowers, not Moved, non-null.
   - Upkeep: refresh in `prune` from per-state `dirty_` fed by `Traits::wrote` (local_mut :65 / set_local :78 /
     erase :82, + `drop_borrowers`). `unite` = memoized pool union, differing locals marked dirty.
   - Query: aggregate memo node -> (epoch, IdSet); leaf = `permits_of` fold; branch = `unite`; epoch bumped in
     `changed`. live(S) = agg(held_ minus dirty) U permits(dirty holders now).
     H(access) = rootset(root).minus(rootset.minus(live)).minus(permits), then `conflicting` on hits. Pool `minus`
     memoized -> repeated state O(1). `ignore_local` = agg(held_ minus {h}).
   - Unchanged: deferred / held scans, C, dovetail. CROSSCHECK: I1 rebuild per query + agg == `active`.
   - Undo: aggregate + pool memos write through `note_fill`. Memory: counted in `tables`.

#### File map
- src/borrowing.cpp: `charge` :160, `dovetail` :184 (S1); `permits_of` :2693, `escape_of` :2735 (S2); forward-work
  line :5425 (S1 per-site counters `h_units c_units escape_units permit_units`: superseded by sp7c's
  `site_*` split, Notes `### sp7 slice 3`); `active_h` :2761, `access` :3052,
  `outliving_loan` :3463 (S4).
- src/borrow_sparse.hpp: `closure` :346 -> `fold`; `materialize` :276; `changed` :475 epoch (S4).
- src/borrow_view.hpp: `held_`, `dirty_`, `unite` :184 (S3). borrow_undo.hpp unchanged.
- tests/borrow_shapes.py: `repoint(n)` in `scaling_probes` :113 (S1, measured only).
- tests/test_compiler.py: `test_borrow_scaling` :2537/:2554, slow :2710, `test_borrow_tables_bounded` :2625,
  `test_sparse_dovetail` :3009. tests/borrow_regions.cpp (S2).
(Line numbers as of main before sp7c; re-grep.)

#### Steps (each < 1 h; slice 4 = S1-S2, sp7e = S3-S4)
- S1 D431 clamp + `own` guard + per-site counters + `repoint` probe. Check: `test_sparse_dovetail` pinned `== 2*16`
  (RED on main ~122); nloops2 from `borrow_growth` (:2554, :2710) into `borrow_scaling`; RED on pre-slice main +
  C:\repos\tmp\r4ap\base\cruxc.exe; per-site split nloops2 / chain / repoint in Notes; `borrow_work` perf gate
  re-recorded Win + Linux.
- S2 D432 fold. Check: chain into `borrow_scaling` (RED main + base); `tables_bounded` gains chain(30) + pools 4n/n
  <= 4.4 via `sparse_pools`; borrow-regions: fold == `walk` on cyclic phi DAG, stale memo misses after `changed`.
- S3 D433 data: `HeldPool` + `held_` / `dirty_` + I1 CROSSCHECK; H not switched. Check: full ctest CROSSCHECK 0 E9000;
  `test_sparse_crosscheck_meter` :3063 green.
- S4 D433 query: H via aggregate + rootset intersection. Check: `repoint` in `borrow_scaling` (RED on S2 tip);
  `tables_bounded` sparse <= 4x dense incl. repoint(30).

#### Verification (every step)
Build, fast ctest, full Win Debug on tip. borrow-diff `--oracle` fast + slow (CMakeLists:802/:805) 0 hard. Model fast
110/187/3/0/0, slow 7931/11970/51/48/0 exact. `test_sparse_crosscheck_meter` green. libFuzzer `crux-fuzz-borrowdiff`
0 mismatches. `borrow_bench.py` table in Notes. Linux Debug at S2 + S4 tips.

#### Bump + security
- D180 unchanged; no format / cache key / schema change. `borrow_work` re-recorded (sp7 allowed).
- Meter = DoS bound, reviewer high. Clamp needs every charge in dovetailed code BEFORE its work: audit :2764, :2849,
  :2859, :2920-2935, :2989, :3016. Re-run slow borrow-scaling CPU ratio <= 6. Fold / aggregate / HeldPool tables:
  one entry per charged miss, counted in `tables` (:5430), gated by `tables_bounded`.

#### Risks
- Clamp vs nested dovetail -> hang: `own` guard; if no nesting reachable (grep), assert instead.
- Units fall -> E0002 points move: `budget_cases` "nested loops" 480 may fit -> resize (`test_borrow_work_budget`), never loosen.
- Fold skips `unseen` / generation -> stale memo -> unsound: CROSSCHECK :2752 / :2796 + regions unit test.
- nloops2 cause misread -> S1 per-site split shows C > 16 -> S3/S4 ahead of S2. Report; never loosen gate.
- Patricia n log n residue may push 4n/n > 4.4 at small n -> data in Notes, gate moves to next step.

#### Calls (defaults; user may overrule)
- D431 clamp in `charge` / `dovetail` (alt: split every lump into per-step charges, 6 sites).
- D432 one `fold` shared with `materialize` (alt: one walker per summary).
- D433 seam = follow-up sp7e, only if `repoint` RED after S2 (alt: build now).

### sp7 slice 4 (branch `r4ap-sp7d`; sp7c nits + S1 D431 clamp; S2 D432 fold = slice 4b)

- Carry (sp7c review): site split test asserts all five nloops2 sites > 0 (region 424..3145, the old
  comment said none); forward join `==` SiteScope hoisted to a named guard; per-site counter saturates
  like the total.
- S1 D431: `charge` books up to a running attempt's limit (<= budget) and throws DovetailCap;
  `dovetail` decides `own = start + cap < outer limit` before each attempt (rethrows a cap it does
  not own). Answers unchanged. The `own` guard keeps a nested dovetail (if any path reaches one)
  from looping on the outer cap.
- Split (Debug, scale 0; units other version edge interval region cut), main -> S1:
  - nloops2 30: 7674 -> 7557, 60: 16295 -> 15264, 120: 36355 -> 30737 (4n/n 4.74 -> 4.07);
    version 1568 / 4125 / 12059 -> 1459 / 3104 / 6452 (x2.13 / 2.08: linear, the cut lumps
    were booked under version); cut 7778 -> 2160 at 120. 15 -> 60 on main 4.33 (passes), so
    borrow_scaling uses n = 30 (fast, RED on main 4.73; base fails earlier on depth) and 60 slow.
  - repoint (new probe, D442) 30 / 60 / 120: main 6135 / 13133 / 29886 (4.87) -> 5999 / 12079 /
    24294 (4.05): linear after the clamp -> D433 seam (sp7e) not needed by its own trigger.
  - chain unchanged 5451 / 11482 / 26554 (4.87; region 834 / 2599 / 8860) -> slice 4b (D432).
  - nloops3 9888 / 19676 / 39282 (3.97, unchanged).
- test_sparse_dovetail cut pin = sum of caps 176 (x = 1: H 16; x = 2: H 16 C 16 H 32 C 32 H 64,
  C decides); the design's `2*16` guess and "main ~122" were off (main 298).
- Meter audit (DoS): every charge in `active_h`, `held_now`, `live_c`, `index_bases`,
  `outliving_c` precedes its work, so a clamped throw skips the work it did not pay. Uncharged:
  `live_c`'s held loop skips valued entries off the meter (O(held) per query, pre-existing) ->
  hardening-debt.
- Perf gate (Win) counters unchanged (the gate project cuts no attempt): no re-record; Linux not
  re-run (same counters expected, phase end G4).

### sp7 slice 4b (branch `r4ap-sp7e`; sp7d review guard + S2 D432 fold)

- Guard (sp7d review): `repoint` joins `borrow_scaling` (fast 30, slow 60 + CPU ratio) via
  `borrow_shapes.gated_probes` (scaling_probes unchanged: bench / diff corpus / harness count).
  Pre-D431 (4dad014) repoint 30 -> 120 = 6135 -> 29886 (4.87): the gate fails there.
- S2 D432: `Regions::closure` -> public `fold<V>(handle, hit, put, leaf, join, stop_fixed)`;
  `materialize` = `fold<Refs>` with `stop_fixed` (charges as before). `permits_of` / `escape_of`
  misses = fold over IdSet union / EscapeSummary join (`join_escape`); fixed regions walked
  (not stopped at), every visited region memoized ((generation) / (generation, scope_version));
  non-fixed regions visited set `unseen = false`, so `changed` bumps generations above them.
  CROSSCHECK escape compare (per-reference scan) and H == dense `active` unchanged.
- Units (Debug, scale 0), 30 / 120 (4n/n), main -> 4b:
  - chain 5451 / 26554 (4.87; region 834 / 8860) -> 4832 / 18539 (3.84; region 215 / 845);
    60 -> 240 4.01; base (2291c06) 174049 / 9222424.
  - repoint 5999 / 24294 -> 6055 / 24560 (4.06); nloops2 7557 / 30737 -> 7587 / 30857 (4.07);
    nloops3 9916 / 39400 (3.97): a fold miss charges per region visited (+ the base refs once).
- Pools: chain(30 -> 120) 877 -> 4301 (4.90), 60 -> 240 1829 -> 9983 (5.46): n log n from the
  materialized prefix LoanSets (Patricia, design Risks) -> the planned `pools 4n/n <= 4.4` gate is
  not added (D443); chain(30) joined `tables_bounded`'s tables / regions / 4x-dense bounds.
- Perf gate Win: cold / one-body borrow_work +20 -> re-recorded (reason in expected.json);
  Linux not re-run (hardening-debt). libFuzzer borrowdiff is Linux-only (CRUX_FUZZ): Windows ran
  the replay / fault tests only (hardening-debt).

### sp7 slice 3b (branch `r4ap-sp7f`; sp7e review carry + nloops3 gate; k / F recal = 3c)

- Carry: Linux perf gate takes the sp7e +20 (524726 -> 524746, 524744 -> 524764; borrow_work
  deterministic, Win == Linux every record), checked by the G4 leg. `permits_of` CROSSCHECK:
  hit or fold (`permit_fold`) == per-reference permit union of `refs.check()`, off the meter;
  `test_sparse_crosscheck_meter` adds repoint(15) next to chain (units equal, no E9000).
- D444: nloops3 into `borrow_scaling` (fast 15, slow 30 + CPU ratio 6), ceiling 8; Debug scale 0
  units 15 / 30 / 60 / 120 = 5047 / 9940 / 19758 / 39424 (4n/n 3.91 / 3.97; u/B 6.58 -> 7.10).
  Base 2291c06: 17917 -> 277462 (x15.5, 99.4 u/B) -> fails. Slow borrow-scaling green.
- Left for 3c: D441 k / F on the legit corpus (gen 100k 1.47 u/B, lowering_mix, examples; stopgap
  `### R4a+.7` table), refusal fixtures at the new k, `--borrow-work-scale 0` drops, 580 defer + if
  plain-default pin, CPU ratio on every slow shape, D443 pools, A/B vs base 10k / 100k.

### sp7 slice 3c (branch `r4ap-sp7g`; sp7f review carry + D441 recal)

- Carry: `CRUX_INTERNAL_BORROW_SPARSE_FAULT=permit_fold` adds a bogus id to each permits_of fold miss ->
  CROSSCHECK E9000 "the permit fold differs" (`test_sparse_permit_fold_fault`, repoint(15)); nloops3 comment
  says the sp7f measured u/B (7.10).
- `scripts/borrow_calibrate.py` (legit corpus + refusals, D52 k suggestion); D445 k = 32, F 5.2e6 (stopgap
  `### R4a+.7`). Meter untouched -> units / perf gate exact (no re-record).
- D446 fixtures + scale-0 drops, D447 580 defer / if pin (E0002 default, scale 2 accepts), D448 chain pools
  n log n gate (877 / 1829 / 4301 / 9983 at 30 / 60 / 120 / 240).
- Slow borrow-scaling: ratio <= 6 on every shape (D445), green (Debug, CRUX_SLOW_TESTS=1, ~10 s).
- A/B vs base (2291c06) gen 10k / 100k borrow ms + RSS: NOT run, host 77% CPU (shared) -> sp8 quiet window.

### sp8 (branch `r4ap-sp8`; phase end + sp7g review carry)

- Carry: D449 budget ceiling 8e6 (DoS should; `test_borrow_work_ceiling`), per-case CPU caps back in
  `test_borrow_work_budget` (DENSE nested loops 20 s), `scaling_units` fails without `reference_loans`,
  `borrow_calibrate.py` constants from the compiler + `--large` + errored rows exit 1, forced-fault E9000 names
  the fault. G8 blockers: `permit_fold` unused `this` capture; `crux::Expr` small fields beside `symbol` (Padding).
- Security review: `docs/audits/2026-11-21-r4ap-security.md` (8 rows; #1 fixed by D449; D450 hooks env-only).
- A/B vs base (sp1 tip, Debug build; `crux build --offline --timings` cold, `reference_loans` phase seconds +
  peak process commit of the job, paired interleaved, Windows CPU 0-25% before / during):

| project | A/A borrow s | A/B borrow s (base -> tip) | ratio | A/B peak commit MiB | ratio |
|---|---|---|---|---|---|
| gen 10k (5 pairs) | 0.495 -> 0.490 (0.99) | 0.313 -> 0.509 | **1.63** | 265.1 -> 288.5 | **1.09** |
| gen 100k (3 pairs) | 5.05 -> 5.18 (1.02) | 3.92 -> 5.83 | **1.49** | 1360.9 -> 1321.1 | 0.97 |

- Gate <= 1.05x MISSED (Debug; the base exists only as Debug, so no Release pair). Whole `crux check` CPU at
  10k: 0.97 -> 1.22 s (1.26x, includes lane B frontend growth since base). D451: R4a+ closes with the miss
  recorded; small-body constant factor -> R4a+ perf carry (Risks: D177 fallback = loop-free bodies dense, or
  cheaper per-body setup), measured Release vs a Release base build first. Alt: hold R4a+ open until <= 1.05x.
- Gates (rebased on main 3257e397; Windows Debug, shared host, not perf-sensitive). Final tip 386051b7: G1 PASS,
  G8 PASS 105 files, G2 PASS 94/94, G7 PASS 1/1. Tip 7c480032 (before the four G8 fixes, which touch only
  src/main.cpp staged-link formatting / move and test harnesses): G3 PASS 116/116 (1593 s, incl. slow
  borrow-model / borrow-scaling / borrow-diff / loop-rounds), G4 Linux 110/111: only `editor-manifests` (Zed pin
  check needs git history; the WSL mirror has none; main's 0053f62e, debt line, Windows passes). G8 on main
  failed on four pre-existing files (aws_lc_test_data.cc not in compile_commands, main.cpp format + no-move,
  fuzz_utf8 + vendor_link exception escape): fixed in their own commits. G5 / G6 / G10 not run.
- Fuzz: Windows `ctest -R ^fuzz-` 12/12 (borrowdiff replays 38 inputs); Linux libFuzzer (ASan + UBSan, 120 s
  each, seeds examples + regressions + text): borrow 113338 runs, borrowdiff 57035 runs, 0 crashes / diffs.
  The long borrowdiff campaign stays HX debt (sp7g line).
- Review nit: `test_borrow_work_ceiling` fast pin now 266 KB (~3 s, still pins 8M); 1 MB case
  `test_borrow_work_ceiling_slow` in the borrow-scaling ctest.

### R4a+ perf carry (branch `r4ap-perf`; D451 -> D452, D453)

- Method: Release builds of base 2291c06 (scratch worktree) and the tip (main f22d21d7), `crux build --offline
  --timings` cold (`.crux` removed), `reference_loans` phase seconds, peak job commit + job CPU (Windows job
  object), paired interleaved, order alternating, medians; Windows CPU < 25% before each batch (one loaded batch
  at 70-100% discarded). gen 10k: 361 bodies, 356 KB; gen 100k likewise generated.

| Release (borrow s, median) | A/A | base -> tip (pre-fix) | ratio | base -> D452 | ratio | peak commit (D452) |
|---|---|---|---|---|---|---|
| gen 10k (5-6 pairs) | 0.0141 -> 0.0138 (0.98) | 0.0140 -> 0.0274 | **1.95** | 0.0133 -> 0.0196 | **1.47** | 384 -> 450 MiB (1.17) |
| gen 100k (2-3 pairs) | 0.1408 -> 0.1429 (1.02) | 0.1409 -> 0.2684 | **1.90** | 0.1415 -> 0.1938 | **1.37** | 924 -> 960 MiB (1.04) |

- Pre-fix tip -> D452 (Release 10k, 4 pairs): 0.0283 -> 0.0196 (0.69x). Debug (base = sp8's Debug 2291c06):
  10k 0.280 -> 0.320 s (1.14x), 100k 3.12 -> 3.12 s (1.00x); peak 1.08x / 0.98x (sp8: 1.63x / 1.49x).
- Profile (temporary steady_clock timers per body phase, reverted; no sampling profiler without elevation),
  Release gen 10k totals: base 14 ms = cfg + liveness 5.4 + forward 8.2 + rest 0.6. Tip sparse 27.7 ms = cfg
  4.7 + liveness 4.2 + forward 16.5 + checker ctor / dtor 2.1. Tip with DENSE=1: 20.5 ms (forward 9.2). Cause:
  the sparse forward (phase 1 + phase 2 re-run of every block, region tables) costs 2x dense on small bodies,
  and the richer liveness (loop forest, intervals, versions) + checker tables add ~5 ms on both engines.
- D452 cutoff 2048 B: 350 / 361 gen 10k bodies dense (4096: all 361, same time on a quiet host).
  Whole-build job CPU (codegen + link included) stays 1.43x / 1.45x vs base in Release: frontend + codegen
  growth since base (lane B), not borrow (borrow = ~3% of the cold build).
- Tests: borrow ctests green with CRUX_SLOW_TESTS=1 (conformance, borrow-harness incl. SmallBodyTests,
  borrow-diff + borrow-diff-slow --oracle hard 0, borrow-scaling, borrow-model(-slow), loop-rounds, fuzz
  replays, perf-gate re-recorded Windows; Linux derived, G4 not run).
- Slice 2 (D453): per-body setup on both engines (liveness build, cfg, BorrowChecker tables: pool / reuse across
  bodies, fewer per-body allocations), then A/B again vs the same base; or accept the residual.
