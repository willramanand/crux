# Generics + borrowing semantics (R4 step 0)

ROADMAP.md:240-246 (row 1). This doc holds the semantics. The executable-model half of the row is r4-foundations
a2 (D108), so the row ticks when a2 merges. Phase plan + seams: `r4-foundations.md` (D102-D119). Calls D120-D129
(lane A extension). Seams cite main @9c88453. Each paper-code block is an acceptance target tagged with the step that
compiles it; d5 runs all of them as `tests/r4_paper/*.cx`.

## Problem
- Bodies checked once (D115) -> body rules hold for every admissible instance; spec never says what plain `T` admits.
- Spec defers containers of `ref struct` (§6 Borrowed structs (`ref struct`)) / linear values (§9 Linear types (must finish)) to generics; associated types get no bounds
  (§11 Generics, interfaces, and closures) yet `Iterator` yields `&T`; `from` defaults (§6 Returned borrows and readable dependency contracts) lack a generic rule; closures are ref structs
  (§11 Closures and callable types) yet `sort_by<T, F: Fn..>` (§11 Closures and callable types) passes plain-looking `F`.
- Rust holes (implied bounds, variance, coherence + dyn, dropck) + over-strict cases (NLL 3); no lifetime params
  here (§6 Returned borrows and readable dependency contracts). Meaning of plain `T` / `ref T` = breaking to change once std exists -> fixed now; rest liftable.

## Approach: one capability set per type parameter
| Param | Body may | Admitted args |
| --- | --- | --- |
| `T` | move, borrow, store in owned sites, drop implicitly | owned; not linear; no `Result` inside; no loans |
| `T: Copy` | + copy | + must be copyable (spec §5 Copy and move) |
| `<linear T>` (D-C216) | - implicit drop / overwrite / `discard` | + linear, + result-bearing |
| `ref T` (Q3) | - owned storage; opaque loans held to drop | + borrowed: refs, views, ref structs, closures, `&I` |
| `F: Fn..` | as `ref F` + call | non-linear closures, fn pointers, named fns |
| `<linear F: FnOnce..>` | as `F: FnOnce..` - implicit drop (must call) | + linear closures |

- Interface bounds add body powers; the prefixes `linear` / `ref` admit more args and remove powers (D-C216:
  capabilities that admit more are prefixes, like `linear struct` / `ref struct`; bounds after `:` only add powers). An `Fn..` bound is both by
  definition (call power + implied `ref`). The call site checks args, the body checks powers -> an instance never
  needs something the body lacked (D126).
- Interfaces add only their methods (D118). Associated types carry their declaration's capability (D124).

## Calls (planner defaults; user may overrule)
120. D120: plain `T` = owned value of unknown type: maybe noncopyable, maybe has a destructor. It holds no loans, is
     never linear, never result-bearing, never `void` (D126). The body must write `move` (copyable instances accept
     it: checker.cpp:2076-2080). Borrowed, linear and `Result`-holding args -> bound error at the call. So `ArrayList<T>`,
     `Map`, `Shared<T>` reject ref structs, linear values and results (answers D113, spec §6 Borrowed structs (`ref struct`) / §9 Linear types (must finish); `Shared`
     cycles can never leak a linear value). Alt: plain `T` = any type; rejected: every body would carry all limits.
121. D121 (amended SR-b, D-C216 / D-C130): `Copy` is a compiler-implemented marker interface in `src/std_ops.cx`; a
     user `impl` of it -> E04xx. Linear admission is the parameter prefix `linear` (`<linear T>`, `<linear F:
     FnOnce(..)>`), not an interface: there is no `Linear` interface to implement or name. `<linear T: Copy>` ->
     E04xx (was `Copy + Linear`). `<linear T>`: every `T` is consumed on each success exit (E0208,
     names consumers); never `discard`ed or overwritten; error exits clean up normally (§9 Linear types (must finish)). A result may be
     `discard`ed (§8 Errors and panics), a linear value may not (§9 Linear types (must finish)) -> they differ, but result-bearing implies the linear flag
     for admission only: a result-bearing arg needs a `linear` slot, whose body never drops or discards it, which is
     legal for both. c2 interface flags = {copy, linear, result-bearing, ref}. A generic aggregate's flags come from
     its fields under the bounds, published per param ("copyable when K, V copyable").
122. D122: `<ref T>` / `ref type X;` (spelling Q3; D-C216 makes `linear` the same kind of prefix; both together =
     `<linear ref T>`, the order of `linear ref struct`, D-C131). A value of `T` carries an opaque loan set: storage limited to the
     ref-struct sites (§6 Borrowed structs (`ref struct`)); an aggregate with a `T` field must be a `ref struct` (E0204). Moves carry the set.
     Dropck: an instance may have a destructor (§6 Borrowed structs (`ref struct`)) -> dropping any value whose type contains a `ref` param, a
     call-bound param (`F: Fn..`) or a `ref` associated type (transitively: fields, optionals, arrays, closure
     captures) is a use of all its loans at the drop point. `let t = make(&buf); use(&t); buf.clear();` in a body ->
     E0202 (t is only borrowed, so its implicit drop at scope end follows the clear); same for `W<T>` (`ref struct
     W<ref T> { t: T; }`, no destructor of its own), `T?`, `T[N]`, `I.Item` and a `[move t]` closure; `consume(move t)`
     or an inner block ends it earlier. No `may_dangle`. A bound on
     `Fn` / `FnMut` / `FnOnce` implies `ref` (§11 Closures and callable types works as written). Lands c5 (params + `ref type`) and d3 (Fn
     implication). Before c5: a borrowed arg to a generic param -> E04xx "needs a `ref` parameter".
123. D123: `from` defaults in generic signatures = §6 Returned borrows and readable dependency contracts unchanged. Borrowed inputs = `Type::contains_borrow`
     (crux.hpp:404) extended to `ref`-capable / call-bound params and `ref` associated types; plain `T`, `Copy`,
     `linear T` and plain `T.X` never count. Computed once on the generic signature (checker.cpp:3116-3150); instances
     inherit it. Substitution never adds an input. `ref T := u32` keeps a superset contract (conservative, sound).
     `fn first<T>(s: Slice<T>): &T?` -> from `s`; `fn max_by<T, F: Fn(&T, &T): Ordering>(s: Slice<T>, c: F): &T?`
     needs `from s` (two inputs). Tests c3.
124. D124: associated types. Plain `type X;` -> an impl `type X = ..` that is borrowed, linear or result-bearing ->
     E04xx. `ref type X;` -> ref capability. A result typed `Self.X` (X ref) depends on the loans the `self` value
     holds, not on the call's receiver borrow (generic `from self.field`, §6 Borrowed structs (`ref struct`); default site checker.cpp:3133). An
     impl matches only when its contract lies inside those loans (`from self.rest` ok, `from self` -> E0204) ->
     `Iterator` is never lending; lending APIs stay inherent. Exclusive loans: a shared view or reborrow of a place
     holding an exclusive loan is a borrow of that place, the same as `&mut self.rest[i]` -> a shared `from
     self.field` result is legal only when the field's loans are shared (`fn peek(self: &ItemsMut<T>): &T? from
     self.rest { return &self.rest[0]; }` -> E0204, K16d); an exclusive value returned `from self.field` must be
     unreachable from `self` after return -> only by moving the view out and splitting it (Q9, K16). Caller: values
     that left through that move-out + split path and carry one exclusive loan are disjoint by construction, so they
     never conflict with each other (a conflict needs a new access to the loaned place): `let a = it.next(); let b =
     it.next();` both stay live (P1b). No other value can carry an exclusive loan without a borrow of its place, so
     a live `&T` never coexists with a `&mut T` on one item. Coherence makes `T.X` unique (§11 Generics, interfaces, and closures, D127).
125. D125: closures: capture rules §11 Closures and callable types; a borrowing closure = anonymous ref struct, one scope. Param and result
     types are written (§11 Closures and callable types) -> no signature inference. A closure result may borrow only from its params (§6 Returned borrows and readable dependency contracts
     default), never from captures (E0204). Copyable iff every capture is copyable and none is `&mut` (§6 Borrowed structs (`ref struct`)).
     Linear iff a `[move x]` capture is linear or result-bearing (aggregate rule §9 Linear types (must finish) on §11 Closures and callable types); in a generic body
     a `[move t]` capture of a `linear T` param counts as linear (an instance may be), so `fn g<linear T>(t: T)
     { run(fn [move t]() { .. }); }` with plain `run<F: FnOnce()>` -> bound error at the call (K19). Such a closure
     implements only FnOnce, never Fn / FnMut (the call-by-value of Fn / FnMut would be the body's only way to
     consume the closure, leaving the capture unconsumed): only `<linear F: FnOnce..>` params admit it; plain
     `F: Fn..` / `FnOnce..` -> bound error at the call. Its body is checked as the owner of `self` and must consume
     each such capture on every success exit, else E0208 at the closure (so `[move cb]() { cb.peek(); }` fails
     there, not at the call). `new` of a linear closure -> E04xx (`own Fn..` is
     never linear, so it fits plain `T` slots, P5); same rule for future `own I`. `new` requires all captures owned,
     checked where `new` is written -> capturing a `ref T` or `linear T` value in `new fn` fails in the body, once.
126. D126: check-once scope: an accepted generic body -> no instance adds a type / ownership / borrow / result /
     linear diagnostic or a hole. An instantiation reports only (a) bound failures at the instantiating call, or
     (b) E0002 representation limits (D117). Required: no implied bounds (each fn restates bounds); method resolution
     fixed at the definition (D118); const params bare in types in R4 (`f32[N]`, not `f32[N + 1]`); folding in an
     instance never turns a runtime trap into a compile error; one destructor per generic type (§11 Generics, interfaces, and closures). `void` is
     never a type argument (E04xx at the call; else checker.cpp:412 fires in the instance). A type param in a
     `c struct` field (§14 C interoperability and ABI), an `extern` / `export` signature -> E04xx at the definition (C-compat is per type).
127. D127: impl heads name a nominal constructor (`impl<T: Hash> Hash for Holder<T>`). Overlap key = (interface with its
     type args, constructor), spec §11 "with given type arguments": two impls overlap when their interface args
     unify; a generic arg overlaps any concrete one. `impl<T> I for Items<T>` + `impl I for Items<u32>` -> E04xx
     (overlap, c2); `impl<T> Mul<T> for V` + `impl Mul<f32> for V` -> E04xx; `impl Mul<f32> for Vec3` + `impl Mul
     for Vec3` (Rhs = Self) do not overlap, accepted (§11 Operators). D118's one-method-name rule (E0404) would reject that
     pair (both `mul`): default taken = c2 exempts impls of one interface with different args from E0404, and a
     `.mul(..)` method call on such a pair -> E0405 (use the operator; operators dispatch on operand types, §11 Operators);
     c2 / c7 confirm, d5 friction entry. Blanket `impl<T> I for T` -> E04xx. No automatic `impl I for &I`.
     `f32` / `f64` implement `Eq` (IEEE `==`), not `Order` (§11 Operators) or
     `Hash` -> `Map<f32, V, N>` fails at the bound.
128. D128: no subtyping or variance anywhere. Callable types (`fn(..)`, `Fn(..)`) compare exactly, contracts
     included. A borrowed result in a callable type needs exactly one borrowed param (no `from` in type syntax).
     Through a `&mut` param or a `&mut self` field, a callee may store a loan-carrying value only if the target
     already holds those loans (`self.rest = self.rest.slice(..)` ok; `*slot = y`, `self.text = other` -> E0204).
     The caller's view of a target's loans never grows.
129. D129: no two-phase borrows in R4. `v.push(v.len())` keeps the receiver `&mut` live while the args evaluate
     (left to right, §5 Types and numeric behavior; arg loop borrowing.cpp:1488-1530) -> E0202 + hint "bind `v.len()` first" (hint a5).
     D1123 (lane C `if-expr-2`, 2026-11-29) lifts it for reborrow arguments: a `&mut` local / field
     path (`f`, `c.p`) passed to a call is reserved (a shared loan) while the later arguments run, then
     activated (its exclusive loan checked against all live loans, the later arguments' included):
     `f(g, g.n)` ok, `f(g, bump(g))` / `f(g, &g.n)` E0202 (Rust's two-phase rule). Autoref receivers
     (`v.push(v.len())`), `*r` reborrows, `operands_first` / defer / store-plan / scoped-spawn calls keep
     D129. borrowing.cpp Expr::Call `Reserved`. The reference's own path (`f`, `c.p`) is also accessed
     exclusively, at the reborrow and at activation: a loan of the reference or of the ref struct
     holding it (`keep(f, getn2(&f))`, `keepc(c.p, &c)`, `keepr(&c, c.p)`) reads through the `&mut`:
     E0202 (review 1; the earlier-argument form was an older hole).

## Check-once guarantee (D115 + D126)
- Claim: body accepted with param capabilities C, args satisfy C at every call -> each instance is accepted with the
  same loans, moves and obligations; cleanup = the instance's own drops (none for copyable or destructor-free args),
  never one the body did not allow. Why: every body operation is legal for the weakest admitted type, and an arg can
  only weaken what the body assumed (copyable, no destructor, no loans, not linear).
- Tests: `CRUX_INTERNAL_RECHECK_INSTANCES=1` -> any diagnostic = ICE (c4 on, every generics commit; full suite c8 /
  d6). c4 generator wraps a2 programs in `fn g<T..>` (incl. K20), random admitted args, judges instances concretely;
  unsound = 0. Each rejection test fails on the reverted check (commit body). Paper code O0 / O2 at d5.
- Format: none at a1; c2 `crux-deep-3` holds the four flags -> no c5 bump; codes E04xx (D119). Security: K rows =
  mitigation tests; reviewer high c3 / c4 / c5 / d3 / d4 + verifier on borrow-code fixes; DoS stays D117.

## Adversarial catalogue (verdict; test home)
- K1 NLL 1, loan past last use (`let s = d.slice(0, 4); use(s); reset(&mut d);`) -> accept (today). a2 seed.
- K2 NLL 2, P2 `bump`: loan in the `if let` arm, arm returns, `insert` after -> accept (null path no loan). a6.
- K3 NLL 3 / Polonius, `if let v = m.get_mut(&k) { return v; } m.insert(k, 1);` -> accept (`from` checked at the
  `return` only). a2 seed records today's E0902; accept at a4 (loans) + a6 (optional matching).
- K4 NLL 4, `&mut` cursor reassigned in a loop (`cur = &mut *next`): today E0902 (borrowing.cpp:979) -> accept a4.
- K5 Polonius loop (get-or-advance `while`, filtering `next`) -> accept a4; seeds a2.
- K6 two-phase `v.push(v.len())` -> E0202 + hint (D129). a2 seed, hint a5, d5 friction entry.
- K7 rust#25860 implied bounds + fn-pointer variance -> cannot arise (D126, D128). d2 coerce-contract rejection.
- K8 `&mut` invariance / store-through (`fn f(x: &mut &i32, y: &i32) { *x = y; }`) -> E0204 (D128). a2 seed, b6.
- K9 rust#57893 coherence + dyn + associated types -> cannot arise: nominal heads, no blanket impls (D127). c2.
- K10 dropck, concrete: a ref-struct destructor runs before its loans end (§6 Borrowed structs (`ref struct`)); its drop point uses its loans. b6.
- K11 rust#24292 leak + scoped guard -> safety never relies on destructors; `Shared<T>` plain (D120). c5.
- K12 rust#66544 Pin / CoerceUnsized -> N/A: no self-refs (§6 Returned borrows and readable dependency contracts), user `Deref`, unsizing. K18 specialization: §11 Generics, interfaces, and closures.
- K13 escaping borrowing closure (`new fn() { use(&x); }`; `ref T` capture in `new`) -> E04xx in the body. d4.
- K14 closure result borrowing a capture -> E0204; closure arg vs earlier `&mut` arg (P3 rejected) -> E0202. d3.
- K15 lending `Iterator` impl (`next` result from `&mut self`) -> E0204 at the impl (D124). c5.
- K16 IterMut: (a) view moved out of `self.rest` through `&mut self` must be restored before every exit, error exits
  included (else E0206, D110); (b) `&mut self.rest[0]` returned -> E0204, `self.rest.slice(..)` while it lives ->
  E0202, so P1b splits (Q9); (c) caller holds two split items on one exclusive loan (D124); (d) shared `fn peek(self:
  &ItemsMut<T>): &T? from self.rest { return &self.rest[0]; }` -> E0204 at `peek` (a shared view of an exclusive
  field borrows the field, D124), so `let p = it.peek(); if let a = it.next() { *a += 1; } if let q = p { read(*q);
  }` never compiles.
  b7 / c5 (K16d test home c5; c4 model + generator include it).
- K17 instance-only errors: `T := Result<..>` (D120 bound), `N - 1` at N = 0 (runtime trap), polymorphic recursion
  (E0002, D117), two bounds giving one method name (E0405, D118). c3-c6.
- K19 linear closure: `[move cb]` (cb linear / a result) passed to plain `F: FnOnce` / `F: Fn` or put in `new` ->
  E04xx / bound error (D125); `<linear F: FnOnce>` body dropping `f` uncalled -> E0208; closure with a linear capture
  whose body only reads it (`fn [move cb]() { cb.peek(); }`, never Fn / FnMut) -> E0208 at the closure. Generic:
  `fn g<linear T>(t: T) { run(fn [move t]() { .. }); }` (plain `F: FnOnce`) -> bound error (D125). d3 / d4; c4
  generator case.
- K20 dropck, generic: `let t = make(&buf); use(&t); buf.clear();` with `ref T` -> E0202 (D122); also `let w: W<T> =
  { t: make(&buf) }; use(&w); buf.clear();` (`ref struct W<ref T> { t: T; }`) and a `[move t]` closure, same E0202.
  c5 + c4 model.
- K21 overlapping impls (`impl<T> I for Items<T>` + `impl I for Items<u32>`; `impl<T> Mul<T> for V` + `impl Mul<f32>
  for V`) -> E04xx; accept `impl Mul<f32> for Vec3` + `impl Mul<Vec3> for Vec3` (different interface args, D127). c2.
- K22 `T := void` -> E04xx at the call; `c struct S<T> { x: T; }` / generic `extern` -> E04xx at definition. c3.

## Paper code
```c
// P1 iterators over Slice. Items + impl: c5. count: d3. Run: d5.
interface Iterator { ref type Item; fn next(self: &mut Self): Self.Item?; }    // std; Q3 spelling
ref struct Items<T> { rest: Slice<T>; }
fn Items.over<T>(items: Slice<T>): Items<T> { return { rest: items }; }         // Q2 spelling
impl<T> Iterator for Items<T> {
    type Item = &T;
    fn next(self: &mut Items<T>): &T? from self.rest {                          // inside self's loans (D124)
        if (self.rest.len() == 0) { return null; }
        let first = &self.rest[0];                   // shared loans: view carries them, no field borrow (b7)
        self.rest = self.rest.slice(1, self.rest.len());                        // same loans (D128)
        return first;
    }
}
fn count<ref I: Iterator, F: Fn(&I.Item): bool>(var it: I, keep: F): usize {
    var n: usize = 0;
    while (true) { if let item = it.next() { if (keep(&item)) { n += 1; } } else { break; } }
    return n;
}
fn pair(parts: Slice<u32>): u32 {
    var it = Items.over(parts);                      // T inferred from the argument (D115)
    let a = it.next(); let b = it.next();            // both live: they depend on `parts`, not on `&mut it`
    if let x = a { if let y = b { return *x + *y; } }
    return 0;
}

// P1b IterMut. b7 (partial move through &mut self) + c3 (Q9) + c5.
ref struct ItemsMut<T> { rest: SliceMut<T>; }
impl<T> Iterator for ItemsMut<T> {
    type Item = &mut T;
    fn next(self: &mut ItemsMut<T>): &mut T? from self.rest {
        if (self.rest.len() == 0) { return null; }
        let s = (move self.rest).split_first();      // view moved out (K16a); traps on empty like indexing
        self.rest = move s.rest;                     // restored before the exit
        return s.first;                              // unreachable from self (D124)
    }
}
fn bump_pair(parts: SliceMut<u32>) {
    var it: ItemsMut<u32> = { rest: move parts };
    let a = it.next(); let b = it.next();            // one exclusive loan, two live items (D124)
    if let x = a { if let y = b { *x += 1; *y += 1; } }
}

// P2 fixed-capacity Map. c6 (const N) + c7 (`==` via Eq). bump: a6 shape (K2).
interface Hash { fn hash(self: &Self): u64; }                                   // std_ops.cx
enum MapError { full }
struct Map<K: Hash + Eq, V, const N: usize> { keys: (K?)[N]; values: (V?)[N]; used: usize; }
fn Map.empty<K: Hash + Eq, V, const N: usize>(): Map<K, V, N> {
    return { keys: [null; N], values: [null; N], used: 0 };                     // Q6
}
fn Map.get_mut<K: Hash + Eq, V, const N: usize>(self: &mut Map<K, V, N>, key: &K): &mut V? {
    // probe from key.hash() % N, compare keys with `==`; default dependency = receiver
}
fn Map.insert<K: Hash + Eq, V, const N: usize>(self: &mut Map<K, V, N>, key: K, value: V) fails MapError {
    // `move` into slots; an old V is dropped (V plain -> never linear, D120)
}
fn bump(m: &mut Map<u32, u32, 64>, k: u32) fails MapError {
    if let v = m.get_mut(&k) { *v += 1; return ok(); }
    return m.insert(k, 1);                           // the null path holds no loan
}
// rejected: Map<StringView, u32, 8> (borrowed K, D120); Map<f32, u32, 8> (no Hash, D127)

// P3 sort_by. Named comparator: d2. Borrowing closure: d3. Run: d5.
fn sort_by<T, F: Fn(&T, &T): Ordering>(items: SliceMut<T>, compare: F) {
    var i: usize = 1;
    while (i < items.len()) {
        var j = i;
        while (j > 0 && compare(&items[j - 1], &items[j]).is_greater()) { items.swap(j - 1, j); j -= 1; }  // Q7
        i += 1;
    }
}
struct Part { cost: u32; kind: usize; }
fn plan(parts: SliceMut<Part>, weight: Slice<u32>) {
    sort_by(parts, fn(a: &Part, b: &Part): Ordering => weight[a.kind].compare(&weight[b.kind]));   // Q5
}
// rejected: sort_by(&mut list, fn(a: &Part, b: &Part): Ordering => a.cost.compare(&list[0].cost)) -> E0202

// P4 Rhift-style linear command buffer. b5 (linear), c3 (`<linear T>`), d3 (FnOnce). Run: d5.
linear struct CommandBuffer { raw: u64; }
struct Queue { raw: u64; }
struct Mesh { id: u32; }
ref struct Pass { cb: &mut CommandBuffer; }
enum GpuError { lost }
fn CommandBuffer.begin(): CommandBuffer fails GpuError { /* acquire */ }
fn Pass.draw(self: &mut Pass, mesh: &Mesh) { /* record into self.cb */ }
interface Finish { fn finish(self: Self, queue: &mut Queue) fails GpuError; }
impl Finish for CommandBuffer {
    fn finish(self: CommandBuffer, queue: &mut Queue) fails GpuError { /* submit, consume self (b5) */ }
}
fn record<F: FnOnce(&mut Pass)>(cb: &mut CommandBuffer, body: F) {
    var pass: Pass = { cb: &mut *cb };
    body(&mut pass);                                 // pass ends before cb's loan does
}
fn submit_both<linear T: Finish>(a: T, b: T, queue: &mut Queue) fails GpuError {
    try (move a).finish(queue);                      // error exit: b is cleaned up normally (§9 Linear types (must finish))
    return (move b).finish(queue);
}
fn frame(queue: &mut Queue, mesh: &Mesh) fails GpuError {
    var cb = try CommandBuffer.begin();
    record(&mut cb, fn(p: &mut Pass) { p.draw(mesh); });    // borrows `mesh`: ref-struct closure, not linear
    return (move cb).finish(queue);                          // drop this line -> E0208
}
// rejected: fn hold<T>(x: T) {} with CommandBuffer (bound, D120); fn lose<linear T>(x: T) {} (E0208 once);
//           record(&mut other, fn [move cb](p: &mut Pass) { .. }) (linear closure into plain FnOnce, K19)

// P5 Ptah-style stored handlers. d4. Run: d5.
struct Event { code: u32; }
struct Counter { hits: u32; }
fn Counter.record(self: &mut Counter, e: &Event) { self.hits += 1; }
struct Bus { slots: (own FnMut(&Event))?[8]; used: usize; }    // own FnMut: owned, never linear -> plain slot
fn Bus.on(self: &mut Bus, handler: own FnMut(&Event)) { self.slots[self.used] = move handler; self.used += 1; }
fn wrap<T>(state: T, apply: fn(&mut T, &Event)): own FnMut(&Event) {
    return new fn [move state, move apply](e: &Event) { apply(&mut state, e); };   // owned, plain T not linear
}
fn setup(bus: &mut Bus) { bus.on(wrap(Counter { hits: 0 }, Counter.record)); }
// rejected: fn tap(bus: &mut Bus, hits: &mut u32) { bus.on(new fn(e: &Event) { *hits += 1; }); } -> E04xx (§11 Closures and callable types)
//           wrap with `ref T` or `linear T` -> E04xx in wrap's body (D125)
```

## Open questions (spec gaps; default taken, no extra syntax built)
- Q1 range-`for` (§7 Control flow, optionals, and tagged unions, D103): not in R4. Protocol = `Iterator` (§11 Generics, interfaces, and closures); std loops use `while` + `if let` (P1).
- Q2 generic method / impl spelling (spec shows neither): default `fn Items.next<T>(self: &mut Items<T>)` and
  `impl<T> I for Items<T>`. Alt `fn Items<T>.next`. P2 repeats bounds per method -> d5 friction entry.
- Q3 `ref` capability spelling: default `<ref T>` / `ref type Item;` (mirrors `ref struct`, §6 Borrowed structs (`ref struct`)). c5.
- Q4 `Linear` reads as "is linear" but means "may be linear": resolved by D-C216, `<linear T>` reads like `<ref T>`
  ("may be linear"), so the prefix mirrors `linear struct` without claiming every instance is linear.
- Q5 spec §11 Closures and callable types `a.cost.cmp(b.cost)` vs table §11 Operators `compare(self: &Self, other: &Self)`: default `compare(&x)`; c7.
- Q6 `[null; N]` with a noncopyable payload (E0102, checker.cpp:1966): default allow (fresh constant per slot). c6.
- Q7 `SliceMut<T>.swap(i, j)`, compiler-known like `slice` (only safe path to sort noncopyable `T`): add at c3.
- Q8 associated-type equality (`I: Iterator<Item = T>`) for `collect`: not in R4; R5 decides.
- Q9 `SliceMut<T>.split_first(self: SliceMut<T>): SplitFirst<T>` (`ref struct { first: &mut T; rest: SliceMut<T>; }`,
  traps on empty) + `split_at`, compiler-known beside Q7 (only safe path to IterMut, K16): add at c3.

## Restrictions liftable later (each lift accepts strictly more programs; no accepted program changes meaning)
- Two-phase receiver reservation (D129). Fn-bound params stop counting for `from` (only ambiguous signatures change).
- Closure results borrowing captures (D125). Several independent `from` sources (§6 Returned borrows and readable dependency contracts). Out-param contracts (D128).
- Containers of linear values / results / borrowed values (conditional ref-ness per instance). Linear `own Fn..`.
- A "no destructor" bound that lets `ref T` loans end at last use (D122). Non-overlapping specific impls (D127).
- Const arithmetic in types (D126). Associated-type equality / bounds (Q8). Qualified calls for E0405.
- Generic methods behind `&I`. Blanket impls: only for interfaces declared after the lift (else coherence breaks).
- Not liftable: the meaning of plain `T`, `Copy`, `linear`, `ref` incl. its drop rule (D120-D122). Fixed here.

## Steps (no new steps; R4c stays 8, R4d stays 6; additions to r4-foundations steps)
- a1 [O] this doc. Check: reviewer high: each D + K row has a home step + test, each paper block a tag, cites match.
- a2 +K1-K8 seeds, today's verdicts in Notes. a4 +K3-K5 accept. a5 +D129 hint (K6). a6 +K2, K3 (optional matching).
- b6 +K8 store-through, K10 drop-point trace. b7 +K16a/b, P1 `first` rule, P1b shape.
- c2 interface flags {copy, linear, result-bearing, ref} + bounds; D127 overlap (K21), K9.
- c3 +D120 / D121 bound checks, D123 `first` / `max_by` contracts, D126 void + C-compat (K22), Q7 `swap`, Q9 split,
  P4 `submit_both`. c4 recheck + generator (K20, K16d, K19 generic cases). c5 +`ref` (D122, D124), K11, K15,
  K16c / d, K20. c6 +Q6, bare const (D126). c7 +float `Eq` (D127), Q5 spec fix.
- d2 +K7. d3 +Fn implies `ref`, D125, K14, K19 bound. d4 +K13, K19 `new`, P5. d5 runs P1-P5, friction log K6 / Q2.

## Notes (filled per step)
