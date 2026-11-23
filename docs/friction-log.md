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
- Outcome:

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
