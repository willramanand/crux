# Lang review 01 — ownership + borrowing

Scope: user prompt §4 (4.1 inferred borrowed aggregates, 4.2 `<ref T>`, 4.3 `from`), §5 (field-scoped receiver
contracts), receiver-view frontend divergence (roadmap L1.2), compiler bugs L3.1 / L3.2 / L3.4.
Base: cairn main 16a3fbaf5, prebuilt `C:/repos/cairn/build-release/clynxc.exe` (Dec 10; behaviour matched the
review's evidence dumps byte-for-byte, so not stale for these paths). Probes: `C:/repos/tmp/lang-review/ownership/pNN-*`.
Breaking changes allowed (user 2026-12-11): migration = work item, never a reason to keep a worse design.

Notation: `[pNN/x]` = probe file under the probes dir; `file:line` = cairn unless prefixed.

---

## 0. Teachability: can the model be four concepts?

Target core: **`T` value, `own T`, `&T`, `&mut T`** + two rules: (R1) a loan lasts until its last transitive use;
(R2) a value that holds a borrow is itself a borrowed value (it cannot outlive the loan, cannot go to owned storage).

Today a user meets, beyond the four: `from` (+ `from a, b`, `from p.f`), `ref struct`, `ref enum`, `<ref T>`,
`ref type`, receiver views `self: &mut T.{..}`, move-restore / holes, sealed arena list, store plans (SA.12),
`carried` referent loans (`&mut &T`), dropck-for-loans. Inventory below says which are **derivable** (→ inference,
disappear from the teaching surface) and which are irreducible.

| construct | syntax | enforcing code | why (ledger) | friction (counts: std / packages / vortex / rhift / veyl) | verdict |
|---|---|---|---|---|---|
| implicit copy / explicit move | `move x`; Copy types copy | borrowing.cpp `Expr::Member` E0205/E0902 (6115); lowering backstop `lowering/statements.cpp:235` | no hidden ownership transfer | `move` uses 6136 / 8646 / 14720 / 2490 / 2131 | keep |
| `&` / `&mut`, last-use loans | `&x`, `&mut x` | borrowing.cpp `BorrowChecker` (dense + sparse engines, 8560-8660) | core | — | keep |
| two-phase reborrow | `f(r, r.n)`, autoref `v.push(v.len())` | borrowing.cpp 6386 (reborrow), `autoref_two_phase` 3358 | D1123, D129, F4 review | — | keep (Clynx shadow retired, §6) |
| returned borrow `from` | `): &T from a` | borrowing.cpp `verify_return`; defaults in checker | spec §6 "readable dependency contracts", D949 multi | `from` on 764 / 252 / 178 / 28 / 36 fns; **bare `from self` 505 / 223 / 113 / 18 / 29 — all redundant** (methods default to `self`, [p10/f1,f6]) | improve inference + lint (§3) |
| `from self.field` | `): StringView? from self.text` | `borrow_field` in return facts (frontend_cx/borrow.cpp:909) | lending iterators | 86 / 0 / 0 / 0 / 0 | keep (real information) |
| `ref struct` | `ref struct W { r: &T; }` | checker E0207 storage; borrowing.cpp ref-struct params (format 10 paths) | spec §6 "marker explicit, part of interface" | 195 / 69 / 28 / 18 / 2 decls | infer (§1) |
| `ref enum` | `ref enum P { one { r: &i32 } }` | same | R4-13, D948 | 8 / 2 / 0 / 2 / 0 | infer (§1) |
| `<ref T>` | `fn id<ref T>(x: T): T` | checker E0204 "declare `<ref T>`" (instantiate_type ~3985) | DF.3a | 592 occurrences, 88 std files; 62 of 232 std free generic fns; 23 std generic struct heads (`TarReader<ref R>`, iterator adaptors) / 47 / 101 / 4 / 0 | redesign: flip default (§2) |
| `ref type` | `ref type Item;` | checker conformance E0204 | lending iterators | 2 / 0 / 0 / 0 / 0 | remove with §2 flip |
| field-scoped receiver | `self: &mut World.{events, &velocities}` | borrowing.cpp `infer_receiver_views` 9152, `rv_eligible_method` ~8780, call-site narrowing 6279-6306 + 6436-6460 + 6483-6520; lint W0929 lint.cpp:1110 | D-C118, GE.2 | **published views: 0 uses in std or any consumer** (only `tools/fmt-cx/layout.cx` + tests) | keep inference; change contract model (§5) |
| field-sensitive borrowing | `&mut s.a` + `&s.b` | borrowing.cpp Path field projections | — | — | keep |
| cross-fn / cross-module | signature only | callers read `exported_receiver_view` / `from` | separate compilation | — | keep |
| across `await` | E0209 | async_transform.cpp:756 | frame may move once suspended | — | keep until stable frames (L10.4) |
| temporaries | `make(&buf).len()`; E0902 "bind the owning temporary" | borrowing.cpp `store_scan` 4960, `Expr::Temporary` 5244 | full-expression temporaries | see L3.2 (§7) | fix |
| owning pointers | `own T`, `&owner` coercion | spec §6; checker owner coercion | — | — | keep |
| collections | `ArrayList<T>` plain T; dynamic index = overlap; `get_two_mut` | sealed std list (spec §6) | — | `ArrayList<StringView>` impossible (`<linear T>` only), offsets workaround e.g. packages `weft/src/testkit.cx:584` `ArrayList<(usize, usize)>` | generalize (§2) |
| store plans | `fn Bag.put(self: &mut Bag<T>, v: T)` | SA.12, D-C314, D1023-1025 | `replace`/`swap`, containers of borrows | — | keep (becomes the general container rule) |
| carried referent loans | `& &T`, `&mut &T`, `&R` | D1031, D745 | — | E0902 for `(&R)?`, `&R[2]` | keep, shrink E0902 list |
| move-restore / holes | `self.rest = (move self.rest)[1..n]` | spec §6 bullets | `IterMut` without unsafe | advanced only | keep (advanced chapter) |
| interior mutability | `Cell<T: Copy>`, ch15 | std/cell.cx:23 | no hidden sync | Cell/RefCell 36 / 9 / 5 / 0 / 9 | keep (library) |
| `Shared<T>` | explicit `.clone()` | library | no auto refcount | `Shared.new` 1 in std | keep (library) |
| arenas | `Arena.create` (`&` → `&mut`), `ArenaList.push/get` | sealed by path (spec §6 "audited list") | D1018, D1032, D1034 | `.create(` 0 / 373 / 207 / 162 / 205 | keep sealed; ledger it (L9.1). With §2 `ArenaList.push` becomes an ordinary store-plan fn → one fewer sealed item |
| scoped threads / tasks | `Scope.start` | borrowing.cpp `scoped_spawn` (6389 et al.) | R8.3 | — | keep |
| L3.1 reborrow workaround | `let c = &mut *self.conn; c.m()` | — | — | `let x = &mut *self.f;` 31 / 7 / 0 / 0 / 0 | fix (§7) |

(Counts: `C:/repos/tmp/lang-review/ownership/p08-friction/count.py` → `counts.txt`; regex-based, `packages/` contains
copies of rhift / veyl, so don't sum columns.)

**Answer:** yes, with §1 + §2 + §3 the teaching surface shrinks to 4 concepts + R1 + R2 + one annotation (`from`,
only when the default "receiver, else all borrowed inputs" is wrong). `ref`-markers, `<ref T>` and `ref type`
vanish; receiver views become invisible inside a package. Advanced chapter: move-restore holes, store plans, sealed
arena ops, E0209.

---

## 1. (4.1) Inferred borrowed aggregates

**Current.** Only `ref struct` / `ref enum` may hold borrowed fields (spec §6 "marker explicit, part of the
published interface; never an inferred API change"). Generic `ref struct W<ref T>` is borrowed **for every
instance**, even `W<u32>`:

- `[p09/r1]` `ref struct W<ref T> {t: T} struct H { w: W<u32>; }` → E0207 "a ref struct can only be a field of another ref struct"
- `[p09/r2]` `new W<u32>{..}` → E0207; `[p09/r3]` `ArrayList<W<u32>>` → E0204.

So std `TarReader<ref R>`, `ZipReader<ref R>`, csv/xml `Reader<ref R>`, all iterator adaptors (`Map`, `Filter`,
`Zip`, ... `<ref I: Iterator>`) can never be stored in an owned struct even over owned inputs; std keeps twins
instead (`BufReader<R: Read>` plain vs `Reader<ref R: Read>` ref; `grep -rh "^pub (ref )?struct (Buf)?(Reader|Writer)"`).
That is the "two worlds" cost — duplicated types, and generic code that must pick a world.

**Why it exists.** Interface stability: a private field change must not silently make a public type borrowed.
Also one-scope loans (all loans of a value share one scope) keep the analysis lifetime-parameter-free.

**Options.**
- (K) keep explicit marker. Zero work; keeps twins + instance over-approximation.
- (I1) instance-level only: keep the marker on the generic declaration as "may borrow", but an instance borrows iff
  a type argument borrows (or a literal borrowed field exists). `W<u32>` = plain value. Cost: `contains_borrow`
  of a Named instance = OR over args — already structural (checker `Type::contains_borrow`). No body analysis.
- (I2) full structural inference: borrowedness = "some field type (after substitution) contains a borrow, or some
  type argument borrows". `ref` keyword optional, as an assertion (`ref struct` = error if it does NOT borrow; a
  plain-written struct may still borrow). Like Rust auto traits (Send/Sync) — structural, leaks through private
  fields; mitigated by API diff tooling.
- (I3) I2 for non-`pub` types, explicit marker required on `pub` types (error "pub struct borrows: write `ref
  struct`" with fix-it).

Edge cases checked against I2:
- nested / optional / result payloads / arrays: already structural in `contains_borrow` (D1036 arrays, optionals) → free.
- enums: same as structs (payload union) → `ref enum` disappears.
- generics: instance rule (I1) is the core; phantom raw storage (`ArrayList` holds `T` behind `*mut T`) is covered
  because the rule ORs type args, not just fields.
- cfg / build conditions: field types are post-cfg → borrowedness is per-target, same as layout already is.
- aliases: transparent → resolved type decides.
- recursion: borrowed self-reference is E0207 today; inference = least fixpoint over the type graph (Tarjan on
  struct decls, like `Copy`/`linear` derivation); a cycle through `own`/`Shared` can't carry borrows (those reject
  borrowed T) → terminates.
- associated types: under §2 they default borrowable; instance `contains_borrow` consults the resolved projection.
- cross-module / caching: borrowedness depends only on field types + args = already in the interface fingerprint
  (layout + field types). **No new invalidation edge.**
- API compat: adding a borrowed private field flips a pub type to borrowed → downstream E0207. I3 forces the
  author to say so; I2 needs `clynx api-diff` to flag it.

**Recommendation: I1 + I3** (classification: improve inference + simplify syntax). `ref` dropped from generic
heads and private types; remains as a required, checked word on `pub` types that *literally* hold borrows (fields
typed `&T`/view), where it is real API information. A `pub struct Reader<R: Read>` over `R = &mut File` is borrowed
per instance with no keyword. Twins (`BufReader` vs `Reader<ref R>`) merge.

```c
// today
pub ref struct Map<ref I: Iterator, ref U, ref F: FnMut(I.Item): U> impl Iterator { it: I; f: F; }
struct Pipeline { m: Map<Range<u32>, u32, fn(u32): u32>; }   // E0207 today
// proposed
pub struct Map<I: Iterator, U, F: FnMut(I.Item): U> impl Iterator { it: I; f: F; }
struct Pipeline { m: Map<Range<u32>, u32, fn(u32): u32>; }   // OK: instance holds no borrow
fn f(xs: Slice<u32>) { let m = xs.iter().map(dbl); }          // instance borrows xs: local-only (R2)
```

Safety mechanism unchanged: E0207 storage check + loan propagation key off `contains_borrow` of the instance
(checker `instantiate_type` / `make_instance` 4530; borrowing.cpp ref-struct parameter paths). Runtime: none.
Build: one OR per instance, cached on the instance (`Structure` traits). Diagnostics: E0207 note must name the
type argument / field that makes the instance borrowed ("`Map<SliceIter<u32>, ..>` borrows because `I =
SliceIter<u32>` holds a `Slice<u32>`").
Migration: drop `ref` from generic heads + private types (mechanical fix-it); merge std twins.
Open: (a) does any std unsafe code rely on "a `ref struct` instance is never in heap memory"? → audit with L9.2.
(b) copyability: "ref struct with only shared borrows + copyable fields is copyable" is already the structural
Copy rule → unchanged.

---

## 2. (4.2) `<ref T>` vs default-borrowable generics

**Current.** Plain `T` never holds a borrow (`[p09/r4,r5,r6]`: `W<&i32>`, `id(&a)`, `emit(&mut tee)` → E0204
"declare `<ref T>`"). `<ref T>` values live only where a ref struct may; results typed `T` borrow from `T` inputs.
`ArrayList` is `<linear T>` (not ref) → **no heap list of borrowed views**; only sealed `ArenaList<ref T>`.

**What today's default guarantees locally.** In a generic body a plain `T` may be: put in `new`, `Shared`, globals,
heap containers, moved to threads (with Transfer), returned without a `from`. Caller side: a generic call with
plain `T` creates no loan dependency through `T`-typed results. That makes unsafe container code loan-oblivious.

**Options.**
- (K) keep `<ref T>`. Friction: 592 occurrences in std; many are pure ceremony, e.g.
  `fn TarReader.read_entry_to<ref W: Write>(self: &mut Self, out: &mut W)` — the `ref` exists only so a
  borrowed sink (a ref struct writer) can be passed. Every new generic API author must predict it; forgetting it =
  E0204 at a *user's* call site, fix = API change.
- (F) flip (Rust model): every type parameter admits borrows; a body that needs owned storage states
  `T: Owned` (Rust `T: 'static`). `Transfer`, `Shared<T>`, globals, `new`, `own T`, thread spawn imply / require
  `Owned`. `ref type` disappears (associated types default borrowable; `type Item: Owned` when needed). Body
  checking = today's `<ref T>` rules (already implemented: SA.12, D1031, dropck-for-`ref T` D1000) — so the
  implementation already exists; the flip changes which word is default.
- (B) infer `ref`-ness per param from the body. Public contract would depend on the body → API instability;
  rejected for pub; for private fns not worth a second mode.

Comparison:
| | K | F |
|---|---|---|
| safety | same mechanisms | same (bodies checked with today's `<ref T>` rules; `Owned` bound checked at instantiation like `Copy`) |
| runtime | none | none (bounds are check-only) |
| mono / instances | same | same instance count (borrowed instances already exist for `<ref T>` fns) |
| borrow work | — | generic calls with borrowing args propagate loans to results (only when args borrow; owned args = empty loan sets) — measure on synthetic Vortex (L4.1 counters) before/after |
| incremental | bound changes = signature changes | same |
| diagnostics | E0204 at user call → "library should declare `<ref T>`" (user can't fix) | E0102-like "`T` needs `Owned` because body stores it in `new` (line ..)" at the *library* author's body → author fixes once |
| teaching | extra keyword + extra concept | none (only a bound users hit when storing to heap/threads) |

**Recommendation: F** (classification: redesign; removes `<ref T>`, `ref type`). Pair with §1-I1 so containers
become borrow-polymorphic: `ArrayList<StringView>` is a borrowed local instance whose loans = union of pushed
values' loans (the existing SA.12 container-store rule, D1023-D1025) — Vec<&str> without lifetimes, within the
one-scope limitation. `ArenaList` stops being a sealed special case.

```c
// today
fn first<ref I: Iter>(var it: I): I.Item? { return it.next(); }
var segs = ArrayList<(usize, usize)>.new();            // offsets because ArrayList<StringView> is impossible
// proposed
fn first<I: Iter>(var it: I): I.Item? { return it.next(); }
var segs = ArrayList<StringView>.new();                // borrowed instance: local-only, holds the text loan
fn spawn<F: FnOnce() + Transfer + Owned>(f: F) ...     // the one place the bound is written
```
Risks: every std `unsafe` generic container must be re-audited for "stores T somewhere that outlives the instance
value" (global caches, thread hand-off) → those get `Owned` (L9.2 extension). One-scope limitation becomes more
visible (a list of views from two sources keeps both borrowed) → diagnostic must say which push added the loan.
Migration: delete `ref` from params (fix-it), add `Owned` where the compiler asks (few: thread/task/Shared/global
APIs); add an entry to the planned L11 migration guide.

---

## 3. (4.3) `from` inference

**Current rule** ([p10]): method with borrowed receiver → default `from self` even when other borrowed params exist
(`[p10/f2]` returning `k` → E0204 "must borrow from input 'self'"); free fn with exactly one borrowed input →
default that input (`[p10/f4]`); ≥2 borrowed inputs, no `from` → E0204 "ambiguous" (`[p10/f5]`). No lint for
redundant clauses (`grep -i "redundant.*from" src/diagnostic_index.inc src/checker.cpp` → nothing).

**Unnecessary today** (count.py): bare `from self` on methods = **505 std, 223 packages, 113 vortex, 18 rhift,
29 veyl** — every one restates the default. Free fns whose `from x` names the only reference-typed input (and
no other param of unknown type): 47 / 13 / 8 / 6 / 2 (lower bound; params of named types counted as "may borrow").
`from self.f` (86 std) and multi lists (42 std) carry information.

**Options.**
- (K) keep + nothing.
- (L) lint W09xx "redundant `from`" + `clynx fix` + std/consumer sweep. Zero semantic change.
- (U) default for ≥2 borrowed inputs (free fns) = union of all borrowed inputs (today's `from a, b, ..`).
  Signature-only (never body-derived), never weaker than any explicit choice (it is the strongest dependency), and
  stable under body edits. Narrowing later is caller-compatible. Diagnostic at a caller conflict: "result may borrow
  `a` and `b` (default: every borrowed input); write `from b` on `pick` to narrow".
- (T) type-directed (only inputs whose type can yield the result type). Rejected: changes with unrelated
  signature edits, surprising.

**Recommendation: L now; U** (classification: improve inference). Rule to teach: "a returned borrow comes from the
receiver; without a receiver, from every borrowed input; `from` narrows". Keep explicit `from` mandatory only where
it narrows. Methods keep receiver default (Rust elision norm). Note: manual `06-borrowing.md:4-5` says "names at
most one input" but `:167` teaches `from a, b` → fix (also L6.2).

---

## 4. Field-scoped receivers — current state (facts for §5)

- Inference: `infer_receiver_views` (borrowing.cpp:9152) walks each eligible method (`rv_eligible_method`: value
  struct, `&`/`&mut` receiver; excludes ref struct, extern, destructor, closure, async, gen, `fresh_loan`,
  `carried_view`, store plans, `summary_skipped`/lazy bodies), then a **monotone worklist fixpoint over same-unit
  call edges** (recursion + chains OK).
- Use: call site picks `callee->inferred_receiver_view` if callee in the same unit, else
  `exported_receiver_view` (written `.{..}`, default whole self) — borrowing.cpp:6299-6302. So inference scope =
  **one module**; cross-module = explicit only. Generic instances look up the generic (`instance_call->generic`).
  Dyn calls (`dyn_slot != -1`) → whole self. Receivers whose element `contains_borrow()` (ref structs) → whole
  self (6280-6283).
- Methods returning field refs: F4 — a `from self` result holds the view's loans; a `&mut` result makes all view
  loans exclusive (`view_all_exclusive`, 6309).
- Incremental: inferred view saved / restored with body summaries (checker.cpp:32440-32483, std_snapshot.cpp:1507);
  callers in other modules never depend on it.
- Published contract: **zero production uses** (§0). Cross-module rejection message has no hint
  (`[p04/nv]`: "access conflicts with shared loan at 5:12" + note, nothing about views).
- Probes: same-module disjoint call accepted (cxx) `[p01/receiver]`; cross-module with written view accepted
  `[p04]`; cross-module without view rejected `[p04/nv]`.

## 5. Field-scoped receiver contracts — alternatives

| criterion | A: explicit pub, inferred same-module (+ IDE gen) = today + tooling | B: inferred, published in module interface | C: inferred + optional freezing contract | **D: inferred within package, explicit at package boundary (+ fix-it)** |
|---|---|---|---|---|
| API stability | best: contract written | worst: private body edit widens view → downstream breaks silently | as B unless frozen | stable for external users (package = versioning unit); internal edits break only same-package callers, reported in same build |
| cross-module | whole self unless written (adoption 0 → effectively whole self) | full precision | full precision | full precision inside package; written view across packages |
| chains | same-module fixpoint | cross-module needs callee summary first (DAG order; SCC fixpoint for cycles) | as B | as B, bounded to package |
| recursion | fixpoint | fixpoint | fixpoint | fixpoint |
| interface + dyn | whole self (no view on requirements) | same | same | same — keep; a view on an interface requirement is a contract on all impls (reject, today E0102/E0201) |
| generics | view of generic template | same | same | same |
| methods returning field refs | F4 rule | same | same | same |
| interior mutability | `&self` + Cell field = shared read of that field; correct | same | same | same |
| incremental invalidation | none cross-module | callee body edit → interface fingerprint changes when view changes → callers recheck (early cutoff L4.4 needed) | as B | as B but only intra-package; external fingerprint excludes inferred views |
| separate compilation | yes | yes (summary in interface, like inferred types in .cmi) but body → interface edge | same | yes across packages; intra-package body → summary edge |
| latency | baseline | + summary edge | same | same as B, smaller blast radius |
| diagnostics | must teach "publish a view" at the first rejected call (L7.6) | precise, but errors can appear far from the edit that caused them | error "view frozen" on violation | intra-package: "conflict because `World.emit` (world.cx:12) now writes `chunks`"; cross-package: fix-it with inferred `.{..}` |

**Recommendation: D** (classification: improve inference + tooling). Rationale: A's explicit contract is right at
the versioning boundary but has 0 adoption, so in practice moving a helper into a sibling module silently widens
borrows (review §1) — friction with no API benefit inside one package. B leaks body details into public API. C is
B plus a knob nobody sets. D gives A's stability where it matters and B's precision everywhere else.
Requirements: (1) inferred view stored in the module summary in a *package-internal* section, excluded from the
external interface fingerprint; (2) early cutoff: a callee body edit that leaves the view unchanged must not
recheck callers (L4.4); (3) `clynx fix` writes the inferred `.{..}` on `pub` methods when an external caller is
rejected; W0929 stays; (4) LSP hover shows the effective view; `api-diff` lists view changes; (5) counter for
summary-edge rechecks (L4.1). Rejected-call diagnostic names the conflicting field path and, for cross-package
calls, prints the exact narrower signature the body proves.
Open: module import cycles inside a package → SCC fixpoint cost (measure); whether the C++ `program_import` path
can carry a per-package summary section (C++ only; Clynx frontend retired 2026-12-11).

---

## 6. Receiver-view divergence (L1.2) — root cause + fix design

> **Superseded (user 2026-12-11):** Clynx frontend retired (C++ = only implementation, tag `frontend-cx-final`,
> retirement = L0.4). Do NOT port to flow.cx. L1.2 → close as "resolved by retirement". Keep from this section:
> (1) the root cause below as the record of why the shadow drifted (feeds the later self-host port, L-SH);
> (2) the C++-side regression tests p01-p04 (valid / invalid receiver, autoref two-phase, single-arg view, pg shape,
> cross-module with / without written view, incremental callee view change) — add them to the C++ suite now, since
> the C++ path had no test for the twophase-only and pg shapes; (3) extract `resolve_call_receiver_view` helper in
> borrowing.cpp anyway (used by L-OWN.8 package-scoped views). Replace the span-equality autoref test with an
> explicit checker `autoref` flag (fragile today).

Reproduced (`[p01]`, `[p02]`, `[p03]`, `[p04]`; `CRUX_INTERNAL_DUMP=borrow:<f> clynxc check --frontend=cxx|clynx`):

| case | cxx verdict | Clynx flow.cx shadow |
|---|---|---|
| `w.emit(&w.chunks)`, emit writes `events` [p01/receiver] | accept | E0202 212..221 "conflicts with exclusive loan at 6:5" |
| same, emit writes `chunks` [p01/conflict] | E0202 at call 205..222 "conflicts with shared loan at 6:12" | E0202 at **arg** 212..221 (different primary) |
| `w.set(w.chunks)`, set writes whole `*self` (autoref two-phase only) [p02/twophase] | accept | E0202 "exclusive loan at 6:5" |
| `let c=&mut w.chunks; w.emit(); *c+=1` (view only, 1 arg) [p02/fields] | accept | E0202 at `w.emit()` |
| pg shape: `self.write_all(self.buf[0..4])`, `self: &mut Conn` [p03] (= `std/sql/pg/conn.cx:2532`) | accept, exit 4 | E0202 199..229 "conflicts with shared loan at 4:68" |
| cross-module, written `.{events}` [p04] | accept | E0202 |

Public exits agree because the C++ checker decides; flow.cx is shadow (frontend_cx/borrow.cpp:1-5).

**Root cause (two independent gaps in compiler/src/borrow/flow.cx `call`, 6394ff):**
1. **No receiver view at all.** C++ narrows arg 0 to view entries in both the reborrow path (borrowing.cpp
   6436-6460: per `arg0_view` entry, field-projected `Access`, exclusive only if entry/`view_all_exclusive`) and the
   autoref path (6483-6520). The bridge never sends the view: `return_facts` / parameter facts
   (frontend_cx/borrow.cpp:871-960) carry `from` sources, store plans, mut params — nothing per call; the only view
   data crossing is the *declaration* (`receiver_view_written/entries`, ast_schema.hpp:361-367), never the
   resolved `inferred_receiver_view` / `exported_receiver_view` nor the callee-unit choice. flow.cx has no
   receiver-view concept (`grep -i receiver_view compiler/src/borrow` → none). → pg case, fields case,
   cross-module case.
2. **No autoref two-phase.** C++ `autoref_two_phase` (3358; F4 review) reserves an autoref `&mut w` receiver while
   later args run. flow.cx only two-phases `reborrow_root` args (6458); an autoref `Borrow` arg goes through
   `expression()` → immediate exclusive whole-`w` loan → the arg `&w.chunks` conflicts (explains the different
   primary span in the invalid case and the `twophase` case).

**Fix design.**
- One C++ helper `resolve_call_receiver_view(const Expr& call, const ReceiverViewLookup&, size_t current_unit)
  → {entries, all_exclusive, autoref_two_phase}` extracted from borrowing.cpp 6279-6310 + 3358; borrowing.cpp uses
  it (no behaviour change).
- Bridge: per Call node, emit `rv` words (entry count; per entry: field-index path, exclusive bit; flags
  all_exclusive, autoref_two_phase) — new CxfTag on the call expr; bump borrow facts format. Replace the
  span-equality autoref test with an explicit checker flag `autoref` on the Borrow node (span trick is fragile).
- flow.cx `call`: (a) arg 0 with `rv` present → expand base places by entries in both reborrow and Borrow paths,
  mirroring C++ (shared reservation for exclusive entries, `taken` for shared ones); (b) Borrow arg with
  `autoref_two_phase` → reservation + activation like the reborrow path.
- Dump: add `loans` section to `crux-borrow-1` (per call: arg index, place path, kind, reserved?) and make
  `tests/borrow_diff.py` compare structured loan sets before message text (review §1 "next change").

**Regression tests** (each shown failing on old flow.cx via shadow dump diff, passing after):
1. p01/receiver (valid, cxx = clynx accept); 2. p01/conflict (invalid, same primary span 205..222 + related);
3. p02/twophase (autoref two-phase, whole-self callee); 4. p02/fields (single-arg, live `&mut` field);
5. p03/pg (self reborrow + field-slice arg) + the real `std/sql/pg/conn.cx` unit in borrow_diff corpus (expect the
12 SQL diffs → 0 or each explained); 6. p04 cross-module with written view (accept) / without (reject, both sides);
7. incremental: caller cached, callee edited from `events` → `chunks` same module → clean == incremental == LSP
reject; 8. F4: `&mut` result `from self` with a view (all-exclusive); 9. generic instance call
(`instance_call->generic` view); 10. dyn call stays whole-self.

---

## 7. Compiler bugs folded in

### L3.1 — `&mut` field of a `&mut` ref struct passed as `&mut` → E0902 (both frontends)
Bisect `[p05/v1..v9]` (`ref struct Session { conn: &mut Conn; }`):
- E0902 "reference liveness could not be established": `self.conn.bump()` (autoref), `Conn.bump(self.conn)`,
  `take(self.conn)` with `self: &mut Session`; also free `fn f(s: &mut Session) { s.conn.bump() }`.
- OK: `(&mut *self.conn).bump()`, shared `self.conn.peek()`, `&Self`, local `s: Session` / `var s` (by value), `&mut
  &mut Conn` param.
So **not method-specific**: any `&mut`-typed *field place reached through a `&mut` reference* used as a `&mut`
argument without an explicit `&mut *`. Mechanism: borrowing.cpp Call reborrow branch (6357-6420): `Member` with
`through_deref` → `reborrow_root = self`, `two_phase = false`, `holder`/`places(*arg)` walk; E0902 is raised by
`require_ready` (3854) on the root local whose `Value` has `terminal && references.empty()` — the reborrow of a
**carried** loan (D1031, `at[0] == carried_loans`) passes the referent's loans unchanged and adds none, leaving the
path with no own loan; the explicit `&mut *self.conn` goes through the `Borrow` path that takes a fresh loan on the
referent place. (Exact line that empties the value not pinned without a debugger; the bisect fixes the branch.)
**Fix:** checker canonicalises an implicit reborrow of a `&mut` *place* argument (`Member`/`Dereference` chains, incl.
autoref receivers) into explicit `&mut *place` — the form that already works — instead of a fourth reborrow
shape in borrowing.cpp. Tests: v1, v2, v7 accept; a conflicting variant
(`let a = &self.conn.n; take(self.conn); use(a)`) rejects E0202; then delete 38 workarounds
(`let x = &mut *self.f;`: std 31, packages 7 — e.g. std `collection/array_list.cx:686`, weft `src/ws.cx:337..433`).

### L3.2 — E0902 on temporaries: two different causes
`[p06]`:
- (a) `if (temp().view() == "x")`, `let b = temp().view() == "x";` → E0902 "bind the owning temporary before
  retaining a loan into it"; yet `eq(temp().view(), "x")` (plain call) → OK. `==` on non-primitive lowers to
  `Eq.eq(&lhs, &rhs)`: `&(temp().view())` materialises an `Expr::Temporary` (borrowing.cpp:5244) and
  `store(...)` → `store_scan` (4960) rejects a value whose loan root is in `temporary_resources` (the `temp()`
  String). Store of a temporary into a *later temporary of the same full expression* is safe (both die at the
  end of the full expression, reverse order). **Fix:** in `store_scan`, allow a `temporary_resources` root when the
  destination is an `Expr::Temporary` of the same full expression created after the root (track a full-expression
  id on temporaries); keep the error for named locals (`let v = temp().view();` stays E0902 → suggestion "bind
  `temp()` first").
- (b) `mk().s.view()` → E0902 "noncopyable field requires explicit move" (borrowing.cpp 6115): the checker treats
  `mk().s` (field of an rvalue) as a value copy, not a place. **Fix:** checker materialises the rvalue base into a
  Temporary and marks `mk().s` a place for autoref (C++/Rust: temporaries are places until end of full expr).
- `xs[0].0 != "a"` over `Slice<(String, i32)>` now passes (`[p06/t3,t4]`); original G0.15 shape probably the
  `ArrayList` index path — re-derive from the G0.10 sweep site before closing.

### L3.4 — instance cache keyed by spelled name: confirmed, and it is a **soundness bug in generic checking**
Minimal `[p07/min_m]`: `struct Box2<V> { v: V; }` + unbounded `fn Box2.put(..)` + bounded `fn Box2<V: Copy>.get(self:
&Self): V { return self.v; }` → false E0205 on `get`. Reverse `[p07/min_n]`: bounded member first, then unbounded
`fn Box2.dup(self: &Self): V { return self.v; }` → **accepted** (copies an opaque `V`). With `Box2<String>` `[p07/min_o]`
the double copy is only caught by the lowering backstop: `E9000 internal error: unchecked resource copy reached
lowering` (lowering/statements.cpp:235), or D115 recheck ICE with `CRUX_INTERNAL_RECHECK_INSTANCES=1`. Not a runtime
hole today (backstop), but the generic body check is unsound and users see an ICE.
Root cause: `make_instance` (checker.cpp:4530) keys `program.structures` by `"Box2<" + args[i].name + ">"`
(4559-4567); a `Type::Parameter` arg is keyed by its spelling `V` while its traits (`copyable`, `borrows`, `linear`)
differ per declaring scope (`scope_type_parameter` 1514 resolves by name). `same_param_traits` (4577) already
compares exactly these traits but is used only to flag snapshot reclaim. The df5b test (test_compiler.py:16578)
additionally has invalid bodies under the generic rule (`= val` without `move`, `get` copying `V?` without
`V: Copy`) → fix the test too.
**Fix:** key parametric args by identity: spelling + declaring-scope id + trait bits (or a hash of
`same_param_traits` fields) in `make_instance`; miss → new instance. Tests: min_m accept, min_n reject (E0205 on
`dup`), min_o reject at check (not E9000), df5b corrected (`move val`, `V: Copy` on `get`) passes in debug +
release + recheck; std snapshot + LSP hover show distinct instances.

---

## 8. Ranked top findings
1. **Generic instance cache unsound** (L3.4): bounded/unbounded methods share a spelled instance → false accepts of
   copies of opaque `V`, caught only as E9000 in lowering. Priority above other L3 rows.
2. **Clynx borrow shadow lacked receiver views *and* autoref two-phase** (L1.2) — two causes; moot after frontend
   retirement, but the C++ suite lacks tests for those shapes → add them.
3. **`ref struct<ref T>` borrows for every instance** → `TarReader<File>`, iterator adaptors over owned data can't
   be stored; std twins. Instance-level borrowedness (§1) fixes it with zero new analysis.
4. **`<ref T>` default is backwards** (592 std occurrences, user-unfixable E0204); flip to borrowable + `Owned`
   (§2) — implementation already exists as `<ref T>` rules; unlocks `ArrayList<StringView>`.
5. **888 redundant `from self`** across std + consumers; lint + sweep; default union for multi-input (§3).
6. **Published receiver views: 0 uses** → cross-module = whole self in practice; move inference scope to package
   (§5 D) + fix-it.
7. L3.1 is any `&mut` field through `&mut` ref struct as `&mut` arg (not method-only); canonicalise to `&mut *p`.
8. L3.2 is two bugs: `==` temporaries (store_scan) and rvalue field places.

## 9. Proposed roadmap tasks (lead slots numbers; "L-OWN.n")
- **L-OWN.1 (= L3.4, raise priority)** instance identity. Files: checker.cpp `make_instance`, `scope_type_parameter`;
  std_snapshot instance keys; LSP. Steps: key = spelling + scope id + trait bits → tests min_m/n/o, df5b fixed.
  Acceptance: min_n E0205 at check, no E9000; snapshot reclaim counter unchanged on std. Risk: instance count grows
  (measure `instance_name_bytes`, std snapshot size). Deps: none.
- **L-OWN.2 (= L1.2) — REVISED: frontend retired.** Close L1.2 via L0.4; only add the C++ regression tests
  p01-p04 + incremental callee-view-change test + `autoref` checker flag + helper extraction. Original plan kept
  for reference: receiver view + autoref two-phase in flow.cx. Files: borrowing.cpp (extract helper),
  frontend_cx/borrow.cpp + ast_schema (call `rv` words), checker (autoref flag), compiler/src/borrow/flow.cx `call`,
  borrow_dump + tests/borrow_diff.py (structured loans). Tests §6 list. Acceptance: borrow_diff SQL diffs 12 → 0
  (or each minimised); p01-p04 identical dumps. Deps: L1.1. Risk: format bump touches std snapshot.
- **L-OWN.3 (= L3.1)** checker canonicalises implicit `&mut` place reborrow → `&mut *place`. Tests p05 v1/v2/v7 +
  conflict variant; sweep 38 workarounds. Risk: span of synthesized Borrow (diagnostics) — keep operand span.
- **L-OWN.4 (= L3.2a/b)** full-expression temporaries: store_scan same-full-expr rule; rvalue field place. Tests
  p06 t1/t12/t14 accept, `let v = temp().view(); use(v)` stays E0902 with "bind" fix-it. Risk: drop-order
  reasoning for temporaries with destructors (D1000) — add dropck test.
- **L-OWN.5** instance-level borrowedness + optional `ref` (§1 I1+I3). Files: checker `contains_borrow` for Named
  instances, E0207 sites, ref-struct parameter paths in borrowing.cpp. Tests p09 r1-r3 accept for `u32`
  args, reject for `&u32` args; pub struct with literal borrowed field w/o `ref` → error + fix-it. Then merge std
  twins (BufReader/Reader). First write the design in docs/architecture/borrowed-aggregates.md. Deps: L-OWN.1.
- **L-OWN.6** flip generic default + `Owned` bound; delete `<ref T>` / `ref type` (§2). Files: checker
  (instantiate_type E0204, bounds), borrowing.cpp generic-body rules, std audit of unsafe generic storage
  (L9.2), manual ch6. Tests: p09 r4-r6 accept; `spawn` of borrowed closure → "needs Owned"; `ArrayList<StringView>`
  local accept, stored in owned struct reject; borrow-work counter A/B on synthetic Vortex (L4.1) ≤ +5%.
  Deps: L-OWN.5, L4.1. Risk: highest of the set (soundness of std unsafe containers).
- **L-OWN.7** `from` cleanup: redundant-`from` lint + `clynx fix` + sweep (888+76 sites); then union default for
  multi-input fns + caller diagnostic. Tests: p10 f1-f6 + union case. Manual ch6:4 fix.
- **L-OWN.8** receiver views package-scoped (§5 D): package-internal summary section, early cutoff, fix-it for
  cross-package rejects, hover + api-diff. Deps: L4.4, L-OWN.2. Tests: §6 #6-7 extended to two modules in one
  package (accept without written view) vs two packages (reject + fix-it text).
- Roadmap rows changed: L1.2 (two causes, design above), L3.1 (scope widened, fix = canonicalise), L3.2 (split a/b),
  L3.4 (soundness, priority up), L7.6 (fix-it wording per §5), L9.2 (add Owned audit if L-OWN.6).

## 10. Rejected ideas
- Lifetime parameters / per-field loan scopes: breaks "C simplicity"; one-scope + split structs covers observed code.
- Body-inferred `ref`-ness of generic params or `from` for pub APIs: body edits would change public contracts.
- Type-directed `from` inference: brittle under unrelated signature edits.
- Alternative B (publish inferred views to all consumers): leaks private body changes into semver surface.
- Alternative C (freezing knob): adds a concept nobody uses (precedent: 0 published views).
- Unsealing `Arena.create`: keep sealed; L-OWN.6 removes `ArenaList.push` from the sealed list naturally.
- Lifting E0209 now: needs stable frames first (L10.4).
