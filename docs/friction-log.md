# Friction log

Language / std / tooling pain found while writing real Crux (dogfood std code from R4, self-hosting S, Rhift G).
One entry per pain point. Reviewed at each phase end: each entry -> spec amendment, std addition, roadmap item, or
"won't fix" with reason. Never silent hacks.

Entry format:

```
## <date> <phase/step> <short title>
- Hurt: what was hard / impossible / verbose (code sample, <= 10 lines)
- Workaround: what was done instead
- Proposal: language / std / tool change
- Outcome: (filled at phase-end review) amendment / roadmap / won't fix + why
```

## Reviews

### R4c phase end (generics, 2026-11-22)
- No entry was written during R4c itself (c1-c7 built features, no dogfood code); the review covers the entries
  that name generics. None is fully fixed, so none moves out; outcomes filled below.
- Partly fixed: S1 slice 2 `Result<T, E>` (user generic enums + generic fns build now; std `Result` / `?` = R5);
  S1 slice 3 "generic calls E0901" (generic calls build; `ArrayList` = R5, `ref struct` = R4b).
- Open, R4c-shaped: GE.0 scene_graph `Store<Node>.new()` on an unknown type still reports E0901 "explicit type
  arguments are parsed but not checked yet" before E0100 (checker.cpp:3919) -> R4c carry; std `Store<T>` = R5.
- Open, other phases: defer loan (R4a), nested `fails` spelling (spec), `std::io` (R6a), static view arrays,
  `ref struct` (R4b), `&mut` -> `&` reborrow + two-phase borrows (R4a), two `&mut` into one array (GE.1),
  receiver borrows (GE.1 / D-C118), fn pointers (R4d d2), `Uninit` refs (lane B), return-move spelling (lane A).

## Entries

## 2026-11-20 M step 2 (manual ch. 07) defer holds its loan to block exit
- Hurt: a deferred call's `&mut` argument is borrowed from the `defer` line until the block ends, so a second
  `defer` on the same place (or a later field write) is E0202:
  `defer bump(&mut counter); defer bump(&mut counter);` -> `E0202: access conflicts with exclusive loan at 13:16`
- Workaround: one `defer` calling a helper that does both steps; no writes to the place after the `defer`.
- Proposal: borrow the deferred arguments at block exit (when the call runs), not at the `defer` statement
  (Zig / Go evaluate-at-defer differs; Crux could snapshot only copy args and re-borrow places at exit).
- Outcome:

## 2026-11-20 M step 2 (manual ch. 09) nested result has no `fails` spelling
- Hurt: `fn inner(): i32 fails A fails B` is E0003 (`expected '{', found 'fails'`); a result inside a result
  needs the internal spelling `Result<i32, A> fails B` (as in `examples/nested-results.cx`), which the manual
  never introduces.
- Workaround: manual shows only one `fails` level; nested cases use `Result<T, E>`.
- Proposal: decide one public spelling (parenthesized `(i32 fails A) fails B`, or document `Result<T, E>` as
  the canonical type name) and amend the spec.
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) no way to read input
- Hurt: a formatter needs its input file, but there is no file, stdin or args API (R6a) and no
  stdout: a Crux program can only return an exit code.
- Workaround: `tests/test_fmt_cx.py` generates one program per corpus file with the source bytes and the
  expected C++ token triples as `u8[N]` / `u32[M]` array literals; result = exit code (10 + mismatch index).
- Proposal: pull a minimal `std::io` (read all stdin to bytes, write bytes to stdout, args) ahead of the
  rest of R6a; it unblocks every tool-shaped dogfood program (fmt, Rhift asset tools).
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) no table of string views
- Hurt: the operator table (`"<<=", ">>=", "::", ...`) cannot be data:
  `let ops: StringView[2] = ["<<=", ">>="];` -> `E0901: arrays of borrowed elements are not implemented`
  (also no `const` arrays of text). C++ uses `static const std::vector<std::string> pairs`.
- Workaround: 30-way `||` chain of `starts(src, at, "<<=".bytes())` calls in `lex::operator`.
- Proposal: allow arrays (and `const` arrays) of `StringView` / `Slice<T>` elements whose loans are all
  static (literals): no borrow tracking needed for `'static` text; general borrowed elements later.
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) cursor must be threaded by hand
- Hurt: the natural lexer is `ref struct Lexer { src: Slice<u8>; at: usize; }` with
  `fn Lexer.next(self: &mut Lexer): Token`; `ref struct` (spec section 6) is not built yet.
- Workaround: pure `lex::next(src, at): Token`; caller passes `t.end` back each call.
- Proposal: land `ref struct` (spec already specifies it) before more S1 slices; every tool / parser
  wants a borrowed cursor.
- Outcome:

## 2026-11-21 S1 slice 2 (fmt-cx lexer) error results without `fails` plumbing
- Hurt: every scan helper (hole -> interpolated -> plain / raw / char, recursive) can fail with a
  code + span; `fails` would need `try` at each call and a catch in `piece`; no `Option` /
  generic `Result<T, E>` yet (R4c), no `min` / `max` helpers.
- Workaround: one `Scan { end, error, from, to }` struct, `error != 0` checks after each call
  (D-C45); hand-written `escape_end` / `char_end` for `std::min`.
- Proposal: generic `Result` + `?`-style propagation for value-returning scanners after R4c;
  `std` integer `min` / `max`.
- Outcome: (R4c review) partly fixed: user generic enums / fns build (c5); std `Result` + `?` + `min` / `max` -> R5.

## 2026-11-21 S1 slice 3 (fmt-cx layout) no `&mut T` -> `&T` at call sites
- Hurt: read-only helpers (`at`, `ended`, `opens`) taking `p: &Layout` cannot be called with the
  `p: &mut Layout` the parser threads (E0102 expected &Layout, found &mut Layout).
- Workaround: every helper takes `&mut Layout`, even pure reads.
- Proposal: implicit shared reborrow of `&mut T` where `&T` is expected (as `SliceMut` -> `Slice`).
- Outcome:

## 2026-11-21 S1 slice 3 (fmt-cx layout) no two-phase borrow for `f(p, p.field)`
- Hurt: `mark(p, p.tok.start, role)` = E0202: the `&mut p` argument loan starts before the later
  argument reads `p.tok`; same for `mark(p, need(src, p, ..), role)`.
- Workaround: `mark_here` / `mark_need` wrappers that hoist the read into a `let` first.
- Proposal: two-phase borrows (`&mut` argument activates at the call) or evaluate plain-value
  arguments before the loan starts.
- Outcome: D1123 (2026-11-29, C++ checker): a `&mut` local / field reborrow argument is reserved until
  the call, so `mark(p, p.tok.start, role)` checks; `mark(p, need(src, p, ..), role)` (a `&mut` use
  in a later argument) stays E0202 as in Rust. Crux checker mirror: lane A carry.

## 2026-11-21 S1 slice 3 (fmt-cx layout) role tables = fixed arrays in one big struct
- Hurt: no `ArrayList` (R5), generic calls E0901: marks / splits / skips are fixed arrays inside
  `Layout` (~170 KB), overflow = `failed` 2; parser state cannot hold the source view (`ref
  struct` not built), so `src` is threaded beside `p` through every function.
- Workaround: capacity consts + `layout::empty()` with `[x; N]` repeat literals; `(src, p)` pairs.
- Proposal: R5 `ArrayList<Mark>`; `ref struct Parser { src: Slice<u8>, .. }`.
- Outcome: (R4c review) generic calls build now (c3 / c4); `ArrayList` -> R5, `ref struct` -> R4b.

## 2026-11-22 GE.0 (pairwise_collision, double_buffer) two `&mut` into one array
- Hurt: `resolve(&mut bodies[i], &mut bodies[j]);` and `step(&b[cur], &mut b[1 - cur]);` ->
  `E0202: access conflicts with exclusive loan` (dynamic indices overlap, spec :327).
- Workaround: copy both out + write back (Copy only); double buffer = two fields + flag, call
  written twice.
- Proposal: GE.1 `get_two_mut(i, j)` (checked), `split_at_mut`, std `swap(&mut a, &mut b)`.
- Outcome:

## 2026-11-22 GE.0 (ecs_two_stores, event_queue) method receiver borrows the whole world
- Hurt: `integrate(world.position_edit(), world.velocity_view(), dt);` and `world.emit(e)` while
  `let body = &mut world.bodies[i];` is live -> E0202; the same code through fields builds.
- Workaround: use the fields directly (`&mut world.positions`, `world.events.push(e)`).
- Proposal: GE.1 store-pair access; D-C118 [L] field-scoped receivers (`self: &mut World.{events}`);
  GE.2 shared queue as the runtime alternative.
- Outcome:

## 2026-11-22 GE.0 (scene_graph) no std `Store<T>` / `Handle<T>`
- Hurt: `var nodes = Store<Node>.new();` -> E0901 "generic type arguments are parsed but not
  checked yet" (reported before E0100 unknown type: misleading first error).
- Workaround: 60-line hand-written generational store for one node type.
- Proposal: std `Store<T>` / `Handle<T>` with R5 collections; unknown-type error first (lane A).
- Outcome: (R4c review) still E0901 first on 0.3.22 tip (checker.cpp:3919) -> R4c carry (r4-foundations.md
  `### c8`); std `Store<T>` -> R5.

## 2026-11-22 GE.0 (callback_registry) no function-pointer types
- Hurt: `systems: fn(&mut World)[4];` -> E0003 expected identifier (spec section 11 fn types).
- Workaround: closed `enum System` + one `match` dispatcher; each new system edits both.
- Proposal: R4d fn pointer types + closures; then check `self.systems[i](self)` is accepted.
- Outcome:

## 2026-11-22 GE.0 (three_borrows) `ref struct` not built
- Hurt: `ref struct Ctx { positions: SliceMut<Vec2>; .. }` -> E0003 + E0204.
- Workaround: three separate parameters, all three field borrows spelled at every call.
- Proposal: build `ref struct` (lane A); GE.3 then measures the one-scope rule (D-C121).
- Outcome:

## 2026-11-22 GE.0 (particle_pool) `Uninit` has no in-place reference
- Hurt: editing a live slot needs `let p = slot.as_mut_ptr(); unsafe { (*p).life -= 1; }`;
  `spawn` is reserved, so `Pool.spawn` had to be renamed.
- Workaround: raw pointer + one SAFETY-commented unsafe block; method named `emit`.
- Proposal: `unsafe fn Uninit.assume_init_mut(self: &mut Self): &mut T` (+ `_ref`), lane B.
- Outcome:

## 2026-11-22 GE.0 (asset_cache, ecs_two_stores) small spelling costs
- Hurt: `return found;` of an `&mut Texture` binding -> E0205 "requires explicit move" (Rust
  reborrows); `fn World.velocities()` beside field `velocities` -> E0101 name collision.
- Workaround: `return move found;`; accessor renamed `velocity_view`.
- Proposal: implicit move of a local reference in `return` (lane A); keep E0101 (one namespace is
  deliberate) unless the user wants Rust-style field/method overlap.
- Outcome:

## 2026-11-23 R5.4a (std ArrayList) no view of non-Copy elements in a signature
- Hurt: `fn ArrayList.as_slice(self: &Self): Slice<T> from self` is E0901 "arrays of result-bearing or
  noncopyable elements are not implemented" for an unbounded `T`; a method cannot bound the owner's `T`.
- Workaround: free fns `collection::as_slice<T: Copy>(&list)` / `as_mut_slice` (D831); `list[i]` for any T.
- Proposal: views (`Slice<T>` / `SliceMut<T>`) of non-Copy elements: reject move-out of `view[i]`, drop the
  old value on `view[i] = v`; then `list.as_slice()` methods. Also: std cannot raise `P0005` (D830).
- Outcome:

## 2026-11-23 R4d d5 dogfood: overview
- Five paper programs (generics-borrowing.md "Paper code" P1-P5) written as `tests/r4_paper/*.cx`, ctest
  `r4-paper` (O0 + O2, stdout checked). All five run; each deviation from the paper is one entry below
  (severity: high = paper design cannot be written, medium = verbose workaround or wrong-looking error,
  low = spelling cost). One compiler bug fixed in the step (entry 19). P1b (IterMut) not written: needs Q9
  `split_first`, not built.
- Feel: closures (`Fn` bounds, `own FnMut`, `new fn [move ..]`, methods as `Fn` values), `fails` / `try`,
  `fmt::Buffer` interpolation, ArrayList and Arena all worked first try once spelled right. The pain is in
  borrowed generics (no `<ref T>`, no re-slicing through `&mut`), non-Copy containers / arrays, and a long
  tail of small spelling costs with errors that do not name the fix.
- Outcome:

## 2026-11-23 R4d d5 (P1) severity high: `<ref T>` / `ref type` not built, no iterator over `&T`
- Hurt: the paper's `count<ref I: Iterator, ..>` and `type Items.Item = &T` cannot be written:
  `fn count<ref I: Iterator>(var it: I): usize { return 0; }` -> `E0003: expected '>', found 'I'`.
- Workaround: items are copies (`Item = T`, `T: Copy`); a borrowing iterator is not possible.
- Proposal: build D122 / D124 (`<ref T>`, `ref type Item;`) before std iterators (R5); spec Q3 spelling.
- Outcome: DF.3a built `<ref T>` (paper `count<ref I: Iterator, ..>` runs); `ref type` = DF.3b; DF.3c
  slice 1: `tests/r4_paper/iterators.cx` is P1 as written (`Item = &T`, re-sliced `rest`).

## 2026-11-23 R4d d5 (P1) severity high: re-slicing a view field through `&mut self` is E0902
- Hurt: the core of a slice iterator:
  `ref struct It { rest: Slice<u32>; }`
  `fn It.skip(self: &mut It) { self.rest = self.rest.slice(1, self.rest.len()); }`
  -> `E0902: storing a borrow through a reference to a ref struct is not supported yet`.
- Workaround: keep the whole slice plus a `pos: usize` index.
- Proposal: D128 same-loan store (the value stored carries only loans the field already had).
- Outcome: DF.2 built (D758, per field position): `self.rest = self.rest.slice(1, self.rest.len())` runs; any
  other loan stored through the reference -> E0204. `SliceMut` move-out + restore left for DF.2b (still E0902).

## 2026-11-23 R4d d5 (P1, P5) severity high: views / arrays of non-Copy elements are E0901
- Hurt: `ref struct Items<T> { rest: Slice<T>; }` -> `E0901: arrays of result-bearing or noncopyable
  elements are not implemented`; same for P5's handler slots `((own FnMut(&Event))?)[8]` (seen before in
  R5.4a ArrayList entry).
- Workaround: `T: Copy` bound on the iterator; handlers in `ArrayList<own FnMut(&Event)>`.
- Proposal: the R5.4a proposal (no move-out of `view[i]`, drop old on store), plus fixed arrays of
  noncopyable elements (per-element drop).
- Outcome: DF.1a fixed arrays of noncopyable / destructor elements built (handler slots work); views = DF.1b.

## 2026-11-23 R4d d5 (P2) severity high: const generic parameters not built
- Hurt: `struct Map<K, V, const N: usize> { used: usize; }` -> `E0901: const generic parameters are not
  checked yet` (c6 still open).
- Workaround: module `const N: usize = 8;` and `Map<K, V>` with one fixed capacity.
- Proposal: build c6 before R4 closes, or move P2's const capacity to the c6 row explicitly.
- Outcome:

## 2026-11-23 R4d d5 (P4) severity high: `linear struct` not built
- Hurt: `linear struct CommandBuffer { raw: u64; }` -> `E0003: expected function or constant declaration`
  (b5 still open); the must-finish rule of the GPU command buffer cannot be stated.
- Workaround: plain struct + `done` flag + destructor that exits 70 when dropped unfinished (run time,
  not the paper's compile-time E0208). `<linear T: Finish>` itself parses and runs with a plain T.
- Proposal: build b5 (D-C213 / E0208) before Rhift; P4 becomes a linear test then.
- Outcome:

## 2026-11-23 R4d d5 (P3) severity medium: integers have no `compare` method
- Hurt: `fn f(a: u32, b: u32): Ordering { return a.compare(&b); }` -> `E0102: type 'u32' has no method
  'compare'`, though `u32` meets `T: Order` and `a.compare(&b).is_lt()` works inside a `T: Order` body
  (a bare `compare` result there is E0901 at instantiation).
- Workaround: a hand-written `fn order(a: u32, b: u32): Ordering` (3 ifs).
- Proposal: compiler-provided `compare` (and `eq`) on every integer / `char` / `bool`, also as a value in
  instances (debt row R4d d5).
- Outcome:

## 2026-11-23 R4d d5 (P1, P2) severity medium: static call on a generic type needs explicit args, error misleads
- Hurt: `Items.over(parts)` (T inferable from `parts: Slice<u32>`) -> `E0110: unknown module alias 'Items'`.
- Workaround: `Items<u32>.over(parts)`, `Map<Key, u32>.empty()`.
- Proposal: infer the type's args from the call (like generic fns, D115); at least say "Items is generic:
  write Items<..>.over" instead of "unknown module alias".
- Outcome:

## 2026-11-23 R4d d5 (P2, P5) severity medium: no borrow of a struct literal
- Hurt: `m.get_mut(&Key { id: k })` / `bus.emit(&Event { code: 1 })` -> `E0106: a borrow requires an
  addressable place`.
- Workaround: `let key = Key { id: k }; m.get_mut(&key)`.
- Proposal: a temporary for `&Literal { .. }` living to the end of the full expression (Rust / C++ rule).
- Outcome:

## 2026-11-23 R4d d5 (P2) severity medium: `[null; N]` of a generic optional needs `T: Copy`
- Hurt: `struct M<K> { keys: (K?)[4]; }` `fn M.empty(): M<K> { return { keys: [null; 4] }; }` ->
  `E0102: a repeat literal requires a copyable element type` (paper Q6 default "allow" not built).
- Workaround: `K: Copy` and `V: Copy` bounds on the map (any non-Copy key / value now impossible).
- Proposal: Q6: `[null; N]` (any constant `null`) allowed for any `T?`.
- Outcome: fixed in DF.1a (`[null; N]` for any optional element).

## 2026-11-23 R4d d5 (P3) severity medium: a generic call does not coerce `&mut arr` to `SliceMut<T>`
- Hurt: `fn s<T: Copy>(v: SliceMut<T>) {}` `var w: u32[3] = [3, 1, 2]; s(&mut w);` -> `E0102: argument 1
  of 's' is &mut u32[3], which does not fit SliceMut<T>` (a non-generic `SliceMut<u32>` param accepts it).
- Workaround: `let view: SliceMut<u32> = &mut w; s(view);`.
- Proposal: unify `&mut X[N]` with `SliceMut<T>` (and `&X[N]` with `Slice<T>`) in `generic_call`.
- Outcome:

## 2026-11-23 R4d d5 (P5) severity medium: calling an `own FnMut` held in a container
- Hurt: `self.handlers[i](e)` -> `E0104: an exclusive borrow requires a mutable place`;
  `let h = &mut self.handlers[i]; h(e);` -> `E0102: binding 'h' is not callable`.
- Workaround: `(*h)(e)`.
- Proposal: auto-deref a `&mut own FnMut` / `&own Fn` callee; an `IndexMut` place as an FnMut callee.
- Outcome:

## 2026-11-23 R4d d5 (P5) severity low: fn pointer type over a generic parameter
- Hurt: `fn wrap<T>(state: T, apply: fn(&mut T, &Event)): own FnMut(&Event)` -> `E0901: function pointer
  types over generic parameters are not implemented`.
- Workaround: `F: Fn(&mut T, &Event)` bound (a method `Counter.record` still passes as the argument).
- Proposal: fn pointers over type parameters (substituted per instance).
- Outcome:

## 2026-11-23 R4d d5 (P5) severity low: `own Fn..` not spellable as an expression type argument
- Hurt: `ArrayList<own FnMut(&Event)>.new()` -> `E0003: expected identifier`.
- Workaround: `ArrayList.new()` where the expected type is known (struct literal field).
- Proposal: accept the full type grammar in expression type arguments.
- Outcome:

## 2026-11-23 R4d d5 (P1) severity low: `&&T` lexes as `&&`; `& &T` then E0902
- Hurt: `fn(x: &&u32): bool => **x > 3` -> `E0003: expected identifier`; `& &u32` -> `E0902: references to
  reference-containing storage are not yet supported`.
- Workaround: a Copy item type, so the bound takes `&I.Item` = `&u32`.
- Proposal: split `&&` in type position (Rust does); references to references.
- Outcome: `&&T` fixed `ac2e076f` (fric-fix): the parser splits `&&` in type position; `& &T` already worked since DF.3b slice 3 (test_double_ampersand_reference_types).

## 2026-11-23 R4d d5 (all) severity low: a `Result` has no methods
- Hurt: `if (report(&mut out).is_err()) { .. }` -> `E0102: type 'Result<void,FormatOverflow>' has no
  methods`; counting failures needs a 4-line `match { ok() => 0, err(e) => 1, }`.
- Workaround: `match` (or `discard` when the error is irrelevant).
- Proposal: `is_ok()` / `is_err()` on results (compiler-known like `?? `), or an `is ok` test.
- Outcome:

## 2026-11-23 R4d d5 (P1) severity low: generic-type methods inherit `<T>` silently
- Hurt: `fn Items.over<T>(items: Slice<T>): Items<T>` -> `E0101: duplicate type parameter 'T'` (paper Q2
  spelling); the cheat sheet had no generic-type method example.
- Workaround: `fn Items.over(items: Slice<T>)`: the owner's parameters (and bounds) are in scope. Good
  news for Q2: no bound repetition per method.
- Proposal: note "methods of `S<T>` already have `T`" on E0101; cheat sheet row added (this step).
- Outcome:

## 2026-11-23 R4d d5 (P5) severity low: optional-then-array suffix needs parens
- Hurt: `(own FnMut(&Event))?[8]` -> `E0003: parenthesize an optional before applying a pointer or array
  suffix`: `((own FnMut(&Event))?)[8]`.
- Workaround: the extra parens (then E0901 anyway, entry above).
- Proposal: keep (the note names the fix); revisit if common.
- Outcome:

## 2026-11-23 R4d d5 (P1) severity medium, FIXED: a bound naming an earlier parameter's associated type
- Hurt: `fn count<I: Iterator, F: Fn(&I.Item): bool>(..)` -> `E0003: module-qualified types use '::', not
  '.'` (parser registered the parameter names only after the whole list).
- Workaround: none needed: fixed in this step (src/parser.cpp `generic_params`, test
  `test_bound_names_earlier_param_item`).
- Outcome: fixed (R4d d5).

## 2026-11-23 R4d d5 (P2, P4) severity low, seen again: `move` on local references, `&mut` -> `&`
- Hurt: `if let v = &mut self.values[i] { return v; }` -> E0205 (needs `return move v;`, GE.0 entry);
  `frame(&mut queue, mesh)` with `mesh: &mut Mesh` from `Arena.create` -> `E0102: expected &Mesh, found
  &mut Mesh` (R4a reborrow entry).
- Workaround: `return move v;`, `&*mesh`.
- Proposal: as in the earlier entries (implicit move of a returned local reference; `&mut` -> `&` at calls).
- Outcome:

## 2026-11-23 R4d d5 (P4) severity low: mutating a by-value `self` gives no `var` hint
- Hurt: `fn C.a(self: C): i32 { self.done = true; return 1; }` -> `E0104: cannot assign through an
  immutable place`; the fix (`var self: C`) is not named, and the cheat sheet did not show `var` params.
- Workaround: `fn CommandBuffer.finish(var self: CommandBuffer, ..)` (works).
- Proposal: E0104 note "declare the parameter `var self: C`"; cheat sheet line added (this step).
- Outcome:

## 2026-11-23 R4d d5 (P4) severity low: `crux fmt` explodes a trailing closure argument
- Hurt: `record(&mut cb, fn(p: &mut Pass) { p.draw(mesh); });` is reformatted to six lines (one per
  argument, closure body indented twice); callback-heavy code (Rhift record / Ptah handlers) doubles in
  height.
- Workaround: accepted the formatter output (tests/r4_paper/command_buffer.cx).
- Proposal: hug a last block-closure argument (`record(&mut cb, fn(p: &mut Pass) {` .. `});`), like
  rustfmt / gofmt / zig fmt.
- Outcome:

## 2026-11-23 S1 slice 8 (fmt-cx CLI) severity medium: block arms in value-producing `match`
- Hurt: `let x = match fs::read_dir(p) { ok(l) => move l, err(e) => { report; return err(..); } };`
  is E0901 "block arms in value-producing match expressions are not implemented". Every fallible
  std call that needs a reported error turns into a statement `match` + flag / early return
  (tools/fmt-cx/main.cx `absolute`, `read_all`, `walk`).
- Workaround: statement `match` with `return` in the `ok` arm, error path after it.
- Proposal: block arms yielding a value (Rust), or `try .. else |e| { .. }` style catch.
- Outcome:

## 2026-11-23 S1 slice 8 (fmt-cx CLI) severity low: no `if` expression, no composite `const`
- Hurt: `bit = if (indent) 1 else 2;` is E0003; `const help: StringView = "..";` is E0901
  (composite constants). Both are routine in CLI code.
- Workaround: `var` + `if` statement; `fn help_text(): StringView { return ".."; }`.
- Proposal: `if (c) a else b` expressions; `StringView` constants from literals.
- Outcome:

## 2026-11-23 S1 slice 8 (fmt-cx CLI) severity low: `main fails E` exit code fixed at 1
- Hurt: a tool with exit 1 = "needs formatting" and 2 = error cannot let errors reach `main`
  (`error: ..` + exit 1 collides with the check result).
- Workaround: `main(): i32 fails io::Error` calls `run(): i32 fails Stop` and maps errors to 2.
- Proposal: an `exit_code(self)` hook on E (like `description`), or `process::exit` docs.
- Outcome:

## 2026-11-23 S1 slice 8 (fmt-cx CLI) severity low: byte-slice helpers + sort missing
- Hurt: comparing an `OsString` argument with `"--check"` needs a hand `same(a, b)` loop (no
  `Slice<u8>` `==` / `starts_with` / `ends_with`); sorting `read_dir` entries needs a hand
  insertion sort (std has no `slice::sort`); no TOML reader for `crux-fmt.toml` (hand subset).
- Workaround: helpers in tools/fmt-cx/main.cx (`same`, `before`, `is_source`, `parse_config`).
- Proposal: `slice::equal` / `starts_with` / `ends_with`, `slice::sort_by`, later `std::toml`.
- Outcome:

## 2026-11-23 S1 slice 8 (fmt-cx CLI) severity low: temporaries and `StringView` holes
- Hurt: `at.view().parent()` in `if let` is E0204 (retained reference borrows a temporary);
  `$"{s.view()}"` for a `String` is E0902 (D557 view from a borrowed input); `std::ffi::OsString`
  in a type position is E0110 (needs an import).
- Workaround: bind `let here = at.view();` first; `{s}` (a `String` hole works); `import
  std::ffi::OsString;`.
- Proposal: temporary lifetime extension in `if let`; E0902 note "use `{s}`".
- Outcome:

## 2026-11-24 DF.3b slice 5 severity medium: no bound for a closure that owns its captures
- Hurt: with `Fn..` implying `ref` (D766), `fn wrap<T, F: Fn(&mut T, &Event)>(state: T, apply: F):
  own FnMut(&Event) { return new fn [move state, move apply](..) {..}; }` is E0207 (F may borrow;
  the old accept let a borrowing closure escape into the box). `fn(&mut T, ..)` pointers over a
  type parameter are E0901, so the generic form has no spelling (tests/r4_paper/event_bus.cx).
- Workaround: `wrap` takes a concrete `fn(&mut Counter, &Event)` pointer.
- Proposal: an owning closure bound (`F: own Fn(..)` / no-`ref` opt-out, Rust `'static`) checked per
  instance; fn pointer types over type parameters.
- Outcome:

## 2026-11-24 S1.9b std cannot add methods to built-in types
- Hurt: `fn u8.is_ascii_digit(self: Self)` / `fn StringView.starts_with(self: &Self, ..)` in std are
  E0100 "unknown type 'Self'"; `impl I for u8 { .. }` is E0701 legacy syntax. Rust parity names
  (`b.is_ascii_digit()`, `text.starts_with("x")`, `xs.starts_with(ys)`) cannot be written.
- Workaround: free functions `ascii::is_digit(b)`, `string::starts_with(text, p)`,
  `slice::starts_with(xs, ys)` (D-C284, crux-fmt-s1.md), like `collection::equal` (D835).
- Proposal: R5c.1 sealed std methods on built-in types (`u8`, `StringView`, `Slice<T>`), then flip.
- Outcome:

## 2026-11-24 L1 slice 4 severity low: no `StringView == StringView`

- Context: testing text slices (`s[1..3]` against `"\u{e9}"`).
- Repro: `fn f(a: StringView): bool { return a == "x"; }` -> E0102 "operator requires numeric operands".
- Workaround: `String.from(a) == b` (allocates) in tests/test_compiler.py `test_l1_string_view_slicing`.
- Proposal: compiler-known `==` / `!=` on `StringView` (byte equality, like `String.Eq<StringView>`);
  ROADMAP L1 carry row.
- Outcome:

## 2026-11-24 S1.9b StringView carries no loans
- Hurt: `string::split` as a `ref struct Split impl iter::Iterator` (Item `StringView`) can not be
  written: `fn split(text: StringView, sep: StringView): Split from text, sep` is E0204 "'from'
  must name a borrowed input"; without `from` E0204 "a returned borrow requires a borrowed input";
  a plain struct holding `StringView` is E0204 "borrowed references can only be stored in ref
  struct fields"; `StringView.from_utf8_unchecked(slice)` returned from `next` is E0902 (D557
  transient view). Same wall for fmt-cx text: a validated `StringView` of file bytes can only be
  passed straight into a call, never bound.
- Workaround: none taken; split not shipped, fmt-cx keeps `Slice<u8>` text (D-C285).
- Proposal: ROADMAP "StringView to std source" (`ref struct StringView { bytes: Slice<u8> }`, real
  loans), then S1.9b slice 3.
- Outcome: roadmap. Slice 1 (D776) gives StringView real loans: bind / return views, `from text`,
  ref struct fields, `&mut StringView`; std source move = slices 2-3.

## 2026-11-24 L1 slice 5 severity medium: no integer bound for generic bodies

- Context: giving `std::ops::Range<T>` a `next()` so a range is a std::iter::Iterator.
- Repro: `struct R<T: Copy> { start: T; end: T; } fn R.next(self: &mut R<T>): T? { if (self.start <
  self.end) { let v = self.start; self.start += 1; return v; } return null; }` -> E0102 "operator
  '<' needs T to implement ops::Order"; `+= 1` needs a `T` one as well.
- Workaround: `for (i in r)` over a Range is a compiler counting loop (D-C268); Range has no `next()`,
  so it cannot be passed where a generic `I: Iterator` is expected.
- Proposal: a std integer bound (`T: num::Integer` with `Order` + `Add` + `T.one()`, or a
  compiler-known `Integer` marker) and then `Range.next()`; ROADMAP L1 carry row.
- Outcome:

## 2026-11-24 R5.10a severity medium: no generic interface methods

- Context: `std::hash::Hash` (Rust: `fn hash<H: Hasher>(&self, state: &mut H)`).
- Repro: `interface H { fn hash<S: Sink>(self: &Self, s: &mut S); }` -> E0901 "generic declarations
  are parsed but not checked yet" (inherent `fn T.m<U>` works since c3 slice 3, interface members do not).
- Workaround: `Hash.hash` takes the concrete `&mut SipHash13`; any other hasher (a counting hasher for
  the R5d.5 P2 bar, FxHash-style fast hashers) cannot be plugged into `T: Hash` types.
- Proposal: generic interface methods (monomorphized per conformance + hasher), then
  `fn hash<H: Hasher>`; ROADMAP R5.10 carry row.
- Outcome:

## 2026-11-24 R5.10a severity medium: no bit-reinterpreting integer cast

- Context: hashing `i32` as its two's-complement bytes.
- Repro: `let a: i32 = -1; let b = a as u32;` -> P0004 "conversion out of range" (checked `as`).
- Workaround: `std::hash` private `twos(v: i64, width)` lifts a negative value by 2^63, converts, ORs
  the sign bit back and masks (a branch on every signed hash).
- Proposal: a std / compiler-known same-width reinterpret (Rust `i32::cast_unsigned` /
  `to_bits`-style, Zig `@bitCast`), e.g. `v.cast_unsigned()` with R5c.1 sealed methods; ROADMAP row.
- Outcome: `float-fmt` (2026-11-29, D1112): std::math `x.cast_unsigned()` / `x.cast_signed()` on every
  same-width pair + `f32` / `f64` `to_bits` / `from_bits` (string-format.md `## R5.9b`).

## 2026-11-24 R5.10a severity low: std cannot conform `StringView` / `Slice<u8>` to an interface

- Context: `StringView impl Hash;` / `Slice<u8> impl Hash;` in `std::hash`.
- Repro: `StringView impl H;` -> E0901 "impls for this kind of type are not implemented";
  `Slice<u8> impl H;` -> E0901 "a conformance statement for a compound type is not implemented".
- Workaround: `SipHash13.write_str(text)` / `write(bytes)`; a struct holding text feeds it by hand.
- Proposal: R5c.1 sealed std conformances on built-in compound types (with D-R5c.10 sealed methods).
- Outcome:

## 2026-11-24 R5.10a severity medium: `*p as u64` parses as `*(p as u64)`

- Context: `fn u32.hash(self: &u32, ..) { state.put(*self as u64); }`.
- Repro: `fn f(p: &u32): u64 { return *p as u64; }` -> E0102 "'as' requires numeric types" (Rust / C:
  unary `*` binds tighter than the cast).
- Workaround: `(*self) as u64` everywhere in `std::hash`.
- Proposal: unary operators bind tighter than `as` (parser precedence table); ROADMAP row.
- Outcome: fixed `e61e39b7` (fric-fix): prefix operands parse at the postfix level, spec 20 grammar; tree-sitter too (test_prefix_operators_bind_tighter_than_as).

## 2026-11-24 DF.3c severity high: std cannot split one `SliceMut` into two exclusive parts
- Hurt: `slice::split_first_mut` (P1b IterMut, Q9) has no expressible body, safe or `unsafe`:
  `let rest = SliceMut.from_raw_parts_mut(view, p.add(1), n - 1);`
  `let one = SliceMut.from_raw_parts_mut(view, p, 1);` -> E0202 (second anchor read vs the first view);
  `&mut *p` borrows the pointer local (returned -> E0204); `memory::transmute<&mut T>(p)` -> E0902.
- Workaround: none; DF.3c slice 1 ships only the shared `split_first` / `split_at`; P1b stays unwritten.
- Proposal: compiler-known `split_first_mut` / `split_at_mut` (Q9 original) or an unsafe split-anchor
  primitive (dogfood-fixes.md `### DF.3c` Left); ROADMAP DF.3c slice 2.
- Outcome: DF.3c slice 2 (D772): unsafe split anchor `SliceMut.from_raw_parts_split`; `split_first_mut` /
  `split_at_mut` in std.

## 2026-11-24 DF.3c slice 2 severity low: no field of a noncopyable call result
- Hurt: `return slice::split_at_mut<u32>(v, 1).right;` -> E0902 "noncopyable fields/payloads require
  move; partial moves are not implemented" (Rust: `v.split_at_mut(1).1`).
- Workaround: `let s = slice::split_at_mut<u32>(v, 1); return move s.right;` (tests + manual 11 say so).
- Proposal: a field of an rvalue struct moves out (the rest of the temporary drops); ROADMAP row.
- Outcome:

## 2026-11-24 R5.10b severity high: generic `T fails E` result is an internal error

- Context: `Map.try_insert(..): V? fails AllocError` (Rust `try_insert` returning the old value).
- Repro (`cruxc check`):
  `module main; enum E { a } fn f<V>(v: V): V fails E { return ok(move v); }`
  `fn main(): i32 { match f<i32>(7) { ok(o) => {}, err(e) => {}, } return 42; }`
  -> E9000 "invalid map<K, T> key": `Checker::substitute` rebuilds `Result<i32, E>` without
  registering its result shape, then `check_match` looks it up (`program.enumerations->at`). A
  `void` / concrete success type works.
- Workaround: `Map.try_insert` returns `fails AllocError` only (old value dropped); no
  `try_get_or_insert`; fallible callers `try m.try_reserve(1)` then `insert` / `get_or_insert`.
- Proposal: register substituted result shapes (the `resolve_type` Result path) in `substitute`;
  ROADMAP R5.10 carry row.
- Outcome: already fixed on main (`73d43a3b`, generic-body result shapes); explicit `f<i32>` form pinned by test_explicit_result_shape (`2341ab93`).

## 2026-11-24 R5.10b severity medium: `char` has no `ops::Eq`

- Context: `Map<char, i32>` (count characters).
- Repro: `import std::collection::Map; fn main() { var m = Map<char, i32>.new(); }` -> E0414 "type
  char does not implement Eq" (`==` on `char` works; integers and `bool` satisfy the bound).
- Workaround: manual example keys on `u8` bytes.
- Proposal: `char` (and the other built-ins with `==`) conform to `ops::Eq` like the integers;
  ROADMAP R5.10 carry row.
- Outcome:

## 2026-11-24 R5.10c severity medium: no `Clone` interface for owned set operations

- Context: Rust `&a | &b` / `HashSet::union(..).cloned().collect()` (an owned union / intersection set).
- Hurt: a generic `Set<T>` cannot copy a `T` out of a borrowed set: std has no `Clone` (or `Copy`)
  interface to bound on, so `fn Set.union(self: &Self, other: &Set<T>): Set<T>` cannot be written.
- Workaround: borrowing `intersection` / `difference` iterators (`&T` items) + `is_subset` /
  `is_disjoint`; callers with copyable values build the owned set with a `for` + `insert(*v)`.
- Proposal: std `Clone` interface (explicit `.clone()`, rule 7) with built-in conformances; then owned
  set ops + a `union` iterator; ROADMAP R5.10 carry row.
- Outcome:

## 2026-11-24 DF.3b slice 9 severity medium: an optional result hint infers a generic `T` as the payload

- Context: `fn Holder.take(self: &mut Holder): It? from self.it { return memory::replace(&mut self.it, null); }`.
- Repro (old compiler too, plain `T`): `struct P<U> { v: U?; } fn P.take(self: &mut Self): U? { return
  memory::replace(&mut self.v, null); }` -> E0102 "expected &mut U, found &mut U?"; with `replace<U?>` the
  return (or `let r: U? = ..`, `keep = ..` into an optional) is E0102 "expected U, found U?". Also
  `fn put<U>(slot: &mut U?)` called with `&mut o` (`o: u32?`) is E0102 "does not fit &mut U?".
- Workaround: bind without a hint first: `let old = memory::replace(&mut self.it, null); return move old;`.
- Proposal: the implicit optional wrap of a hint (`T` into `T?`) must not unify a generic result with the
  payload when the call itself can produce `T?`; infer `U` from `u32?` against `U?`. ROADMAP DF.3f.
- Outcome:

## 2026-11-24 R5.10b s2 severity medium: spec bit intrinsics (`trailing_zeros`, `from_le`) missing

- Context: `Map` SWAR group probe (D963) needs the lowest match byte of a `u64` group word (Rust
  `trailing_zeros() / 8`) and a little-endian load (`u64::from_le`).
- Repro (`cruxc check`): `module main; fn main(): i32 { let x: u64 = 8; return x.trailing_zeros() as i32; }`
  -> E0102 "type 'u64' has no method 'trailing_zeros'"; `u64.from_le(x)` -> E0110. Spec section 5
  item 6 lists both.
- Workaround: `hash_map.cx` `lowest` isolates the low bit and multiplies by `0x0001020304050607`
  (byte index lands in the top byte); `load_group` reads the word natively (x86-64 / AArch64 are
  little-endian).
- Proposal: ROADMAP H7.1 (bit intrinsics + endian methods); then `lowest` = `trailing_zeros() / 8`
  and `load_group` = `from_le`.
- Outcome:

## 2026-11-24 R5.10b s2 severity high: by-value ref struct cannot return its `&mut` loan

- Context: Rust `map.entry(k).or_insert(v)` consumes the entry and returns `&'a mut V`.
- Repro (`cruxc check`): `module main; ref struct H { p: &mut i32; }`
  `fn H.get(self: H): &mut i32 from self.p { return self.p; }` -> E0204 "a mutable returned borrow
  requires an exclusive input" (checker.cpp: `contains_mutable_borrow` of the by-value ref struct
  parameter is false at signature time; the `from self.p` field check itself passes).
- Workaround: `Entry` methods take `self: &mut Self` and return `from self.map`; `Entry.and_modify`
  returns nothing (`&mut Entry` result = E0902 "returning a reference to a ref struct"), so the
  Rust chain `.and_modify(f).or_insert(v)` is two statements on a `var e = m.entry(k)`.
- Proposal: count a by-value ref struct parameter with a `&mut` field as an exclusive input
  (lane A, DF.3c); then by-value `or_insert` + chaining `and_modify`. ROADMAP R5.10 carry row.
- Update (r5c-1, D774, D-C293): `from self.map` became a disjoint split at the caller (two live
  results of one entry = one slot twice), so the results now borrow the entry (`from self`).
  Cost: `let v = m.entry(k).or_insert(0);` kept past its statement is E0204 (temporary receiver);
  workaround `var e = m.entry(k); let v = e.or_insert(0);`. The proposal above removes it.
- Outcome:

## 2026-11-24 R5.10b s2 severity medium: `for` over a non-Copy iterator value

- Context: `for (v in m.values_mut()) { *v += 1; }` (Rust `for v in m.values_mut()`).
- Repro: `module main; import std::collection::Map; fn main(): i32 { var m = Map<u32, i32>.new();`
  `for (v in m.values_mut()) { *v += 1; } return 42; }` -> E0205 "an existing noncopyable value
  requires explicit move" on the call (an rvalue); `Keys` (Copy) works.
- Workaround: `var vs = m.values_mut(); for (v in move vs) { .. }` or `while let`.
- Proposal: L1 `for` lowering moves an rvalue iterable without `move`; ROADMAP R5.10 carry row.
- Outcome:

## 2026-11-24 R5.10b s2 severity medium: reading the shared field of an `iter_mut` item

- Context: `for (kv in m.iter_mut()) { *kv.value += *kv.key; }` (Rust `for (k, v) in m.iter_mut()`).
- Repro: `var it = m.iter_mut(); while let kv = it.next() { let k = *kv.key; *kv.value += k; }`
  on a `Map<u32, u32>` -> E0202 "access may conflict: exclusive loan live on a path through" the
  `it.next()` call: `KeyValueMut { key: &K, value: &mut V }` carries one exclusive loan, and a read
  through its shared `key` field counts as a conflicting access.
- Workaround: none for key-dependent updates inside `iter_mut`; `retain(fn(k, v) ..)` sees both;
  else `get_mut` per key.
- Proposal: per-field loans for ref struct items (lane A, DF.3c); ROADMAP R5.10 carry row.
- Outcome: feature, not a quick fix (fric-fix triage 2026-11-28). Reduced: `fn get(m: &mut M): KV from m`
  then `let k = *kv.key;` is E0202: the `from m` result takes a shared loan (key) and an exclusive loan
  (value) on the same projected path, so the key read conflicts with its sibling. Letting siblings permit
  each other breaks the permits-closure invariant (I7 crosscheck); needs per-field result paths (DF.3c).

## 2026-11-24 R5.10b s3 severity medium: no bound on an iterator's `Item` type

- Context: Rust `map.extend(iter)` takes `IntoIterator<Item = (K, V)>`; `Map.extend` wants any
  iterator of `KeyValue<K, V>`.
- Repro (`cruxc check`): `fn fill<T, I: iter::Iterator>(list: &mut ArrayList<T>, var items: I) {
  if let x = items.next() { list.push(move x); } }` -> E0102 "expected T, found I.Item"; there is no
  spelling for `I.Item = T` in a bound.
- Workaround: `Map.extend(other: Map<K, V>)` / `Set.extend(other: Set<T>)` take a whole collection
  (D-C291).
- Proposal: associated-type equality in bounds (`I: Iterator<Item = T>` shape); ROADMAP R5.10 carry.
- Outcome:

## 2026-11-24 R5.10b s3 severity low: one C symbol cannot be declared twice; no std clock

- Context: the bench twin needs a monotonic clock; std has none, and `std::sys::windows` declares
  `QueryPerformanceCounter` privately.
- Repro: `module main; extern C fn QueryPerformanceCounter(c: i64*): c_int; fn main(): i32 {
  var t: i64 = 0; unsafe { QueryPerformanceCounter(&raw mut t); } return 0; }` + any std import that
  loads `std::sys::windows` -> E0611 "duplicate C symbol 'QueryPerformanceCounter'".
- Workaround: `GetSystemTimePreciseAsFileTime` (100 ns ticks), each row times a whole phase.
- Proposal: identical redeclarations of one C symbol are allowed (same signature), and a std clock
  (`std::time::Instant`); ROADMAP R5.10 carry.
- Outcome:

## 2026-11-24 R5c.1 slice a severity medium: sealed view methods need a view, not an array

- Context: `fn Slice.is_empty` / `first` / `last`, `fn SliceMut.reverse` / `swap` answer a
  `Slice<T>` / `SliceMut<T>` receiver only.
- Repro: `module main; import std::slice; fn main(): i32 { let xs: u32[2] = [1, 2];
  if (xs.is_empty()) { return 1; } return 0; }` -> E0102 "type 'u32[2]' has no methods".
- Workaround: `let s: Slice<u32> = &xs; s.is_empty()` (or `xs[0..2]`).
- Proposal: a sized-array receiver auto-views (`&xs` / `&mut xs` by the method's owner) for sealed
  view methods, like Rust's unsized coercion; ROADMAP R5c.1 slice 2.
- Outcome: fixed R5c.1 slice 2: `xs.is_empty()` / `xs.reverse()` on `u32[N]` borrow the array
  (`&` / `&mut` by the method's owner) and view it.

## 2026-11-24 R8.1 severity medium: std buffers cannot cross threads

- Context: `thread::start` takes `Transfer` captures / results; `String`, `Path`, `ArrayList<T>`,
  `Map` are not `Transfer` (D860: `AllocRef` may hold a non-atomic `Shared` allocator count).
- Repro: `fn t<T: Transfer>(x: T) {} fn main() { t(String.new()); }` -> E0863 naming
  `ArrayList<u8>.ptr: u8*` (no opt-in any more).
- Workaround: pass scalars / plain structs to threads; build strings on the child thread.
- Proposal: `AllocRef.shared` over an atomic count (after `AtomicShared`, R8.6), AllocRef both,
  restore the ArrayList opt-ins; ROADMAP R8 D860 carry row.
- Outcome: fixed R8 carries: `AllocRef.shared` takes `AtomicShared<A: Share + Transfer>`, AllocRef
  both, ArrayList opt-ins back (String / Path / ... both; memory-model.md D860).

## 2026-11-24 R8.1 slice 2 severity high: generic `R fails E` with R inferred crashed (fixed)

- Context: `thread::Builder.start<R, F>(..): JoinHandle<R> fails io::Error`; a `match` on the call.
- Repro: `fn run<R>(f: R): R fails i32 { return ok(move f); } fn main(): i32 { return match run(42)
  { ok(v) => v, err(e) => 1, }; }` -> E9000 "invalid map<K, T> key" (checker, then lowering in
  instances).
- Workaround: none needed; fixed in the slice (result shape made on demand, `test_inferred_result_shape`).
- Proposal: done.
- Outcome: fixed R8.1 slice 2.

## 2026-11-24 R8.1 slice 2 severity medium: optional-pointer out-param to C; method on a call result

- Context: `GetThreadDescription(thread, PWSTR*)` in std::sys::windows.
- Repro: `extern C fn GetThreadDescription(t: c_size, name: ((const u16*)?)*): i32;` called with
  `&raw mut found` (`found: (const u16*)? = null`) leaves `found` null after the OS stored a pointer;
  `memory::transmute<P>(x).add(i)` -> E0102 "type 'const u16*' has no methods" (a local first works).
- Workaround: `c_size*` out-param + `memory::transmute<ConstU16Ptr>` into a local.
- Proposal: spec the `T*?` C layout (null niche) or reject `T*?*` in extern signatures (E06xx);
  pointer methods on any pointer-typed expression. ROADMAP R8 carry row.
- Outcome: H4.2c (D889) specs the layout: `T*?` is one null-niche word everywhere, so `((const u16*)?)*` is C's `PCWSTR*` (pointer methods on expressions: R8 carry row). R8 carries: a generic call result named by an
  explicit argument (`transmute<P>(x)`) takes pointer methods (`test_pointer_method_on_transmute_result`);
  std::sys::windows drops the `c_size*` workaround for `((const u16*)?)*`.

## 2026-11-24 R8.1 slice 2 severity medium: a closure cannot capture a match-arm binding

- Context: manual 23 Builder example joins the handle from a `match` arm on another thread.
- Repro: `match r { ok(h) => { let j = thread::start(fn [move h](): bool { return (move h).join(); });
  }, err(e) => {}, }` -> E0100 "closure capture 'h' names no enclosing parameter or local".
- Workaround: pass the binding to a helper fn that captures its parameter.
- Proposal: pattern bindings (match arms, `if let`) are locals for capture lists; ROADMAP R8 carry row.
- Outcome: fixed R8 carries: arm / `if let` pattern bindings are capturable locals in guard + body
  (`test_closure_captures_pattern_binding`).

## 2026-11-24 H4.2b `Atomic<T*?>` not available
- Hurt: an atomic optional pointer (lock-free stack head, lazily published object) is E0860:
  `let head = Atomic<Node*?>.new(null);` -> "an optional pointer is two words".
- Workaround: `Atomic<Node*>` with `null` as the empty value (raw pointers may be null), test `== null`.
- Proposal: null-niche storage layout for `T*?` (one word, like the C boundary already does) ->
  `Atomic<T*?>` (D866); ROADMAP H4 row "T*? null-niche layout".
- Outcome: H4.2c (D889): `Atomic<Node*?>.new(null)` works (pointer table, C `_Atomic(T *)`).

## 2026-11-28 P3.0 (compiler/ skeleton) [P3-F1, feature] no `?? return` early exit on an optional
- Hurt: unwrapping an optional argument at the C seam needs a block per value:
  `let h = host ?? return null;` is rejected.
- Workaround: `if let h = host { ... } return null;` (body nested one level).
- Proposal: `??` accepts a diverging right side (`return` / `break` / `panic`), like Rust `let-else`.
- Outcome:

## 2026-11-28 P3.0 (compiler/ skeleton) [P3-F2, blocker] `let s = &mut *p;` then passing `s` is E0202
- Hurt: reborrowing a raw session pointer into a named `&mut` local and passing it on is E0202; the inline
  `handle_new(&mut *p)` spelling works.
- Workaround: write `&mut *p` at every call site inside the `unsafe` block.
- Proposal: a `&mut` local from a raw-pointer deref is an ordinary reborrow (loan ends at last use).
- Outcome: fixed `4f4c762d` (fric-fix): a reborrow through the raw-pointer anchor loan is mutable per the reference type (test_raw_pointer_reborrow_named_local_passed_on).

## 2026-11-28 P3.0 (compiler/ skeleton) [P3-F3, feature] no owned value <-> raw pointer conversion
- Hurt: an opaque C handle (`CxfSession*`) owning a Crux value has no `Box::into_raw` / `from_raw` spelling;
  the session is boxed with `memory::alloc` + a write and freed by hand.
- Workaround: `memory::alloc` + `write` in `cxf_open`; `read` + `discard move` + `memory::free` in `cxf_close`.
- Proposal: std `into_raw(own T): T*` + `unsafe from_raw(T*): own T` pair.
- Outcome:

## 2026-11-28 P3.0 (compiler/ skeleton) [P3-F4, feature] `c struct` fields private by default
- Hurt: a `pub c struct` (C layout, emitted into the header) still needs `pub` on every field before another
  module can read it (E0111), though C sees every field anyway.
- Workaround: `pub` on each field.
- Proposal: `c struct` fields default public (C layout = no encapsulation), or the E0111 hint names the rule.
- Outcome:

## 2026-11-28 P3.1 (compiler/ lexer) [P3-F5, feature] no empty `Slice<T>` value
- Hurt: `cxf_lex` with a null skip pointer must pass an empty `Slice<u32>` to `lex::lex`; std has no
  `Slice.empty()` and no `[]` slice literal.
- Workaround: `let none: u32[1] = [0];` then `none[0..0]` (compiler/src/lib.cx cxf_lex).
- Proposal: `Slice<T>.empty()` (or `[]` coercing to `Slice<T>`).
- Outcome:

## 2026-11-28 P3.2-1 (compiler/ parser) `v.push(v[i])` is E0202
- Kind: feature
- Hurt: copying an element of a list onto its own end (`v.push(v[i])`, arena child copies) borrows `v`
  mutably and shared at once (E0202), though `v[i]` is a `u32` copy read before the call.
- Workaround: `let x = v[i]; v.push(x);` (compiler/src/syntax/ast.cx, `FRICTION(P3.2-1)`).
- Proposal: evaluate Copy-typed arguments before the `&mut self` receiver borrow (two-phase borrows).
- Outcome: open. D1123 covers `&mut` reborrow arguments only; an autoref receiver (`v.push(..)`)
  keeps D129 (hardening-debt `## if expression`).

## 2026-11-28 P3.2-2 (compiler/ parser) `&mut` field of a ref struct needs explicit deref
- Kind: feature
- Hurt: `G { a: &mut Ast }`: every arena call is `(*g.a).add(..)`; `g.a.add(..)` does not auto-deref.
- Workaround: `(*g.a)` at ~200 sites (compiler/src/syntax/grammar.cx, `FRICTION(P3.2-2)`).
- Proposal: method calls auto-deref `&mut` fields like locals.
- Outcome:

## 2026-11-28 P3.2-3 (compiler/ parser) no two-phase borrows for `f(g, g.field)` / `f(g, h(g))`
- Kind: feature
- Hurt: the parser state `g: &mut G` is passed everywhere; `leaf(g, k, end_at(g, close))`,
  `add_flag(g, n, g.text_literals)` and `g.src[start_at(g, i)]` are E0202.
- Workaround: hoist each such argument into a local first (pattern through grammar.cx,
  `FRICTION(P3.2-3)`); same pain as the 2026-11-21 S1 slice 3 entry.
- Proposal: two-phase borrows (arguments evaluated before the `&mut` borrow activates).
- Outcome: D1123 (2026-11-29, C++ checker): `add_flag(g, n, g.text_literals)` checks; `leaf(g, k,
  end_at(g, close))` (a `&mut` use in a later argument) stays E0202 as in Rust. Crux checker mirror:
  lane A carry.

## 2026-11-28 P3.2-4 (compiler/ parser) fn cannot return a ref struct built from several borrows
- Kind: feature
- Hurt: `fn G.new(src: Slice<u8>, t: &Tokens, a: &mut Ast): G` is rejected (no way to say the result
  borrows from all three), so there is no constructor.
- Workaround: `grammar::parse` builds `G { .. }` inline (`FRICTION(P3.2-4)`).
- Proposal: lifetime elision for ref-struct returns = the intersection of the borrowed params.
- Outcome:

## 2026-11-28 P3.2-5 (compiler/ parser) no `bool as u32`
- Kind: feature
- Hurt: packing flags (`flag_bits`) needs `b as u32`; the cast is rejected.
- Workaround: `fn b(x: bool): u32 { if (x) { return 1; } return 0; }` (`FRICTION(P3.2-5)`).
- Proposal: allow `bool as <integer>` (0 / 1), like C and Rust.
- Outcome:

## 2026-11-28 P3.2-6 (compiler/ parser) keywords cannot be enum members
- Kind: feature
- Hurt: `CxfTag` mirrors the C++ field names; `type`, `interface`, `distinct` are keywords, so
  `CxfTag.type` cannot be declared.
- Workaround: generated tags carry a trailing `_` (`type_`), also in the C header and the importer
  schema (compiler/src/abi.cx, `FRICTION(P3.2-6)`).
- Proposal: raw identifiers (`r#type`-like) or keywords allowed after `.` in member position.
- Outcome:

## 2026-11-28 P3.3-1 (compiler/ resolver) no `&mut T` -> `&T` reborrow at a call
- Kind: feature
- Hurt: `run(r: &mut R)` calls read-only helpers (`units(r)`, `local(r, j)`); a `&R` parameter is E0102
  for a `&mut R` argument, so every helper takes `&mut R`, and then `f(r, r.col[i])` is E0202 too
  (P3.2-3).
- Workaround: read-only helpers take `&mut R`; column reads hoisted into locals
  (compiler/src/names/resolve.cx, `FRICTION(P3.3-1)`); same as the 2026-11-21 S1 slice 3 entry.
- Proposal: implicit shared reborrow `&mut T` -> `&T` at argument position + two-phase borrows.
- Outcome: partial: D1123 (2026-11-29) makes `f(r, r.col[i])` check in the C++ checker; the
  `&mut T` -> `&T` argument reborrow is still open.

## 2026-11-28 P3.4-1 (compiler/ checker) fn cannot return a View built from raw arena columns
- Kind: feature
- Hurt: instance fields resolve in the template's home unit; a `view_of(c, unit): View` helper that
  builds `View { .. }` from `Slice.from_raw_parts` over the `CxfAst` arena is rejected (no way to say
  the result borrows from the arena, same root as P3.2-4).
- Workaround: `at_unit` builds the View inline at its one call site and dispatches from there
  (compiler/src/check/declare.cx, `FRICTION(P3.4-1)`).
- Proposal: ref-struct returns may borrow from a raw-pointer source inside `unsafe` (caller-chosen
  lifetime), or P3.2-4 elision.
- Outcome:
