# Clynx language simplicity audit (current state)

This audit describes cairn `16a3fbaf5` on 2026-12-11. All source line numbers and frontend counts refer to that
revision. The [ledger](language-decision-ledger.md) records decisions from 2026-12-12 separately from these
observations. Those decisions include the experimental status of generators, the scope of std and the conditions
for error and async proposals. This audit changes no language rules. Final-report digest:
[language-review-summary.md](language-review-summary.md). Target design:
[language-simplification-design.md](language-simplification-design.md). Capability model:
[structural-capabilities.md](structural-capabilities.md). Plan: [language-simplification-roadmap.md](language-simplification-roadmap.md).
Choices: [language-decision-matrix.md](language-decision-matrix.md), [language-decision-ledger.md](language-decision-ledger.md).

Appendices (investigator notes, evidence + probe ledgers):

| # | Note | Area |
|---|---|---|
| A1 | [01-ownership-borrowing.md](lang-review/01-ownership-borrowing.md) | ownership, borrows, `ref`, `from`, receiver views, borrow bugs |
| A2 | [02-callables-errors-cleanup.md](lang-review/02-callables-errors-cleanup.md) | closures, Fn kinds, `defer`, drop, linear, Result |
| A3 | [03-capabilities-trusted-contracts.md](lang-review/03-capabilities-trusted-contracts.md) | Copy/Transfer/Share/…, std privilege, unsafe audit |
| A4 | [04-async-concurrency.md](lang-review/04-async-concurrency.md) | async ops, pinning, E0209, executors, cancel |
| A5 | [05-stdlib-consistency-imports.md](lang-review/05-stdlib-consistency-imports.md) | import cost, naming, duplicates, std boundary |
| A6 | [06-build-perf-architecture.md](lang-review/06-build-perf-architecture.md) | incremental taint, fingerprints, compiler structure |
| A7 | [07-concept-inventory-docs-diagnostics.md](lang-review/07-concept-inventory-docs-diagnostics.md) | keywords, annotations, diagnostics, doc drift |
| A8 | [08-consumer-friction-dx.md](lang-review/08-consumer-friction-dx.md) | real-code counts (vortex, weft, std, thoth), scenarios s01–s27 |

Probes: `C:/repos/tmp/lang-review/<area>/` (areas: ownership, callables, capabilities, async, stdlib, buildperf,
inventory, consumers). Paths below are relative to the cairn root unless they start with `C:/`.

## 1. Executive summary

Clynx has a small ownership model with four ownership forms (`T`, `own T`, `&T`, `&mut T`) and two loan
rules (a loan lives until its last transitive use; a value holding a borrow is a borrowed value) (A1 §0). The
complexity users pay comes from the layers around that core, not from the core:

1. **Five spellings for one kind of fact.** Capability facts are written as prefix keywords, `impl` statements,
   `impl unsafe`, annotations, and hidden module-name privilege (A7 §2.2, A3 §1).
2. **Annotation burden that the compiler could carry.** ~590 `<ref T>` parameters in std, 527 bare `from self`
   clauses, 3,110 direct return candidates in A8, 774 `&*` reborrows in vortex, 9,279 `discard`s in vortex
   (§3, re-counted).
3. **Correctness risks.** Four require action: async op Transfer (L10.0), instance cache keyed by spelled name (L3.4),
   std privilege granted by module *name* (any user file declaring `module std::memory::core;` gets it), and
   cancellation dropping linear values without a documented completion rule. Plus one compile-time DoS (marker check 2^n) and one ICE.
4. **Per-unit taint defeats incremental builds on generic code.** The source scan flags 1,500 of 1,512 generated Vortex units as likely tainted. The private edit repeats
   98.1% of cold borrow work there and 0.5% on classic 100k (A6 §1).
5. **Diagnostics without structure.** The A7 probes produced no structured notes or fix-its. The LSP parses message text at
   43 sites. ≥50 messages cite ledger ids from a ledger that was deleted (A7 §3).

Much of the language already works and should stay: explicit `own`, no lifetime parameters, `linear`, Result plus
`try` with no exceptions, `impl unsafe` as the single trust point, executor-free async ops, C ABI and freestanding,
and no preprocessor (§7).

The direction, detailed in the design doc: one spelling per fact; inference only inside a body or package, with an
explicit signature at the package boundary; seal std trust by provenance, not by name; fix the soundness holes first;
memoize capability derivation; replace per-unit taint with an effect log.

## 2. Current complexity: concept inventory

Counts are from A7 §1 unless marked. "Spellings" = distinct surface forms that express the concept.

| Concept | Spellings | Std special cases | Consumer workaround (verified count) | Cost class |
|---|---|---|---|---|
| Ownership (`own`, move) | `own T`, `move x`, `return move x`, `(move x).m()`, `discard` | none | vortex `move` 14,613; `return move` vortex 1,294 / weft 411 / std 482; `(move x).` vortex 2,293 | annotation tax |
| Borrows | `&T`, `&mut T`, `&*x`, `&mut *x` | E0902 path canon bug (L3.1) | vortex `&*` 774; 38 E0902 workarounds (std 31, packages 7) | bug + tax |
| Borrowed generics | `<ref T>`, `ref type`, `ref struct` | twin types (BufReader vs `Reader<ref R>`) | std `<ref T>` ~590 | opt-in default is backwards |
| Borrow provenance | `from a`, `from self`, `from a, b` | none | std `from` ~803, bare `from self` 527, elidable 528 (A8) | redundant 2/3 of time |
| Receiver views | `.{field, …}` on receivers | inferred and exported views selected inline (borrowing.cpp:6280–6302) | published `.{` uses: 0 | unused surface |
| Copy | inferred from structure, queried via the bound `T: Copy` (spec §5). No conformance can grant Copy | ≥8 implementations (A3 §2) | — | drift risk |
| Transfer/Share/ReloadSafe | `impl unsafe Transfer` etc., auto-derivation, module privilege | `is_memory_module` 13, `is_atomic_module` 9 sites | code `impl unsafe` 173 (Transfer 100, Share 58, ReloadSafe 15) | trust spread thin |
| Linear | `linear struct`, `linear enum`, `<linear T>` | none | — | keep |
| Callables | `Fn/FnMut/FnOnce`, `own Fn`, `&mut FnMut`, `fn [move x]` | `erase_borrowed_once` (service.cx:576) | 681 package closure literals, 504 with written return type, captures 100% `move` (A2 §1) | inference gap |
| Cleanup | drop, `defer`, linear consume, partial move | `defer` banned in async (E0901) | `defer` statements: 0 in std/packages/vortex, 23 in thoth | eager `defer` unusable (X6) |
| Errors | `Result`, `try`, `fails`, `ok/err`, `wraps` | Only `Slice`, `SliceMut` and `Option` have sealed method owners (parser.cpp:5558). D4.4 proposes adding `Result` | 49% of mapping arms drop the cause (A2 §3) | lossy by default |
| Async | `async fn`, `await`, `block_on`. `tasks` and `spawn` are reserved (E0901, A7 §1.9) | hand-written reactor rules | async_sql: 92 `AtomicShared` + 90 `.lock()` to dodge E0209 (A4) | blocked ordinary code |
| Visibility | `pub`, `pub(std)`, `pub(pkg)`, reserved `public` | `pub(std)` 816 sites | — | std-only tier |
| Keywords | 47 reserved, ≥35 contextual | — | `spawn`, `tasks`, `public` reserved for little or no use | surface noise |
| Annotations | 23 `@ns::name` | `inline` is a keyword, not an annotation | — | inconsistent rule |

Overloaded words: `new` (keyword and `T.new()` convention), `from` (provenance clause and conversion name),
`discard` (ignore a Result or destroy an owned value). A non-Copy binding needs `discard move x` today (A7 p02).

## 3. Evidence: verified counts

Where notes disagreed, the figure was re-counted in this worktree (cairn 16a3fbaf5) or in the consumer tree. Vortex
counts exclude `out/` (2,391 generated files), `reference/`, `.claude/`, `.crux/`: 651,890 lines (3,842,874 with
`out/`).

| Figure | Notes said | Verified | Use |
|---|---|---|---|
| std `<ref T>` | 592 (A1), 588 (A7), 499 (A8) | 587–604 depending on regex | ~590 |
| std code `impl unsafe` | 175 (A3), 161 (roadmap L9.2) | 173 code lines (Transfer 100, Share 58, ReloadSafe 15); 176 raw incl. 3 doc lines (h2.cx:1440, sqlite.cx:153/155) | 173 |
| `defer` statements | 3/1/6 std/packages/vortex (A7) | 0 / 0 / 0; thoth 23 | A2 was right |
| bare `from self` | 505 methods (A1) | 527 clauses | 527 |
| `from` clauses | 797 (A8), 764 fns (A1) | ~803 | ~800 |
| `pub(std)` | 816 | 816 | 816 |
| published receiver views | 0 | 0 | 0 |
| `fn same_sv` copies | 5 | 5 | 5 |
| vortex `(move x).` | 14,496 (A2) | 2,293 | A2 counted `out/` |
| vortex `discard` | 57,593 (A2), 9,012 (A8) | 9,279 | ~9.0–9.3k |
| vortex `&*` | 774 | 774 | 774 |
| vortex size | "4.1 MLOC" (A2) | 651,890 hand-written lines | 652k |

### Reproduction checks

The six A8 trees are vortex, thoth, packaged rhift and veyl, weft and std. The A8 table sums to **2,460**
`return move` and **977** `ok(move …)` matches. The prose total of 2,474 adds syn to the first column.
The second pattern includes non-return calls. Restricting both to an explicit return with a single identifier gives
**2,302 + 808 = 3,110** potential rewrites. These are textual candidates, subject to type checking. Use A8's
`moves.py` exclusions and skip full-line comments. Count `\breturn\s+move\s+\w+\s*;` and
`\breturn\s+ok\s*\(\s*move\s+\w+\s*\)` per line. Fields remain explicit in D2.5.

| Check | Result | Scope |
|---|---|---|
| `rg -o '"E0102"'` in each source tree | 390 in `src`, 289 in `compiler/src` | Quoted occurrences include registrations. The 679 total predates L0.4 |
| A3 p03 `python -I scan_unsafe.py stdlib/std` | 356 of 1,798 (19.8%) | Looks for SAFETY nearby or within the first 200 characters of the block. No judgment of the comment's correctness |
| A3 p05 `python -I classify.py sites.tsv` | 268 / 352 / 44 / 61 | Heuristic A–D token sites across both implementations |
| A3 p06 `Measure-Command` over `clynxc.exe check g_Share_<n>.cx --no-daemon` | Rerun n=16/20/22/24 took 0.077/0.540/2.063/8.053 s. Control `g_none_24.cx` took 0.096 s. A3 originally saw 12.83 s at n=24 | Single samples. Growth and the control motivate memoization. Host load changes absolute times |
| A6 `buildperf/v1/nodaemon-body{2,3,4}.json` | 0, 1, 1 units reused. The last two edits repeated 20,520,836 of 20,921,897 cold borrow units | Windows wall times ranged from 86 to 155 s on a busy host. Use work counters for comparisons |
| External Linux `rss/vortexdev/sample1.json` | Total 4,941 ms, partition 835 ms, artifact validation 218 ms and summary verification 21 ms | The roughly 1.1 s figure combines three stages. Partition memoization alone cannot recover all of it |

The retirement lane found zero differences in its initial 550-item comparison. A separate package and Vortex
scan covered 841 tracked source files, excluding generated output and the C3 archive. Of 52,211 blocks, the
comparison found 18 differing runs. Removing only `closure_outer` lines eliminated the differences. The C++
frontend carried earlier function parameters into test closure names. L0.4 needs a regression test for this case.
This comparison does not establish identical ASTs for all programs.

## 4. Strengths

| Strength | Evidence |
|---|---|
| Small ownership core, no lifetime parameters | A1 §0; first-try clean scenarios s03, s14, s17, s24, s27 (A8) |
| Explicit `own` at signatures: ownership transfer is visible | A1 inventory; N4 satisfied by design |
| `linear` gives must-use obligations without a typestate system | A2 §2.2 cleanup matrix |
| `impl unsafe X` is a single grep-able trust point | A3 §1 |
| Result + `try`, no exceptions, `fails` sugar | A2 §3 |
| Async ops are plain state machines; no mandatory runtime | A4 C1 |
| C ABI + freestanding are first-class | A5, A7 |
| All semantic verdicts already live in C++ (`--frontend=crux` only swaps lexer/parser) | A6 §4.2, main.cpp:612–624 |
| A classic 100k edit repeats 0.5% of the cold borrow work | A6 §1 |

## 5. Weaknesses

### 5.1 Correctness, performance and safety risks

| Id | Hole | Evidence | Effect |
|---|---|---|---|
| S1 (L10.0) | The placeholder operation used for Transfer checks contains only borrowed parameter fields (checker.cpp:17583–17595). The transform adds by-value parameters and live locals later (async_transform.cpp:822). A non-Transfer by-value argument held across await can appear transferable. | probe `async/p14b` | possible data race after `thread::start` handoff |
| S2 (L3.4) | `make_instance` caches instances by spelled name (checker.cpp:4530, key 4559–4567). Two different `T`s with the same spelling share one verdict. | probes `ownership/p07` min_m, min_n, min_o | false accept; caught only by E9000 at lowering/statements.cpp:235 (an ICE, not a diagnostic) |
| S3 | Std privileges (InteriorMut, Uninit never-drop) are granted by module name. A user file declaring `module std::memory::core;` gets them. | probes `capabilities/p01`, `p02` (exit 0 vs 7) | user code bypasses capability checks |
| S4 | Cancel drops linear locals through their destructor (lowering/async.cpp:282). The linear "must consume" obligation is silently waived. | A2 §2.1 X7 | missing policy for cancellation and for values lacking a rollback destructor |
| S5 | Marker rule derivation has no memo (marker_rule 1552–1748); check time doubles per nesting level. | probe `capabilities/p06`: n=24 → 12.8 s | compile-time DoS on generic-heavy code |
| S6 | `own Fn` passed as `&Fn` ICEs in lowering (lowering/types.cpp:261). | A8 C4 B1 | crash |
| S7 | A guard held across await is accepted. | probe `async/p13` | deadlock risk; no diagnostic |
| S8 | MySql `SAFETY` comment at mysql/conn.cx:660 is false; MainThread is non-Transfer only by accident of InteriorMut. | A3 p04, p07 | trust rests on wrong reasoning |

### 5.2 Contradictions (spec vs manual vs compiler)

| Topic | Conflict | Evidence |
|---|---|---|
| Result mapping | spec l.505 `.map_error` vs manual 09:229 `map_err` | A2 §3 |
| `i128`, `distinct`, ArrayList Transfer, UTF-8, `@codegen::naked`, stage table, ch6, README claims | doc says one thing, compiler does another | A7 §5.1 |
| `crux --capabilities` string | hand-written at main.cpp:242–333, not derived | A7 §5.2 |
| Diagnostic footer | says `crux explain`; product is Clynx | A7 §3 |
| Error-return traces | specified, not implemented | A2 §3 |
| `uuid.cx:5-6` doc | claims small import; at O0 `Uuid.nil()` pulls 54 modules / 1072 fns / 1.23 MB, links bcrypt | A5 §1 |
| p14 diagnostic | "parsed but not checked yet" at checker.cpp:3924, 10107, 25258 | A7 §3.1 scorecard |

### 5.3 Unnecessary special cases

| Case | Why unnecessary | Evidence |
|---|---|---|
| Module-name privilege (`is_memory_module`, `is_atomic_module`) | a sealed lang-item marker expresses it without a name check | 13 + 9 sites; S3 |
| std.hash / Flags derive privilege | a `const for` default body gives users the same thing | A8 C3 |
| `pub(std)` | visibility tier only std uses; package-level visibility covers it | 816 sites (A7 §1.6) |
| Redundant std opt-ins | `impl unsafe` on types that already derive the capability | fixed_bit_set.cx:15/18/21, store.cx:116/119/122, pg/conn.cx:6533/6535, tds/conn.cx:155/157 (A3 p04) |
| Twin borrowed types | `BufReader` and `Reader<ref R>` exist because the generic default excludes borrows | A1 §2 |
| `erase_borrowed_once` | exists because `&mut FnOnce` is not a callable form | service.cx:576 (A2) |
| Hardcoded vendor link tables | a `@link::library` annotation would carry the fact | modules.cpp:2347/2385, main.cpp:2958 (A5) |
| `inline` keyword | a codegen hint, belongs with the `@codegen` annotations | A7 §2.2 |
| `same_sv` ×5 | private copies of a std string compare | A5 duplicates table |

### 5.4 Inconsistent concepts

| Concept | Inconsistency | Evidence |
|---|---|---|
| Capability spelling | prefix keyword / `impl` / `impl unsafe` / annotation / module name | A7 §2.2 (five spellings) |
| Copy | ≥8 independent implementations; tuple settle in a frontend-only path | A3 §2 (`src/frontend_cx/program_import.cpp` 1389–1410, not `src/program_import.cpp` as A3/A7 cite) |
| Fn bounds in std | `retain` and `sort_by` take different Fn kinds for the same shape | A2 §1 |
| Naming | `try_` sometimes means "fails", sometimes "may return none"; allocator suffix; Duration vs ms ints; `_to` encoders | A5 §3.1 |
| Duplicate abstractions | two Context types, several stream interfaces, SqlCancel, hex/base64 copies | A5 §3.2 |
| Package boundary of std | sqlite/odbc, QUIC/h3, smtp, validate/jobs ship in std | A5 §4 |
| InteriorMut vs Transfer | InteriorMut kills Transfer (Rust: only Share) | A3 Q1 |

### 5.5 Developer friction (ranked by A8 count × frequency)

| Rank | Friction | Count | Fix (design ref) |
|---|---|---|---|
| 1 | `&mut T` does not coerce to `&T` | vortex `&*` 774 | D2.4 |
| 2 | `return move local` required | 3,110 candidate returns (§3) | D2.5 |
| 3 | Closure return type must be written | 504 of 681 package literals | D4.1 |
| 4 | E0902 on `&mut` field through `&mut` | 38 workarounds | D2.6 (bug) |
| 5 | Generic params reject borrows by default | ~590 `<ref T>` | D2.2 |
| 6 | Redundant `from` | 528 elidable | D2.3 |
| 7 | E0209 blocks ordinary async code | 92 `AtomicShared` + 90 `.lock()` in async_sql | D6.3 |
| 8 | Error cause dropped in mapping | 49% of arms | D4.4 |
| 9 | No derived Eq/Hash | A8 C3 | D1.3 |
| 10 | `for` over `&mut` yields `&` | A8 C7 | D2.7 |

Scenario corpus: only 5 of 27 scenarios compiled first-try (A8 §1).

### 5.6 Technical debt

| Debt | Evidence |
|---|---|
| Rationale lost: decision ledger (787 D-ids) deleted in 76cfb9886; ≥50 messages still cite D-ids | A7 §3 |
| LSP parses message text (43 sites) because diagnostics carry no structure | A7 §3 |
| Std doc test fails: Windows E0611 posix/winsock symbol collision; Linux 943 E0700 + 37 E0704 (11 from a checker bug at src/doc/check.cpp:86–101) | A7 §4 |
| Build ID omits source inputs including runtime and included files | A6 §5 |
| `test_compiler.py` and `checker.cpp` are monoliths | A6 §4 |
| `block_on` busy-spins (>1M polls in 500 ms) | probe `async/p11` |
| Windows reactor caps at 63 handles (no timer heap) | A4 |
| 1,798 unsafe blocks, 20% with nearby `SAFETY` text | A3 §8 |

### 5.7 Compiler implementation complexity

| Area | Cost | Evidence |
|---|---|---|
| Per-unit taint | every `make_instance` bumps `body_effects` (checker.cpp:4532, 11816, …) → 1,500/1,512 synthetic units likely tainted | A6 §1 taint probe table (7 cases) |
| Surface hash | one hash for the whole interface → no early cutoff on body-only edits that leak inferred facts | A6 §2 |
| Two frontends | `--frontend=crux` (default when linked) runs the Clynx lexer/parser via `lex_hook`/`parse_hook`; `frontend_cx/program_import.cpp` rehydrates tables for standalone builds (main.cpp:2306) | A6 §4.2, verified |
| Loader | takes the full import closure (modules.cpp ~1668); facades are pure re-exports; 37% of std internal imports go through facades | A5 §1 |
| Dead-code retention | unit-live keeps whole units (reachability.cpp:605/686); fast_x64 emits one `.text` (fast_x64.cpp:3305 vs 6255) | A5 §1 |
| Std snapshot | misses on every sqluuid build (153 modules) | A5 §1 |
| Frontend diffs | 12 borrow diffs (1 family), 236 type diffs (~83% accounting) | A6 §4.2 |

## 6. Recommended changes (index)

Full per-change specs live in the design doc; ordering in the roadmap.

| # | Change | Class | Design | Roadmap |
|---|---|---|---|---|
| 1 | Resolve S1–S8 | fix | D0, D6.6, SC §9 | phase 0, L10.9, LC4a, LC8 |
| 2 | One spelling family for capabilities; seal std trust by lang-item provenance | consolidate | D1, SC | LC1–LC3 |
| 3 | Memoized capability derivation (Caps bitset, SCC fixpoint) | redesign | SC §5 | LC1a, LC1 |
| 4 | `&mut → &` coercion at non-generic expected types | improve inference | D2.4 | L-DX.1 |
| 5 | Implicit move on `return local` / `ok(local)` / tail | simplify syntax | D2.5 | L-DX.2 |
| 6 | Generic params admit borrows by default; `Owned` bound | generalize | D2.2 | L-OWN.5, L-OWN.6 |
| 7 | Default `from` = union of borrowed inputs; redundant-`from` lint | improve inference | D2.3 | L-OWN.7 |
| 8 | Receiver views inferred inside a package, explicit at the boundary | improve inference | D2.8 | L-OWN.8 |
| 9 | Contextual closure typing; move-capture inference | improve inference | D4.1 | L7.3, L7.8 |
| 10 | Lazy `defer` | redesign | D4.2 | L7.7 |
| 11 | Effect log + replay; instance verdict cache | redesign | D3 | L4.2, L4.3 |
| 12 | Structured diagnostics (notes, fix-its, registry) | redesign | D7 | L1.3, L3.3 |
| 13 | Op Transfer from body + pinning audit, then lift E0209 | redesign | D6 | L10.x |
| 14 | Declaration-only loading, export index, COMDAT, `@link::library` | redesign | D5 | L5.x |
| 15 | Surface consolidation: drop `pub(std)`, `inline` → `@codegen::inline`, unreserve `spawn`/`tasks`/`public` | remove | D1.5 | L7.12 |

## 7. Keep unchanged

| Feature | Why |
|---|---|
| Four ownership forms + R1/R2 | small, learnable, sound (A1 §0) |
| No lifetime parameters | the `from` clause plus R2 covers observed code (A1 §10 rejects lifetime params) |
| Explicit `own` and `move` at ownership-changing call sites (outside the return/scope-end cases) | N4 |
| `linear` with explicit completion obligations | cheap must-use obligation (A2) |
| Explicit Fn kinds in signatures | callers see what a callback may do (A2 §1) |
| Result + `try`; no exceptions; panics terminate | N10 |
| `impl unsafe X` as the only user trust point | A3 |
| Executor-free async ops, no hidden runtime | N6 (A4) |
| No preprocessor; `@ns::name` annotations for build hints | N7 (A7 §2.2) |
| C ABI, freestanding target, `c`/`u` layouts | N14 |
| HTTP stays in std | user decision (roadmap "Disagree with review") |
