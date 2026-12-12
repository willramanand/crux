# Clynx language simplification: target design

Design review of 2026-12-11, updated after user decisions on 2026-12-12. The ledger records the scope of
approval. Other details remain proposals. This document does not change the specification.
Audit (current state + evidence): [language-simplicity-audit.md](language-simplicity-audit.md). Capability model:
[structural-capabilities.md](structural-capabilities.md). Order: [language-simplification-roadmap.md](language-simplification-roadmap.md).
Contested choices: [language-decision-matrix.md](language-decision-matrix.md); decision ids LD-nnn:
[language-decision-ledger.md](language-decision-ledger.md). Appendix refs A1–A8 = `lang-review/01..08-*.md`.

## 0. Principles

### 0.1 Non-negotiables (from the review brief)

Every change below is checked against these. Short codes are used in the per-change tables.

| Code | Rule | Code | Rule |
|---|---|---|---|
| N1 | no garbage collector | N9 | no class inheritance |
| N2 | no automatic reference counting | N10 | no exceptions |
| N3 | no implicit heap allocation | N11 | no weakened safety |
| N4 | no hidden ownership transfer | N12 | no checks removed in optimized builds |
| N5 | no hidden synchronization | N13 | no whole-program analysis for ordinary code |
| N6 | no mandatory async runtime | N14 | keep C ABI + freestanding |
| N7 | no textual preprocessor | N15 | no build-time cost without measured justification |
| N8 | no unrestricted implicit conversions | | |

### 0.2 Complexity and Inference Principle (proposed normative text)

> A Clynx program states ownership, external contracts and actions with observable costs, including allocation,
> synchronization, suspension and failure. The compiler may infer facts that follow predictably and safely from
> local code or declared contracts, without adding hidden runtime work or weakening diagnostics. An inferred fact that a consumer
> outside its body reads is published in the defining item's interface fingerprint; inference never reads another
> unit's body. Prefer a general rule, structural capability or library operation to a new special case. Give each fact one
> spelling. Reserve sealed annotations for compiler contracts and named annotations for explicit policy and hints.

Evaluation of the principle against the evidence:

| Clause | What it buys | Evidence it is right | Risk | Verdict |
|---|---|---|---|---|
| State boundary facts | API stability; separate compilation | A1 §5 (alternative B leaks private edits into API); A6 §3 | some writing at pub items | adopt |
| State run-time-visible facts | N3, N4, N5 hold by construction | A8 §6 rejects last-use implicit move; A2 §6 rejects implicit boxing | — | adopt |
| Infer local facts | targets ~590 `<ref T>`, 528 `from`, 504 closure return types, 774 `&*` | audit §3, §5.5 | inference order bugs | adopt with per-feature acceptance tests |
| Inference-Publication Rule | incremental builds stay per-unit | A6 §3; vortex taint 1,500/1,512 units shows what unscoped effects cost | fingerprint churn if facts flap | adopt; `--explain-cache` names the flipped fact |
| One spelling per fact | concept count drops | five capability spellings (A7 §2.2) | migration churn | adopt; fix-its for every move |

### 0.3 Feature-evaluation criteria (for spec adoption)

Recommendation for L6.7. Make the principle normative after user review. Put the evaluation criteria in the
specification's design guidance. They govern feature proposals, while measured budgets belong to the roadmap.
For each proposal, compare keeping the current rule, composing existing rules, a library solution and the proposed
compiler change. Record allocation, copying, reference counting, synchronization, dispatch, runtime dependencies,
generic instantiation, incremental invalidation, diagnostics and freestanding behavior. Explain how to teach the
result. Evaluate each feature against all eight criteria.

| # | Criterion | Measure |
|---|---|---|
| F1 | Passes N1–N15 | checklist in the design row |
| F2 | Justifies its concept and token cost through measured simplification or a necessary safety repair | counted on std + packages + vortex (excluding generated `out/`) |
| F3 | Local reasoning: a reader can predict behavior from the body and the signatures it calls | no body-to-caller inference edges outside the package |
| F4 | Build cost measured | A/B on the L4.1 harness; budget stated in the row (default ≤ 1% vortex edit, ≤ 5% for borrow-heavy work) |
| F5 | Diagnostics exist before the feature: every new rejection has a code, a rule name and, if mechanical, a fix-it | registry entry (L1.3) |
| F6 | Migration is mechanical or listed | Entry in the planned L11 guide and a fix-it for mechanical changes |
| F7 | One implementation | C++ only after L0.4; shared tables generated, never hand-ported |
| F8 | Evidence of demand | consumer counts, scenario corpus (A8), or a soundness need |

## 1. The small core

Everything else in this document is inference, sugar, or library over these.

| Concept | Rule | Kept from today? |
|---|---|---|
| `T` | A binding owns its value until transfer or scope exit. D2.5 allows an implicit move at return | Return spelling changes |
| `own T` | unique heap owner; transfer always visible at the call site | yes |
| `&T` | shared loan | yes |
| `&mut T` | exclusive loan; coerces to `&T` where a non-generic `&T` is expected (D2.4) | coercion new |
| R1 | a loan lives until its last transitive use | yes |
| R2 | a value holding a loan is a borrowed value; it is local to the loan's scope | yes, now per instance (D2.1) |
| Provenance | a returned loan comes from the receiver; without a receiver, from every borrowed input; `from` narrows (D2.3) | default widened |
| `linear T` | must be consumed on every success exit; destructor runs on error-class exits (§8) | yes |
| Capabilities | Copy, Plain, Zeroable, Transfer, Share, ReloadSafe, Owned, NoDrop: structural, memoized, one spelling family | consolidated (structural-capabilities.md) |
| Cleanup | reverse-order drop + lazy `defer` on ordinary exits and cancellation, panic terminates | `defer` redesigned (D4.2) |
| Errors | `Result` + `try` + `fails`; no exceptions | yes |
| Trust | `unsafe {}` and `impl unsafe X` only; std privilege only via sealed lang items | sealing new |

## 2. Per-change format

Large changes carry the full field table. Smaller ones use the compact table in their section with the same
fields condensed. Field names: Existing, Root cause, Rule (syntax + semantics), Alternatives, Safety model,
NN check, Compiler, Std, Runtime, Build cost (incl. incremental), Diagnostics, Tooling, Migration, Acceptance.

For compact entries, use the linked audit finding for the current behavior and cause, the matrix for alternatives
and rationale, and the roadmap row for the file map, compatibility and test gate. Apply these defaults unless the
entry overrides them. A checker-only rule changes neither runtime representation nor std APIs. Retain the explicit
spelling as the comparison case, verify equivalent lowered behavior and compare warm and clean checks. Each
rejection reports the violated rule and source location through D7.2. A changed public fact must be recorded
according to D3.1. A breaking change requires a migration entry and any mechanical repair under D7.8.

## D0. Correctness first

### D0.1 Async operation Transfer/Share from the frame (L10.0)

| Field | Content |
|---|---|
| Existing | Op struct markers checked at checker.cpp:17583–17595 with only borrowed params as fields; `async_transform.cpp:822–830` refills fields later. Probe `async/p14b`: op holding a non-Transfer `Shared<u32>` across await is accepted by `thread::start`. |
| Root cause | marker check runs before the frame exists |
| Rule | Unless explicitly local, an operation promises Transfer only when all parameters do. Compute this guarantee before checking caller bounds. The transform then checks every frame slot (locals live across an await, child ops): a non-Transfer slot in a Transfer op = **E0865** "`s: Shared<u32>` is kept across `await` in a Transfer operation; mark `@task::local async fn`". `@task::local` makes the op never Transfer. Check Share independently by the same rule and suppress both guarantees on local-only operations. |
| Alternatives | (a) derive markers from the frame (Rust auto-trait leakage): body → caller edge, destabilizes the public contract; (b) ops never Transfer: kills MT executors and `blocking::Pool` handoff. Both rejected (A4 C4). |
| Safety model | closes a data race (non-atomic refcount on two threads) |
| NN check | N11 fixed; N13 kept (no body leak); N5/N6 unaffected |
| Compiler | `async_transform.cpp` slot check; checker signature marker; parser `@task::local` |
| Std | ops that keep `Shared`/thread-affine values across await get `@task::local` (migration list) |
| Runtime | none |
| Build cost | one bit test per frame slot |
| Diagnostics | E0865 with slot name + await line; note naming `@task::local` |
| Tooling | LSP hover on async fn shows live-across-await set (D7.4) |
| Migration | `@task::local` on flagged std/package ops; migration entry yes |
| Acceptance | p14b has a non-Transfer **parameter**, so handoff fails with E0863. A separate operation with transferable parameters and a non-Transfer **local** across suspension must fail with E0865. Its `@task::local` variant fails at handoff with E0863; Transfer-only frames pass; generic instance with non-Transfer `T` rejected per instance; std + rhift build |

### D0.2 Instance identity (L3.4 = L-OWN.1)

| Field | Content |
|---|---|
| Existing | `make_instance` (checker.cpp:4530) keys by `"Box2<" + spelled arg name + ">"` (4559–4567); a parameter `V` from two scopes with different bounds shares one instance. Probes `ownership/p07` min_m (false E0205), min_n (false accept), min_o (E9000 ICE at lowering/statements.cpp:235). |
| Root cause | parametric args keyed by spelling, not identity |
| Rule | instance key = spelling + declaring-scope id + capability bits (`same_param_traits` fields, 4577) |
| Alternatives | Rechecking every lookup avoids stale reuse but duplicates work. A scope key preserves reuse within one declaration |
| Safety model | generic body check becomes sound; lowering backstop stays as an assert |
| NN check | N11 fixed |
| Compiler | `make_instance`, `scope_type_parameter`, std_snapshot instance keys, LSP |
| Std/Runtime | none |
| Build cost | instance count may grow slightly; measure `instance_name_bytes` and snapshot size |
| Diagnostics | min_n → E0205 at check, not E9000 |
| Migration | fix test df5b (test_compiler.py:16578) bodies; no user migration |
| Acceptance | min_m accept, min_n E0205, min_o rejected at check; debug + release + `CRUX_INTERNAL_RECHECK_INSTANCES=1` |

### D0.3 Std trust by sealed provenance (LC2)

Full design in [structural-capabilities.md](structural-capabilities.md) §3. Summary: privilege = shipped-std unit
**and** sealed `@runtime::lang_item(id)` / `@runtime::builtin(id)`; user `module std::…` is an error; a CI grep gate
bans module-name compares outside the lang-item table builder. Closes probes `capabilities/p01`, `p02`.

### D0.4 Cancellation × linear (L10.0b)

| Field | Content |
|---|---|
| Existing | dropping a suspended op drops live slots, including linear ones, through their destructor (lowering/async.cpp:282 `drop_async_frame`); undocumented (A2 §2.1 X7) |
| Root cause | no rule was written for the third exit kind |
| Rule | **cancellation is an error-class exit**: exactly like a failing `try`, linear values run their destructor (rollback) and the success obligation does not apply. Written in manual 07 + 26 and the cleanup matrix (§8). |
| Alternatives | forbid linear values live across await (too strict: DB transactions over async connections are the main use); require `defer await` for linear values (depends on D6.7) — both in the matrix |
| Safety model | Require a synchronous rollback destructor for each live linear slot at any cancellable state, including by-value parameters before first poll. Reject a slot without one |
| NN check | N11 kept; N10 kept (no unwinding) |
| Compiler | E-code for "linear type without destructor live across await" (reuse E0208 family with a cancellation note) |
| Runtime | unchanged (current lowering is already this) |
| Build cost | Inspect initialized slots per suspension state |
| Acceptance | trace tests: cancel at each state with a live linear Txn → rollback once; linear without destructor across await → compile error |

### D0.5 Other phase-0 defects

| Defect | Evidence | Fix | Row |
|---|---|---|---|
| Marker check 2^n | probe `capabilities/p06`: n=24 → 12.8 s; marker_rule 1552–1748 has no memo | memo per type id now; full Caps model later (SC §5) | LC1a |
| `own Fn` as `&Fn` ICE | A8 B1, lowering/types.cpp:261 | lower via borrowed vtable view | L3.7 (L-DX.5) |
| False E0301 through `&mut FnMut(..): Result` / `&mut Task<fallible>` | A2 B1 (probe p26f), A8 B2 (borrowing.cpp:6594) — likely one family | narrow obligation evaluation to the called value | L3.7 bug sweep |
| Guard across await accepted | probe `async/p13` | `@task::not_across_await` (D6.6) | L10.9 |
| Windows reactor 63-handle cap: 64th deadline never wakes | context.cx:728–733, reactor.cx:511–516 | timer heap | L10.11a |
| "parsed but not checked yet" on missing imports | checker.cpp:3924, 10107, 25258 | E0100 + import hint | L3.7 |
| Std doc gate red | Windows E0611; Linux 943 E0700 + 37 E0704 (11 = src/doc/check.cpp:86–101 bug) | fix visibility + checker | L6.3 |

## D1. Surface: one spelling per fact

### D1.1 Keyword / bound / annotation rule

| Fact kind | Spelling | Examples |
|---|---|---|
| Type kind that changes use-site rules | prefix keyword on the declaration | `linear struct`, `ref struct` (pub types that literally hold loans), `c struct`, `u struct` |
| Capability a type has or lacks | conformance statement | `P impl Copy;`, `P impl not Share;`, `P impl unsafe Transfer;`, `Pair<T: Copy> impl Copy;` |
| Requirement on a type parameter | bound | `T: Owned + Transfer`, `T: NoDrop` |
| Widening what `T` admits | one prefix | `<linear T>` (only remaining parameter prefix) |
| Build / codegen / link / layout hint | `@ns::name` annotation | `@codegen::inline`, `@link::library("ws2_32")` |
| Explicit task policy | module-qualified annotation on a declaration | `@task::local`, `@task::not_across_await` |
| Trust | `unsafe` | `unsafe {}`, `impl unsafe X` |

Contested: conformance statement vs prefix (`pub copy struct`, A3 C1). Picked statement form so one family covers
add, remove and unsafe add (LD-012, matrix M-03).

### D1.2 Capabilities

See [structural-capabilities.md](structural-capabilities.md). The design doc depends on: Caps bitset with SCC fixpoint
and per-generic formula (LC1); `impl not X` (LC3); sealed provenance (LC2); `Owned` and `NoDrop` bounds; `Unique<T>`;
`Region` sealed unsafe interface; pub Copy/Plain assertions (LC6).

### D1.3 Derived Eq / Hash / Order (L-DX.3)

| Existing | Root cause | Rule | NN | Compiler / Std | Build | Migration | Acceptance |
|---|---|---|---|---|---|---|---|
| 52 hand impls (A8 C3); std enums lack Eq; std.hash backed-enum Hash is a module-name privilege (checker 30083) | no general derive | opt-in: `E impl Eq;` uses a `const for` default body over `meta::fields` (structs) or tag + payload (enums); field not Eq → error at the statement | N8: no implicit Eq for all enums (rejected, A8 §6) | std/ops.cx default bodies; delete std.hash/Flags privilege (LC7) | generic default bodies instantiate per type: measure on L4.1 | hand impls may be deleted; no forced change | `probe_enum_eq.cx` passes; std `ErrorKind`/`Reason` simplified |

### D1.4 InteriorMut and Transfer

Today InteriorMut kills Transfer as well as Share (A3 Q1); MainThread is non-Transfer only by that accident
(A3 p07). Target: Rust rule — a type with interior mutability is Transfer iff its contents are Transfer, never
Share. Thread-affine types say so with `impl not Transfer` (MainThread, reactor `local_only`). Sound because a move
requires no live loans, so no `&InteriorMut` can survive a move. Class: **after prerequisites** (LC3 negative markers
+ audit list of every type that relies on the accident). LD-014.

### D1.5 Surface consolidation (L7.12, was 07's 8.9)

| Change | Count | Rule | Migration |
|---|---|---|---|
| delete `pub(std)` | 816 sites | `pub(pkg)` covers it; std is a package | fix-it rewrite |
| unreserve `public`, `spawn`, `tasks` | — | these spellings are reserved today. D6.4 proposes `async let` independently of the unimplemented `tasks` and `spawn` | none |
| `inline` / `noinline` → `@codegen::inline` / `@codegen::noinline` | — | hint → annotation (D1.1) | fix-it |
| lang constructs resolve lang items without an import | `gen fn` → `std::iter`, `size_of` → `memory` (A7 §7 #8) | lang items are found by id | none |
| redundant `ref` on Fn bounds | 57 (A2 §4) | lint, then gone with D2.2 | fix-it |

### D1.6 Generators

Keep `gen fn` experimental under LD-030. Usage is sparse (A7 §7 #9). Report its status in the feature inventory
and revisit stabilization only when streams can share the implementation. Check suspension and drop behavior on both.

## D2. Ownership and borrowing ergonomics

### D2.1 Instance-level borrowedness (L-OWN.5)

| Field | Content |
|---|---|
| Existing | `ref struct W<ref T>` borrows for every instance: `W<u32>` cannot be a field (E0207), probes `ownership/p09` r1–r3; std keeps twins (BufReader vs `Reader<ref R>`) |
| Root cause | borrowedness is a property of the declaration, not the instance |
| Rule | an instance borrows iff a type argument borrows or a field literally holds a loan (I1). `ref` is required, checked, only on pub types whose fields literally hold `&T`/views (I3); dropped from generic heads and private types. |
| Alternatives | keep marker (K); full structural inference without the pub keyword (I2, needs api-diff) — matrix M-05 |
| Safety model | unchanged mechanism: E0207 + loan propagation key off `contains_borrow` of the instance |
| NN check | N11 kept; N13 kept (field types + args are already in the fingerprint; no new edge, A1 §1) |
| Compiler | `contains_borrow` for Named instances includes arguments and actual loan-bearing fields; E0207 sites; ref-struct param paths in borrowing.cpp |
| Std | merge twins; iterator adaptors storable over owned inputs |
| Runtime | none |
| Build cost | one OR per instance, cached |
| Diagnostics | E0207 note names the argument or field that makes the instance borrowed |
| Migration | drop `ref` from generic heads + private types (fix-it); pub type with a literal borrowed field and no `ref` → error + fix-it |
| Acceptance | p09 r1–r3 accept for `u32`, reject for `&u32`; twins merged; audit "no std unsafe code assumes a ref instance is never on the heap" |

### D2.2 Default-borrowable generics + `Owned` (L-OWN.6)

LD-017 approves a prototype only. The proposed default change depends on the unsafe-container audit, proof that
loans cannot escape and a measured increase of at most 5% in borrow work. Passing those gates supplies evidence
for a decision on adoption.

| Field | Content |
|---|---|
| Existing | plain `T` never holds a loan; `<ref T>` opts in. ~590 `<ref T>` in std; E0204 lands at the *user's* call site with a fix only the library can make (A1 §2) |
| Root cause | the default protects unsafe container code from loans, paid for by every API author |
| Rule | every type parameter admits borrowed types. A body that stores `T` where a loan cannot follow (heap via `new`/`own`, `Shared`, globals, thread or task handoff) needs `T: Owned`. `thread::start` takes `F: FnOnce() + Transfer + Owned`; scoped threads take `Transfer` only. Associated types default borrowable; `type Item: Owned` when needed. `<ref T>` and `ref type` are deleted. `<linear T>` stays. |
| Alternatives | keep `<ref T>` (K); infer `ref`-ness from bodies (B, rejected: body → API) — matrix M-04 |
| Safety model | generic bodies are checked with today's `<ref T>` rules (SA.12, D1031, D1000), already implemented; `Owned` checked at instantiation like Copy. Template borrow-checked once parametrically; instances never re-run borrow analysis (A6 §3). |
| NN check | N11 kept if std unsafe containers are audited; N15: gate below |
| Compiler | instantiate_type E0204 path, bound `Owned`, borrowing.cpp generic-body rules |
| Std | audit every unsafe generic container for "stores `T` beyond the instance value" → `Owned` (LC4a before the flip); `ArrayList<StringView>` becomes a borrowed local instance; `ArenaList` stops being sealed |
| Runtime | none |
| Build cost | borrow work A/B on synthetic vortex via L4.1 counters: **≤ +5%** or the flip does not land |
| Diagnostics | error moves to the library body: "`T` needs `Owned` because it is stored by `new` (line …)"; the one-scope limit names which push added the loan |
| Tooling | fix-it deletes `ref` from params; adds `Owned` where asked |
| Migration | yes (`<ref T>` removal, `Owned` additions) |
| Acceptance | p09 r4–r6 accept; `thread::start` with a borrowed closure → "needs Owned"; `ArrayList<StringView>` local accepted, stored in an owned struct rejected; std audit list closed; borrow-work gate met |

### D2.3 `from` default and lint (L-OWN.7)

| Field | Content |
|---|---|
| Existing | method default `from self`; free fn with one borrowed input defaults to it; ≥2 → E0204 "ambiguous". 527 bare `from self` restate the default; 528 elidable overall (A8) |
| Rule | step 1: lint "redundant `from`" + `clynx fix` sweep. Step 2: free fns with ≥2 borrowed inputs default to the **union** of all borrowed inputs; `from` only narrows. Teach: "a returned borrow comes from the receiver; without one, from every borrowed input; `from` narrows". |
| Alternatives | type-directed `from` (rejected: changes with unrelated signature edits, A1 §3) |
| Safety | union is the strongest dependency; never weaker than an explicit choice |
| NN | N13: signature-only |
| Build | none |
| Diagnostics | caller conflict: "result may borrow `a` and `b` (default: every borrowed input); write `from b` on `pick` to narrow" |
| Migration | sweep deletes redundant clauses; no forced change |
| Acceptance | p10 f1–f6 + union case; manual ch6:4 fixed |

### D2.4 `&mut T → &T` coercion (L-DX.1)

| Field | Content |
|---|---|
| Existing | no coercion; vortex writes `&*x` 774 times |
| Rule | an expression of type `&mut T` is accepted where a **known, non-generic** `&T` is expected (arg, let with type, field init, return). No coercion during generic inference: `T` binds `&mut X` (Rust rule). The coerced loan is shared for its duration (R1). |
| Alternatives | coercion everywhere incl. inference (ambiguous binding of `T`) — rejected |
| Safety | a shared reborrow of an exclusive loan; writes through the original while the shared loan lives → E0202 as today |
| NN | N8: a single, subtype-like loan weakening, not a value conversion — allowed |
| Compiler | generalise the SliceMut branch of `coerce` (checker.cpp ~13930) |
| Build | none |
| Migration | optional sweep of `&*` |
| Acceptance | `fail_no_mut_to_shared_coercion.cx` compiles; write-while-shared → E0202; vortex suite green |

### D2.5 Implicit moves at return (L-DX.2)

| Field | Content |
|---|---|
| Audit baseline | `return move x` was required. Vortex had 1,294, weft 411 and std 482. Audit §3 counts 3,110 direct return candidates including `ok` |
| Rule | Revised LD-031 allows an implicit move of a returned noncopyable local, by-value parameter or owned field, including a field of by-value `self`. Explicit `move` remains valid |
| Return positions | Start at `return` or the result of an expression-bodied function or closure. Follow parentheses, transparent compiler coercions, built-in `ok` and `err` payloads and the selected value of a returned `if` or `match`. Blocks gain no implicit tail |
| Boundary | Ordinary calls, even ones with similar names, assignments, aggregate construction, captures and `discard` keep their rules. Conditions and scrutinees keep theirs. Last use alone never implies a move |
| Safety | Require a legal explicit move at the same place. Respect loans, statics, element and destructor restrictions, deferred reads, partial moves and linear obligations. Copyable values still copy |
| Compiler | Apply the existing move checks to the selected value. Evaluate it once and preserve borrowing origins, generic bounds and cleanup order |
| Migration | Optional. Keep `return move local;` or spell it `return local;`. Leave consuming calls explicit |
| Acceptance | Compare implicit and explicit forms for both allowed and forbidden transfers. Check branch selection, exactly-once drops of remaining fields, forced instances, both backends and editor diagnostics |

### D2.6 Borrow-checker bugs (L-OWN.3, L-OWN.4)

| Bug | Evidence | Fix | Acceptance |
|---|---|---|---|
| E0902 on `&mut` field through `&mut` used as `&mut` arg (L3.1) | probe `ownership/p05` v1–v9; 38 workarounds (std 31, packages 7) | canonicalise implicit reborrow of a `&mut` place to `&mut *place` (the form that works) | v1/v2/v7 accept; conflict variant E0202; delete 38 workarounds |
| `==` on temporaries (L3.2a) | `store_scan` borrowing.cpp:4960 vs Temporary 5244 | allow a temporary root stored into a later temporary of the same full expression | p06 t1/t12/t14 accept; `let v = temp().view()` stays E0902 with "bind" fix-it |
| rvalue field place (L3.2b) | borrowing.cpp:6115 | materialise rvalue base as Temporary, mark field a place | `mk().s.view()` accepted |
| s26: returning `&R` E0902; supertrait not implied; `&&I` no auto-deref | A8 scenarios | bug sweep | each scenario fail_* passes |

### D2.7 Iteration (L-DX.7)

`for x in &mut c` yields `&mut` elements (today `&`); Iterator default methods instead of free adapter fns. Depends
on default bodies (exist) and D2.2. Acceptance: s08/s18/s22 fail_* pass.

### D2.8 Receiver views (L-OWN.8)

| Field | Content |
|---|---|
| Existing | views inferred per module; across modules whole `self` unless `.{…}` is written; published `.{` uses: 0. Moving a helper to a sibling module silently widens borrows. |
| Rule | inferred within a **package**; at the package boundary the view is the written one (default whole `self`). `clynx fix` writes the inferred `.{…}` on a pub method when an external caller is rejected. `.{}` becomes an advanced, tool-written form. |
| Alternatives | A explicit-only (status quo), B publish inferred views (leaks body into API), C freezing knob, deprecate `.{}` (loses cross-package precision) — matrix M-06 |
| Safety | unchanged |
| NN | N13: inference bounded to a package; inferred views live in a package-internal summary section excluded from the external fingerprint |
| Compiler | `resolve_call_receiver_view` helper (borrowing.cpp 6279–6310 + 3358); explicit `autoref` flag replacing span equality |
| Build | intra-package callee body edit → summary edge; needs early cutoff (L4.4) and an L4.1 counter |
| Diagnostics | intra-package: "conflict because `World.emit` (world.cx:12) now writes `chunks`"; cross-package: fix-it with the narrower signature |
| Tooling | hover shows effective view; api-diff lists view changes |
| Migration | none forced |
| Acceptance | two modules in one package accept without written view; two packages reject + fix-it text; C++ regression tests p01–p04 |

### D2.9 Other ownership items

| Item | Rule | Row | Class |
|---|---|---|---|
| `own I` + `std::any` | owned interface object (fat ptr, drop slot); `new T as own I`; then `Any` downcast. Removes weft di.cx unsafe. | L-DX.6 | after prereqs (LC4a audit, layout and Transfer risk high) |
| Deref | `.get()` hop via a Deref interface; never auto-`.lock()` (N5) | L7.2 | implement |
| Receiver-driven method lookup | search the defining module of the receiver type without an import | L-DX.8 | after D1.5 |
| Needless `discard` | measure share of vortex's ~9.3k `discard` that are needless before any syntax change | L8.2 | investigate |

## D3. Incremental semantic architecture

### D3.1 Rule

The Inference-Publication Rule (A6 §3) is the gate for every inference feature in this document:

| Inferred fact | Where it may be read | Publication |
|---|---|---|
| instance borrowedness (D2.1) | anywhere | field types + args already in fingerprint; no new edge |
| generic param admits borrows (D2.2) | anywhere | bounds are signature |
| `from` default (D2.3) | anywhere | signature-only |
| receiver view (D2.8) | same package | package-internal summary section |
| closure types/captures (D4.1, D4.3) | enclosing body | body-local; escaping closure types need a nameable env |
| async frame size | anywhere holding the op by value | published (layout) |
| op Transfer (D0.1) | anywhere | signature-determined |
| Caps (SC) | anywhere | Caps + per-param formula in `interface_text` and snapshot |

### D3.2 Effect log + replay (L4.2)

| Field | Content |
|---|---|
| Existing | every `make_instance` and similar bumps `body_effects` (checker.cpp:140–160, 4532, 11816) → the whole unit is "tainted" and never summarized. Vortex: 1,500/1,512 units tainted, borrow work 98.1% of cold; classic: 0.5% |
| Rule (compiler-internal) | each `++body_effects` site becomes `record_effect(Effect{kind, canonical key})`; summary v4 stores per-fn effect lists; on skip, replay through the same idempotent APIs in recorded order. Keys are content-keyed, never per-module ordinals across units. `body_effect_mark` stays as an assertion under `--verify-incremental`. |
| Alternatives | per-fn taint (subsumed), generic-slice cache first (attacks ~6.5%), full query-engine rewrite (unmeasured, N15) — matrix M-10 |
| Safety | sound iff every effect kind is recorded; verify mode compares replayed vs fresh registry deltas |
| NN | N13 kept; N15: this is the measured justification for everything in D2/D4 |
| Build cost | target: vortex edit `units_summarized` ≥ 1,400, borrow work ≤ 30% of cold |
| Security | summary file is untrusted input: bound counts, MAC as today, tampered `fx` line → SummaryStale |
| Acceptance | clean == incremental on vortex, classic, incremental_fuzz; probe unit with `ArrayList<u64>` reused |

### D3.3 Follow-ons

| Row | Change | Gate |
|---|---|---|
| L4.1 (amend) | taint counters per effect kind; `--explain-cache` prints first tainting effect | vortex report by kind |
| L4.2b | partition / placement memo keyed by unit effect multiset | vortex partition ≤ 20% of today |
| L4.3 | instance verdict cache: template body fingerprint + canonical substitution + arg layouts + impl identities + consts | instance checks ≈ new instances only |
| L4.4 | split surface hash: decl / layout / borrow-export / inline | flipping a replace bit re-keys callers only |
| L4.9 | per-package checked snapshots (generalise std snapshot) | edit checks only the edited package |
| L4.10 | parallel body checking via `BodyResult` | byte-identical outputs at 1/N workers |
| L1.1 (amend) | one compiler ID over target sources, include closure, embedded runtime, output-shaping scripts, toolchain and settings. Track std sources separately | std comment edit keeps ID |
| L1.4 | `--emit-deps` depfile from the no-op input manifest | depfile ⊇ opened files |

## D4. Callables and resource management

### D4.1 Contextual closure typing (L7.3)

| Field | Content |
|---|---|
| Existing | params 100% typed, return types written on 504 of 681 package literals; >85% have an expected type (A2 §1.2); `=>` closure with no return type is silently void (B3) |
| Rule | closure param and return types fill from the expected type: Fn bound, `&Fn`, `own Fn`, fn pointer, field, typed `let`. Generic `U` inferred from the `=>` body (`Iter.map`). Reject a silent void fallback (B3). Without an immediate expected type require locally typed parameters, infer the expression result and diagnose missing information at the literal. Do not infer from later uses (LD-032). Fn kinds stay explicit in signatures. Sugar: bare `f: FnMut(A): R` param = anonymous bound. |
| Alternatives | `\|x\|` syntax (second spelling, rejected); infer callee Fn kind from body (API instability, rejected) |
| NN | N3/N4: no boxing, no hidden capture change |
| Build | ≤ 1% vortex edit bench |
| Migration | optional sweep |
| Acceptance | sweep drops annotations at ≥ 80% of literals; B3 regression |

### D4.2 Lazy `defer` (L7.7)

| Field | Content |
|---|---|
| Existing | eager args, loans held to block end: `defer b.flush(); b.push(4);` → E0202 (A2 X6). 0 uses in std, packages, vortex; 23 in thoth. Banned in async (E0901). |
| Root cause | Go-style eager capture combined with loan tracking |
| Rule | `defer stmt;` / `defer { … }`: the body is checked and emitted at each exit of the block, seeing values current at exit ("paste this at every exit"). No captures; no loans held between registration and exit (borrow checker treats it as a use at each exit edge). Body may not `return`, `break`, `continue`, `try` out, or `await`. Results must be handled (`discard` ok). Runs in reverse registration order with drops. |
| Alternatives | keep (unused), remove (rejected: tiny, C-familiar), hybrid lazy/eager (two rules), `errdefer` (rejected D-C307) — matrix M-08 |
| Safety | same as inlining the code at each exit |
| NN | N10 (no unwinding), N3 (no closure storage) |
| Compiler | parser block form; borrow check per exit edge; lowering emits per exit (as today) |
| Runtime | No extra closure storage. Measure generated code size as exit count increases |
| Diagnostics | fix "shared loan" wording for `&mut` receivers |
| Migration | Review all 23 thoth sites. Bind an argument to a local before registration where eager evaluation matters |
| Acceptance | `defer b.flush(); b.push(4);` accepted; value seen at exit; control transfer out rejected |

`defer await expr;` (D6.7) is the only await-bearing form, async fns only.

### D4.3 Callable forms

| Change | Existing | Rule | NN / safety | Row |
|---|---|---|---|---|
| `&mut FnOnce(A): R [+ Transfer]` | std erases borrowed once-closures with unsafe `erase_borrowed_once` (service.cx:576) | callable once via drop flag in the vtable; never called → caller drops | removes an unsafe site | L7.4 |
| capture-free `own Fn` | dummy captures to get an owned callable | fn item / capture-free `fn` literal → `own Fn` with null env, no alloc | N3 kept (no alloc) | L-DX.4 |
| move-capture inference | capture lists 100% `move` | M1: a capture moved in the body is moved; M2: copyable capture in an owning context is copied | N4: the move is written in the body | L7.8 |
| generic fn values + `ffi::callback` | per-type hand trampolines for C callbacks | pointer to a generic instance; generic non-header `export C fn`; trampoline per closure type | N14 kept; ABI unchanged | L7.9 |
| callable hygiene | `fails` unparseable in callable types (B2); std `retain`/`sort_by` kinds differ; `$closure0$env` in E0414 (B4) | parse `fails`; lint "bound stricter than needed"; std sweep; demangle | — | L7.10 |

### D4.4 Errors (L7.5)

| Field | Content |
|---|---|
| Existing | 49% of mapping arms drop the cause; spec l.505 `.map_error` vs manual 09:229 `map_err`; error-return traces specified, not implemented |
| Rule | `Result` becomes a sealed std owner (parser.cpp:5556 list) with methods `map_err, or_err, ok, err, is_ok, is_err, unwrap_or, unwrap_or_else`; context lives in typed variants via `wraps` (one-step, exact). No generic allocating `context(msg)` (N3; 02 wins over 05/08, LD-016). `fails` sugar and `Result` closures unify (B2). LD-033, LD-034 and LD-039 govern tracing, let-else and borrowed errors below. |
| NN | N8 (no implicit conversion graph), N10 |
| Acceptance | `try` + `map_err` chains; `wraps` unchanged; docs agree |

Offer error-return traces only when explicitly enabled for debugging (LD-033). When disabled, they must add no
storage, ABI changes or runtime work. Compare generated code against a trace-free build and test propagation with
traces enabled. Defer let-else until Result adapters land, then count remaining nested matches (LD-034). Any later
let-else proposal must require a diverging else branch. Defer borrowed errors until provenance and non-escape
hold across `try`, wrapping, temporary lifetimes and async suspension (LD-039).

### D4.5 `consume self` (L7.11)

A `consume self;` statement would end an owned by-value receiver inside its defining module. Lower it through the
same checked destructuring path as `let T { .. } = move self` (X2). Skip only the outer destructor. Drop remaining
initialized fields once and reject a live loan or outstanding linear field. This gives a transaction's commit path
an explicit endpoint without introducing a general escape from cleanup. Test the successful commit, rollback on
error before consumption, a borrowed receiver and a later use of the consumed receiver.

### D4.6 BufWriter

Today `BufWriter` attempts a flush on drop and ignores the error. Its existing `flush()` and `into_inner()`
methods report errors (`stdlib/std/io/buffered.cx:373,407,511`). LD-035 selects linear completion.
Require a successful, fallible `finish` or explicit `abort` on ordinary exits. On failure return control of
the writer and its unwritten tail to the caller. Retrying must never duplicate an accepted prefix. Error
cleanup, cancellation and drop release resources without another write. Test short writes followed by failure,
explicit retry, abandonment and cancellation. Completion does not guarantee storage durability.

## D5. Standard library consolidation

| Change | Evidence | Rule | Row | NN / build |
|---|---|---|---|---|
| per-function COMDAT in fast_x64 | single `.text` (fast_x64.cpp:3305 vs 6255) | `.text$<sym>` + `/OPT:REF` / `--gc-sections` | L5.0 | N15: smaller links; acceptance uuid O0 exe < 250 KB, no bcrypt import |
| std import hygiene | 37% of std internal imports via facades; `crypto::kdf` mixes pbkdf2/argon2 | std imports name leaves; split kdf; lint "no facade import inside std" | L5.1a | uuid closure ≤ 25 modules |
| `@link::library` + link demand from reached externs | hardcoded tables modules.cpp:2347/2385, main.cpp:2958 | annotation on extern blocks; demand from reached externs | L5.1b | security: bound lib name charset + count |
| export index | full-closure loader (modules.cpp ~1668) | facade pub import → index rows; symbol import loads defining module + signature deps | L5.2 | sqluuid ≤ uuid + 2 modules |
| declaration-only std loading | — | bodies from snapshot on reach | L5.3 | — |
| contract card | prose 139 panic mentions, 0 tags | derived card (alloc / panics / blocks / thread) in doc JSON, HTML, hover | L5.4 | derived, never hand tags |
| naming sweep | A5 §3 | `try_` = fails only; allocator `_in` suffix; Duration everywhere; iterator/error names; `_to` encoders | L5.5 | migration entries in the planned L11 guide |
| duplicates | two Contexts, stream interfaces, SqlCancel, hex/base64, `same_sv` ×5 | one of each; `task::Context` → `task::Cx` (D6.8, LD-015; 05's `PollCx` not taken) | L5.6, L7.1 | — |
| std boundary | A5 §4 | LD-038 keeps HTTP and general primitives, including the SQL interface and pool, in std. Move database drivers (including SQLite and ODBC), SMTP and policy helpers to first-party packages | L5.7 | Measure QUIC/H3 import and link costs after L5.1b before deciding placement |
| allocation visibility | `new` has two roles | LD-040 keeps `new T` for explicit allocation and `T.new()` as a constructor call. Document the difference and flag hidden allocation | L5.4 | Compare allocating and non-allocating constructors in docs and diagnostics |

## D6. Async and concurrency

Order fix (A4): pinning before borrowing children. Sequence after phase 0 (L10.0, L10.0b, L10.11a): L10.1 → (L10.2 ∥ L10.3) → L10.4 →
L10.5 → L10.6 → L10.7 → L10.8 → L10.9 → L10.10 → L10.11b–d.

| # | Change | Existing / evidence | Rule | NN | Row |
|---|---|---|---|---|---|
| D6.1 | op Transfer | D0.1 | — | — | L10.0 |
| D6.2 | parking `block_on` | busy-spins, >1M polls in 500 ms (probe `async/p11`) | per-thread parker; `block_on_spin`, `block_on_with(park)` for freestanding; leaves return `unsupported` instead of blocking | N6: no hidden reactor; N14 | L10.2 |
| D6.3 | flow-based pinning, then lift E0209 | E0209 blocks ordinary code (p02/p09/p18); async_sql: 92 `AtomicShared` + 90 `.lock()` | D1127 + rules P1–P5 (tracked places only; no move out of `own` box; pin-ref inherits through `from`; pin-refs not storable; Fixed ⇒ not Copy/Plain) + frame drop-order guarantee; error **E0211**; one shared post-check pass. Then lift E0209 for `async fn`; remove the async_sql dodge. | N11: ≥25-case adversarial matrix, proof and adversarial traces; N5: removes hidden sync from std | L10.4, L10.5 |
| D6.4 | structured concurrency | no spawn/join in std; p15 library join works | `join/select` library (after L10.0); `async let` in-frame children (after L10.5); `Group` for dynamic counts. No global spawn. | N3, N6 | L10.6 |
| D6.5 | cancellation | drop = abort; Windows 63 cap | ambient `Cx.scope`, leaf rule (≤ 1% bench), `timeout/shield/cancel_scope/checkpoint`; cancel × linear per D0.4 | N5 | L10.7 |
| D6.6 | guards across await | p13 accepted | `@task::not_across_await` type attribute → **E0923**; on MutexGuard, RwLock guards, cell guards, MainThread tokens | — | L10.9 |
| D6.7 | async cleanup | `defer` E0901 in async | `defer await expr;` shielded under executor grace; `async drop fn` deferred until evidence | hidden suspension avoided | L10.8 |
| D6.8 | naming | `task::Context` | `task::Cx` + `task::waker` split | — | L10.3 |
| D6.9 | syntax | async in interfaces/closures E0003 | parse + E0901 "not yet" now; then static interfaces (`H.m.Op`), async closures, `task::boxed`, `async fn main`, streams last | — | L10.1, L10.10 |
| D6.10 | runtime | — | timer heap (L10.11a, phase 0), `blocking::Pool` + DNS off executor, async channel/`Notify`, `run_for(budget)` | N6 | L10.11 |

Retain the P4 restriction on repeated `select(&mut a, &mut b)` (LD-036). Relax it only with proof of stable
addresses and progress under cancellation, a constantly ready peer and repolling. Prototype lending Fn (LD-037)
by tying the returned operation to the borrowed closure environment. Reject overlapping mutable calls and test
that a subsequent call succeeds once the first operation completes or drops and its loan ends. Consider separate
AsyncFn kinds only if existing bounds cannot express a concrete use.

## D7. Diagnostics, docs, tooling

| # | Change | Evidence | Rule | Row |
|---|---|---|---|---|
| D7.1 | registry + message lint | ≥50 messages cite deleted D-ids; E0102 overloaded (679 quoted occurrences including compiler/src at the audit revision) | registry incl. E0001–4; reserve E0211/E0865/E0922/E0923; lint bans `(D…)`, milestone ids, mangled names; split E0102/E0204/E0902 families | L1.3 (+8.2) |
| D7.2 | structured diagnostics | 0 notes / 0 fixes on all probes; LSP parses text at 43 sites | `kind`, `rule`, `origin[]`, `fixes[]`; first for E0202/3/4/7/8/9, E0302, E0863, E0902; LSP consumes `fixes[]`; footer `clynx explain` | L3.3 (+8.3), after L0.4 |
| D7.3 | feature inventory | hand-written capabilities string main.cpp:242–333 (≥11 false) | `features.toml` → capabilities JSON, README table, spec status appendix | L2.3 = L6.1 (8.4) |
| D7.4 | LSP ownership hovers | — | effective view, result origin, Caps + failing path, captures, live-across-await set, allocation marker | L7.6 (+8.5) |
| D7.5 | std doc gate green | §D0.5 | fix visibility + checker bug; gate pre-merge | L6.3 (8.6) |
| D7.6 | docs layering + rationale | ledger deleted 76cfb9886 | restore cited ids or strip; spec stage table generated; this review's ledger continues as LD-ids | L6.5 (8.7) |
| D7.7 | naming | `crux` in user-visible output | Crux → Clynx sweep | L6.6 (8.8) |
| D7.8 | migration + agent pack | user decision | For each breaking change, add an entry to the planned docs/migration/language.md and a fix-it for mechanical edits. Assemble the agent pack in docs/migration/AGENT-BRIEF.md | L11 |

## 8. Unified cleanup behavior matrix

Target behavior after this design. ✓ = cleanup runs, reverse registration order. ✗ = no cleanup (documented).
E = compile error. Rule numbers = the user's cleanup rules (1 ownership model, 2 scope exit destroys, 3 deterministic
order, 4 move transfers duty, 5 error = ordinary cleanup, 6 linear obligations, 7 panic per termination model,
8 cancellation safe). Today's behavior and probes: A2 §2.2.

| Value \ exit | fallthrough | return | try-error | break / continue | panic | cancel (drop op) | thread exit |
|---|---|---|---|---|---|---|---|
| owned with `drop fn` | ✓ (2,3) | ✓ (2,3) | ✓ (5) | ✓ (2) | ✗ process terminates (7) | ✓ (8) | ✓ joined/scoped; detached at process end ✗ (7) |
| moved-out value | none here; duty moved (4) | same | same | same | — | same | same |
| partially moved | remaining fields ✓ (2,4) | ✓ | ✓ | ✓ | ✗ | ✓ per-slot flags | ✓ |
| partially constructed | initialized fields ✓ | ✓ | ✓ (5) | ✓ | ✗ | ✓ | ✓ |
| lazy `defer` | ✓ body at exit (3) | ✓ | ✓ | ✓ | ✗ (7) | ✓ sync body (8); `defer await` only in async fns, shielded | ✓ |
| linear with destructor | E unless consumed (6) | success: E unless consumed; literal `return err`: destructor (5,6) | destructor = rollback (5,6) | E unless consumed (6) | ✗ (7) | destructor = rollback, error-class exit (6,8) | `JoinHandle<linear R>` must be joined (6) |
| linear without destructor | E unless consumed | E unless consumed | E unless consumed | E unless consumed | ✗ | **E if live at any cancellable state** (8) | must be joined |
| borrowed value | local loans end at last use | returned loans follow result origin | surviving error loans follow the result contract | exiting local loans end | — | frame loans end after cleanup | scoped loans end after join |
| `own FnOnce` not called | captures dropped once | ✓ | ✓ | ✓ | ✗ | ✓ | ✓ |
| `&mut FnOnce` not called | caller drops captures | ✓ | ✓ | ✓ | ✗ | ✓ | ✓ |
| guard (`@task::not_across_await`) | ✓ unlock | ✓ | ✓ | ✓ | ✗ | E if live across await (D6.6) | ✓ |
| `Uninit<T>` / `forget` | never drops (sealed, documented) | same | same | same | — | same | same |

Documented exceptions kept: `memory::forget` (non-linear only), destructuring / `consume self` in the type's module
(X2), `process::exit` + panic + detached threads at process end (X3), `Uninit` (X4), `return sub()` with a live linear
is a success exit (X5).

A branch, loop back edge, early return or propagated error cleans only the scopes it exits. Evaluate the outgoing
value first and transfer its cleanup duty before running the remaining actions. A returned loan must still have a
live source permitted by the result contract. For partially initialized values, clean initialized, unmoved fields
on every ordinary exit and cancellation. Before first poll the frame owns its arguments. At suspension, destroy
borrowers before their owners. After completion, dropping the frame must not repeat a cleanup or drop the result
already transferred to the caller.

Synchronous destruction cannot poll an asynchronous cleanup. On cooperative cancellation the executor may poll
shielded cleanup within its grace period. Abrupt frame destruction or exhausted grace must still run synchronous
fallbacks and release every resource safely, without promising that a network close or flush completed. Reject a
linear obligation whose only cancellation path would require another poll. Test both paths independently.

## 9. Follow-up decisions

The user settled all twelve review directions on 2026-12-12. The [ledger](language-decision-ledger.md)
records options considered, including four follow-up choices.

| ID | Accepted direction | Design |
|---|---|---|
| LD-031 | Revised 2026-12-12. Allow legal moves of owned bindings and fields at return, including fields of by-value `self` | D2.5 |
| LD-032 | Use immediate context or require typed parameters and infer the expression result | D4.1 |
| LD-035 | Use linear, recoverable completion or explicit abandonment with no implicit retry | D4.6 |
| LD-041 | Infer privately. Check opt-in public Copy and Plain guarantees, including conditional generic promises. Reject unsafe overrides and preview migration before publication | D1.2, LC6 |
