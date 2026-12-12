# Clynx language simplification roadmap

Plan of 2026-12-11, updated on 2026-12-12. It combines the L section of `clynx-packages/ROADMAP.md` with tasks proposed
by the eight investigator notes (A1–A8 = `lang-review/01..08-*.md`). The lead copies accepted rows into the master
roadmap; this file is the detailed task source. Design: [language-simplification-design.md](language-simplification-design.md)
(D-refs), [structural-capabilities.md](structural-capabilities.md) (SC-refs). Choices: [matrix](language-decision-matrix.md),
[ledger](language-decision-ledger.md). Audit: [language-simplicity-audit.md](language-simplicity-audit.md).

## 1. Rules for every row

Each row below inherits these requirements; a row's own cells add to them.

| Requirement | Content |
|---|---|
| Approval | The dated ledger defines approved scope. LD-030 through LD-041 have approved directions. A prototype or measurement decision leaves final semantics and specification edits unapproved |
| Design note | multi-file rows get `docs/architecture/<feature>.md` (problem, approach, file map, verification) before code |
| Regression test | each fix ships a test shown failing on the old compiler |
| Compatibility | For a breaking language change, start L11.1 with that change even during phase 0. Require a migration guide entry (L11.1) + fix-it if mechanical (L11.2) + migrate-on-change sweep of std, clynx-packages, cairn main in the same phase. "Mig" column = yes/no |
| Safety | Every change receives independent review. Add a fresh verifier only when review fixes touch networking, persistence, security or threading. Bound untrusted counts, lengths and nesting when parsing summaries, manifests or annotations |
| Perf | inference / checking rows A/B on the L4.1 harness; default budget ≤ 1% vortex edit time, row may state another |
| Docs | spec + manual + feature inventory (L2.3) updated in the same change; diagnostics registered (L1.3) before first emission |
| Gate | step gate = build + touched tests (< 5 min); full suites nightly; phase end = full Windows + Linux suite |
| Lanes | Run up to three builder lanes in separate worktrees. After review and any required verification, the lead resolves open questions, merges by fast-forward and pushes |

File shorthand is relative to `src/` for the compiler, `stdlib/std/` for library modules and `tests/` for fixtures.
Use the A1–A8 probe tables to reconstruct cases in the repository before changing behavior. The scratch directories
are evidence, never a CI dependency. For each row, start with the cited probe or benchmark, record the current
diagnostic or counter, make the listed changes and compare the new result with the acceptance column. For cache
and snapshot changes, require cold, warm and edited builds to agree on output, diagnostics and reachable instances.
Run performance comparisons with matching toolchain, flags, cache state and host load. Keep timing targets separate
from work counters. If a row changes observable behavior despite a “no” in the migration column, L11 still applies.

Columns: **Id** | **What** (objective + implementation steps) | **Why** (evidence) | **Ref** (design) | **Files** |
**Gate** (tests + acceptance) | **Deps** | **Risk** | **Mig**.

## 2. Superseded, dropped, renumbered

| Old row | Fate | Reason |
|---|---|---|
| L1.2 receiver-view divergence | dropped | Keep probes p01–p04 in L0.4. Evaluate receiver helper extraction and an explicit `autoref` flag only in L-OWN.8 (A1 §6) |
| L2.1, L2.2 parity | dropped | one frontend after L0.4 |
| L3.6 `program_import` alias spelling | dropped | L0.4 removed `src/frontend_cx/program_import.cpp` and the frontend hooks that could reach it |
| L3.1 | = L-OWN.3 | scope widened: any `&mut` field through `&mut` (A1 §7) |
| L3.2 | = L-OWN.4 | split a (`==` temporaries) / b (rvalue field place) |
| L3.3 | ⊂ L3.3 structured diagnostics (A7 8.3) | wording fix is one case of structured diagnostics |
| L3.4 | = L-OWN.1, raised to phase 0 | soundness bug, not precision |
| L4.3 generic slices first | reordered: L4.3 = instance verdict cache after L4.2 | slices attack ~6.5% of vortex body lines; taint blocks ~90% (A6 §6) |
| L5.1 export index | renumbered L5.2 | A5 order: COMDAT + hygiene first |
| L5.2 vendor requirements | renumbered L5.1b (`@link::library`) | A5 |
| L5.3 profile uuid | closed | answered by A5 §0–§1 (full-closure loader, unit-live retention, single `.text`, link tables) |
| L6.1 | merged into L2.3 | same file, one row (A7 8.4) |
| L7.5 `context(msg)` | dropped from the row | allocating generic context violates N3; typed `wraps` variants instead (A2 §6, LD-016) |
| L9.1 trusted-op ledger | → LC2 + LC5 | provenance rule + contract shapes replace a ledger of names |
| L9.2 Transfer/Share audit (161) | → LC4, count corrected to 173 | verified code lines: Transfer 100, Share 58, ReloadSafe 15 |
| L9.4 unsafe review by class | → LC4 | tagged SAFETY classes |
| L10 8-step list | → L10.0–L10.11 (A4) | order fixed: pinning before borrowing children |
| A7 8.9 "new L7.7" | renumbered L7.12 | collides with A2's L7.7 lazy `defer` |
| A7 8.1–8.8 | 8.1 = L3.7; 8.2 ⊂ L1.3; 8.3 = L3.3; 8.4 = L2.3; 8.5 ⊂ L7.6; 8.6 = L6.3; 8.7 = L6.5; 8.8 = L6.6 | dedupe |
| A8 L-DX.5 bugs | ⊂ L3.7 bug sweep | one sweep row |
| A8 L-DX.9 safe join/select | = L10.6a | same work |
| A1 L-OWN.2 | L0.4 and L-OWN.8 | C++ tests in retirement, receiver refactoring in L-OWN.8 |
| A6 L2.1 amend | dropped | parity gone |

## 3. Phase 0 — correctness and baselines

Phase 0 requires green Windows and Linux suites, no known false accepts and recorded L4.1 baselines.
At [`317aa0c70`](https://github.com/willramanand/crux/commit/317aa0c70b5ebabeac525fd1306c6781b244ee86),
16 of 22 Phase 0 items in the ecosystem roadmap are complete. Full suite results apply to the
named revisions. See the [migration guide](../migration/language.md) for changes to user code.

Hosted Linux Release and Fast checks passed on Clang 23.1.6 and 23.1.7 in
[run 48969460891](https://github.com/willramanand/crux/actions/runs/48969460891) and
[48972791712](https://github.com/willramanand/crux/actions/runs/48972791712).
[Both jobs at `27862a816`](https://github.com/willramanand/crux/actions/runs/48975371436) exposed SQL failures.
[Run 48980956421 at `317aa0c70`](https://github.com/willramanand/crux/actions/runs/48980956421)
checks fixes `6397d308d` and `4007a0887`.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L0.1 | Done. Windows Release at `888abafd9` passed 200 tests. The follow-up fixed benchmark cleanup at `ae11a674c` and HTTP shutdown readiness through `2978543d4` | `bench-builds` previously hit WinError 5 on cleanup | — | Windows CTest, build benchmarks, HTTP tests | `4007a0887` passed 203 tests including benchmarks and HTTP in 2,711.58 s with zero failures. Only `editor-grammars` and `perf-gate-timed` skipped | L0.4 | low | no |
| L0.2 | Done. [Linux staging](linux-vendor-stage.md) builds eleven vendors offline with platform-specific SQLite imports and Linux c-ares configuration. See [counter changes](linux-perf-counters.md) | Fixes cover std roots, filesystem timing, [prewarm cancellation](lsp-prewarm-backoff.md) and sealed annotation formatting | — | recipes, scripts, tests | Native Linux at `961fa087e` passed 198 tests with zero failures. Only `editor-grammars` and `perf-gate-timed` skipped | L0.1 | low | no |
| L0.3 | Done. [Linux CI](linux-ci.md) through `448385111` builds Release and runs Fast on Ubuntu x64 for each push | Detect regressions across Clang patches | — | `.github/workflows/linux.yml`, `scripts/ci-linux.sh` | Both versions passed at `448385111` and `ad5d0efea`. See the later SQL rerun above | L0.2 | low | no |
| L0.4 | Done. Changes through `8747b17a8` retired the Clynx frontend, bootstrap, `--frontend`, parity tools and self-hosting docs. Preserved `frontend-cx-final` at `16a3fbaf5`. Regression tests cover temporary shared borrows, `char` equality and ordering, and closure scope in sealed methods from `aff30bc0b` | The original 550 cases matched. A scan of 841 files found 18 stale `closure_outer` cases fixed in `6258f654e` | D7, A6 §4.2 | parser, driver, CMake, tests | C++ tests cover p01–p04, cross-module views and incremental changes. The parser test passed. Three focused tests passed with both fast and LLVM backends. Windows saw no new reproducible failures. Clean builds took 77.18 s before and 36.67 s after, one sample each | historical tag | high | yes |
| L1.1 | `233be4ff5` collects both tools' build inputs and settings. Through `2db395c74` the driver checks the selected executable and the daemon rejects mismatched IDs. See [build identity](build-identity.md) | Ninja audits covered 378 prior omissions. Compiler edits changed the ID and a std comment preserved it. Mixed pairs with identical file metadata passed targeted Windows Release and Linux Debug tests even on a shared socket | D3.3 | `scripts/compiler_identity.cmake`, `compiler_identity.cpp`, `project_main.cpp`, `noop.cpp`, `daemon.cpp` | Require clean and warm results to agree. Record clean, one-source edit and unchanged build times on a quiet host | L0.4 | low | no |
| L1.3 | Done. `8d34b17e7` established the [registry](diagnostic-registry.md). Lint, diagnostic splits and fixtures landed through `05fae0052` | E0126 and E0213 distinguish linear and borrowed generic arguments. E0127 covers builtin arity, E0212 ambiguous origins, F0001 formatter failures and E0901 unsupported partial moves | D7.1 | `diagnostic_index.inc`, `scripts/gen_diagnostic_index.py`, `tests/test_diagnostic_registry.py` | The scan went from 62 internal references to zero. Registry checks reject duplicate and missing codes | — | low | no |
| L4.1 | Partial. [Object counters](object-validation-counters.md) through `74cc9e17a` separate reused bytes, digest hits and streamed bytes. Add summary rejects by reason, tainted units and functions by effect, checked bodies, borrow runs, requested and new instances, and recomputed partition keys by std and user code | One-body 10k edits had 20 digest hits and zero streamed bytes on each host. Timing was contended | D3.3 | checker, summary, noop, benchmark scripts | Explain the first blocking effect in `--explain-cache`, test all seven A6 probes and report quiet Windows and Linux baselines including a new generic instance | — | low | no |
| L10.0 | Done. [Async handoff](async-handoff.md) through `0942fa32c` derives Transfer and Share from signatures and checks retained slots. Rhift `809023cf` marks five frame loops `@task::local` | `async/p14b` allowed unsafe handoff | D0.1 | async transform, checker, parser, manual 26 and 13 | E0863 at handoff and E0865 at suspension. Generic frames and Transfer-only `@task::no_share` remain checked | L1.3 | med | yes |
| L10.0b | Done. [Cancellation](linear-cancellation.md) through `8e8acdc7e` requires rollback from construction through each suspension. Generic storage checks use final frame layouts | List cleanup through `f64dcaa6d` fixes the forced `ArrayList.drop_range_and_free` recheck by destroying initialized slots in place | D0.4, §8 | async transform, borrowing, instances, manual 07 and 26 | Reject missing rollback with E0208 and trace one rollback per live value | L10.0 | low | yes |
| L10.0b follow-up | Done. `98aae0a4e` enforces [DF.4b](linear-parameters.md) in normal checking. [Generic result checks](generic-result-obligations.md) through `3a5f42aab` reject the `Holder<Result<i32, i32>>.finish` case | Forced instance checks previously reported E9000 wrapping E0301 | §8 | checker, borrowing, instances | Check, build and editor report E0301 at the call. Associated type projections remain open in L3.7 | L10.0b | med | no |
| L-OWN.1 | L3.4 [scopes generic instances](instance-identity.md) to their declarations through `4c2ca1c68`. df5b now passes | p07 accepts `min_m` and reports E0205 for `min_n` and `min_o` during checking. The probe snapshot grew 15.2% | D0.2 | checker, std snapshot, LSP | Repeat final timings on a quiet host. Median CPU ratio was 1.0057 with contention in four of seven pairs | — | med | no |
| LC2 | Partial. [Declaration provenance](std-provenance.md) covers the reserved std root, literal traits, builtins, task and interface roles, reflection bounds and descriptors (`a494b880d`), ranges and flags (`848d49cd0`), and `Bencher`, `Vec3A` and `Mat3` (`e970f8df0`) | `capabilities/p01` and `p02` fail with E0116 | SC §3 | modules, `lang_items.hpp`, `builtin_roles.hpp`, checker, annotations, std | Replace remaining name checks including architecture and SIMD roles. Reject each untrusted twin and update the inventory | L0.4 | low | yes |
| LC1a | Done. `c8f442d79` [visits each shared marker obligation once per query](marker-memo.md) | p06 at depth 24 dropped from 6.36 CPU seconds to under 0.3 on Windows Release | SC §5 | checker | Identical verdicts on 193 inputs and std checks for Windows and Linux targets | — | low | no |
| L10.11a | Done. [Reactor timer heap](reactor-deadlines.md) through `4932f0084` preserves Windows wakes during mixed waits. Custom reactors need `register_timer` and `waker` | The raw Windows wait handle limit remains. Timers no longer consume those slots | D6.10 | task, reactor, timer, context | Focused Windows and Linux runs completed 1,000 concurrent deadlines and 10,000 sleeps | — | low | yes |
| L3.7 | Partial. Earlier fixes covered [terminating matches](terminating-match-expressions.md), s09, name lookup and [s19](local-task-results.md). New fixes cover [callable `fails`](callable-fails.md), `own` expression type arguments, [closure results and E0414](closure-expression-results.md) through `6e83b5346`, wildcard and nested cleanup through `a7c75b8cd`, and forced `iter::count` and `PgConn.copy_in` loan checks through `053946363` | Open cases include results hidden in associated types such as `I.Item`, null substitution, private `meta::Record` fields, `defer` E0202 wording, s26 `&R` E0902, supertraits, `&&I` dereference, V-024 and POSIX/Winsock E0611 | D0.5 | parser, checker, borrowing, lowering, compiler tests | Compare normal and forced checks on projected results. Port remaining A2/A8 cases with old failures, exact diagnostics or successful lowering, and negative controls | L0.4 | low | no |
| L6.3 | Done. `b7fa908a1` selects ABI imports by target, checks interface `@fails` tags and documents existing APIs without changing visibility. See the [std doc gate](std-doc-gate.md) | Windows cleared E0611. Linux cross-target generation cleared 943 E0700 and 37 E0704 errors | D7.5 | `tests/test_doc_examples_std.py`, `doc/check.cpp`, std sources | `doc-examples-std` passed natively on Windows `888abafd9` and Linux `993d1b926` | — | low | no |
| L3.5 | Done. `0390834d3` sets the [SysV variadic register count](fast-sysv-variadics.md) in `al` | Linux calls such as `fcntl` fell back to LLVM | — | `codegen/fast_x64.cpp` | All 73 cold phase6a units used fast_x64 on Linux. LLVM stayed unloaded | L0.2 | low | no |
| L-DX.10 | Done. `f71f36773` added 27 scenarios and 22 variants. Keep each fixture and update its expectation with the owning change | Only 5 of 27 compiled on the first attempt in A8 | A8 | `tests/ergonomics/scenarios`, `tests/test_scenarios.py` | Check exit status and diagnostic sequences for all 49 files. s09 now lowers on both backends and s19 accepts a handled fallible task | — | low | no |

## 4. Phase 1 — foundational simplification

Gate: principle adopted in spec; migration infrastructure live before the first breaking change of phase 2.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L6.7 | Adopt the Complexity and Inference Principle + feature-evaluation criteria F1–F8 + Inference-Publication Rule into the spec (design section, normative) | every later row is judged by it | D §0.2–0.3, D3.1 | spec | user approves text | — | low | no |
| L11.1 | Create docs/migration/language.md. For every break include its ID, version/commit, what + why, old → new, grep/regex, rewrite rule, new diagnostic, verify step | user decision (breaking OK, guide required) | D7.8 | docs/migration | first entry lands with the first breaking row | — | low | — |
| L11.2 | `clynx fix --migrate <id>` or `--migrate all` applies mechanical fix-its (dry-run diff default) | mechanical migration for users + agents | D7.8 | fix-it engine (needs L3.3 `fixes[]`) | per-entry fix-it test | L3.3 | med | — |
| L11.3 | Write the self-contained agent pack in docs/migration/AGENT-BRIEF.md | user decision | D7.8 | docs | dry run on one package | L11.1 | low | — |
| L3.3 | Structured diagnostics: `kind`, `rule`, `origin[]`, `fixes[]`; fill E0202/3/4/7/8/9, E0302, E0863, E0902 (incl. "conflict demonstrated" vs "could not establish" split + legal rewrite note); LSP consumes `fixes[]`, delete message parsing as each lands; footer `clynx explain` | 0 notes / 0 fixes on all probes; LSP parses text at 43 sites (A7 §3) | D7.2 | diagnostic_render.cpp, checkers, lsp/features_actions.cpp | per-code JSON golden; LSP action tests; 16 probes ≥ 8/10, fixes non-empty where mechanical | L1.3, L0.4 | med | no |
| L2.3 | `features.toml` inventory (= L6.1): feature → parser/checker/borrow/snapshot/LSP/lowering/diags/tests; generates capabilities JSON 2.0, README table, spec status appendix; delete hand string main.cpp:242–333 | ≥11 false entries in the hand string (A7 §5) | D7.3 | new file, main.cpp, project_main | inventory CTest (evidence exists + passes; negative codes) | L6.2 | low | no |
| L6.2 | Doc limitation rule (every "not yet" pairs with `expect-error`) + contradictions: i128, ArrayList Transfer, README claims, ch6 return sources, stage table, UTF-8 headings, `@codegen::naked` planned, spec l.505 `.map_error` vs manual 09:229, spec destructor block (l.528–539), std/memory/core.cx:283 stale comment, manual 04 default bodies, spec L981, uuid.cx:5–6 O0 claim | A7 §5.1–5.2, A2 §5, A8 B6/B7, A5 §8 | D7 | spec, manual, README | doc build fails when a limit is lifted | — | low | no |
| L6.5 | Docs layering + rationale recovery: restore ledger lines for ids still cited (or strip ids); spec stage table generated; arch-doc status header lint | ledger (787 D-ids) deleted in 76cfb9886 | D7.6 | docs/ledger.md, lint | 0 dangling `.md`, 0 unresolved D-ids | L2.3 | low | no |
| L6.6 | Naming sweep Crux → Clynx in user-visible output (binaries, env, cache dir, schema, messages) | A7 §6 | D7.7 | strings, CMake | grep test on user-visible output | L0.4 | low | yes |
| LC1 | Caps bitset + SCC fixpoint + per-generic formula; one `caps()` replaces marker_rule / plain_rule / zero_valid / `traits()` copy loops / type_facts; `src/capabilities.def`; snapshot carries Caps | Copy ≥8 implementations; recompute per query (A3 §2) | SC §5 | new src/capabilities.{hpp,cpp,def}, checker.cpp 1244–1748, 3661–3706, 6330, 30416–30573, std_snapshot.cpp | zero verdict diffs over std + tests; p06 linear | LC1a, L0.4 | med | no |
| LC3 | `impl not X;` + redundant-`impl unsafe` lint (error in std); migrate 8 phantom fields; delete redundant opt-ins; fix MySql SAFETY doc | A3 C2, p04 | SC §4 | parser, checker, std files listed in SC §1 | `impl not Share` then `T: Share` → E0863 "opted out at"; lint fires on fixed_bit_set | LC1 | low | yes |
| LC4a | Audit unsafe generic containers, erased owners and cross-thread handoffs before changing storage or borrowing. Record escape points, destructor order, affinity and required bounds per type. Correct the MySql comment | A3 p04/p07, D2.2 | SC §9 | stdlib/std, checker.cpp, tests/test_compiler.py | each type has a reviewed contract, a non-Transfer negative test where applicable, a positive valid owner and a drop-count test. Block the flip on any unresolved escape | LC3 | high | no |
| LC6 | Check opt-in public Copy and Plain promises, including conditional generic promises. Retain private inference and layout dependencies. Reject unsafe overrides | A3 C1, LD-041 | SC §2, D1.1 | checker.cpp, interface_text 33545 | reject invalid promises at their declarations. Preview eligible exports and affected callers without automatically publishing incidental guarantees | LC1 | med | yes |
| L7.12 | Surface consolidation: delete `pub(std)` (816) → `pub(pkg)`; unreserve `public`, `spawn` and `tasks`; `inline`/`noinline` → `@codegen::*`; lang constructs resolve lang items without import (`gen fn`, `size_of`) | A7 §7 #8–9 | D1.5 | parser.cpp:30, std | old spellings hit a migration diagnostic; sweeps done | L3.3, LC2 | med | yes |

## 5. Phase 2 — ownership and borrowing ergonomics

Gate: vortex + std + packages build after sweeps; borrow-work counter within budget.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L-OWN.3 | (= L3.1) canonicalise implicit `&mut` place reborrow to `&mut *place`; delete 38 workarounds (std 31, packages 7; e.g. array_list.cx:686, weft ws.cx:337–433) | probe `ownership/p05` | D2.6 | borrowing.cpp 6357–6420, checker | v1/v2/v7 accept; conflict variant E0202; synthesized Borrow keeps operand span | L0.4 | low | no |
| L-OWN.4 | (= L3.2a/b) same-full-expression temporaries in `store_scan`; rvalue field place | probe `ownership/p06` | D2.6 | borrowing.cpp 4960, 5244, 6115 | t1/t12/t14 accept; `let v = temp().view()` stays E0902 with "bind" fix-it; dropck test for temporaries with destructors | L0.4 | med | no |
| L-DX.1 | `&mut T → &T` coercion at known non-generic expected types; none during generic inference | vortex `&*` 774 | D2.4 | checker.cpp `coerce` ~13930; spec §6 | `fail_no_mut_to_shared_coercion.cx` compiles; write-while-shared E0202; vortex green | — | low | no |
| L-DX.2 | Priority under revised LD-031. Allow legal moves of returned bindings and owned fields, including by-value `self`, arrow results, built-in `ok` and `err` payloads and selected `if` and `match` values | 3,110 direct return candidates (audit §3) | D2.5 | checker, spec, manual, migration guide | Compare explicit and implicit moves, including loans, deferred reads and remaining-field drops. Preserve non-return checks and block syntax. Verify forced instances, both backends and editor results | L0.1 | low | optional |
| L-OWN.5 | Instance-level borrowedness; `ref` only on pub types with literal loan fields; merge std twins (BufReader/Reader) | probes p09 r1–r3; twins | D2.1 | checker `contains_borrow`, E0207 sites, borrowing.cpp ref-struct paths | r1–r3 accept for `u32`, reject for `&u32`; pub literal-loan type without `ref` → error + fix-it; audit "ref instance never on heap" assumptions | L-OWN.1, LC4a | med | yes |
| L-OWN.6 | Prototype borrowed parameters and an `Owned` bound (LD-017). Audit unsafe containers and prove loan containment before considering a default change or deleting `<ref T>` and `ref type` | ~590 `<ref T>`; user-unfixable E0204 | D2.2 | checker instantiate_type, bounds, borrowing.cpp generic-body rules, std | p09 r4–r6 accept; borrowed closure to `thread::start` → "needs Owned"; `ArrayList<StringView>` local ok / stored in owned struct rejected; **borrow work ≤ +5% on synthetic vortex**; audit list closed | L-OWN.5, L4.1, LC4a | **high** | yes |
| L-OWN.7 | Redundant-`from` lint + `clynx fix` sweep; then union default for ≥2 borrowed inputs + caller diagnostic; manual ch6:4 fix | 527 bare `from self`; 528 elidable | D2.3 | checker, lint | p10 f1–f6 + union case | L3.3 | low | yes |
| L-DX.7 | `for` over exclusive view yields `&mut`; Iterator default methods | A8 C7 | D2.7 | checker for-loop, std/iter.cx | s08/s18/s22 fail_* pass | L-OWN.6 | med | yes |
| L-DX.8 | Receiver-driven method lookup (defining module of the receiver type) | A8 C9 | D2.9 | checker `find_method` | s04 without `import std::string`; ambiguity rules tested | L7.12 | med | no |
| L7.2 | `Deref`/`DerefMut` (receiver + field access only; own methods win + shadow lint; hover shows step; never auto-`.lock()`) | `.get()` chains (A8 C8) | D2.9 | checker.cpp, stdlib/std/ops.cx, LSP navigation | own methods win, ambiguous candidates reject, no implicit lock, hover shows each step | — | med | no |

## 6. Phase 3 — incremental semantic architecture

Gate: clean == incremental on vortex, classic and incremental_fuzz at every step.

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L4.2 | Effect log + replay: every `++body_effects` → `record_effect`; summary v4 `fx` lines; replay in `take_summary`; mark stays an assertion under `--verify-incremental` | taint: vortex 1,500/1,512 units, borrow work 98.1% of cold | D3.2 | checker.cpp, summary.hpp/.cpp, borrowing.cpp | vortex edit `units_summarized` ≥ 1,400, borrow work ≤ 30% of cold, outputs identical; tampered `fx` → SummaryStale (security review) | L4.1 | med | no |
| L4.2b | Partition / placement memo keyed by unit effect multiset | partition took 835 ms of 4,941 ms in the Linux sample (audit §3) | D3.3 | codegen/cgu.cpp, instances.cpp, main.cpp:2920 | partition ≤ 20% of today | L4.2 | med | no |
| L4.3 | Instance verdict cache (template fingerprint + canonical substitution + layouts + impl identities + consts) | next cost after taint | D3.3 | instances.cpp, checker instance clone path | changed-layout instance re-checks; unchanged reused; edit instance checks ≈ new instances | L4.2, L-OWN.1 | med | no |
| L4.4 | Split surface hash: decl / layout / borrow-export / inline; importer key uses only consumed parts | early cutoff (A6 §2.2) | D3.3 | checker.cpp 33545–34440, build_cache.cpp | flipping a replace bit re-keys callers only | L4.2 | med | no |
| L-OWN.8 | Extract `resolve_call_receiver_view` and distinguish autoref from an explicit loan. Receiver views package-scoped: package-internal summary section; fix-it for cross-package rejects; hover + api-diff; summary-edge counter | 0 published views; location-dependent acceptance | D2.8 | borrowing.cpp helper, summary, LSP | same-package accept without view; cross-package reject + fix-it; incremental callee view change | L4.4, L0.4 | med | no |
| L4.5 | Metadata + memory: stop rebuilding whole-program manifest/JSON per edit; memory sampling at 1/4/default workers | no-op spends 138 of 146 ms validating manifest at 1M lines | D3.3 | noop.cpp, manifest | record peak memory by worker count, reduce bytes rehashed on no-op, verify unchanged artifacts | L4.1 | low | no |
| L4.6 | Diagnose the sqluuid warm miss with strict snapshot rejection tracing. Async operation support already shipped in v4 (`4a071d4a9`, `e866aef8b`). Check incomplete wiring, synthesized methods and dropped dependencies before changing eligibility | A5 §1.4, 153 modules | D5 | std_snapshot.cpp:5929–5967, 6281–6312, tests | `std_snapshot_hit=1` warm on eligible sql facade imports. Compare snapshot on/off diagnostics and behavior. Incomplete snapshots must still be refused | L4.1 | med | no |
| L4.7 | Continue cross-package inlining A4–A7 | avoid repeated cross-package codegen work | [inline plan](xpkg-inline.md) | use its implementation map and preserve producer fingerprints | run the A4–A7 cases and compare edited producer results against a clean build | earlier inline stages | med | no |
| L4.8 | Quiet-host Windows baseline incl. link of 1,570 objects; O2 private edit + link-only profiled | contended-host numbers unusable (A6 §1.4) | D3.3 | bench scripts | Windows numbers with spread | L4.1 | low | no |
| L4.9 | Per-package checked snapshots (generalise std snapshot) | end state: edit checks only edited package | D3.3 | std_snapshot.cpp generalised | hydrate == check, one field at a time | L4.2–L4.4 | high (schema) | no |
| L4.10 | Parallel body checking via `BodyResult` | cold `.bodies` scaling | D3.3 | `Phases::bodies` | byte-identical outputs at 1/N workers; TSan | L4.2 | med (threading) | no |
| L1.4 | `--emit-deps` depfile from the no-op input manifest | external build systems; ID closure check | D3.3 | main.cpp, noop.cpp | depfile ⊇ opened files | L1.1 | low | no |

## 7. Phase 4 — callables and resource management

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L7.3 | Contextual closure typing: params + return from Fn bound / `&Fn` / `own Fn` / fn ptr / field / typed let; generic `U` from `=>` body; without immediate context require locally typed parameters, infer the expression result, reject silent void and never consult later calls (LD-032); bare `f: FnMut(..)` anonymous bound | 504/681 written returns; >85% have context | D4.1 | parser.cpp closure_literal, checker call-arg inference order | each context kind; `Iter.map` generic `U`; B3 regression; sweep drops ≥ 80% of annotations; ≤ 1% vortex edit | L3.7 | med | no |
| L7.8 | Move-capture inference (M1 body-move, M2 copyable in owning context) | capture lists 100% `move` | D4.3 | checker `scan_closure` | E0205 cases accepted; E0201 note; mutation of inferred copy rejected | L7.3 | low-med | no |
| L7.4 | `&mut FnOnce(A): R [+ Transfer]`; delete `erase_borrowed_once` (service.cx:576) | only unsafe closure eraser in std | D4.3 | checker call-interface conformance, lowering vtable `call_once` + drop flag | call once / twice (E0201) / never (caller drops) / cross-thread scoped | L7.3 | med | no |
| L-DX.4 | Capture-free `own Fn` (fn item / capture-free literal, null env, no alloc) | dummy captures in weft | D4.3 | checker `boxed_closure`, `owned_closure_coercion` | s11 fail_* pass; alloc count 0 | — | low | no |
| L7.9 | Generic fn values + generic non-header `export C fn` + `ffi::callback` | per-type hand trampolines | D4.3 | checker, lowering, symbol naming | pointer to instance; C trampoline per closure type; `--emit-llvm` ABI diff unchanged | L7.3 | med | no |
| L7.10 | Callable hygiene: `fails` in callable types; lint "bound stricter than needed" + redundant `ref` on Fn bounds (57); std `retain`/`sort_by` kinds | A2 §4 #9 | D4.3 | parser, lint, std | lint tests; std sweep | L7.3 | low | yes |
| L7.7 | Lazy `defer stmt` or `defer { … }` (checked + emitted per exit; no captures; no control transfer or await out); migrate 23 thoth sites | `defer b.flush(); b.push(4);` E0202; 0 uses in std/packages/vortex | D4.2 | spec §9, parser, borrowing.cpp exit edges, lowering | X6 shape accepted; exit-time value; control transfer rejected; results handled | L3.3 | med | yes |
| L7.11 | `consume self;` (type's module only) skips destructor; document X5 and X7 | linear commit idiom needs destructuring today | D4.5 | parser, checker | Txn commit skips only the outer drop, fields drop once, rollback remains intact on error, invalid receiver or remaining linear field rejected | — | low | no |
| L-DX.3 | Opt-in derived Eq/Hash/Order via `const for` default bodies; remove std.hash/Flags privilege | 52 hand impls; std-only privilege (checker 30083) | D1.3 | std/ops.cx, checker | `probe_enum_eq.cx`; field-not-Eq diagnostic; default-body perf on L4.1 | LC2 | med | no |
| L-DX.6 | `own I` + `std::any` (owned fat ptr, drop slot, `new T as own I`, downcast) | weft di.cx unsafe | D2.9 | checker 5439, lowering vtable, std/any.cx | E0901 file passes; drop once; Transfer rules | LC4a | **high** | no |
| L7.6 | Teaching tables (callback decision, exit behavior = design §8 matrix backed by trace tests p10–p16) + LSP ownership hovers (view, origin, Caps + failing path, captures, live-across-await, alloc marker) | A2, A7 8.5 | D7.4, §8 | manual, lsp/features_navigation.cpp | each matrix cell has a trace test; hover tests; live editor check | L3.3, L-OWN.8 | med | no |
| D4.6 | Make BufWriter linear. Require recoverable `finish` or explicit `abort`. Preserve unwritten bytes and keep durability separate | LD-035, current drop ignores flush failure | D4.6 | stdlib/std/io/buffered.cx, tests | inject short writes and failures. Caller-directed retry writes the tail once. Error cleanup, cancellation and drop never retry. Reject incomplete success paths | L10.0b | high | yes |

## 8. Phase 5 — std consolidation

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L5.0 | fast_x64 per-function COMDAT + `/OPT:REF` / `--gc-sections` | single `.text`; `Uuid.nil()` O0 = 1.23 MB, links bcrypt | D5 | codegen/fast_x64.cpp ~3305/6255, main.cpp ~4211 | uuid O0 exe < 250 KB, no bcrypt import; PDB line tables valid | — | med (COFF section limits) | no |
| L5.1a | Std import hygiene: leaves not facades; split `crypto::kdf`; lint "no facade import inside std" | 37% via facades | D5 | 239 std files, sql/pg/auth.cx:18 | uuid closure ≤ 25 modules; 0 facade imports in std | — | low | no |
| L5.1b | Link demand from reached externs + `@link::library`; delete tables modules.cpp:2347/2385, main.cpp:2958 | hardcoded vendor tables | D5, SC §7 D | reachability.cpp, sys/vendor | sqluuid builds on Linux without vendor libs; security: bounded lib name charset + count | — | low | no |
| L5.2 | Export index (old L5.1) | full-closure loader (modules.cpp ~1668) | D5 | summaries, std_snapshot.cpp, modules.cpp follow/visit | sqluuid ≤ uuid + 2 modules; coherence fixtures | L5.1a, L4.6 | med | no |
| L5.3 | Declaration-only std loading | — | D5 | loader | uuid cold check loads bodies only of reached modules | L5.2 | med | no |
| L5.4 | Derived contract card (alloc / panics / blocks / thread) in doc JSON, HTML, hover; `--check-conventions`. Document `new T` allocation vs `T.new()` construction. Flag hidden allocation (LD-040) | 139 prose panic mentions, 0 tags | D5 | doc generator, reachability | 100% pub fns carry a card; golden for 10 fns, including allocating and allocation-free constructors | — | low | no |
| L5.5 | Naming sweep (`try_` = fails only; `_in` allocator; Duration; iterator/error names; `_to` encoders) | A5 §3 | D5 | std | guide entries, fix-it tests and std suite green | L5.4 | low (wide churn) | yes |
| L5.6 | Consolidation: one stream interface family, delete SqlCancel, AsyncIoResult/AsyncTlsResult, private hex/base64/ascii/int-parse copies; File impl Flush; BufRead; BufReader `using(alloc)` | A5 §3.2 | D5 | std | unique definitions verified by search, migrated std suite and round-trip stream tests green | L7.1, L7.5 | med | yes |
| L7.1 | StringView `impl Eq, Order, Hash`; `==` across String/StringView; delete 5 `same_sv` + consumer `eq_sv` | probe `stdlib/sveq` E0102 | D5 | std | sweeps done | — | low | yes |
| L7.5 | Result as sealed std owner + `map_err, or_err, ok, err, is_ok, is_err, unwrap_or, unwrap_or_else`; no generic allocating `context()` | 49% of mapping arms drop the cause | D4.4 | parser.cpp:5556, std/result.cx | try + map_err chains; `wraps` unchanged | L7.3 | low | yes |
| LD-033 | Add opt-in debug traces for error returns | reconcile the trace promise with observed behavior | D4.4 | compiler options, lowering, runtime | trace propagation when enabled. Verify identical generated code, ABI and storage with tracing off against a trace-free build | L1.1 | med | no |
| LD-034 | Defer let-else. Count nested matches remaining after Result adapters | avoid redundant syntax | D4.4 | std and consumer scenarios A8 | publish before and after counts. Any later proposal must require a diverging else and equivalent exit cleanup | L7.5 | low | no |
| LD-039 | Defer borrowed errors. Test provenance across propagation, wrapping, temporaries and suspension | avoid escaping payloads | D4.4 | checker.cpp, borrowing.cpp, async_transform.cpp, tests | require a proof and negative escape cases for each path before reconsideration | loan and async test coverage | high | no |
| LC5 | Sealed contract shapes: `Region` unsafe interface + `create` lang item, `NoDrop` bound, StableList, scope / foreign-symbol lang items, `Unique<T>`; delete name-keyed tables | fresh_loan etc. keyed by fn names (A3 C10) | SC §6 | checker 26670–26675, 26923–26951, 27133–27142, 11723–11731; std/memory | arena suite; user pool implementing Region (+); same-shape non-lang fn (−); "no `&self` free" fuzz per impl | LC2, LC1 | med | yes |
| L5.7 | Retain HTTP and general primitives including the SQL interface and pool. Extract database drivers including SQLite and ODBC, SMTP and policy helpers to first-party packages | A5 §4, LD-038 | D5 | stdlib/std, clynx-packages/packages | test migrated consumers and driver targets. Compare QUIC/H3 import and link costs after L5.1b before deciding its placement | sql-split, L5.1b | high | yes |

## 9. Phase 6 — async and concurrency

Order: L10.1 → (L10.2 ∥ L10.3) → L10.4 → L10.5 → L10.6 → L10.7 → L10.8 → L10.9 → L10.10 → L10.11b–d (L10.0,
L10.0b, L10.11a done in phase 0; L10.6a may ship right after L10.0).

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| L10.1 | Diag quality: parse `async` in interface / closure / `async gen` → E0901 "not yet"; recursion hint names the hand state machine | E0003 today (p03/p05/p08) | D6.9 | parser, checker | p03/p05/p08 → E0901 | L1.3 | low | no |
| L10.2 | Parking `block_on` + `block_on_spin` + `block_on_with(park)`; leaves return `unsupported` instead of blocking; rhift `async_wait.cx` migration | >1M polls in 500 ms (p11) | D6.2 | task.cx, thread.cx/sys futex, timer.cx, context.cx | p11 ≤ 3 polls, CPU ~0; stale wake ASan; freestanding link | — | low | yes |
| L10.3 | `task::Context` → `task::Cx` + `task::waker` split | naming (D1126); 05's `PollCx` not taken (LD-015) | D6.8 | std/task, consumers | mechanical sweep | — | low | yes |
| L10.4 | Flow-based pinning: `pin` param modifier, structural `fixed`, pin facts with P1–P5, E0211, one shared post-check pass; `Operation.poll(pin self)`; std `&mut self` audit for Fixed holders; safe `spawn_in(pin slot)` | D1127 audit rows 8–13, 19 gaps (A4 C3) | D6.3 | parser, AST, new pass, std/task | ≥ 25-case adversarial matrix (accept + reject per audit row), debug + release; guards fail on old compiler; written proof sketch | L10.1, L10.3 | **high** (memory safety) | yes |
| L10.5 | Lift E0209 for `async fn` + frame drop-order guarantee + sync `defer` across await; remove async_sql `AtomicShared`/Mutex dodge | p02/p09/p18; 92 + 90 sites | D6.3 | async_transform.cpp:720–817, lowering/async.cpp:282 | p02/p09/p18 run under ASan; drop order per state; A/B fewer atomics/locks per query | L10.4, L7.7 | **high** | yes |
| L10.6 | (a) `join/join3/select/Either` library (= L-DX.9; after L10.0); (b) `async let` in-frame children; (c) `Group` + `.Op` path + LocalExecutor ready queue | no safe join → unsafe in apps (A8 C11) | D6.4 | std/task, parser, transform | keep repeated borrowed `select` restricted pending address stability and progress proof (LD-036). Test cancellation, repoll and a constantly ready peer. Check E0202 and children borrowing locals; drop at every state; alloc counter flat; TSan cross-thread wake | (a) L10.0; (b)(c) L10.5 | med | no (`tasks` is reserved, `async let` is new) |
| L10.7 | Cancellation: ambient `Cx.scope`, leaf rule, `timeout/shield/cancel_scope/checkpoint/yield_now`; `block_on` root ctx + `block_on_ctx`; trace tests incl. live linear | A4 C6 | D6.5 | std/task, context.cx | leaf check ≤ 1% on `tcp_1000_echo` | L10.6 | med | no |
| L10.8 | `defer await expr;` shielded under executor grace; `AsyncTlsStream` close_notify through it; `async drop fn` deferred | A4 C7 | D6.7 | parser, transform | close_notify on graceful exits, synchronous fallback on abrupt drop or grace timeout, exactly one resource release | L7.7, L10.5, L10.7 | med | no |
| L10.9 | `@task::not_across_await` → E0923 on MutexGuard, RwLock guards, cell guards, MainThread tokens | p13 accepted | D6.6 | transform, std | p13 → E0923 | L1.3 | low | yes |
| L10.10 | Syntax: async fn in interfaces (static, `H.m.Op`, `ErasedOp` caller storage), async closures, `task::boxed` recursion, `async fn main`, streams / `async gen` last | A4 C9 | D6.9 | parser, checker, std | positive and negative fixture for each form, no hidden allocation for recursion, prototype lending Fn, reject overlapping mutable calls and allow sequential reuse after the loan ends. Consider AsyncFn kinds only on evidence of insufficient bounds (LD-037) | L10.6 | med | no |
| L10.11 | (b) `blocking::Pool` + DNS off executor (async_tcp.cx:795); (c) async channel / `Notify` / jobs-handle-as-Operation; (d) `LocalExecutor.run_for(budget)` | A4 C10 | D6.10 | std/task | DNS leaves the polling thread, channel wakes once, budget bounds ticks, freestanding links without reactor | L10.2 | low | no |

## 10. Phase 7 — validation and hardening

| Id | What | Why | Ref | Files | Gate | Deps | Risk | Mig |
|---|---|---|---|---|---|---|---|---|
| LC4 | Tagged SAFETY audit (= L9.2 + L9.4): `/// SAFETY(<class>)` lint (error in std); tag 173 opt-ins + 1,798 blocks; `Unique<T>` removes M1 (28); M7 (49) human audit; recheck LC4a contracts after the generic changes; per-class test template; compile-fail test with non-transferable element per generic container | 20% of blocks have SAFETY comments; MySql doc false | SC §9 | std, lint | count per class tagged + reviewed; per-container compile-fail tests | LC3, LC4a, LC5 | low (volume) | no |
| LC7 | Remove D-bucket std knowledge: `@runtime::hook`, `@link::library`, `const fn` for const_constructors, general derive for Flags/Hash, `@test` | 61 sites | SC §7 | modules.cpp, checker, build_cache.cpp:839–845, lowering/abi.cpp:691–695 | 0 D-bucket string compares (grep gate) | LC2, L-DX.3, L5.1b | low | no |
| LC8 | InteriorMut is Transfer iff contents Transfer (never Share); explicit `impl not Transfer` on MainThread, reactor `local_only` and every type found by the audit | Rust rule; intent rides on accident (p07) | D1.4 | checker / caps table | audit list closed; MainThread still rejected by `thread::start`; deleted `impl unsafe Transfer` lines counted | LC3, LC4 | med | yes |
| L9.3 | Backend matrix: bounds/overflow/shift/misaligned/cleanup through fast x64, LLVM debug, LLVM opt; fallback counted separately | N12 | — | tests | matrix green | — | low | no |
| L9.5 | Panic across C API: `--deny-panic-from` example + fallible wrapper | N14 | — | manual ch17 | example builds | — | low | no |
| L6.4 | Flaky / stale gates: LSP incremental counter test, perf gate schema, dead doc links | — | — | tests | stable over 20 runs | — | low | no |
| L8.1 | `check --target T --test` compiles test programs; `--lint` covers `tests/`; `slice::eq` inference; u8 ascii import rule; fmt long lines; lockfile line endings | papercuts | — | project_main.cpp, checker.cpp, formatter.cpp | invalid test programs fail check and lint, inference and import fixtures pass, formatting and lockfile rewrites are idempotent | — | low | no |
| L8.2 | Needless-`discard` lint — **measure first** what share of vortex's ~9.3k `discard` are needless | A8 §7 | D2.9 | lint | measurement report, then lint | — | low | no |
| L8.3 | fmt-cx pointer type argument | pointer syntax drifts | — | formatter.cpp, tests/test_fmt_cx.py | pointer type argument round-trips and second format is unchanged | — | low | no |
| L11.4 | Run the agent pack on clynx-packages → veyl → rhift → vortex-crux (→ thoth if added); each run's misses fix guide/fix-its before the next | proof of migration | D7.8 | — | each repo builds + tests after pack | L11.1–3 | med | — |

## 11. Long term

| Id | What | Condition |
|---|---|---|
| L-SH | Self-hosting: one deliberate port of the C++ frontend to Clynx from tag `frontend-cx-final` | after the language is frozen (spec stable, L phase done) |
| D1.6 | Keep generators experimental (LD-030) | reconsider stabilization only when L10.10 streams can share their implementation |
| — | `async drop fn` | only on G5.1 evidence after `defer await` |

## 12. Critical path

```
L0.4 → L0.1 → L0.2 → L0.3
L0.4 → (L1.1, L3.7, LC2)
L0.4 + L1.3 → L3.3 → L11.2
L1.3 → L10.0 → L10.0b
L4.1 → L4.2 → (L4.2b, L4.3, L4.4) → L-OWN.8 → L4.9
L-OWN.1 + LC4a → L-OWN.5 → L-OWN.6 (gate: L4.1 counters)
LC1a + L0.4 → LC1 → LC3 → LC4a → L-DX.6
LC1 + LC2 → LC5
LC4a + LC5 → LC4 → LC8
L7.3 → (L7.8, L7.4, L7.9, L7.10, L7.5)
L7.7 + L10.4 → L10.5 → L10.6b/c → L10.7 → L10.8
```

Prioritize L-DX.2 under the revised LD-031 decision. Finish LC2 and L3.7. Collect quiet timings
for L1.1 and L3.4 alongside the remaining L4.1 measurements.
The dependency column controls ordering within each phase. Where the ledger requests evidence, collect it before expanding the approved scope.
