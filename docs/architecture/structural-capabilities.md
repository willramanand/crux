# Structural capabilities and sealed std trust

Proposed design of 2026-12-11, updated 2026-12-12. Soundness fixes take priority. LD-017 authorizes a
borrowed-generics prototype subject to the unsafe storage audit, proof of loan containment and a 5% ceiling on
additional borrow work. LD-041 approves opt-in public Copy and Plain promises. The capability model and
spellings below are proposals. Part of the language simplification set:
[audit](language-simplicity-audit.md), [design](language-simplification-design.md) (D1.2), [roadmap](language-simplification-roadmap.md)
(LC1–LC8), [matrix](language-decision-matrix.md), [ledger](language-decision-ledger.md). Evidence appendix:
[A3 capabilities note](lang-review/03-capabilities-trusted-contracts.md); probes `C:/repos/tmp/lang-review/capabilities/p01..p07`.

## 1. Problem

| Problem | Evidence |
|---|---|
| Five spellings for capability facts: prefix keyword, `impl`, `impl unsafe`, annotation, module-name privilege | A7 §2.2 |
| Copy implemented ≥8 times; Plain/ZeroValid recomputed per query; markers outside the `TypeTraits` bitset | A3 §1–§2; `TypeTraits` crux.hpp:499–529 |
| Marker check is exponential: `marker_rule` (checker 1552–1748) has no memo | probe p06: n=24 → 12.8 s for one bound |
| Std privilege by module **name**: a user unit declaring `module std::memory::core;` gains InteriorMut and Uninit semantics | probes p01, p02 (exit 0 vs 7); 13 `is_memory_module` + 9 `is_atomic_module` sites |
| No negative marker: std fakes `impl not Share` with phantom raw-ptr fields, which also kill Transfer, which then needs an `impl unsafe Transfer` | 8 sites: sql/async_sql.cx:1139, 2337, 2910, 3267, 3374, 4028, 4164; task/reactor.cx:120 |
| Redundant unsafe opt-ins (structural verdict already true) | fixed_bit_set.cx:15/18/21, store.cx:116/119/122, pg/conn.cx:6533/6535, tds/conn.cx:155/157 (p04) |
| Wrong SAFETY justification | mysql/conn.cx:660 (claims scalars only; `compress_codec` holds `u8*`) |
| Intent riding on accident | MainThread is non-Transfer only because InteriorMut kills Transfer (p07) |
| Trusted contracts keyed by fn names (Arena.create fresh_loan, ArenaList, Scope.start, Library.symbol) | checker 26670–26675, 26923–26951, 27133–27142 |
| Pub Copy is implicit: adding a private `String` field silently breaks downstream copies | A3 C1 |

Verified std counts (this worktree): code `impl unsafe` lines **173** (Transfer 100, Share 58, ReloadSafe 15);
A3 counted 175, roadmap L9.2 says 161. `unsafe {` blocks 1,798, 356 (19.8%) with nearby SAFETY text (A3 §8, rerun in audit §3).

## 2. The capability set

One table, one spelling family. "Derived" = computed from structure; a statement can only assert (checked),
remove (safe), or add under `unsafe`.

| Capability | Meaning | Derived rule | User spelling | Bound |
|---|---|---|---|---|
| Copy | bitwise duplicate is a valid second value | all fields Copy, no destructor, not linear; `&T` yes, `&mut T` no | private: inferred; pub: `P impl Copy;` assertion (LC6, LD-041); conditional `Pair<T: Copy> impl Copy;` | `T: Copy` |
| Plain | bytes are the value (no padding, no destructor, no pointers needing provenance) | layout rule (plain_rule 1244–1432) | pub assertion `P impl Plain;` | `T: Plain` |
| Zeroable | all-zero bytes are a valid value | per-field `zero_valid` | none | `T: Zeroable` |
| Transfer | may move to another thread | all fields Transfer; raw ptr no; InteriorMut: per D1.4 | `impl not Transfer;` / `impl unsafe Transfer;` | `T: Transfer` |
| Share | `&T` may be used from several threads | all fields Share; InteriorMut no | `impl not Share;` / `impl unsafe Share;` | `T: Share` |
| ReloadSafe | survives hot reload | no borrows, no closures | `impl not ReloadSafe;` / `impl unsafe ReloadSafe;` | `T: ReloadSafe` |
| Owned | holds no loan | not `borrows` after substitution | none (derived only) | `T: Owned` (new, D2.2) |
| NoDrop | no destructor, no cleanup | not `cleanup` | none | `T: NoDrop` (new; replaces Arena special case checker 11723–11731) |
| Linear | must be consumed | `linear struct`, field linear | prefix `linear` (changes use-site rules) | `<linear T>` widening prefix |
| Borrowed | instance holds a loan | per instance (D2.1) | `ref` only on pub types with literal loan fields | — |
| internal only | cleanup, destructor, interior, never_drops, mut_borrows, loan_drop, immovable | derived | none | none |

Under LD-041, export only explicitly promised Copy and Plain guarantees. Check each at the declaration
against all permitted type arguments, including conditional generic promises. Continue inferring both facts
privately. Neither may be granted unsafely. A migration preview lists eligible guarantees and dependent uses
before maintainers select which commitments to publish. In particular, current padding-free layout alone
does not authorize publishing Plain.

User spelling summary: conformance statements (`impl X`, `impl not X`, `impl unsafe X`) and bounds. No prefix for
Copy/Plain (A3 proposed `pub copy struct`; matrix M-03 picks the statement form so add/remove/unsafe-add share one
family). User `impl unsafe Plain` / `impl unsafe Copy` stay rejected (computable facts; A3 rejected ideas).

## 3. Sealed lang-item provenance (LC2)

Proposed normative rule (from A3 C10):

1. A compiler privilege attaches to an **item identity**: a declaration in a unit with `shipped_std` provenance (path
   under `CRUX_STDLIB_DIR` **and** module `std…`) carrying a sealed annotation `@runtime::lang_item(id)` or
   `@runtime::builtin(id)`.
2. Sealed annotations outside shipped std are errors (E0801 exists for `builtin`; extend to `lang_item`).
3. A user `module std::…` declaration is an error ("module root `std` is reserved"). Closes the p01/p02 class on day one.
4. Every compiler check by module string or std type name is replaced by `lang_items[id] == decl`. The table is
   filled at std load and carried by the snapshot. A CI grep test bans `module_name ==`, `is_memory_module`,
   `is_atomic_module` and `name == "<StdType>"` outside the table builder.
5. Matching a signature never confers anything: each contract has a negative test where a same-shape user fn gets
   ordinary rules.

Build cost: one table lookup replaces a string compare. Migration: users who declared `module std::…` (none known)
must rename. Acceptance: p01, p02 compile errors; grep gate green; per-lang-item negative test.

## 4. Negative markers (LC3)

| Field | Content |
|---|---|
| Rule | `T impl not Share;` / `impl not Transfer;` / `impl not ReloadSafe;` / `impl not Copy;` removes a derived capability. Safe (removing a capability cannot be unsound), no SAFETY doc. |
| Lint | `impl unsafe X` where the structural verdict already holds → error in std, warning elsewhere |
| Diagnostics | `T: Share` on an opted-out type → E0863 "opted out at …" |
| Migration | 8 phantom fields → `impl not Share;`; their forced `impl unsafe Transfer` lines deleted; redundant opt-ins deleted; MySql SAFETY doc fixed |
| Acceptance | `impl not Share` then `T: Share` → E0863 with location; redundant lint fires on the fixed_bit_set lines |

## 5. Memoized derivation (LC1a now, LC1 full)

```
Caps = bitset {copy, cleanup, destructor, linear, never_drops, interior, borrows, mut_borrows, loan_drop,
               share, transfer, reload_safe, plain, zero_valid, immovable}
caps(type_id) -> Caps        // type_id = interned canonical instance id
```

| Part | Rule |
|---|---|
| Leaf table | one row per type form (int, float, ptr, `&T`, `&mut T`, fn ptr, slice, array, optional, tuple, interface object, closure, async frame) in `src/capabilities.def` |
| Nominal | Combine field bits by their own rules (all for Copy, any for cleanup or loans), then apply `declared(S)`; declared = `impl unsafe X` (adds, with param-bit needs), `impl not X` (removes), assertions (checked), sealed lang-item roots (InteriorMut, Uninit, Atomic, `Unique`) by identity |
| Recursion | Use strongly connected components of the type graph. Start universal properties true and existential properties false. Propagate changes through reverse edges until stable. Reject cycles requiring infinite layout first |
| Generics | `caps(S<T>)` computed once as a monotone bit formula over `caps(T)`; an instance evaluates the formula, no walk; measure formula size and cap expansion by sharing repeated subexpressions |
| No trait solver | markers come only from declared adds with param-bit needs; a bound check is a bit test |
| Interface | Caps + per-param formula in `interface_text` and the std snapshot; retain layout and every observed field dependency even when assertions replace private spelling in the public contract (L4.4) |
| Closures / async | closure caps follow the same per-bit rules over captures; async frame caps per D0.1 (signature-determined, body-checked) |

LC1a (phase 0) adds only the per-type memo to `marker_rule` so p06 visits each completed subproblem once. Key by canonical type, marker and relevant bounds in the checking context. Never publish provisional results from a recursion cycle. LC1 (phase 1)
replaces marker_rule / plain_rule / zero_valid / `traits()` copy loops / type_facts with `caps()`; the frontend-only
tuple settle (`src/frontend_cx/program_import.cpp:1389–1410`) disappears with L0.4. Gates: zero verdict diffs over
std + tests; p06 n=24 < 0.3 s. Build cost: O(types) instead of O(2^n); snapshot load with no marker walk.

## 6. Sealed contract shapes (LC5)

The compiler knows one lang item per **contract shape**, never per std type name.

| Shape | Interface | Trusted part | Replaces |
|---|---|---|---|
| Region (arena / pool / slab) | `@runtime::lang_item("region") pub unsafe interface Region { unsafe fn alloc_slot<T: NoDrop>(self: &Self): &mut Uninit<T>; }` plus safe lang-item `create(r: &R, value: T): &mut T` with fresh-loan semantics | one `alloc_slot` per allocator + "no `&self` method invalidates slots" (doc + fuzz test per impl) | name-keyed fresh_loan for Arena.create/try_create; ArenaList store plan; D959 special case → `T: NoDrop` |
| StableList | elements never move while borrowed | impl | ArenaList.get carried_view by name |
| Scope | join-before-return | `@runtime::lang_item("scope")` on Scope.start / Pool.scope | scoped_spawn / scope_entry name tables |
| Foreign symbol | symbol valid while Library alive | `@runtime::lang_item("foreign_symbol")` | Library.symbol / load_table names |
| Unique owner | `Unique<T>`: propagate Transfer and Share subject to the owner contract. Preserve unique ownership, cleanup, and non-Copy and non-Plain status | one compiler rule | 28 M1 opt-ins (ArrayList/Box-like) become structural |

Packages may implement `Region` with `impl unsafe Region` (same trust level as `impl unsafe Share`), with no compiler
edit. Rejected: region types in the type system (Cyclone; too big), keeping name tables (spoofable, blocks package
allocators).

## 7. Std knowledge buckets

Token sites from A3 §6 (`p05-std-knowledge/scan.py`; both frontends at `16a3fbaf5`, classified again in audit §3. Recount the C++ tree after L0.4).

| Bucket | Meaning | Sites today | Target | How |
|---|---|---|---|---|
| A fundamental | syntax desugars to a std item (ops, Option/Result, slices, literals, Fn*, Iterator, Range, Poll/Context, Caller, PanicInfo) | 268 | all via lang-item id; count stays, string compares → 0 | LC2 |
| B intrinsic | compiler implements the op (meta builtins, Atomic, memory ops, InteriorMut, Uninit, Simd, math.fast) | 352 | one builtin-id table keyed by `@runtime::builtin` | LC2 |
| C trusted contract | std code whose invariant the compiler trusts (Arena, ArenaList, Scope, Library) | 44 | ~5 shape lang items | LC5 |
| D ordinary library | removable special cases (Flags/Hash sugar, fmt Handler, test, runtime hooks by import, link tables, const_constructors) | 61 | 0 | LC7: `@runtime::hook`, `@link::library`, `const fn`, general derive (D1.3), `@test` |

## 8. Internal vs user-facing syntax

| User-facing | Internal only |
|---|---|
| `impl X;` assertion (pub Copy/Plain), `impl not X;`, `impl unsafe X;`, bounds `Copy, Plain, Zeroable, Transfer, Share, ReloadSafe, Owned, NoDrop`, `linear`, `<linear T>`, `ref` (pub literal-loan types only), `unsafe interface Region` (implementers) | Caps bits cleanup/destructor/interior/never_drops/borrows/mut_borrows/loan_drop/immovable; lang-item ids; per-param formulas; Unpin-like `immovable` (no user trait, A3 C6); no `?Sized` (no unsized by-value types) |

## 9. Trust audit (LC4 = L9.2 + L9.4)

Every `impl unsafe` and `unsafe {}` carries `/// SAFETY(<class>): …` (lint; error in std). Classes: owner, immutable,
sync, handle, confined, carried, ffi, init, pun, raw-rw, parts, alloc. Current std opt-in classes (A3 §8, heuristic over 176 raw matches including documentation, before filtering to 173 code lines):
M1 owner 28 (→ `Unique<T>` → 0), M2 immutable 31, M3 sync 41, M4 handle 24, M5 confined 1, M6 carried 2, M7 unclear 49
(human audit first). Block classes: FFI 63% (1,139) → candidate `extern "C" safe fn` for pure-value C functions. Add the
`Owned` audit of unsafe generic containers (D2.2) to the same pass.

## 10. Sequencing and design questions

Seal provenance and memoize existing queries in phase 0. Phase 1 introduces LC1, LC3 and the LC4a audit of
unsafe storage, erased owners and thread handoff. That audit precedes L-OWN.5, L-OWN.6 and L-DX.6. LC6 implements LD-041 once LC1 is ready. Add LC5 contract shapes in phase 5. Complete LC4 and LC7 in phase 7 before changing InteriorMut in LC8.

| Reference | Question | Proposed handling |
|---|---|---|
| LD-041 (approved) | Checked public Copy and Plain promises | Preview inferred capabilities before migration. Let maintainers select public promises, including conditional assertions for generics. Keep private inference and prohibit unsafe overrides |
| LD-014 | InteriorMut currently prevents Transfer | Consider changing this rule only after LC3 and the affinity audit |
| Q3 (A3) | does a user `module std::atomic;` fn get intrinsic lowering? | moot after LC2 rule 3; add a negative test anyway |
| Q2 (A3) | tuple-settle loan-fact drift | moot after L0.4 (path is `src/frontend_cx/program_import.cpp`, Clynx bridge only) |
