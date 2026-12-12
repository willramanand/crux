# Clynx language review: final report

Status: review, 2026-12-11. Digest of [language-simplicity-audit.md](language-simplicity-audit.md) and its
appendices; design detail in [language-simplification-design.md](language-simplification-design.md); order in
[language-simplification-roadmap.md](language-simplification-roadmap.md); choices in
[language-decision-matrix.md](language-decision-matrix.md) and [language-decision-ledger.md](language-decision-ledger.md).
Appendix refs: A1–A8 = `lang-review/01..08-*.md`.

## 1. Top 10 improvements

| # | Improvement | Payoff | Evidence | Roadmap |
|---|---|---|---|---|
| 1 | Close the soundness holes: async op Transfer from the frame, instance cache keyed by scope id, std trust by sealed provenance, cancel × linear rule | safety claims become true | probes async/p14b, ownership/p07, capabilities/p01–p02; lowering/async.cpp:282 | L10.0, L-OWN.1, LC2, L10.0b |
| 2 | Effect log + replay instead of per-unit taint, then instance verdict cache | incremental builds work on generic code (vortex: 1,500/1,512 units tainted today) | A6 §1 | L4.2, L4.3 |
| 3 | `&mut T → &T` coercion at known non-generic expected types | removes 774 `&*` in vortex | A8 C1 | L-DX.1 |
| 4 | Implicit move on `return local` / `ok(local)` / tail expression | ~3.4k `return move` sites | A8 C2 | L-DX.2 |
| 5 | Generic params admit borrows by default; `Owned` bound when needed | deletes ~590 `<ref T>`, twin std types; unlocks `ArrayList<StringView>` | A1 §1–§2 | L-OWN.5, L-OWN.6 |
| 6 | One spelling family for capability facts + memoized derivation | five spellings → one; 2^n marker check → linear | A7 §2.2, A3 C9, probe capabilities/p06 | LC1, LC3, LC5 |
| 7 | Structured diagnostics: notes, fix-its, registry, LSP on structure | every friction fix above can ship a mechanical fix-it | A7 §3 | L1.3, L3.7 |
| 8 | Contextual closure typing + move-capture inference | 504 of 681 closure literals write a return type that context already fixes | A2 §1.2 | L7.3, L7.8 |
| 9 | Lazy `defer` + `defer await` | `defer` usable at all (0 uses in std/packages/vortex today) | A2 §2.4 | L7.7, L10.8 |
| 10 | Declaration-only loading + export index + per-fn sections | `Uuid.nil()` at O0: 54 modules / 1072 fns / 1.23 MB today | A5 §0.1 | L5.0–L5.3 |

## 2. Five largest architectural risks

| # | Risk | Why it is large | Mitigation |
|---|---|---|---|
| 1 | Open soundness holes (L10.0, L3.4, module-name privilege, cancel × linear) | the safety model is the product; each is a false accept today | phase 0, each with a regression probe shown to fail on old code |
| 2 | L0.4 frontend retirement switches the production lexer/parser | default `--frontend=crux` runs the Clynx lexer/parser via `lex_hook`/`parse_hook` (main.cpp:612–624); retirement changes what parses every build | keep receiver probes p01–p04 as C++ tests; diff the C++ parse of std + packages + vortex before switching |
| 3 | Flipping the generic default to admit borrows | every std unsafe container must be audited for borrowed `T`; inference cost could grow | prototype behind a flag; gate borrow work ≤ +5% on synthetic vortex (L4.1 harness); container audit list first |
| 4 | Lifting E0209 via flow-based pinning | memory safety of self-referential frames; 20-row pinning audit (D1127) | pin before borrowing children (A4 order fix); E0211; drop-order guarantee; probes per audit row |
| 5 | Per-unit taint / incremental architecture | without the effect log, every inference feature above makes builds slower | effect log first, Inference-Publication Rule as a hard gate for every new inferred fact |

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

Four ownership forms + two loan rules; no lifetime parameters; explicit `own`/`move` outside return/scope-end;
`linear` + `consume`; explicit Fn kinds in signatures; Result + `try`, no exceptions; panic = process termination;
`impl unsafe X` as the single trust point; executor-free async ops; no preprocessor; C ABI + freestanding; HTTP in std
(user decision).

## 5. Biggest build-perf opportunities

| Opportunity | Evidence | Roadmap |
|---|---|---|
| Effect log + replay (kill per-unit taint) | 1,500/1,512 vortex units tainted; borrow work 98.1% of cold | L4.2 |
| Instance verdict cache (template body fingerprint + canonical substitution; needs L3.4's scope-id key first) | A6 §2.3; checker.cpp:4530 | L4.3 |
| Per-unit partition / instance placement memo keyed by effect multiset | ~1.1 s of 5 s vortex edit is whole-program recompute (A6 §6) | L4.2b |
| Split surface hash in 4 parts → early cutoff | A6 §2.2 | L4.4 |
| Memoized marker derivation | 2^n: n=24 → 12.8 s | LC5 |
| Declaration-only loading + export index | full-closure loader (modules.cpp ~1668) | L5.2, L5.3 |
| COMDAT / per-fn sections in fast_x64 | single `.text` (fast_x64.cpp:3305) | L5.0 |
| Std snapshot covering sql family | misses every sqluuid build (153 modules) | L4.6 |

## 6. Biggest ergonomics opportunities

| Opportunity | Count removed | Roadmap |
|---|---|---|
| `&mut → &` coercion | 774 `&*` (vortex) | L-DX.1 |
| Implicit `return` move | ~3.4k | L-DX.2 |
| Default-borrowable generics | ~590 `<ref T>` | L-OWN.6 |
| `from` default + lint | 528 | L-OWN.7 |
| Closure return inference | 504 | L7.3 |
| Lift E0209 | 92 `AtomicShared` + 90 `.lock()` in async_sql | L10.4–L10.6 |
| E0902 canonicalisation fix | 38 workarounds | L-OWN.3 |
| Derived Eq/Hash via `const for` defaults | A8 C3 | L-DX.3 |
| Error mapping keeps cause | 49% of arms drop it | L7.5 |

## 7. Changes that most distinguish Clynx

| Change | Distinction |
|---|---|
| Borrow safety without lifetime parameters: four forms, two rules, `from` provenance | Rust-class safety at near-C++ surface weight |
| Inference-Publication Rule: inference never crosses a package boundary unless written down | fast, predictable incremental builds by construction |
| Sealed lang-item provenance: std is ordinary code plus a few sealed markers | no name-based magic; the trust base is a list |
| Executor-free async ops with flow-based pinning (no `Pin<P>`) | async usable on freestanding / embedded / game loops |
| Lazy `defer` + `linear` + cancel-as-error-exit | one cleanup matrix covering every exit, including cancellation |
| Structured diagnostics with fix-its for every migration | breaking changes are mechanical for users and agents (L11) |
