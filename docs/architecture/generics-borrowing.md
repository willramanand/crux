# Generics + borrowing semantics (R4 step 0)

ROADMAP.md:240-246 (row 1). This doc holds the semantics. The executable-model half of the row is r4-foundations
a2 (D108), so the row ticks when a2 merges. Phase plan + seams: `r4-foundations.md` (D102-D119). Calls D120-D129
(lane A extension). Seams cite main @9c88453. Each paper-code block is an acceptance target tagged with the step that
compiles it; d5 runs all of them as `tests/r4_paper/*.cx`.

## Problem
- Generic bodies are checked once (D115) -> body rules must hold for every admissible instance. Spec does not say
  what plain `T` admits.
- Spec defers to generics: containers of `ref struct` (l.235) and of linear values (l.367). Associated types get no
  bounds (l.412), yet `Iterator` must yield `&T`. `from` defaults (l.206-208) count "borrowed inputs" with no generic
  rule. Closures are ref structs (l.452), yet `sort_by<T, F: Fn..>` (l.454) passes them as plain-looking `F`.
- Rust shipped the same features with known holes (implied bounds, variance, coherence + dyn) and over-strict cases
  (NLL problem case 3). Crux has no lifetime params (l.214) -> every case needs a Crux answer.
- Changing the meaning of plain `T` after std exists = breaking -> fix it now. Everything else stays liftable.

## Approach: one capability set per type parameter
| Param | Body may | Admitted args |
| --- | --- | --- |
| `T` | move, borrow, store in owned sites, drop implicitly | owned; not linear; no `Result` inside; no loans |
| `T: Copy` | + copy | + must be copyable (spec l.167-169) |
| `T: Linear` | - implicit drop / overwrite / `discard` | + linear, + result-bearing |
| `ref T` (Q3) | - owned storage; values carry opaque loans | + borrowed: refs, views, ref structs, closures, `&I` |
| `F: Fn..` | as `ref F` + call | closures, fn pointers, named fns |

- Bounds either add body powers (`Copy`, interfaces) or admit more args (`Linear`, `ref`). Never both. The call site
  checks args, the body checks powers -> an instance can never need something the body lacked (D126).
- Interfaces add only their methods (D118). Associated types carry their declaration's capability (D124).

## Calls (planner defaults; user may overrule)
120. D120: plain `T` = owned value of unknown type: maybe noncopyable, maybe has a destructor. It holds no loans, is
     never linear, never result-bearing. The body must write `move` (instances that turn out copyable accept it:
     checker.cpp:2076-2080). Borrowed, linear and `Result`-holding args -> bound error at the call. So `Array<T>`,
     `Map`, `Shared<T>` reject ref structs, linear values and results (answers D113, spec l.235 / l.367; `Shared`
     cycles can never leak a linear value). Alt: plain `T` = any type; rejected because every body would then carry
     the ref + linear limits.
121. D121: `Copy` and `Linear` are compiler-implemented marker interfaces in `src/std_ops.cx`. A user `impl` of
     either -> E04xx; `Copy + Linear` -> E04xx (no meaning). `T: Linear`: every `T` is consumed on each success
     exit (E0208, names consumers); error exits clean up normally (l.366). A pending result is an obligation, i.e.
     linear (l.308 = l.365). A generic aggregate's copy / linear traits come from its fields under the bounds and are
     published per param ("copyable when K, V copyable").
122. D122: `ref T` / `ref type X;` (spelling Q3). A value of `T` carries an opaque loan set: storage limited to the
     ref-struct sites (l.235), and an aggregate with a `T` field must be a `ref struct` (E0204). Moves carry the set.
     A bound on `Fn` / `FnMut` / `FnOnce` implies `ref` (so l.454 works as written). Lands c5 (params + `ref type`)
     and d3 (Fn implication). Before c5: a borrowed arg to a generic param -> E04xx "needs a `ref` parameter".
123. D123: `from` defaults in generic signatures = l.206-208 unchanged. Borrowed inputs = `Type::contains_borrow`
     (crux.hpp:404) extended to `ref`-capable / call-bound params and `ref` associated types; plain `T`, `Copy`,
     `Linear` and plain `T.X` never count. Computed once on the generic signature (checker.cpp:3116-3150); instances
     inherit it. Substitution never adds an input (plain params hold no loans). `ref T := u32` keeps a superset
     contract (conservative, never unsound). `fn first<T>(s: Slice<T>): &T?` -> from `s`.
     `fn max_by<T, F: Fn(&T, &T): Ordering>(s: Slice<T>, c: F): &T?` needs `from s`.
124. D124: associated types. Plain `type X;` -> impl `type Item = &T` is E04xx. `ref type X;` -> ref capability. In an
     interface, a result typed `Self.X` (X ref) depends on the loans the `self` value holds, not on the call's
     receiver borrow (generic `from self.field`, l.236; default site checker.cpp:3133). An impl matches only when its
     contract lies inside those loans (`from self.rest` ok, `from self` -> E0204). -> `Iterator` is never lending;
     lending APIs stay inherent. Coherence makes `T.X` unique (l.422).
125. D125: closures: capture rules l.451-456; a borrowing closure = anonymous ref struct, one scope. Param and result
     types are written (l.449) -> no signature inference. A closure result may borrow only from its params (l.206
     default), never from captures (E0204). Copyable iff every capture is copyable and none is `&mut` (l.237). `new`
     requires all captures owned, checked where `new` is written -> a generic body capturing a `ref T` value in
     `new fn` fails in the body, once. Plain `T` via `[move t]` is fine.
126. D126: check-once scope: an accepted generic body -> no instance adds a type / ownership / borrow / result /
     linear diagnostic or a hole. An instantiation reports only (a) bound failures at the instantiating call, or
     (b) E0002 representation limits (D117). Required: no implied bounds (each fn restates bounds; `Map<K, V>` in a
     signature implies nothing); method resolution fixed at the definition (D118); const params appear bare in types
     in R4 (`f32[N]`, not `f32[N + 1]`); folding in an instance never turns a runtime trap into a compile error; one
     destructor per generic type, no specialization (l.409).
127. D127: impl heads name a nominal constructor (`impl<T: Hash> Hash for Box<T>`). Blanket `impl<T> I for T` ->
     E04xx. No automatic `impl I for &I`. `f32` / `f64` implement `Eq` (IEEE `==`), but not `Order` (l.440) or `Hash`
     -> `Map<f32, V, N>` fails at the bound.
128. D128: no subtyping or variance anywhere. Callable types (`fn(..)`, `Fn(..)`) compare exactly, contracts
     included. A borrowed result in a callable type needs exactly one borrowed param (no `from` in type syntax).
     Through a `&mut` param or a `&mut self` field, a callee may store a loan-carrying value only if the target
     already holds those loans (`self.rest = self.rest.slice(..)` ok; `*slot = y`, `self.text = other` -> E0204).
     The caller's view of a target's loans never grows.
129. D129: no two-phase borrows in R4. `v.push(v.len())` keeps the receiver `&mut` live while the args evaluate
     (left to right, l.162; arg loop borrowing.cpp:1488-1530) -> E0202 + hint "bind `v.len()` first".

## Check-once guarantee (D115 + D126)
- Claim: body accepted with param capabilities C, args satisfy C at every call -> each instance is accepted with
  identical loans, moves and cleanup. Why: every body operation is legal for the weakest admitted type, and an arg
  can only weaken what the body assumed (copyable, no destructor, no loans, not linear).
- Tests: `CRUX_INTERNAL_RECHECK_INSTANCES=1` -> any diagnostic = ICE (from c4; full suite at c8 / d6). Model
  generator (c4): wraps a2 programs in `fn g<T..>` bodies, instantiates with random admitted args and judges each
  instance concretely; unsound class must stay 0.

## Adversarial catalogue (verdict; test home)
- K1 NLL case 1, loan past last use: `let s = d.slice(0, 4); use(s); reset(&mut d);` -> accept (today,
  Ownership Refinements l.29). Existing returned-borrow tests + a2 seed.
- K2 NLL case 2, branch-local loan: P2 `bump` `if let v = m.get_mut(&k) {..} else { m.insert(..) }` -> accept (the
  null arm holds no loan). a6 test.
- K3 NLL case 3 / Polonius, conditional return: `if let v = m.get_mut(&k) { return v; } m.insert(k, 1); ..`.
  Expected accept by design: loans end at last use, the `from` contract is checked only at the `return`, no named
  region keeps the loan alive on the other path. a2 seed records today's verdict; E0902 = imprecise, fixed by
  a4 / a6.
- K4 NLL case 4, `&mut` cursor reassigned in a loop (`cur = &mut *next`): today E0902 (borrowing.cpp:979) -> accept
  at a4. `Vec<&mut T>` half: rejected by storage (D120).
- K5 Polonius loop variant (get-or-advance `while`, filtering `next`) -> accept, a4; same seeds as K3.
- K6 two-phase `v.push(v.len())` -> E0202 + hint (D129). a2 seed, d5 friction entry.
- K7 rust#25860 implied bounds + fn-pointer variance -> cannot arise: no lifetime params, no implied bounds (D126),
  exact callable contracts (D128). d2 rejection test (coerce fn with a different contract).
- K8 `&mut` invariance / store-through (`fn f(x: &mut &i32, y: &i32) { *x = y; }`; ref-struct field set through
  `&mut self`) -> E0204 (D128). a2 seed records today's verdict; b6 test.
- K9 rust#57893 coherence + dyn + associated types -> cannot arise: nominal heads, no blanket impls, no auto
  `impl I for &I` (D127). c2 tests.
- K10 dropck / `may_dangle` -> plain containers hold no loans (D120); a ref-struct destructor runs before its loans
  end (l.237). b6 trace test.
- K11 rust#24292 leak + scoped guard -> safety never relies on destructors; scoped concurrency = compiler-joined
  (l.213); `Shared<T>` plain -> no linear inside cycles. c5 bound test.
- K12 rust#66544 Pin / CoerceUnsized -> N/A: no self-refs (l.214), no user `Deref`, no unsizing coercions.
- K13 escaping borrowing closure (`new fn() { use(&x); }`; generic `ref T` capture in `new`) -> E04xx in the body
  (D125). d4.
- K14 closure result borrowing a capture -> E0204 (D125); closure arg conflicting with an earlier `&mut` arg (P3
  rejected line) -> E0202. d3.
- K15 lending `Iterator` impl (`next` result from `&mut self`) -> E0204 at the impl (D124). c5.
- K16 IterMut aliasing: yielding `&mut` twice through `from self.items` -> E0202 unless the view is moved out of the
  field and the rest stored back (partial move, D110). b7 / c5.
- K17 instance-only errors: `T := Result<..>` dropped implicitly (D120 bound), `N - 1` at N = 0 (runtime trap,
  D126), polymorphic recursion (E0002, D117), two bounds giving one method name (E0405, D118). c3-c6.
- K18 lifetime-dependent specialization -> excluded (l.409).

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
        let first = &self.rest[0];                   // carries rest's loans, not a borrow of the field (b7)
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

// P4 Rhift-style linear command buffer. b5 (linear), c3 (T: Linear), d3 (FnOnce). Run: d5.
linear struct CommandBuffer { raw: u64; }
ref struct Pass { cb: &mut CommandBuffer; }
enum GpuError { lost }
interface Finish { fn finish(self: Self, queue: &mut Queue) fails GpuError; }
impl Finish for CommandBuffer {
    fn finish(self: CommandBuffer, queue: &mut Queue) fails GpuError { /* submit, consume self (b5) */ }
}
fn record<F: FnOnce(&mut Pass)>(cb: &mut CommandBuffer, body: F) {
    var pass: Pass = { cb: &mut *cb };
    body(&mut pass);                                 // pass ends before cb's loan does
}
fn submit_both<T: Linear + Finish>(a: T, b: T, queue: &mut Queue) fails GpuError {
    try (move a).finish(queue);                      // error exit: b is cleaned up normally (l.366)
    return (move b).finish(queue);
}
fn frame(queue: &mut Queue, mesh: &Mesh) fails GpuError {
    var cb = try CommandBuffer.begin();
    record(&mut cb, fn(p: &mut Pass) { p.draw(mesh); });    // borrows `mesh`: ref-struct closure
    return (move cb).finish(queue);                          // drop this line -> E0208
}
// rejected: fn hold<T>(x: T) {} with CommandBuffer (bound, D120); fn lose<T: Linear>(x: T) {} (E0208 once)

// P5 Ptah-style stored handlers. d4. Run: d5.
struct Bus { slots: (own FnMut(&Event))?[8]; used: usize; }    // own FnMut is owned -> plain slot ok
fn Bus.on(self: &mut Bus, handler: own FnMut(&Event)) { self.slots[self.used] = move handler; self.used += 1; }
fn wrap<T>(state: T, apply: fn(&mut T, &Event)): own FnMut(&Event) {
    return new fn [move state, move apply](e: &Event) { apply(&mut state, e); };   // all captures owned
}
fn setup(bus: &mut Bus, log: &mut Log) {
    bus.on(wrap(Counter { hits: 0 }, Counter.record));
    // bus.on(new fn(e: &Event) { log.add(e.code); });   -> E04xx: borrowing closure in `new` (l.456)
    // wrap with `ref T`                                  -> E04xx in wrap's body (D125)
}
```

## Open questions (spec gaps; default taken, no extra syntax built)
- Q1 range-`for` (l.252, D103): not in R4. Protocol = `Iterator` (l.412). Spelling stays the user's call; std
  loops use `while` + `if let .. else { break; }` (P1).
- Q2 generic method / impl spelling (spec shows neither): default `fn Items.next<T>(self: &mut Items<T>)` (fn
  generics reused) and `impl<T> I for Items<T>`. Alt `fn Items<T>.next`. P2 repeats bounds per method -> d5
  friction entry (impl-block sugar = later).
- Q3 `ref` capability spelling: default `<ref T>` / `ref type Item;` (mirrors `ref struct`, l.233). c5.
- Q4 `Linear` reads as "is linear" but means "may be linear": default keep ROADMAP name.
- Q5 spec l.449 `a.cost.cmp(b.cost)` vs table l.434 `compare(self: &Self, other: &Self)`: default `compare(&x)`;
  c7 fixes the l.449 example.
- Q6 `[null; N]` with a noncopyable payload (E0102, checker.cpp:1966): default allow (each slot a fresh constant). c6.
- Q7 `SliceMut<T>.swap(i, j)`, compiler-known like `slice` (sorting noncopyable `T` has no other safe path):
  default add at c3.
- Q8 associated-type equality (`I: Iterator<Item = T>`) for `collect`: not in R4; R5 decides.

## Restrictions liftable later (each lift accepts strictly more programs; no accepted program changes meaning)
- Two-phase receiver reservation (D129). Fn-bound params stop counting for `from` (only ambiguous signatures,
  all rejected today, change).
- Closure results borrowing captures (D125). Several independent `from` sources (l.208). Out-param loan contracts
  (D128).
- Containers of linear values (consuming APIs + `T: Linear`), of results, of borrowed values (conditional ref-ness:
  `Map<StringView, ..>` becomes a ref struct per instance).
- Const arithmetic in types (D126). Associated-type equality / bounds (Q8). Qualified calls for E0405.
- Generic methods behind `&I`. Blanket impls: only for interfaces declared after the lift (else coherence breaks).
- Not liftable: the meaning of plain `T`, `Copy`, `Linear`, `ref` (D120-D122). Fixed here.

## File map (main @9c88453)
- `src/std_ops.cx` (new, c2 / c3): `Copy`, `Linear`, `Eq`, `Order`, `Ordering` (+ `is_greater`), `Hash`, ops table;
  `Fn` family compiler-known.
- `src/generics.{hpp,cpp}` (c3-c5): per-param capability, bound checks at calls, substitution.
  `src/interfaces.cpp` (c2, c5): nominal heads (D127), associated capability + contract match (D124).
- `src/crux.hpp`: `TypeTraits` :223 (+ `borrowed`, D113), `contains_borrow` :404 / `copyable` :416 learn params.
- `src/checker.cpp`: `from` defaults :3116-3150 (D123 / D124), `move` rule :2076-2080, repeat E0102 :1966 (Q6),
  struct-field E0204 :3010 (D122), owned storage E0204 :410.
- `src/borrowing.cpp`: call args :1483-1530 (D129, D128 call side), `store` :1039-1058 (D128), E0902 loop
  reborrow :979 (K4), partial move :1381 (K16), subview loans :1162 (P1 `first`).
- `src/parser.cpp`: Slice / SliceMut :408-415, E0901 generic types :432-434 (c1).
- Tests: `tests/r4_paper/p1..p5.cx` (d5), `tests/borrow_model/gen.py` (seeds K1-K8 at a2, generic wrapper at c4),
  `tests/test_compiler.py` (one rejection test per D and per K row).

## Steps (no new steps; R4c stays 8, R4d stays 6; additions to r4-foundations steps)
- a1 [O] this doc. Check: reviewer high: each D120-D129 + K row has a home step and test, each paper block has a tag,
  spec line cites match.
- a2 +K1-K8 seeds with today's verdicts in Notes. b6 +K8 store-through, K10 trace. b7 +K16, P1 `first` rule.
- c2 interface text carries per-param capability flags {copy, linear, ref} + bounds (c5 then needs no bump).
- c3 +D120 / D121 bound checks, Q7 `swap`, P4 `submit_both`. c5 +`ref` (D122, D124), K11, K15. c6 +Q6, bare
  const (D126). c7 +float `Eq` (D127), Q5 spec fix.
- d2 +K7. d3 +Fn implies `ref`, D125, K14. d4 +K13, P5. d5 runs P1-P5, friction log for K6 / Q2.

## Verification
- From c4: recheck-instances green on every commit touching generics; full suite at c8 / d6 (D126).
- Model: unsound = 0 (a2 onward); the c4 generic-wrapper generator adds instance programs.
- Each rejection test fails on the reverted check (fail-on-old in commit body). Paper code runs O0 / O2 at d5.

## Format bump + security
- Docs only at a1: no version. Interface text: c2's `crux-deep-3` already holds the capability flags -> no c5 bump.
  New codes are E04xx (D119 ranges).
- Security: generic soundness = untrusted-source safety. The K rows are the mitigation tests. Reviewer high at
  c3 / c4 / c5 / d3 / d4, plus a verifier when the review leads to borrow-code fixes. Instantiation DoS stays D117.

## Notes (filled per step)
