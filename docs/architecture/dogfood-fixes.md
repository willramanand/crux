# Dogfood fixes (DF): the paper code as written

Status: DF.0 design (planner 2026-11-23, saved by lead). Inputs: friction-log `R4d d5` (21 entries), the R5.4a
ArrayList entry, the S1 `&mut`->`&` entry; generics-borrowing.md D120-D129, Q3-Q9, paper P1-P5; spec §1 rule 11.
Calls keep their D-DF labels (final).

## Problem
d5 ported P1-P5 to `tests/r4_paper/*.cx`. Every program carries workarounds:
- P1: copies + index.
- P2: module `const N` + `K: Copy`.
- P4: exit-70 runtime linear check.
- P5: ArrayList handlers + `F: Fn`.

5 high gaps -> paper design not writable. The rest -> spelling costs, or errors that do not name the fix. Rhift G1 / H9
lock patterns in -> fix first. Most fixes = specified but not built (§9 linear, §11 const, D122-D128) -> few new concepts.

## Entry -> verdict -> step (e# = friction-log order)
- e1 `<ref T>`/`ref type` -> build (D122/D124) -> DF.3. e2 re-slice through `&mut self` -> build (D128) -> DF.2.
- e3 non-Copy views/arrays + R5.4a -> build -> DF.1. e4 const N -> build c6 rest -> DF.5. e5 linear -> build §9 -> DF.4.
- e6 int `compare`, e10 generic `&mut arr`->`SliceMut<T>`, e19b `&mut T`->`&T` (+S1 entry) -> DF.6a.
- e7 static call on generic type, e8 borrow of a non-place, e11 `own FnMut` callee -> DF.6b. e9 `[null; N]` -> DF.1a
  (needs non-Copy arrays; moved from DF.6).
- e13 `own Fn` type arg, e14a `&&` lexing, e16 method `<T>` note, e20 `var self` hint -> DF.7a. e14b `& &T` -> DF.3b.
- e12 fn ptr over generic, e15 Result methods, e21 fmt trailing closure -> DF.7b.
- NOT fixed:
  - e17 `?[..]` parens: D743 = one suffix rule. The error already names the fix; DF.1 makes the parenthesized form
    compile -> outcome "kept".
  - e19a implicit move of a returned local `&mut`: spec §5:219 bans partially implicit moves -> cut; replaced by an
    E0205 note (DF.7a, D-DF5).
  - e18: already fixed (D757); DF.8 closes it.

## Approach
### DF.1 Non-Copy arrays + views (e3, e9, R5.4a)
- Rule 11: pass. Lifts an E0901 limitation. Drop / store rules = existing §6 (old value dropped after the RHS) and §9
  (reverse cleanup). (c) = C array of structs + dtor loop. Moving an element out = library (`memory::replace`), not syntax.
- Spec:
  - §10 Views: "element type any `T`. A noncopyable `x[i]` is borrowed or replaced, never moved out (`move x[i]` E0206:
    use `memory::replace` / `slice::swap`). `x[i] = v` drops the old element after `v`."
  - §10 arrays (:530): "noncopyable / destructor elements dropped in reverse index order; a literal left by `try`
    midway drops the built elements in reverse".
  - §10 repeat (:537): "`value` copyable, or the constant `null` (fresh per slot, Q6)".
  - §9 (:510): "arrays / views of linear elements: not yet (E0901)".
- E-codes:
  - E0901 checker.cpp:3271-3274 removed for noncopyable / destructor elements; kept for linear, message names it.
  - Result-bearing elements -> E0301 as a permanent rule (D-DF8).
  - E0902 `move a[i]` (borrowing.cpp:4497-4499) -> E0206 + replace hint.
  - E0102 "repeat literal requires a copyable element" (checker.cpp:10012) narrowed.
- std:
  - Add `memory::replace<T>(dest: &mut T, value: T): T` (memory/core.cx, beside `swap`:21). Then re-point the
    DF.1a hints at it: E0206 / E0205 texts (borrowing.cpp, now `memory::swap(&mut a[i], &mut v)`), manual
    11-arrays-views.md (noncopyable element bullet), spec Views element-access bullet, test_compiler.py E0206 assert.
  - `slice::swap` drops `T: Copy` (slice.cx:15; raw swap like `memory::swap`).
  - New `ArrayList.as_slice` / `as_mut_slice` methods for any `T`; the free fns at collection.cx:338/345 are deleted
    (no compat).
- Model: no new shape (indices already overlap; elements not modelled). Drop correctness = trace + ASan.
- Tests:
  - Run O0+O2: `((own FnMut(&Event))?)[8]` fill / call / replace; generic iterator over destructor elements; `[null; 4]`
    for generic `K?`; drop trace (store drops old once, scope end reverse, `try` mid-literal).
  - Reject: `move v[i]` E0206, `let x = v[i]` E0205, linear-element array E0901, `Result<..>[2]` E0301.
  - ASan: test_sanitizers.py case (owned elements stored through a view).
- Risks: drop glue at O0 (size gate: hello unchanged, glue only for drop types); arrays of ref structs stay local-only.

### DF.2 Same-loan store (e2, D128)
- Rule 11: pass. Lifts an E0902 conservative limit; the rule was already decided (D128); no syntax.
- Spec §6 `ref struct` "One scope" bullet, added: "Through a reference, a borrow-carrying field may take only a value
  whose loans the referent already holds (`self.rest = self.rest.slice(1, n)`; an exclusive view moves out first:
  `self.rest = (move self.rest).slice(1, n)`). Any other loan -> E0204. The caller's view of the loans never grows."
- E-codes: E0902 at checker.cpp:11157-11171 removed. Violations -> E0204, checked in borrowing.cpp: loans stored
  through `&mut` ⊆ the referent's two-level loans (D745).
- Model: NEW shape `('store_through', r, refexpr)` on an `Item`-reference param with a view field; seeds give both
  verdicts.
- Tests:
  - Run: P1 `next` re-slicing `Slice<u32>`; `SliceMut` move-out + restore.
  - Reject E0204: `self.rest = other_param`; `= local_view`; `SliceMut` re-slice without `move`.
- Risks: soundness core -> reviewer high + verifier.

### DF.3 `<ref T>` / `ref type` (e1, e14b; D122-D124)
- Rule 11: pass. Already specified (D122/D124); §20 grammar already has `ref` in `generic_param`. Mirrors `ref struct`
  and the `<linear T>` prefix (one prefix concept). (f): plain `T` = owned, `ref T` = borrowed. (g): every R5 std iterator
  needs it.
- Spec:
  - §11 new bullet: "`<ref T>` admits borrowed args (references, views, ref structs, borrowing closures). A `T` value is
    stored only where a ref struct may (§6); an aggregate with a `T` field is a `ref struct` (E0204). Dropping a value
    holding `T` uses its loans (no early end). `ref type X;` lets a conformance's `X` borrow; `Self.X` results depend on
    the loans `self` holds (`from self.field`); a lending impl is E0204. `Fn..` bounds imply `ref`."
  - §6: "A reference may point at a borrow-carrying value (`& &T`, `&Slice<T>`, `&mut StringView`); stores through it
    follow DF.2."
  - §20 interface: `[ "ref" ] "type" identifier ";"`.
- E-codes:
  - E0003 on `<ref I>` (parser.cpp:1273, beside `linear`) gone.
  - E0204 "generic type arguments cannot be borrowed" (checker.cpp:1573, 4210) kept for plain params + hint
    "declare `<ref T>`".
  - E0902 references to ref-containing storage (checker.cpp:2345, 10134) removed; E0901 `&mut` view (checker.cpp:2352,
    D558) removed.
  - K15 -> E0204, K20 -> E0202, K8 -> E0204.
- Model: the c4 generator gets `<ref T>` instances (K20, K16d) + K8; unsound = 0. `CRUX_INTERNAL_RECHECK_INSTANCES=1`
  on every commit (D126).
- Q9: `split_first` / `split_at` = `std::slice` library fns with `unsafe` inside, not compiler-known (D-DF6).
- Tests:
  - Run: P1 as written (`Item = &T`, `count<ref I: Iterator, F: Fn(&I.Item): bool>`, two live items); P1b IterMut.
  - Reject: K8, K15, K16a/b/d, K20 x3, plain `T` given `&u32`.
- Risks: soundness core (reviewer high + verifier); loan-set cost in generic bodies (borrow_scaling gate).

### DF.4 Linear types (e5)
- Choice (D-DF1): build the specified `linear struct` (§9, D-C213), not a must-use `own`. Rule 11:
  - `linear` is already a concept: `<linear T>` admission is built (checker.cpp:5640, 13569), and `forget` rejects
    linear values (D584, :8393).
  - A must-use `own` would be a second concept. It forces `new` (heap: hidden cost per (a)/(d) for a GPU handle). It
    never reaches `<linear T>` bodies.
- Engine: reuse result obligations. The E0301 sites (borrowing.cpp:3714 scope exit, :5125/:5151 overwrite, :4588
  field selection) become E0208 for linear values. Discharged only by a move; error exits clean up normally.
- Consumer rule (spec gap, D-DF2): a by-value `self` method of the type, in its module, ends the value. Its success
  exits destroy `self` normally (destructor, then fields). Elsewhere only a move ends it. E0208 names these methods.
- Spec §9 Linear: add the consumer bullet, plus: "`<linear T>` bodies (§11) carry the same obligation; plain `T` params,
  `new`, `forget`, `discard` reject linear values."
- E-codes:
  - E0208 added (diagnostic_index.inc:171ff). E0003 on `linear struct` (parser.cpp:2674 path) gone.
  - Soundness debt fixed here: hardening-debt.md:1283 (annotation instances such as `let s: Shared<T>?` not bound-
    checked) and :1029.
- Model: NEW type `lin` beside `res`. Only a move / `take` discharges it; `discard` rejects; scope end while pending
  rejects.
- Tests:
  - Run: P4 as written, O0+O2. Trace: an error exit runs the destructor once.
  - Reject: scope end; overwrite; discard; `fn lose<linear T>(x: T) {}`; `neg_defer_owns_linear`; `errdefer` owner;
    K19 (into plain `FnOnce`, into `new`, read-only capture); `linear` + Copy; `c struct`.
  - ASan: error-exit cleanup.
- Risks: result verdicts must stay identical (full suite + model); `match move` on linear `T?`; `try` inside a consumer.

### DF.5 Const generics, integer N (e4 = c6 rest)
- Rule 11: pass. Already specified (§11:589). In C terms = an array length inside a struct. Integer only; no type-level
  computation.
- Built (D484): struct / enum params, `T[N]`, layout, arithmetic checked per instance.
- Left (r4-foundations.md:1246):
  - `N` as a value in bodies.
  - Methods / impls / destructors on const-generic types.
  - Fn const params.
  - A const item name as the arg (`Map<K, V, CAP>`).
  - Inference from array lengths (`sum(&a)`, `a: f32[4]`).
- Spec:
  - §10 lengths (:539): + "a const generic parameter".
  - §11 bullet: + "arg = integer literal, const item or enclosing const param; inferred from argument array lengths.
    Interface / alias const params: not yet (E0901, D-DF7)."
- E-codes: E0901 at checker.cpp:12229-12230 removed. :12531 (alias) and :12817 (interface) kept, with the limitation
  named.
- Model: none.
- Tests:
  - Run: P2 as written (`Map<K, V, const N>`, `[null; N]`, `% N`, `Map<Key, u32, 64>.empty()`); inferred `sum`.
  - Reject: N mismatch E0102; two args binding N differently E0102; negative for `usize`; > 1 MiB instance E0002.
  - `N - 1` at N = 0 stays a runtime trap, not a compile error (K17).
- Risks: instance count (D117 bound), names with values (mangling / debug / LSP / doc), code size per N (measure).

### DF.6 Mediums (lane C; independent of DF.1-DF.5)
- a. Integer / `char` `compare` + `eq`, `bool` `eq` (e6):
  - Rule 11: removes a special case (the type meets the `Order` bound but has no method).
  - `builtin_operator_conformance` (checker.cpp:1657) types resolve in `find_method` (:5825-5841). Add `char` if it
    is missing there.
  - Also fix: a bare `compare` result is E0901 at instantiation (a D126 violation).
  - Spec §11 Operators: +1 line.
- a. `&mut T` passes where `&T` is expected (e19b, S1):
  - Rule 11: same rule as `SliceMut`->`Slice` (§10) and the owner coercion (§6); compiler-defined, not a user
    conversion (rule 6).
  - Spec §5:196: +"…and as a shared reborrow where `&T` is expected". D129 unchanged.
- a. Generic `&mut arr` -> `SliceMut<T>` (e10): the coercion at checker.cpp:10141-10146 runs for a generic expected
  type, binding `T` from the element. Spec §10 Views: "…including a generic view".
- b. Static call on a generic type (e7):
  - Spec §11:592 already specifies inference from args (`Pair.make(1, 2)`) -> build it.
  - `qualified` (checker.cpp:4567-4579) tries generic type names before E0110; the expected type binds too.
  - A failure reuses the E0102 "cannot infer" text (:5587) -> "write Items<..>.over".
- b. `&expr` on a non-place (e8):
  - Rule 11: reuses the borrowed-receiver temporary (borrowing.cpp:3856); (c) = C99 compound literal.
  - Any value expression; lives to the end of the statement (D-DF3). Kept past it -> E0204 "bind it first".
  - E0106 (checker.cpp:10120) stays only for non-values. Spec §6: +1 line.
- b. `own FnMut` callee (e11):
  - An IndexMut place counts as a mutable callee (checker.cpp:10130 `mutable_index`).
  - A callee typed `&own Fn..` / `&mut own FnMut..` auto-derefs (:6343), as `.` does.
  - Spec §11 Closures: +1 line.
- Model: none new (reborrow shapes exist).
- Tests: run + reject per item, O0+O2. Rejects: temp kept past its statement E0204; reborrow conflict E0202; ambiguous
  inference E0102. A trace checks when the temp is dropped.

### DF.7 Lows (lane C)
- a [S]:
  - `&&` = two `&` in type position only (spec §3, D-DF9). Expression type args take full types (§11:591 already).
  - Notes:
    - E0101 (checker.cpp:12233, :12548): "methods of `Items<T>` already have `T`".
    - E0104 (:11154): "declare `var self: C`" when the root is a by-value param.
    - E0205 (borrowing.cpp:4412): "write `move v` / `return move v;`" (no auto-fix, spec §5).
  - Cheat-sheet rows.
- b [O]:
  - Result `is_ok(&self)` / `is_err(&self)` (D-DF4, user 2026-11-23; spec §8 +1). Borrowing: reads only, does NOT
    discharge the E0301 obligation; the result is still matched / `try`'d / `discard`ed later. Reject test: `if
    r.is_err() { return; }` with `r` never handled -> E0301.
  - Fn pointer types over type params (checker.cpp:2209): substituted per instance, compared exactly (D128).
  - fmt hugs a last block-closure argument: src/formatter.cpp + tools/fmt-cx/layout.cx (diff = 0) + docs/FORMATTING.md.
    After S1 slice 8 (fmt-cx conflict), in the S1 lane.

## File map
- src/parser.cpp: generic_params :1256 (`ref`), struct decl :2674 (`linear`), interface :2736 (`ref type`), type
  prefix (`&&`), expression type args.
- src/checker.cpp: :3261 array storage, :10012 repeat, :10134 / :2343 refs to borrow-carrying values, :11157 store-
  through, :1573 / :4210 borrowed generic args, :7949 holds_linear, :12229 const params, :1657 / :5825 builtin methods,
  :4567 static calls, :10120 temp borrow, :6343 callee, :2209 fn ptr.
- src/borrowing.cpp: obligations (:3714, :4588, :5125), move-out (:4497), store-through loans, dropck. Lowering: array
  drop glue.
- src/diagnostic_index.inc (E0208 + texts). src/crux.hpp:1908 + checker.cpp:16119 (`crux-deep-N`).
- stdlib/std: memory/core.cx, slice.cx, collection.cx, ops.cx docs.
- src/formatter.cpp, tools/fmt-cx/layout.cx; editors tree-sitter (`ref`, `linear struct`, `&&`, const args).
- tests: test_compiler.py, borrow_model/{model,gen,seeds}.py, test_sanitizers.py, r4_paper/*, test_r4_paper.py,
  test_fmt_cx.py.
- docs: spec §3 / §5 / §6 / §8-§11 / §20; manual 05, 06, 07, 11, 16, 18, 19; docs/agents/crux-for-agents.md;
  generics-borrowing.md (paper respelled, Q9).

## Steps (dependency order; lane A serial unless marked)
- DF.1a [O] Arrays of non-Copy elements: storage, drop glue, store-drops-old, literal cleanup, `move a[i]` E0206,
  `[null; N]`, result / linear element rules. Check: run O0+O2 + trace + ASan; rejects fail on old (E0901).
- DF.1b [O] Views of any `T` + std `replace` / `swap` / ArrayList methods (free fns gone) + manual 11. Check: generic
  dtor-element iterator runs O0+O2; std tests; grep 0 callers of `collection::as_slice`.
- DF.2 [O] Same-loan store + model `store_through`. Check: model unsound 0; run / reject; reviewer high + verifier.
- DF.3a [O] `<ref T>` parse, admission + hint, storage limits, D123 `from`; bump deep-9. Check: parser tests; RECHECK on;
  reject plain `T` + borrowed arg.
- DF.3b [O] `ref type` + D124 contracts, K15, dropck K20, refs to borrow-carrying values + K8. Check: model gen with
  `ref` instances unsound 0; K rows; RECHECK.
- DF.3c [O] `slice::split_first` / `split_at` (std) + P1 / P1b as written + K16. Check: iterators.cx without
  deviations O0+O2; K16 rejects.
- DF.4a [O] `linear struct` + type flag + obligation on the E0301 engine + consumer rule + E0208 + spec §9; deep-10.
  Check: rejects + P4 core runs + error-exit trace; result tests unchanged.
- DF.4b [O] `<linear T>` body obligations, annotation instance bounds (debt :1283 / :1029), defer / errdefer D-C213.
  Check: `lose` E0208; neg_defer tests; RECHECK.
- DF.4c [O] Linear closures (D125, K19) + model `lin`. Check: K19 cases; model unsound 0; P4 as written.
- DF.5a [O] Fn const params, `N` as a value, inference from lengths, const-item args; deep-11. Check: run / reject; RECHECK.
- DF.5b [O] Methods / impls / dtors on const-generic types + P2 as written; security review of const args. Check:
  fixed_map.cx without deviations O0+O2; E0002 / D117 tests.
- DF.6a [O] lane C: int / char / bool methods + D126 fix, `&mut`->`&`, generic `&mut arr`. Check: run / reject; model
  differential; RECHECK.
- DF.6b [O] lane C: static-call inference + message, temp borrow, `own FnMut` callee. Check: run / reject; temp drop trace.
- DF.7a [S] lane C: `&&` split, full-type expression type args, E0101 / E0104 / E0205 notes, cheat sheet. Check:
  parser + message tests fail on old; tree-sitter corpus.
- DF.7b [O] S1 lane after slice 8: Result `is_ok` / `is_err`, fn ptr over generic, fmt hug. Check: run / reject; fmt
  corpus idempotent; fmt-cx diff 0. Linear payload: borrowing test is fine; the obligation stays.
- DF.8a [O] Paper without workarounds + P1b + paper rejected cases (debt :1350); generics-borrowing.md paper respelled;
  every friction outcome filled. Check: ctest r4-paper O0+O2; rejected cases fail on old.
- DF.8b [O] Phase end: full gates, RECHECK full suite, long model gen run, ASan suite, fuzz seeds for new syntax,
  security review, spec stage table, IMPLEMENTATION.md, capabilities JSON, version, sign-off. Check: gates green;
  phase_bench recorded.

## Verification
- Per edit targeted; per commit fast; step end = full Debug on tip (test tiers). Each rejection test is shown to fail
  on old code (commit body).
- Borrow / linear / generic slices: borrow_model differential unsound = 0 (seeds + gen), RECHECK_INSTANCES = 0
  diagnostics, borrow_scaling unchanged.
- Drop slices (DF.1, DF.4, DF.6b): drop-order trace tests + ASan in test_sanitizers.py.
- Paper: `r4-paper` O0+O2 with stdout equal; DF.8 = no deviations, rejected cases present. Size gate: hello world
  unchanged.

## Format bump + security
- Deep interface hash `crux-deep-8` -> 9 (DF.3a, `ref` params / `ref type`), -> 10 (DF.4a, `linear` marker), -> 11
  (DF.5a, fn const params). DF.1 / DF.2 / DF.6 / DF.7 only accept more programs -> no bump.
- `crux-cache` key not bumped: the compiler build id covers codegen (DF.1a confirms; bump if not). Capabilities JSON
  advertises each feature in its slice.
- Security review: DF.5b (const value range, instance count D117, 1 MiB E0002) and DF.8b (new parser paths + interface
  text; fuzz seeds).
- Memory safety: reviewer high + verifier on DF.1a, DF.2, DF.3a-c, DF.4a-c.

## Calls (default taken; user may overrule)
- D-DF1 linear = the specified `linear struct` on the E0301 obligation engine, not a must-use `own` (heap-forced, a
  second concept).
- D-DF2 consumer = a by-value `self` method of the type in its own module; elsewhere only a move ends a linear value.
- D-DF3 `&expr` on a non-place: any value expression, temporary to the end of the statement (not literals only, not
  block scope).
- D-DF4 Result tests = methods `is_ok(&self)` / `is_err(&self)`: borrow, never discharge E0301 (user 2026-11-23
  overruled the by-value form: it let errors vanish unread). No pattern form.
- D-DF5 implicit move of a returned local reference cut (spec §5:219); E0205 note only.
- D-DF6 Q9 `split_first` / `split_at` = std library fns with `unsafe` inside, not compiler-known (amends Q9).
- D-DF7 const params on fns / types / methods only; interface / alias const params and braced `{expr}` args stay out.
- D-DF8 array elements: linear -> E0901 (limitation), result -> E0301 (rule), `move a[i]` -> E0206 + `memory::replace`.
- D-DF9 `&&` split in type position only; `?[..]` parens kept (D743).
- D-C319 (DF.4a) `new` of a linear value = E0208 (owner drop could only leak it; `move *p` of a noncopyable is E0902
  anyway). Alt: owner carries the obligation like a Result (sound, but nothing could consume it).
- D-C320 (DF.4a) store through `&mut` over a linear place = E0208, except an exact refill of a field moved out earlier in
  the body (K16a hole). Alt: allow and drop old (silent skip, rejected).
- D-C321 (DF.4a) a plain type parameter of a struct / enum given a linear argument = E0102 "declare `<linear T>`" (D824
  for types; checked on written args).
- D-C322 (DF.4a) only a literal `return err(..)` and a failing `try` are error exits for E0208; `return r` of a computed
  Result is a success exit (conservative: consume first).
- D758 (DF.2) same-loan store is per field position: the stored value's loans must be the ones that field (same
  position) already carries, not any loan of the referent. Callers project a field's loans by position, so
  `self.a = self.b` would hide b's loan behind a's (unsound) -> E0204. Spec bullet says "that field".
- D759 (DF.2b) move-restore is syntactic + conservative: the value of `place = value` may name the place's root
  only inside its one `move place`, and holds no `match` / `try` (E0201), even for reads of other fields
  (`self.n`) or reads evaluated before the move. Precise evaluation-order tracking deferred (debt row).
  Codes: no restore / other place E0902 (limitation), shared ref + cleanup field E0206 (rule).
- D760 (DF.3a) a `ref T` value = one opaque loan at its own path, exclusive unless `T: Copy` / `Plain` (a `&mut`
  may hide inside; conservative). It counts as a ref struct for storage (`Type::ref_struct()`), so an aggregate
  with a `T` field is the existing E0207 (not E0204), `T[N]` E0901. Admission uses `stores_borrow`: a
  `StringView` arg (D555) also needs `<ref T>`. `Fn..` bounded params stay admitted (D122 implication, DF.3b).
- D761 (DF.3b) D124's "E04xx" = E0204 for both: a plain `type X;` given a borrowed type (reference, view, ref
  struct) and a lending impl of a `Self.X` (X `ref`) result (`from self` written or default; K15). The impl
  contract must be `from self.field` (one field list, no `from a, b`). In a generic body `I.X` (X `ref`) is a
  projection with `borrows` + `mutable_borrows` traits (D760 storage) and a bound call's `I.X` result borrows
  the receiver: conservative, so two live items from one `it` (P1) wait for slice 2 (loans `self` holds).
  Review fix: the requirement itself must name the receiver (`self` first, no `from` or `from self`, no
  `from a, b`): E0204 at the requirement (`requirement_lends_fails`). Else `fn get(self: &mut Self, key: &u32):
  Self.X from key` met by `from self.m` let a generic body hold two `&mut` items from one `g` (alias).
- D762 (DF.3b) call-site order: an inferred argument that fails an interface bound reports E0414 before the
  `<ref T>` admission E0204 (`b.add(&b)` with `x: &T`, T = `&Holder`: the missing `Shape` is the real error).
- D763 (DF.3b) K20 dropck = a liveness use, not a new check: a `let` binding whose type `contains_borrow()` and
  `drop_reads_loans()` (own `drop fn`, a field whose drop does, `TypeTraits::loan_drop`; an owned field without a
  destructor cannot reach the loans; in a generic body a non-Copy parameter / parametric
  struct) is used at its block end and at every `return` / `break` / `continue` (all open levels: conservative)
  while it is in scope. Moving it out ends its loans (the forward state drops them). Conservative: a ref struct
  over `T` without its own destructor still counts (Rust's `may_dangle` precision not modelled).
- D764 (DF.3b slice 3) K20 drop levels mirror ForwardBuilder's scopes: an `if let` binding drops at its body's
  end, a `match` statement arm's bindings and guard / expression temporaries at the arm's end (also used before
  a false guard leaves), a loop's init binding and condition temporaries at the loop exit, any other call
  temporary (`Expr::Temporary`) at the end of the statement's block (D105), a `match` expression arm's
  temporaries with the enclosing statement. `[move g]` captures: covered by the `let` rule (the env is a
  let-bound ref struct whose `loan_drop` comes from the field); now tested. Conservative: `break` / `continue` use every open level (D763).
- D765 (DF.3b slice 3) references to borrow-carrying values: the type-level E0902 (checker.cpp resolve_type
  reference, `&` operand) is gone, so `& &T`, `&Slice<T>`, `&mut &T` are parameter types and call arguments
  like `&R` (D745: the engine's two-level loans were already generic over `contains_borrow`). Liveness: `&t` of
  any borrow-carrying local reads t's loans (was ref structs only; an assignment's target root still does not).
  Stores through `&mut` use DF.2's same-loan check (K8 -> E0204). Kept: a local holding such a reference
  (E0902, D745 slice 1 limit) and `&mut StringView` (E0901, D558: StringView loans are not tracked, the
  same-loan check would see none = unsound accept).
- D766 (DF.3b slice 5) `Fn..` bounds imply `ref` (checker.cpp resolve_bounds: `p.ref || p.fn_signature` sets the
  D122 traits; the written `ref` flag stays off, so signatures / docs print as written). A noncopyable `ref F`
  captured by a closure goes by reference (`&f` / `&mut f` env field, like an owned value), not the
  copy-the-borrow path. D747 kept: F stays a whole parameter type (never the result / inside another type).
  Closes an old unsound accept: `new fn [move apply]` of an Fn-bounded F boxed a borrowing closure into an
  `own Fn` (now E0207; r4_paper event_bus.cx takes a fn pointer, friction log + ROADMAP DF.3d).
- D767 (DF.3b slice 5) second carried level: a `&R` parameter whose R has a reference field `f: &F` / `&mut F`
  with F borrow-carrying (a closure env) gets F's loans at {param, [carried_loans, f.., carried_loans, at..]},
  children of the field's carried loan, exclusive only if both levels are (`carried_nested`); carried_references
  answers paths that start with one `carried_loans`. Deeper levels stay E0902 (user code cannot write them: a ref
  struct field referencing a ref struct is E0207).
- D768 (DF.3b slice 6) `move x` conflicts with every live loan on x whatever x's type (borrowing.cpp
  Expr::Move: was gated on `needs_cleanup()`). Closes an unsound accept: a generic body moved a borrowed `T` /
  `Box<T>` (T may be a drop type), also with RECHECK. Concrete non-drop noncopyable locals that can be
  borrowed today (ref structs need `let rr = &r`, still E0902) were not reachable; the rule is needed once
  `let rr = &r` lands (a moved ref struct's `&mut` loan would otherwise alias rr).
- D769 (DF.3b slice 7) locals holding a reference to a borrow-carrying local (`let rr = &r`, `var rr` then
  `rr = &t`): borrow_cfg `Graph::referents` (per target local: the borrow-carrying `&` roots of its bindings /
  assignments plus the referents of locals they read, fixpoint before the walk, so loops see later `rr = &t`).
  Each read of rr and each level of a place chain rooted at rr (`(*rr).a`, `*rr.a = v`) emits a use of every
  referent before its own record point; the forward pass touches them at the same spots (`expression`,
  `places`) so a referent's last use prunes it there. Over-approximate (all assignments' referents at every
  use) = stricter, never looser. Only a top-level `&R` / `&mut R` local (checker Binding); `(&R)?`, `& &R`
  locals stay E0902.
- D770 (DF.3b slice 8) a bound call whose requirement result is `P.X` / `P.X?` (X `ref`), sourced from a
  `&Self` / `&mut Self` receiver (no `from a, b`), sets `Function::borrow_carried` (checker bound_method,
  `carried_projection`): the borrow engine treats it as `from self.field` with an empty field path
  (`field_references` -> the receiver referent's carried loans, D745), not a child of the `&mut it` reborrow.
  Sound by D761 (every impl is `from self.field`). The opaque `I.X` loan stays exclusive (D760), so two live
  items in a generic body stay E0202 (a `next` reborrowing one `&mut u32` would alias); moving `it` while an
  item lives stays E0202 (D768: the `ref I` value's opaque loan sits at `it`'s own path). P1 "two items" holds
  in concrete code (shared `Slice` field loan) already.
- D771 (DF.3c slice 1) `slice::split_first<T>(view: Slice<T>): SplitFirst<T>` (`{ first: &T, rest:
  Slice<T> }`) and `slice::split_at<T>(view, mid): SplitAt<T>` (`{ left, right }`) are free fns in
  `std::slice` (std cannot declare methods on built-in views yet, like `slice::eq`), safe bodies, result
  `from view` (one input). Empty `split_first` / `mid > len` trap (P0006) as Q9 says, not Rust's
  `Option`: callers check `len()` first. Named ref structs, not tuples (no tuples before L2).
- D772 (DF.3c slice 2, lead call, user-overridable) `_mut` split = option (b): an unsafe split anchor
  primitive, not a compiler-known split. `SliceMut.from_raw_parts_split(anchor, p, len)` (unsafe, E0830
  outside `unsafe`; anchor = a named `&mut` reference / view, else E0102): the view holds the anchor's
  own loans (anchor read, not moved, no new reborrow), so sibling views never conflict with each other,
  the owner stays blocked while any lives (E0202) and none outlives the anchor's loans (E0204). Unsafe
  obligation (`// Sound:` at each use): the views are disjoint and the anchor itself is not used while a
  view lives, for the views' whole life, not only inside the `unsafe` block (the views escape it; the
  checker does not see anchor reuse anywhere, as Rust's raw-parts split).
  General: chunks_mut / Map get_many_mut / swap can cut parts the same way. `slice::split_first_mut` /
  `split_at_mut` (`SplitFirstMut { first: &mut T, rest }`, `SplitAtMut { left, right }`) are written on
  it, traps as D771. Why (b): no compiler-known std fn, one general mechanism, the disjointness
  promise stays explicit in `unsafe`; smallest checker change (one PointerMethod form, no new loan kind).
- D780 (ROADMAP "StringView to std source" slice 2b, lead call, user-overridable): option (c) of the
  slice 2b audit. `ref struct StringView { bytes: Slice<u8> }` lives in a tiny std leaf module, no
  allocator / collection imports, marked with a lang-item annotation; the compiler auto-loads only that
  leaf when a unit has a text literal or names StringView. `std::string` re-exports it (`pub import`,
  R5.3d) and keeps the methods that allocate. Leaf name (builder default): `std::string::view`
  (file string/view.cx under stdlib/std, slice 2c): text stays in the `std::string` family as `std::string::utf8`
  does, a submodule loads without its parent, and `std::string::StringView` keeps its path through the
  re-export. Lang item spelled in an existing reserved namespace, `@runtime::lang_item("StringView")`
  (shipped std only, else E0901): no spec namespace change. Why not (a) implicit load of
  `std::string`: drags allocator + collection modules into every literal-only program (pay for what
  you use, compile speed). Why not (b) plain leaf + alias hook: still needs an implicit load, so (c)
  only adds the annotation that makes the lookup explicit instead of name-based.
- D781 (slice 2c, builder default): the leaf's field is `data`, not `bytes` (a field and a method may not
  share a name, E0101; `bytes()` stays the public accessor). A misplaced lang item is E0801 (the
  built-in annotation attachment code; D780 said E0901). `import std::string::StringView` maps to the
  leaf type in the loader instead of a `pub import` re-export in std::string, so naming the type does
  not load std::string (pay for what you use).
- D782 (slice 2c, builder default): package builds keep shipped std module names as declared
  (`std.string.view`, not `std.std.string.view`), so compiler-named std paths match there too.
- D783 (slice 3, builder default): the LSP answers `StringView` from the leaf's source only (hover =
  `pub ref struct StringView`, layout, `///` block; definition = std/string/view.cx). An import alias
  (`import std::string::StringView as Text;`) links like any symbol import (`import alias Text =`),
  and a spelled `std::string::StringView` with no std.string import hovers too: the checker accepts
  that path (spec section 5), so the c-debt-batch11 "no hover without import" pin is superseded.
- D785 (SA.5, builder default): `CStr` / `WStr` follow the StringView template (D780): one leaf
  `std::ffi::cstr` (file ffi/cstr.cx under stdlib/std) holds both, `@runtime::lang_item("CStr")` /
  `("WStr")` on `ref struct CStr { data: Slice<u8> }` / `ref struct WStr { data: Slice<u16> }`
  (len without the NUL), accessors `ptr` / `len` / `bytes` / `units` as std methods. Auto-load by a
  hidden `$ctext` import when a unit has a `c"..."` / `w"..."` literal or the word `CStr` / `WStr`;
  `import std::ffi::CStr` maps to the leaf without loading std::ffi (allocator + collections). Ref
  struct, not a plain struct: the generic ref struct rules now apply (a literal = static-root loan at
  field 0; `fn id<T>` refuses a CStr with E0204, a plain struct field E0207), which is the borrow
  model R6a.9f slice 3 `CString.as_cstr()` needs anyway (debt: D-C271 revisit). User-visible change:
  the R6a.9f test's `id<T>(c"xyz")` is now `id<ref T>`, as for StringView. Why not one leaf per type:
  two tiny types, one C-boundary topic, one auto-load.
- D787 (s1-9b4, builder default): lowering inlines a call of a *projection* (`inline_projection`,
  src/checker.cpp: non-generic, one `return E;`, E reads only parameters, fields, view lengths /
  data pointers, pointer casts, StringView bytes; no call, check, cleanup) when the callee's unit
  is the caller's or a direct import. The body is then interface: `interface_text` prints
  `inline <link> <shape>` for a public projection (deep tag `crux-deep-11`), so a body edit
  rekeys importers. Why not `alwaysinline` / leave it to LLVM: O2 spent the time in IPSCCP over
  thousands of call sites, and O0 kept every call. Why not a lang-item fast path: the same rule
  serves every user accessor (no name list in the compiler). `CStr.ptr` is one expression now.
- D788 (r6a-9ef, s1-9b4 review nits, builder default): (a) an imported projection inlines only when
  it is a `public_symbol` (exactly what `interface_text` prints an `inline` line for); a private
  helper reached through an imported generic's instance stays a call unless its unit is the one
  being lowered (provider source is in that CGU key). (b) `inline_call` hands its argument copies
  back as soon as the body value exists (already true through the enclosing `expression()`
  release; now local). (c) fmt-cx walks a non-UTF-8 directory entry (lossy name in messages,
  file rewritten); the Windows C++ engine (`CRUX_FMT_ENGINE=cxx`) refuses that run with FMT0002
  (ANSI code page conversion), kept as is: fmt-cx is the shipped default. Alt: fix the C++ walk
  (wide paths through `format_main.cpp`) for parity.
- D786 (s1-9b4, lead preference): a static of a ref struct type stays E0207, `static G: CStr = c"x";`
  included (since D785 it is no longer a plain value). Why not allow `'static` literal views: a
  static's type would then need a loan set the static check does not model (no `from static`
  contract yet, memory-model.md F); static text waits for a `&'static [u8]`-style form. Spec section
  15 statics rule 8 and memory-model.md F name it.
- D784 (slice 3, builder default): the D779 import hint covers every sealed owner whose std module is
  unloaded (`sealed_method_modules`: std.string, std.slice): `s.is_empty()` on a `Slice<u32>` without
  `import std::slice` is E0102 "type 'Slice<u32>' has no method 'is_empty' here; ... add `import
  std::slice;`" (was "type 'u32[]' has no methods"). Numeric sealed methods (std::hash `hash`) need
  their state type imported anyway, so no hint there.

## Implementation notes

### DF.1a
- Checker (validate_array_storage): E0901 only for an element holding a `<linear T>` / `Linear` parameter
  (holds_linear_parameter, checked before the per-name memo: `T` names other parameters elsewhere); a result-bearing
  element is E0301 (rule). Noncopyable / destructor / `own` elements are stored. Repeat: `[null; N]` passes for
  any optional element (E0102 text names `null`).
- Borrowing: `move a[i]` -> E0206 + `memory::replace` / `slice::swap` hint; reading a noncopyable `a[i]` as a value
  -> E0205. `&a[i]`, `a[i].m()`, `a[i] = v` unchanged (places). No model change (elements not modelled).
- Lowering: emit_drop has an Array branch: one counter loop, index `N-1-k`, `drop_at(element)` (no unrolling;
  N = 0 emits nothing). Glue exists only for `needs_cleanup` arrays -> hello unchanged. Array literal: elements stay
  owned temporaries until all are built, then `consume` each (struct-initializer pattern), so a `try` exit midway
  drops the built ones in reverse through the pending temporaries. Repeat consumes its value (copies of a `null`).
  Store `a[i] = v` needed no change: the existing place-store path builds `v`, drops the old element, stores.
- crux-cache key: not bumped. The compiler build id (`scripts/build_id.cmake`, CMakeLists `CRUX_IDENTITY_INPUTS`)
  hashes `src/lowering/*` and `src/codegen/*`, so a codegen change already gives a new cache key.
- Tests: test_compiler.py `test_noncopy_array_elements` (store / scope-end / try-mid-literal frees, `[null; 4]` for
  generic `K?`, `own FnMut` handlers fill / call / replace, O0 + O2; rejects E0206 / E0205 / E0901 / E0301 / E0102);
  `test_array_and_slice_rejections` 4 former E0901 cases now accepted; test_sanitizers.py `owned_array` case.
  RECHECK_INSTANCES=1 clean on the new test; borrow-model fast unsound 0.
- Found (debt rows): `h = new fn [..]` into a `(own FnMut(..))?` place is E0100 `unknown type '$closure0'` (typed
  `let` first works); `if let h = &mut slots[i]` gives a non-callable binding (call `(*h)(x)`; DF.6b e11).

### DF.1b
- Views of noncopyable / destructor `T` already checked + ran after DF.1a (no E0901 left for them): `Slice<D>`
  params, generic `Slice<T>` returns `from self`, `ref struct Walk<T>{view: Slice<T>}` iterator, stores through
  `SliceMut<T>`. Element rules = the array ones (borrowing.cpp Index path is shared).
- Checker: views of linear elements were silently accepted in fn signatures (the per-name memo skipped the
  referent array, and the signature pass ran without the fn's own generics). validate_array_storage now checks
  `type.slice()` before the memo; the bodies() signature loop scopes `TypeParameters` -> E0901 "views of linear
  elements".
- Hints: E0206 / E0205 name `memory::replace(&mut a[i], v)` (E0206 also `slice::swap(view, i, j)`).
- std: `memory::replace<T>` (memory/core.cx, re-exported by `std::memory`); `slice::swap<T>` any `T` (two
  bounds-checked `&raw mut view[i]`, early return on `i == j`, bitwise read / write); `ArrayList.as_slice` /
  `as_mut_slice` methods, free fns deleted; all callers (std, tests, fmt-cx, manual) rewritten by script; grep 0
  `collection::as_slice` callers.
- Rule 9: (b) methods, no `&list` ceremony; (c) bitwise moves, no extra work; (d) Rust names `replace`, `swap`,
  `as_slice`, `as_mut_slice`; (e)-(g) n/a. (a) ch11 / ch19 have no "common tasks" section yet -> debt row.
- Tests: test_compiler.py `test_views_of_noncopy_elements` (generic iterator over `ArrayList<D>` view, replace,
  swap incl. `i == j`, generic store through `SliceMut<T>`, frees [3, 1, 4, 5, 2], 5 drops, O0 + O2; rejects E0206
  / E0205 on views, E0901 linear views incl. via `Bx<T>`); test_std_swap unchanged (Copy cases still pass);
  test_sanitizers.py `owned_array` adds replace + swap through a `SliceMut<D>`. RECHECK_INSTANCES=1 clean.
- Left: DF.1a closure debt rows (`h = new fn` into `(own FnMut)?` E0100, `if let h = &mut slots[i]` not
  callable) are closure checker paths, not views -> stay DF.6b.

### DF.2
- Slice 1 done: checker.cpp Stmt::Assign E0902 "storing a borrow through a reference to a ref struct" removed.
  borrowing.cpp `same_loan_store` (called from Stmt::Assign after the value): the place chain's innermost
  reference to borrow-carrying storage gives the field path below it; the target's permit whose loan path the
  target extends by exactly that path is the reference; its carried loans there come from `borrowed_carried`
  (a `&t` borrow) or `carried_references` (a `&R` parameter). Each stored reference must match a carried one by
  loan id + position (D758), else E0204 naming the rule. Phase-2 / dense only (`region_checks`).
- `self.rest = self.rest.slice(1, n)` passes because a shared view field read through `&mut self` yields its
  carried references and the subslice inherits them. A `SliceMut` field re-sliced without `move` takes a fresh
  reborrow -> E0204 (correct).
- Index in the place chain below the reference (`self.arr[i] = v` with an array of views) -> E0204, conservative.
- `*self = Pair { .. self.inner .. }` with carried values: the whole write still conflicts with the live carried
  loans (E0202, pre-existing whole-write overlap); field stores work.
- Model: `ref struct View { v: &i32; }` param `w: &mut View`; ('viewof', w) / ('store_through', w, e), reject
  kind 'escape'. Seeds S1-S5 (2 accept, 3 E0204) agree. gen.py `add_views` side stream (seed_view) adds `w` +
  stores to ~28% of seeds (83 / 300 fast). Fast tier unsound 0, imprecise 3 / over-strict 0 (= baseline); slow
  tier unsound 0, imprecise 34 / over-strict 31 (baseline 51 / 50); no disagreement involves a store_through.
- Tests: test_compiler.py `test_ref_struct_same_loan_store_runs` (P1 `next`, nested field, generic `Items<T>`;
  O0 + O2 = 42; RECHECK_INSTANCES=1 accept), `test_ref_struct_same_loan_store_rejects` (other param, local
  view, SliceMut re-slice without move, other field, maybe-other, generic; all E0204 with RECHECK=1; old E0902);
  `test_ref_struct_two_level_rules` store / replace cases E0902 -> E0204. borrow_scaling unchanged.
- DF.2b done (D759): borrowing.cpp `move_field` walks Member / Dereference; a `&mut` crossing hands off to
  `move_restore`, a `&` crossing is E0206. Stmt::Assign (`=`, not `value_first`) publishes the place, value and
  its already-evaluated target accesses (`restore_*`, saved / restored by a scope guard). `move_restore`
  requires the same place (`same_place`: Name / Member / Dereference chain), first move only, no cleanup, root
  used once in the value, no `match` / `try`; then a write access on the store targets (from before the value:
  the root may be dead by the move) and an access on each moved reference's loan path, like the Dereference
  place rule: a reborrow `self.rest.slice(0, 1)` is rooted at the carried loan, not below the field, so the
  field write alone missed it (`let s = ..; self.rest = (move self.rest).slice(1, n); s[0] = 1` was accepted
  in the first cut). The restored value then passes `same_loan_store` (D758) unchanged.
- Soundness: nothing reads the moved place before the store (root named once; older loans conflict at the
  move; no early exit inside an expression except `match` arms / `try`, both rejected); a panic aborts without
  unwinding (spec §7 Panics), so no drop or caller sees the hole; no cleanup on the path, so the store drops
  nothing and lowering needs no change (move = load of a no-cleanup value).
- Model: `ref struct MView { m: &mut i32; }` param `x`; ('mviewof', x) = `&mut *x.m`, ('move_restore', x) =
  `x.m = move x.m;` (writes ('e', x, 'm') + the field). Seeds M1-M4 (3 accept, M3 E0202) agree (old: E0902).
  gen.py `add_mviews` stream adds x to ~16% of seeds (47 / 300 fast). Fast unsound 0, imprecise 2 / over-strict 0;
  slow 4000 seeds unsound 0, imprecise 5 / over-strict 3, none involving `x.m`. borrow-scaling passes.
- Tests: test_compiler.py `test_ref_struct_move_restore_runs` (P1 `next` on `SliceMut<u32>`, nested field in a
  loop, generic `Items<T>`; O0 + O2 = 42; RECHECK + SPARSE_CROSSCHECK accept), `..._rejects` (no restore,
  other place E0902; moved place read, root read, moved twice, match E0201; cleanup field, shared ref E0206;
  reborrow live E0202; foreign loan E0204; RECHECK + SPARSE_CROSSCHECK). Manual 06 `items_mut` doctests.

### DF.3
- DF.3a: parser `<ref T>` / `<linear ref T>` beside `linear` (lone `ref` = a name); `GenericParam::ref`, copied to
  methods of `struct S<ref T>`. `resolve_bounds` gives the Parameter type traits `borrows` (+ `mutable_borrows`
  without Copy / Plain, copyable = Copy) -> `ref_struct()` / `contains_borrow()` / `stores_borrow()` see it, so the
  ref-struct storage rules and D123 returned-borrow defaults apply unchanged (D760). Borrow engine: a
  `borrow_parameter()` value carries one loan at its own path (`borrow_paths`, `available`, `reference_type`).
- Admission: generic fn calls, written type args and struct-literal inference reject a borrowed arg for a plain
  param (E0204 "... declare `<ref T>`"); old compiler accepted `id(&a)` and failed later with E0902.
- deep-9: interface text spells `linear` / `ref` prefixes in struct / enum / alias params and now lists a pub fn's
  generic params (`fn id<ref T>(..)`); old cache slots miss.
- Closes the DF.2 debt probe `set<T>(p: &mut T, v: T)` with a ref struct: plain T -> E0204; `ref T` -> same-loan
  store E0204 in the body.
- Tests: test_compiler.py `test_ref_generic_param_runs` (nested ref call, `from x, y`, generic ref struct,
  `&mut` through `ref T`; O0 + O2 = 42; RECHECK accept), `..._rejects`; test_fmt_cx.py `ref-params`; manual 06
  `ref_param` doctests.
- DF.3b slice 1: review nits (enum payload E0207 names `ref T`; `<ref const N>` / `<linear const N>` E0003);
  `test_ref_generic_param_paths` covers `T?`, `[move x]` capture, method `<ref U>` (needs `from u`: the shared
  receiver is the default source), explicit `f<&u32>`; `new fn [move x]` of a `ref T` = E0207 (K13 verdict, odd
  wording, debt). `ref type X;`: `AssociatedType::ref`, parser beside `type`, interface text spells it
  (crux-deep-9 covers it, no bump). Checker: `associated_capability_fails` (impl + list paths, after the
  emplace so `Self.X` still resolves), `lending_fails` before `signature_matches` (which skips the `from`
  compare for a `ref` result), `projection_type(.., borrows)` at the three projection sites (D761).
  Tests: `test_ref_associated_type_runs` (O0 + O2 = 39, RECHECK), `..._rejects`; manual 06 `ref_type`.
- `replace<ref T>` (DF.3a debt) design, not built: a checked store primitive = the body form
  `return move_replace(dest, move value)` whose instance check is DF.2's same-loan store (D758) on `*dest = value`
  per instance (value's loans must be the ones `*dest` already carries, or shared and outliving dest's referent),
  plus a result `from dest` (old value = dest's loans). Needs: a compiler-known intrinsic in std::memory, the
  same-loan check in the generic body for `ref T` (DF.3a closed the plain case), and RECHECK per instance.
  Left for slice 3 with its accept + reject tests (debt row).
- DF.3b slice 2: call-site E0414 before E0204 (D762). K20 dropck (D763): `Builder::drops` in borrow_cfg.cpp
  emits a symbol use (Evaluate, no expr) per drop-reading `let` at block end / return / break / continue;
  borrow_ssa skips the record point for it. Tests `test_dropck_k20`, manual 06 `dropck`.
- DF.3b slice 3: first two commits fix DF.3a's hidden G3 reds (conformance runs failfast, so one red hid the
  next): layout helpers declare `<ref T>`; the raw `read` / deref generic rows now expect the call-site E0204
  (D760) instead of the per-instance E0102. K20 levels (D764) in borrow_cfg.cpp `Builder::drop_level` /
  `temp_level`; refs to borrow-carrying values (D765). Tests `test_dropck_k20` (+8 rejects, 4 accepts),
  `test_refs_to_borrow_carrying_values` (O0 + O2 = 42, RECHECK; K8, dangle, slice store, inner loans via result
  and argument, StringView E0901); manual 06 `ref_to_ref`. `Fn..` implies `ref` tried and backed out: with F
  `ref`, a closure capturing `f` by reference (`fn() => f(1)`, test_closure_calls_captured_closure_run) fails
  E0902 "loans this ref struct carries could not be identified" (env `&F` of a `ref` parameter) and
  `H<F>` needs `ref struct H<ref T>`; needs the env-capture path to carry a `ref` parameter's opaque loan.
- DF.3b slice 4: fmt-cx `interface_declaration` takes `ref` right before `type` (parser.cpp rule); tree-sitter
  `associated_type_declaration` gets `optional('ref')` (regenerated, corpus case, Zed pin bumped). Model:
  gen.py prelude `pass<ref T>(x: T): T from x`, `add_refs` stream (own seed `ref:`) wraps some reference
  locals' fresh borrows in `pass(..)`; model.py evaluates `pass` as its argument. 56 / 300 fast seeds; fast
  unsound 0, imprecise 2; slow 4000 unsound 0, imprecise 5 / over-strict 3; RECHECK fast same. seeds.py RAW
  K20 (plain G + `H<G>` instance) = E0202. `Fn..` implies `ref` probed again: with the capture taken by
  reference (`&f` env field) the checker passes, but the body's call reborrow `&*(*$env).f` (and the existing
  `f: &mut F` FnMut capture `&mut *(*$env).f`) is E0902: `carried_parameters` models one carried level (the
  `&Env` referent's loans), not F's own loan below it. Needs a second carried level (debt row).
- DF.3b slice 5: `Fn..` implies `ref` (D766) + second carried level (D767). Test
  `test_fn_bound_implies_ref_runs` (O0 + O2 = 42, RECHECK; rejects: two `&mut *f` in one call E0202, boxed
  closure keeping `&f` E0207, F in the result E0204); manual 18 `bound_ref`; `closure_bound_rules` "store in
  param type" now reports the general `<ref T>` E0204 message. Found: generic-body move of a `T` value while a
  loan on it is live is accepted (borrowing.cpp Move checks loans only for `needs_cleanup()` types; a type
  parameter is not), also with RECHECK: debt row, BUG.
- DF.3b slice 6: soundness fix only (D768), time box. Test `test_generic_move_while_borrowed_rejected`
  (rejects `T`, closure capturing `&t`, `Box<T>`, `&mut` loan, concrete drop twin; each also with RECHECK;
  accept: loan ends before the move, O0 = 42); manual 06 `move_generic`.
- DF.3b slice 7: `let rr = &r` (D769). Test `test_local_ref_to_ref_struct` (O0 + O2 = 42, RECHECK + dense
  accept; 8 E0202 rejects x default / RECHECK / dense: write / copy / field copy / reassign / move referent,
  `&mut` alias, branch and loop-carried targets; escape E0204; `(&R)?` E0902); manual 06 `local_ref_to_ref`.
- DF.3b slice 8: `Self.X` results in the loans `self` holds (D770). Test `test_self_x_carried_loans` (O0 + O2
  = 42, RECHECK; rejects x default / RECHECK: second live `&mut` item, item + `first(move it)`; dangle E0204);
  `test_ref_associated_type_rejects` "return past the receiver" now uses `from k` (the default `from it`
  return is sound: concrete twin `fn cfirst(var it: Items): &u32?` was already accepted); manual 06
  `ref_type_generic`. Time box: `&mut StringView` + `replace<ref T>` moved to slice 9.
- DF.3b slice 9: `replace<ref T>` (D775). Std body: `uninit_value<T>()` + two `copy_nonoverlapping` +
  `forget` (a raw `read` of a borrow-carrying pointee is E0102, D665; the body moves bitwise, so the generic
  and per-instance body checks see no loans). Checker: `Function::store_through` (sealed: shipped
  `std.memory.core` `replace`) -> `Expr::store_through`. Caller (borrowing.cpp Call, `replace_store`): for a
  borrow-carrying T every loan `value` carries must be one `*dest` holds at the same position (`borrowed_carried`
  of the `&mut place` loan, or a parameter's carried loans; equal or `returned_below`), else E0204; the result is
  a carried `from dest` (field_references, split origin for exclusive loans). A plain T keeps the old caller
  path (no origin). Test `test_replace_ref_t` (O0 + O2 = 42, RECHECK; rejects x default / RECHECK: new loan,
  old escapes, owner access while old lives E0202, param loan into `self.it`, generic forward); manual 06
  `replace_ref`. Review carry first: DF.3c s4 nits (split rule docs = code, E0206 wording, comment).
  `&mut StringView` (means `&mut R` of a ref struct, needs StringView loans: D557 lift, D558 E0901 until then)
  moved to ROADMAP "StringView to std source" (general ref struct rules, no second special case).
- D775 (DF.3b slice 9, lead call, user-overridable): `replace<ref T>` is the same-loan store, not a
  reassignment: `memory::replace(&mut it, It { rest: &b })` with a local `it` is E0204 even when `b` outlives
  `it` (assign the local directly). Design's "or shared and outliving dest's referent" relaxation not built
  (DF.2 has none either). `dest` through a local `&mut` binding (`let d = &mut it; replace(d, ..)`) is E0902
  (carried loans unknown), conservative.
- D776 (ROADMAP "StringView to std source" slice 1, lead call, user-overridable): StringView carries loans
  (lifts D557 / D558, r2-text.md). `contains_borrow(StringView)`; its loans are one opaque shared loan at its
  own path (like a `ref T` value, D760). Retypes `view.bytes()` / `from_utf8_unchecked(slice)` keep the
  operand's loans; a text literal = shared loan on the static-text root (D427; replaces D429 / D430
  `literal_views`). E0902 transient-view rule + D558 E0901 deleted: escapes are the generic E0204, a write
  under a live view E0202, a foreign view stored through `&mut StringView` the DF.2 same-loan E0204. A
  StringView result with no borrowed input (`fn help(): StringView`) needs no `from`: its returned loans
  must all be static text (E0204 "must be static text"). Seed `utf8_view_return_forbidden` (E0204 for
  `fn escape(source: &String): StringView { return source.view(); }`) is superseded: that is an elided
  borrow of `source`, as std's own `String.view` (test SUPERSEDED_SEED_REJECTS).
- D778 (ROADMAP "StringView to std source" slice 2a, builder default, user-overridable): StringView's
  text fns are sealed std methods (`text.starts_with(p)` / `ends_with` / `find` / `split`; free
  `string::` forms gone, no compat). The sealed-owner check maps an owner spelled through a built-in
  type import (`fn StringView.m` after `import std::string::StringView;`) to its internal name.
  `split` stays `Split from self, sep`: one loan set per ref struct (no per-field lifetimes), so
  `from self` alone is E0204 "returned reference must borrow from input 'self'" (Split stores `sep`);
  pieces still borrow only the text (`next` is `from self.rest`). `bytes()` / `byte_len()` stay
  compiler hooks: no std prelude, and literal code uses them without importing std::string.
  Left (slice 2b): `ref struct StringView { bytes: Slice<u8> }` in std source; compiler keeps the
  literal type + `from_utf8_unchecked` hook; drop `Type::string_view()` special cases (crux.hpp
  `stores_borrow` / `static_text_result`, borrowing.cpp D776 opaque loans) for generic ref struct
  rules; literal lowering must build the struct (LLVM `{{ptr, len}}` vs `{ptr, len}`).
  Perf (one run each, std-heavy split / find / starts_with program, fresh cache): O0 0.756 -> 0.736 s,
  O2 0.541 -> 0.534 s (noise).
- D779 (ROADMAP "StringView to std source" slice 2b, builder default, user-overridable): sealed
  StringView methods keep D-C292 (answer only once `std::string` is loaded; no prelude), but a method
  call on a StringView with `std::string` unloaded is E0102 "type 'StringView' has no method 'm' here;
  its std methods live in std::string: add `import std::string;`". `import std::string::StringView;`
  alone does not load the module (built-in type import), so it gets the same hint. Simpler than a
  prelude lookup and consistent with `Slice` sealed methods needing `import std::slice`.
- Slice 2b status (sv-std2b): only the D779 hint + alias tests landed (time box). Left = the std
  `ref struct StringView` itself, blocked on a lead call (open gap, audit 2026-11-24): a literal's type
  must resolve with no import, but the compiler has no prelude / lang-item / implicit module load, and
  `stdlib/std/string.cx` pulls memory, collection, ArrayList, iter, slice, utf8. Options: (a) implicit
  load of `std::string` on the first literal (every literal-only program pays its parse + check; most
  real programs already load it via `std::io`); (b) a tiny leaf module for the struct + a hook that
  aliases `std::string::StringView` to it (needs re-export or the D778 built-in import path kept);
  (c) a lang-item attribute on the struct + auto-load of only that leaf. Recommended: (b)/(c) leaf
  (pay for what you use, compile speed). Then: literal lowering `{ptr,len}` -> `{{ptr,len}}` (lowering
  expressions / types / debug_types, natvis, C ABI), `bytes()` / `byte_len()` as std methods, drop
  `stores_borrow` / `static_text_result` StringView arms + borrowing.cpp D776 opaque loans, re-run
  D555-D558 rejects. Compiler StringView sites now: checker 21, borrowing 4, crux.hpp 4, lowering 5,
  lsp builtins 2, modules 1, resolution 1.
- Slice 2c core plan (sv-std2c): D780 taken (option (c), see Calls); review BUG fixed (typo method on
  a view with std::string loaded: "type 'StringView' has no method 'm'", was "has no methods"; the
  checker has no did-you-mean helper). Core not started (time box): one atomic switch, too big for one
  step. Sites (`grep -n "string_view()\|string_view_name" src`): checker 25, borrowing 5, crux.hpp 6,
  lowering 5 (types.cpp:26 layout, expressions.cpp:152/160 retypes, debug_types.cpp:129), lsp
  builtins 2, modules 1 (modules.cpp:590 built-in import), resolution 1. Order for slice 2c:
  (1) `@runtime::lang_item` row (annotations.cpp table, Struct target, shipped std only) + leaf file;
  (2) auto-load: parser flags a unit with a text literal / `StringView` name, Loader::visit queues a
  hidden import of `std.string.view` (no alias introduced, no E0101 clash); `import
  std::string::StringView` maps to the leaf without loading `std::string`; (3) identity:
  `Type::string_view_name` = `std.string.view.StringView`, literal / retype types carry the struct's
  traits (`borrows`), so `ref_struct()` / `contains_borrow()` answer generically; (4) lowering: drop
  the types.cpp:26 arm (named_body gives `{{ptr, len}}`), literal + retypes build / take field 0,
  debug_types + natvis show `bytes`; (5) `bytes()` / `byte_len()` as leaf methods, drop the
  array_method hook (checker.cpp:7711 / 8276); (6) borrowing: drop `stores_borrow` /
  `static_text_result` StringView arms and the D776 opaque-loan arms (borrowing.cpp:2653 / 2703 /
  2726 / 2813 / 5573), static text = shared loan on the static root for the literal only; (7) re-run
  D555-D558 rejects + D776 tests unchanged. Baseline (one run, std-heavy split / find / starts_with
  program, warm cache): O0 0.88 s, O2 0.85 s; hello world `--release` 156160 B (must not grow).
- Slice 2c core done (sv-std2d), steps (1)-(7):
  (1) `@runtime::lang_item("StringView")` (annotations.cpp row 14, Struct target, `ref struct` attachable;
  checker declare pass: outside shipped std or not the `ref struct StringView` of `std::string::view` ->
  E0801); leaf `stdlib/std/string/view.cx`. D781: the field is `data`, not `bytes` (D780 sketch), since a
  field and a method may not share a name (E0101) and `bytes()` stays the public accessor.
  (2) auto-load: the parser adds a hidden `import std::string::view as $text` (the D628 `$Range`
  pattern; not in the leaf itself) when the module parses a StringView text literal (plain, `$"..."`
  pieces, `@build::embed_text`, the failing-main message) or has the word `StringView`; annotation
  arguments, `c"..."` / `b"..."` and `@build::embed` bytes load nothing. `import std::string::StringView`
  maps the alias to the leaf type without loading `std::string`. Source plans (crux.toml) no longer
  prefix shipped std module names with the package id (`std.std.string.view` -> `std.string.view`),
  so the compiler-named std paths match in package builds too (D782; all std modules start with
  `std.`; a user package named `std` declaring the same path stops at E0112, never mixes) (fixes the old package-mode E0416 /
  E0102 on `std::string` heavy programs). LSP: `StringView` now resolves to the struct; its builtin
  hover still answers (slice 3), and the hidden `$text` import does not count as a std.string import.
  Test pins: link-size debug sets gain `std.string.view$StringView.bytes` (O0 keeps the call).
  (3) identity: `Type::string_view_name` = `std.string.view.StringView`; `string_view_type(program)` gives
  literals / retypes / concat the struct's traits, so `ref_struct()` / `contains_borrow()` /
  `static_text_result` are generic (keyed on a shared-only ref struct).
  (4) lowering: types.cpp / debug_types.cpp arms gone (named body `{ {ptr, i64} }`); a literal stores the
  static `{ptr, len}` into field 0 in `construct()`, `from_utf8_unchecked` / text slices store the slice
  there; view -> slice retype loads field 0. natvis had no arm.
  (5) `bytes()` / `byte_len()` are leaf methods; the array_method hook + sealed redefinition check gone.
  (6) borrowing: `borrow_paths` / `reference_type` / `available` / `stores_borrow` arms gone; a literal is a
  shared static-root loan at field 0, view <-> slice casts shift the reference path by that field.
  (7) D555-D558 rejects unchanged except the four D555 storage rows (plain struct field, `StringView?`
  field, enum payload, `own StringView`): E0204 -> E0207, the generic ref struct rule with a user
  `ref struct`'s exact message (the justified new code). `+` fold / slicing stay built in
  (`user_operand` skips the lang item, else `"a" + ("b" + "c")` asked for ops::Add). Typo-method message moved to the struct
  path (`text_view_missing_method`), hint only when std::string defines the name (D779).
  Survivors (`grep -n "string_view()\|string_view_name\|string_view_path" src`): lang-item hook
  (resolve_type, declare-pass check, literal / retype types), sealed_owner, retype_primitive, text slicing
  (`text_slice` / `viewed_text`, range-index hint), fmt holes, `+` concat, display name, LSP hover +
  import alias, E0100 import hint, the borrowing / lowering view <-> slice casts, parser token scan,
  modules import mapping -> slice 3. Perf vs baseline (heavy split / find / starts_with program, warm):
  base O0 1.39 s / O2 1.19 s, new O0 1.31 s / O2 0.92 s (median of 7, fresh cache root, busy shared host: noise); hello world `--release` 156160 B (unchanged).
- Slice 3 done (sv-std3): sv-std2d review nits (no-input ref struct result E0204 text generic, D779 hint
  reads the SourceProvider overlay, comments name `data`, wrong-struct E0801 test row); LSP from source
  (D783: builtin type-name hover gone, import alias / path link to the struct, `///` blocks above
  annotation lines reach hover); D784 std::slice hint. Survivor audit (`grep -n
  "string_view()\|string_view_name\|string_view_path" src`): every remaining site is the lang-item
  hook the roadmap keeps, no generic rule left to absorb: literal / retype / concat types
  (`string_view_type`, resolve_type alias + path), the UTF-8 constructor (`retype_primitive`, cast
  typing, borrowing / lowering view <-> slice casts), built-in text operators (`text_slice` /
  `viewed_text` / range-index hint, `+` fold + `user_operand`), fmt text holes, sealed owner
  (`sealed_owner` / `sealed_method`, D778 methods live in std::string), the D779 hint, the declare-pass
  E0801 check, `display_type` short name, the loader's `import std::string::StringView` mapping (D781)
  and the LSP `from_utf8_unchecked` contract hover. Size / perf (paired, old = sv-std2d binary, median
  of 7, fresh cache dir each): hello `return 0` and literal hello `--release` 114688 B both (unchanged;
  the 156160 B hello variant was not recorded); split / find / starts_with program O0 0.569 -> 0.537 s,
  O2 0.468 -> 0.466 s (noise).
- SA.5 done (sa-5): sv-std3 review fixes first (SliceMut hint names the real receiver, nested owner
  bounds in `std_module_defines`, overlay capture on a partial load, three stale debt rows). Then
  CStr / WStr to std source (D785): leaf stdlib/std/ffi/cstr.cx, lang items CStr / WStr
  (annotations.cpp table, declare-pass E0801 keyed per item), `lang_item_type` replaces
  `canonical_type` for literal / path / import types. Gone: `c_string_result` / `c_string_method` /
  `c_string_cast`, layout arms (measure / layout_with), lowering types.cpp + debug_types.cpp arms,
  the `Backend::cast` accessor arm and the borrowing accessor arm. Survivors (`grep -n
  "cstr_name\|wstr_name\|cstr_path\|wstr_path\|c_string()\|CText\|WText" src`): literal typing
  (hint + expression), path / import mapping (resolve_type, loader), declare-pass E0801, display
  name, the unknown-method E0102 text (no hint: the leaf is always loaded), the literal lowering
  (field 0 store in `construct`) and the literal's static loan. Size: hello `return 0`, literal
  hello and a `c"..."` hello `--release` 114688 B each (unchanged). Compile A/B (1500 fns with a
  `c"..."` + `w"..."` each, old = main build copy, paired, median of 7, fresh cache): O0 4.225 -> 4.228 s,
  O2 1.993 -> 3.273 s on a busy shared host (noise-prone); deterministic counters: IR instructions 69286 -> 97845 (+41%), borrow_work 285793 -> 364255 (+27%): each accessor is now a real std call (O0 keeps it), the per-call cost StringView methods already pay (same-shape StringView program equal old / new). Not within noise for C-string-heavy code: user call D785 (debt row: inline lang item accessors at O0 or a lowering fast path in a perf step).
- SA.5 perf follow-up (s1-9b4, D787): re-measured on Release builds (old = main~3 3e5cdeb8, new =
  main b55d2504, fix = s1-9b4), paired interleaved, fresh cache per run, median wall / main-process
  CPU. C-string stress (1500 fns: one `c"..."` + one `w"..."`, 6 accessor calls each), 7 runs:
  old O0 0.271 s / O2 0.355 s; new O0 0.311 s / O2 0.883 s (O2 CPU 0.281 -> 0.750 s): real. Cause
  (clang `-ftime-report` on the slot IR): IPSCCP 0.28 s over 9000 call sites of six tiny internal
  accessors. Fix D787 (projection inlining at lowering), 5 runs vs new: O0 0.276 -> 0.270 s, O2
  0.833 -> 0.345 s (CPU 0.766 -> 0.281 s); vs old (7 runs) O2 0.326 -> 0.352 s. Counters: IR
  instructions old 94521 / new 127580 / fix 112577 (a field read = GEP + whole-slice load +
  extract); borrow_work 400639 / 485101 / 485085 (reference_loans ~24 -> ~42 ms: call checking,
  debt row). StringView stress (1500 fns, 6 `byte_len` / `bytes` calls) gains too: O2 0.483 ->
  0.332 s, O0 equal. Tests: test_projection_inline (no accessor call in `main`, exit value),
  test_projection_inline_rekeys_importer (an edited body rebuilds the importer: fails without the
  interface line).
- s1-9b4 nits (r6a-9ef, D788): the gate vs key audit found no stale path (no body-less interface
  load exists; a private helper inlined in a generic instance is covered by the provider source
  key); the `public_symbol` gate makes the rule match `interface_text` literally. Guards:
  test_projection_inline_private_helper_rekeys (edit a private projection behind `wrap<T>`: 3 ->
  9), test_projection_inline_reuses_scratch (16 inlined two-struct-arg calls in one statement:
  <= 2 `%agg` allocas; both pass on the old code too: the enclosing `expression()` already
  released the copies). fmt-cx-cli `non-utf8-entry`.
- D788 gate measured (r6a-9e3): temporary counters in `projection_callee` (reverted) over an
  ArrayList / Map / String program, benchmarks/collections/map/crux/main.cx and the fmt-cx build:
  zero imported projections skipped for being private (std's accessors are all `pub`), so the
  `public_symbol` gate costs no D787 inlining on std-heavy code; no change.

### DF.3c
- Slice 1: shared `slice::split_first` / `split_at` (D771), test `test_std_slice_split` (Rust parity values
  O0 + O2, RECHECK; empty / `mid > len` trap P0006; rejects x default / RECHECK: write while a part lives
  E0202 x2, part of a local returned E0204); manual 11 "Splitting"; spec 6 names them. P1 as written:
  `tests/r4_paper/iterators.cx` now `Item = &T` (std `Iterator`, `ref type`), re-slices `self.rest` through
  `&mut self` (DF.2), two live items, generic `count` over `Fn(&I.Item)` (O0 + O2 + RECHECK); spelling only
  left (`xs[a..b]`, `& &u32`, `Items<u32>.over(&array)`).
- Probed (today's checker): K16b (`&mut self.rest[0]` returned `from self.rest`) and K16d (shared `peek`
  `from self.rest` of a `SliceMut` field) are accepted at the impl, but sound: the caller treats an item from
  an exclusive field as a borrow of `it` (two live items E0202; `peek` then `next` E0202). They must become
  E0204 in the same step that relaxes the caller (P1b).
- Slice 2: the design gap (two exclusive parts of one `SliceMut` had no std body: a second anchored
  `from_raw_parts_mut(view, ..)` = E0202 against the first, `&mut *p` borrows `p`) closed by D772, the
  split anchor `SliceMut.from_raw_parts_split` (checker raw_view, borrowing.cpp copies the anchor's
  references, lowering = `from_raw_parts_mut`). `slice::split_first_mut` / `split_at_mut` on it; test
  `test_std_slice_split_mut` (Rust parity O0 + O2 + RECHECK, both parts written at once, a part split
  again, P0006 traps; rejects: parent write / read while a part lives, second split while the first
  lives, outer part used while inner parts live, part of a local returned x2, primitive outside unsafe
  / expression anchor / owner write / view of a local returned, non-split anchor used twice). Fix on
  the way: `view.as_mut_ptr()` on a view of unbounded `T` was E0205 (borrowing copied `*view`; now
  inspected). borrow_model fast unsound 0. Manual 11 + 14, spec 6.
- Slice 3 (K16a, D773): a field of a `&mut` parameter's referent moves out across statements (borrowing.cpp
  `move_out`): the hole lives in the parameter local's `moved_fields` (`moved_owner` checks places rooted at
  the parameter referent against it), so reads are E0201 / E0203, `self` whole E0206, a whole-field store fills
  it (`restore_hole`), every exit with a hole E0206 (`check_holes`, from `check_results` + before
  `verify_return`). Only one `&mut` hop from a parameter, field without cleanup, else E0902 / E0206. The store
  (DF.2 same-loan rule) also takes call results chained directly on the held loan (`returned_below` over
  `returned_input_of`), so `self.rest = move s.rest` after `split_first_mut(move self.rest)` passes while a
  split of a reborrow (`split_at_mut(self.rest[0..n], 1)`) stays E0204. Test `test_k16a_move_out_restore`
  (O0 + O2 + RECHECK accepts x3, rejects x8 + local-ref E0902); iterators.cx `ItemsMut` + `bump_each` (P1b
  `next` with spelling `slice::split_first_mut<T>(move self.rest)`, `return move s.first`); manual 06, spec
  6. borrow_model fast unsound 0, borrow-scaling pass.
- D773 (DF.3c slice 3, lead call, user-overridable): the K16a restore may carry a split of the moved-out view
  (the held loan, or call results whose one input loan chains back to it), not only the held loan itself.
  Exclusive reborrows of the field stay E0204 (design: "move an exclusive view out first").
- Slice 4 (K16b-d, D774): caller relaxation + impl rule in one step. Caller (borrowing.cpp Call
  `split_call`): a `from p.field` (or carried `Self.X`) result through a reference, on an exclusive loan
  the field holds, takes a split origin (`split_origin`, the lower half of the returned origins): two split
  origins at one position never overlap (`overlaps`), everything else still does, so items of different
  calls coexist while an owner access conflicts (E0202, the field's loan stays in their permits) and an
  escape is E0204. Impl (`verify_split_return`): for a reference parameter, every returned loan inside an
  exclusive-kind carried loan of the field (`SliceMut`, `&mut`; a generic `ref T` field is not checked here: its only `T` result is a
  move out, restored per K16a, and calls on an instantiated field are checked in their own impls; also through
  `&ItemsMut`) must be that loan itself or `returned_below` it, else E0204 (K16b `&mut self.rest[0]`, K16d
  `&self.rest[0]`, a split of a reborrow, the whole reborrow). Test `test_k16_split_items` (O0 + O2 +
  RECHECK: three live items, generic two live items; rejects x3 caller + leak, x5 impl); iterators.cx
  `bump_pair` (spelling `if let x = move a`); borrow_model seeds K16b / K16c / K16c2 / K16d; manual 06,
  spec 6. Review carry first: K16a `move_out` E0902 -> E0206 for a reassigned parameter and a `self`
  never used after the move.
- D774 (DF.3c slice 4, lead call, user-overridable): the split rule keys on the field's type kind at the
  impl and on the caller's loan being exclusive; a result equal to the carried loan itself (the whole view
  moved out, the field restored from elsewhere) counts as moved out. Results in one loop iteration share
  one origin per call expression, so items kept across iterations of the same call still conflict
  (conservative).

### DF.4a
- Types: `TypeTraits.linear_root` (the type itself is an obligation: `linear struct`, or a `<linear T>` instance
  with a linear argument, D869 `instance_linear_root`) + `linear` (root or any field, `contains_linear`).
  `copyable = !destructor && !linear_root`. Parser: `linear struct` / `linear ref struct` -> `Structure.linear`;
  interface text `linear=`; deep hash `crux-deep-12`.
- Borrow engine: obligations reuse the E0301 position sets. `result_paths` adds the root position for a linear
  root; `contains_obligation` = result or linear gates every site that tracked results (store, name use, move,
  member / deref takes, struct / variant literals). Exits: `close` / `check_results` give E0301 for result
  positions, else E0208; error exits (`try`, literal `return err`) skip linear-only pending (D-C322).
  `held_results` counts both kinds. Overwrite of a local / field: E0208; store through a reference: E0208
  unless `refills_hole` (D-C320). `&mut`-argument overwrite stays results-only.
- Consumer (D-DF2): `Function.linear_consumer` = by-value `self` method of a linear struct in its module; the
  engine clears the receiver's root position at entry (the body destroys `self` normally). E0208 hints list
  `Structure.linear_consumers` (`linear_consume_hint`).
- Checker E0208 (`fail_unconsumed`): expression statement, `discard`, match statement value, catch-all / `_` /
  omitted field over a linear payload, `new` (D-C319). E0102: plain struct / enum parameter given a linear
  argument (D-C321).
- Tests: `test_linear_struct_runs` (O0 + release), `test_linear_struct_destructor_once` (trace: one drop per
  exit), `test_linear_struct_rejections` (reject table, array E0901, refill accept), `test_linear_phantom_parameter` (r4-34
  nit); RECHECK_INSTANCES=1 + CRUX_INTERNAL_SPARSE_CROSSCHECK=1 green. Manual 07 Linear section (doctested).
