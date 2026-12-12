# Clynx language review: final report

Review of cairn `16a3fbaf5`, 2026-12-11, updated after user decisions on 2026-12-12.
Digest of [language-simplicity-audit.md](language-simplicity-audit.md) and its
appendices; design detail in [language-simplification-design.md](language-simplification-design.md); order in
[language-simplification-roadmap.md](language-simplification-roadmap.md); choices in
[language-decision-matrix.md](language-decision-matrix.md) and [language-decision-ledger.md](language-decision-ledger.md).
Appendix refs: A1–A8 = `lang-review/01..08-*.md`.

**Approved direction.** Fix soundness first. Allow narrow shared reborrows and moves of returned bindings and fields,
infer closure types from context, infer receiver views within packages with explicit external contracts and
replay compiler effects only with clean and warm parity. Prototype borrowed generics subject to an audit,
proof of loan containment and at most 5% additional borrow work.

**Decisions recorded on 2026-12-12.** Keep generators experimental until streams can share the implementation.
Offer opt-in debug error traces with zero cost when disabled. Measure residual nesting after Result adapters
before considering let-else, which would require a diverging else. Defer borrowed errors until their lifetimes
are proven through propagation, wrapping, temporaries and suspension. Restrict repeated borrowed selection
pending address and progress proofs. Prototype lending Fn with no overlapping mutable calls. Consider separate
AsyncFn kinds only if existing bounds fall short. Preserve explicit `new T` allocation and distinguish
`T.new()` constructor calls in documentation and allocation diagnostics. Keep HTTP and general primitives,
including the SQL interface and pool, in std. Move database drivers including SQLite and ODBC, SMTP and policy
helpers to first-party packages. Measure QUIC/H3 after link-demand fixes before deciding placement.

**Four follow-up choices.** Revised LD-031 allows a legal move from an owned field at return, including
a field of by-value `self`. Explicit `move` stays valid. Use immediate context or typed parameters
and infer closure expression results without consulting later calls (LD-032). Require linear BufWriter completion
with recoverable `finish` or explicit `abort`, without implicit retries (LD-035). Infer privately and check
opt-in public Copy and Plain promises, including conditional generic promises. Forbid unsafe overrides and preview
migration (LD-041). All twelve choices have a direction. Other recommendations below remain proposals.

## 1. Top 10 improvements

| # | Improvement | Payoff | Evidence | Roadmap |
|---|---|---|---|---|
| 1 | Resolve four correctness risks including async op Transfer from the frame, instance cache keyed by scope id, std trust by sealed provenance, cancel × linear rule | reject invalid handoffs and fake std privileges, enforce rollback | probes async/p14b, ownership/p07, capabilities/p01–p02; lowering/async.cpp:282 | L10.0, L-OWN.1, LC2, L10.0b |
| 2 | Effect log + replay instead of per-unit taint, then instance verdict cache | incremental builds work on generic code (vortex: 1,500/1,512 likely tainted in the generated workload) | A6 §1 | L4.2, L4.3 |
| 3 | `&mut T → &T` coercion at known non-generic expected types | 774 `&*` candidates in vortex | A8 C1 | L-DX.1 |
| 4 | Allow implicit moves of returned owned bindings and fields, including built-in `ok` and `err` payloads | 3,110 direct return candidates (audit §3) | A8 C2 | L-DX.2 |
| 5 | Prototype generic parameters that admit borrows and require `Owned` at escapes | deletes ~590 `<ref T>`, twin std types; unlocks `ArrayList<StringView>` | A1 §1–§2 | L-OWN.5, L-OWN.6 |
| 6 | One spelling family for capability facts + memoized derivation | five spellings → one; 2^n marker check → linear | A7 §2.2, A3 C9, probe capabilities/p06 | LC1, LC3, LC5 |
| 7 | Structured diagnostics: notes, fix-its, registry, LSP on structure | every friction fix above can ship a mechanical fix-it | A7 §3 | L1.3, L3.3, L3.7 |
| 8 | Contextual closure typing + move-capture inference | 504 of 681 package literals write a return type. Test which can use context | A2 §1.2 | L7.3, L7.8 |
| 9 | Lazy `defer` + `defer await` | `defer` usable at all (0 uses in std/packages/vortex today) | A2 §2.4 | L7.7, L10.8 |
| 10 | Declaration-only loading + export index + per-fn sections | `Uuid.nil()` at O0: 54 modules / 1072 fns / 1.23 MB today | A5 §0.1 | L5.0–L5.3 |

## 2. Five largest architectural risks

| # | Risk | Why it is large | Mitigation |
|---|---|---|---|
| 1 | Open correctness risks (L10.0, L3.4, module-name privilege, cancel × linear) | the safety model is the product; the first three admit invalid programs and cancellation lacks a clear obligation | phase 0, each with a regression probe shown to fail on old code |
| 2 | L0.4 frontend retirement switches the production lexer/parser | default `--frontend=crux` runs the Clynx lexer/parser via `lex_hook`/`parse_hook` (main.cpp:612–624); retirement changes what parses every build | keep receiver probes p01–p04 as C++ tests; cover the `closure_outer` discrepancy from the 841-file comparison (audit §3) |
| 3 | Flipping the generic default to admit borrows | every std unsafe container must be audited for borrowed `T`; inference cost could grow | prototype behind a flag; gate borrow work ≤ +5% on synthetic vortex (L4.1 harness); container audit list first |
| 4 | Lifting E0209 via flow-based pinning | memory safety of self-referential frames; 20-row pinning audit (D1127) | pin before borrowing children (A4 order fix); E0211; drop-order guarantee; probes per audit row |
| 5 | Per-unit taint / incremental architecture | untracked effects can block reuse or leave stale verdicts | effect log first, Inference-Publication Rule as a hard gate for every new inferred fact |

Also notable: decision rationale was lost when the ledger (787 D-ids) was deleted in 76cfb9886; this review's ledger
restarts it.

## 3. Most unnecessary complexity

| Complexity | Count / evidence | Replace with |
|---|---|---|
| Five spellings for capability facts | A7 §2.2 | conformance statements + bounds (structural-capabilities.md) |
| Std privilege by module name | 13 `is_memory_module` + 9 `is_atomic_module` sites | sealed lang items |
| Opt-in borrowed generics `<ref T>` | ~590 in std | default admit, `Owned` bound |
| `pub(std)` | 816 sites | package visibility |
| Redundant `from` | 528 elidable | union default + lint |
| ≥8 Copy implementations | A3 §2 | one Caps derivation |
| Published receiver views `.{}` | 0 uses | inferred in package, tool-written at boundary |
| Redundant `impl unsafe` opt-ins | fixed_bit_set.cx, store.cx, pg/conn.cx, tds/conn.cx (A3 p04) | delete; derivation covers them |
| `erase_borrowed_once` | service.cx:576 | `&mut FnOnce` |
| Hardcoded vendor link tables | modules.cpp:2347/2385, main.cpp:2958 | `@link::library` |

## 4. Keep unchanged

Four ownership forms, two loan rules, no lifetime parameters and explicit ownership transfers at ordinary calls,
`linear` with explicit completion obligations; explicit Fn kinds in signatures; Result + `try`, no exceptions; panic = process termination;
`impl unsafe X` as the single trust point; executor-free async ops; no preprocessor; C ABI + freestanding; HTTP in std
(user decision).

## 5. Biggest build-perf opportunities

| Opportunity | Evidence | Roadmap |
|---|---|---|
| Effect log + replay (kill per-unit taint) | 1,500/1,512 synthetic units likely tainted; borrow work 98.1% of cold | L4.2 |
| Instance verdict cache (template body fingerprint + canonical substitution; needs L3.4's scope-id key first) | A6 §2.3; checker.cpp:4530 | L4.3 |
| Per-unit partition / instance placement memo keyed by effect multiset | 835 ms of a 4,941 ms Linux edit went to partitioning (A6 §1.4) | L4.2b |
| Split surface hash in 4 parts → early cutoff | A6 §2.2 | L4.4 |
| Memoized marker derivation | 2^n: n=24 → 12.8 s | LC1a, LC1 |
| Declaration-only loading + export index | full-closure loader (modules.cpp ~1668) | L5.2, L5.3 |
| COMDAT / per-fn sections in fast_x64 | single `.text` (fast_x64.cpp:3305) | L5.0 |
| Std snapshot covering sql family | misses every sqluuid build (153 modules) | L4.6 |

## 6. Biggest ergonomics opportunities

| Opportunity | Candidate sites or evidence | Roadmap |
|---|---|---|
| `&mut → &` coercion | 774 `&*` (vortex) | L-DX.1 |
| Implicit `return` move | 3,110 direct returns | L-DX.2 |
| Default-borrowable generics | ~590 `<ref T>` | L-OWN.6 |
| `from` default + lint | 528 | L-OWN.7 |
| Closure return inference | 504 in packages | L7.3 |
| Lift E0209 | 92 `AtomicShared` + 90 `.lock()` in async_sql | L10.4–L10.6 |
| E0902 canonicalisation fix | 38 workarounds | L-OWN.3 |
| Derived Eq/Hash via `const for` defaults | A8 C3 | L-DX.3 |
| Error mapping keeps cause | 49% of arms drop it | L7.5 |

## 7. Changes that most distinguish Clynx

| Change | Distinction |
|---|---|
| Borrow safety without lifetime parameters: four forms, two rules, `from` provenance | the origin of a returned loan can be read from its signature |
| Inference-Publication Rule: inference never crosses a package boundary unless written down | limits which callers must be rechecked |
| Sealed lang-item provenance: std is ordinary code plus a few sealed markers | no name-based magic; the trust base is a list |
| Executor-free async ops with flow-based pinning (no `Pin<P>`) | async usable on freestanding / embedded / game loops |
| Lazy `defer` + `linear` + cancel-as-error-exit | one cleanup matrix covering every exit, including cancellation |
| Structured diagnostics with migration IDs | fix-its handle mechanical edits and the guide explains judgment calls (L11) |
