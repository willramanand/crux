# Game-dev ergonomics (GE)

Status: GE.0 done (design doc + corpus, branch `ge-0-corpus`). GE.1-GE.4 per ROADMAP `## GE Game-dev
ergonomics`. Lane C owns doc + corpus; std split ops = lane B (R5 core) or lane A (after R5
collections); [L] calls -> user review.

## Problem

User question (2026-11-22): "are we falling into Rust's borrow-checker trap?" Rust's reputation in
game dev: the borrow checker fights the shapes games use (one big mutable world, many systems,
index graphs, callbacks, event fan-in). Common Rust escapes: indices everywhere, `RefCell` /
`Rc<RefCell<..>>`, ECS crates with runtime borrow tracking, `split_at_mut`, `unsafe`.

Crux already avoids part of that (spec section 6):
- No lifetime parameters. Returned borrows use one input or `from NAME`; `ref struct` needs no
  `<'a>` (Rust twin of `three_borrows` needs `Ctx<'a>` + `-> Ctx<'_>`).
- `Store<T>` + `Handle<T>` are the specified answer for persistent relationships (graph, scene,
  entity refs) instead of references.
- Conditional return of a borrow is accepted (`asset_cache`: Rust NLL "problem case 3" is E0499,
  Crux builds it as written).
- Struct fields are proved disjoint, so field-wise system calls work (`frame_pipeline`).

Remaining risk, by spec rule:
- Dynamic indices conservatively overlap unless a checked library op splits them (spec :327).
  No such op exists yet -> pairwise and double-buffer code fails (GE.1a: `memory::swap` makes
  double buffering natural; index splits wait for slice 2, D-C124).
- No shared interior mutability (spec section 21 later gate "shared interior mutability", :1925):
  no `Cell` / `RefCell`; fan-in (events, caches touched from many systems) must thread `&mut`.
- `ref struct` loans share one scope (spec :365): a context holding three borrows keeps all three
  for its whole life.
- A method receiver `self: &mut World` borrows the whole world; there is no "this method only
  touches field X" signature, so helpers block disjoint-field use the checker already allows.

Measured today (corpus below): 7 of 10 natural versions fail; 3 of the 7 are features specified
but not built yet (Store / Handle, fn pointer types, `ref struct`), 4 are borrow rules that Rust
shares (index overlap: pairwise, double buffer; whole-receiver method borrow: ECS, event queue). No pattern
needed `unsafe` except the one that is about uninitialized memory. Crux is today about as strict as
Rust on these shapes, not stricter; it does not yet have Rust's escape hatches (`split_at_mut`,
`mem::swap`, `RefCell`, closures).

## Patterns

Each in `tests/ergonomics/<pattern>/`: `crux.cx` (builds today, self-checks, exit 0), optional
`natural.cx` (the most natural Crux that fails today), `rust.rs` + `c.c` (reference twins),
NOTES.md (score, exact diagnostic, fix row).

| # | Pattern | Dir | What it stresses |
|---|---|---|---|
| 1 | ECS system pos += vel over two stores | `ecs_two_stores` | two stores of one world, accessor methods |
| 2 | Pairwise collision `a[i]` / `a[j]` | `pairwise_collision` | two `&mut` into one array |
| 3 | Scene graph via Store + Handle | `scene_graph` | handles, parent lookup, stale handle |
| 4 | Event queue pushed by several systems | `event_queue` | fan-in while holding an entity ref |
| 5 | Input -> camera -> render frame | `frame_pipeline` | staged field borrows |
| 6 | Particle pool with `Uninit` slots | `particle_pool` | `std::memory::Uninit`, live mask |
| 7 | Asset cache lookup-or-load | `asset_cache` | conditional returned `&mut` |
| 8 | Callback / system registry | `callback_registry` | fn table run on its owner |
| 9 | Double-buffered state | `double_buffer` | `&b[cur]` + `&mut b[1 - cur]` |
| 10 | System holding 3 borrows | `three_borrows` | `ref struct` context, one-scope rule |

All collections are fixed arrays: no `ArrayList` until R5 (D-C117).

## Scoring rubric

Per pattern (NOTES.md first lines):
- Natural: does the first-draft Crux build? yes / no.
- Workarounds: count + kind (copy-out, field-not-method, hand-written store, enum dispatch,
  duplicated call, split params).
- unsafe: blocks needed (count), each with a SAFETY comment.
- Lines: code lines (non-blank, non-comment) natural / crux / rust / c. Twins are written in each
  language's usual style (Rust uses `Vec`, iterators, one-line fns), so lines show trend, not
  cost (D-C122).
- Rust: does Rust reject the same natural shape? Separates "Crux-specific" from "inherent to
  borrow checking".

## Friction table

| Pattern | Natural | Code | Workarounds | unsafe | Lines nat / crux / rust / c | Rust same? | Fix row |
|---|---|---|---|---|---|---|---|
| ecs_two_stores | yes (GE.2) | - | 0 | 0 | 35 / 35 / 19 / 20 | Rust rejects (E0502) | GE.2 (`world.position_edit()` + `world.velocity_view()`) |
| pairwise_collision | no | E0202 | 0 std split (`slice::get_two_mut`; natural E0202) | 0 | 25 / 31 / 18 / 14 | yes E0499 (has `split_at_mut`) | GE.1 (`slice::get_two_mut`) landed |
| scene_graph | no | E0901 | 1 hand-written store (60 lines) | 0 | 14 / 75 / 47 / 44 | std none either | R5 std `Store<T>` / `Handle<T>`; GE.1 handle pair |
| event_queue | yes (GE.2) | - | 0 | 0 | 61 / 61 / 26 / 32 | Rust rejects (E0499) | GE.2 (`world.emit()` field-scoped receiver) |
| frame_pipeline | yes | - | 0 | 0 | - / 51 / 23 / 18 | - | none |
| particle_pool | yes | - | 0 | 1 | - / 67 / 36 / 38 | same unsafe | lane B `Uninit.assume_init_mut` |
| asset_cache | yes | - | 0 (`move found` spelling) | 0 | - / 40 / 19 / 24 | Rust rejects (E0499) | lane A implicit move nit |
| callback_registry | yes (R4d d2) | - | 0 (GE.0: enum + match dispatch) | 0 | - / 42 / 19 / 18 | Rust rejects (E0502, copy-out) | none (closures: R4d d3) |
| double_buffer | yes (GE.1a) | - | 0 (`memory::swap`; GE.0: two fields + flag) | 0 | - / 31 / 23 / 20 | Rust idiom same (`mem::swap`) | index form: GE.1a slice 2 |
| three_borrows | yes (GE.3) | - | 0 (`ref struct Ctx` + `&mut` field reborrow) | 0 | 54 / 54 / 28 / 25 | Rust needs `<'a>` | `ref struct` + `three_borrows` promoted |

Totals (GE.4 rescore after GE.1–GE.3; GE.0 was 3/10, 7 workarounds): natural **8/10**; **1** source workaround (`scene_graph` hand-written store pending R5 `Store<T>`/`Handle<T>`) + `pairwise_collision` using std `slice::get_two_mut`, 1 `unsafe` block (`particle_pool`); 0 patterns where Clynx is stricter than Rust on the same shape; 4 where Clynx is strictly more ergonomic than Rust (`ecs_two_stores`, `event_queue`, `asset_cache`, `callback_registry`, plus lifetime-free `ref struct` in `three_borrows`).

## Remaining friction (G1 risk list)

1. `scene_graph`: needs `std::Store<T>` / `Handle<T>` (`ROADMAP.md` R5 collections) + disjoint-handle pair accessor.
2. `pairwise_collision`: dynamic-index overlap `&mut bodies[i]` + `&mut bodies[j]` remains E0202 per spec §6; resolved ergonomically in std via `slice::get_two_mut` / `try_get_two_mut` (no copy-out workaround required).
3. `three_borrows/natural_split.cx`: reading `world.events.len` between two `movement(&mut ctx)` calls fails E0202 because `ref struct Ctx` holds one loan scope (matching Rust `struct Ctx<'a>` E0502); retained as intentional design (no multi-lifetime syntax).
4. `particle_pool`: 1 `unsafe` block (`Uninit`) pending audited slot helpers.

## Simplicity & concept ledger check (GE.4, D-C222)

- **Primitives kept minimal:** one interior-mutability core (`InteriorMut<T>` + `Cell<T>`), one runtime trap flag planned (`MainThread<T>` in R8; no general `RefCell` added), std slice split ops (`TwoMut<T>`, `get_two_mut`, `split_*_mut`) rather than new language constructs, and one receiver-view mechanism (D-C118: same-module body inference + optional explicit `.{...}` contract on `pub fn`).
- **Net concepts vs `docs/architecture/simplicity-review.md` §4:** `+0` unbudgeted concepts (`views + inference` was already counted in the §4 baseline row; zero multi-lifetime or `RefCell` concepts added; `W0929` is tooling-only).

## Fix rows (each friction -> roadmap row)

- GE.1 split-borrow std ops: `get_two_mut(i, j)` (checked i != j) and `split_at_mut` on fixed arrays
  and slices -> pairwise_collision, double_buffer natural. `swap(&mut a, &mut b)` for places ->
  double_buffer Rust-style. `Store<T>` pair / disjoint-handle mutable access -> scene_graph (after
  std Store), ecs_two_stores (`stores_mut`-style pair of component stores).
- GE.2 [L] single-threaded shared mutation: event_queue fan-in (and cache shapes that outgrow
  asset_cache's single owner). Score event_queue before / after; D-C118 is the alternative that
  needs no runtime flag.
- GE.3 `ref struct` multi-scope: blocked until `ref struct` parses (three_borrows natural is
  E0003 today). When it lands: add a `natural_split.cx` that reads `world.events` between two
  passes while the context is still used, score it, then decide (D-C121).
- Outside GE: std `Store<T>` / `Handle<T>` (R5 collections), fn pointer types + closures (R4d),
  `Uninit.assume_init_mut` (lane B raw memory), implicit move of a `&mut` local in `return` and
  the E0901-before-E0100 diagnostic order (lane A). Each has a `docs/friction-log.md` entry.

### GE.1 interior mutability: one primitive, one flag (SR-b; D-C214, D-C215, D-C128, D-C129)

Source: simplicity-review.md X16 / X17, D-C214 / D-C215. The decision table is manual chapter 15 `## Which one
to use` (landed GE.1b); this section does not repeat it, it records the rules the table rests on.

- **Cell (D-C215): landed GE.1b.** `new` / `get` (Copy `T`) / `set` (any `T`, D-C125) / `replace` / `swap` /
  `into_inner`, built only on `InteriorMut<T>` (D-C126 `get_ptr`). Still open: `take` (needs an "empty value"
  interface, R5 with `ArrayList` / `Default`-like). Soundness: no method returns a reference into the cell, and
  no user code runs between a method's raw read and its raw write (the old value's destructor in `set` runs after
  the write), so two live `&Cell` never yield two references to the payload. `Cell` is not `Share` (H4.1 check).
- **MainThread (D-C214): decided, builds at R8 (ROADMAP R8 "Globals").** Spec section 4's "`&mut` checked per
  access" form is withdrawn: it lets two nested calls on one thread each take `&mut` (X17). The API is
  closure-scoped:

  ```crux
  static UI: MainThread<Ui> = MainThread.new(Ui.empty());
  pub fn MainThread.with<R, F: FnOnce(&mut T): R>(self: &Self, f: F): R;   // the only accessor (D-C128)

  fn redraw() { UI.with(fn(ui: &mut Ui) { ui.dirty = true; layout(); }); }
  fn layout() { UI.with(fn(ui: &mut Ui) { ui.w = 0; }); }   // re-entry: traps before a 2nd &mut exists
  ```

  Why at most one `&mut T` is live (each point is a rule `with` must keep; R8 safety review re-checks them):
  1. `with` is the only way to reach `T`: no `get` / `get_mut` / `&T` accessor, reads go through `with` too
     (D-C128). One exclusive flag, no shared-read counter (that would be a general `RefCell`).
  2. Thread check first (D-C129): `with` compares the current thread with the main thread before it reads the
     flag; off-main -> trap. So the flag and `T` are only touched by one thread (no data race on the flag), and
     `MainThread<T>` may be `Share` (needed for a `static`, E0862) through an `impl unsafe Share` whose
     invariant comment cites rules 1-2.
  3. Re-entry flag: set -> trap (P-code, numbered at R8); clear -> set it, call `f`, clear it, return. Any nested
     `with` on the same value (direct, through other functions, through a C callback) traps before the second
     `&mut` is made. Nested `with` on a different `MainThread` value is fine (different payload).
  4. The borrow cannot leave `f`: `R` is a plain parameter (D120: holds no loans), so `f` cannot return `ui` or
     a ref struct holding it; storing `ui` into a capture is a store-through of a shorter borrow (E0204, K8 /
     D128). So when `with` clears the flag, no `&mut T` derived from the call exists.
  5. No path skips the clear and resumes: panics abort without unwinding (spec section 8); C must not unwind or
     `longjmp` across Crux frames (spec section 14); `f` is a sync closure, so nothing suspends with the flag held.
  6. Cost: one thread-id compare + one flag per `with`. This is the one audited runtime borrow flag in std;
     there is no general `RefCell` until a corpus pattern needs one after GE.2 (user review, ROADMAP GE.2).

  Not justified yet (flag for the R8 safety review, not claimed sound here):
  - `&mut T` handed to a scoped task / thread inside `f`: memory-safe only if `T: Transfer` (H4.1), but
    main-thread affinity of OS handles (window, GL context) is not a type property; such handles must be a
    non-`Transfer` type. R8 decides whether `with` requires anything of `T`.
  - "Main thread" when Crux is a library called from a foreign thread (no Crux `main`): R8 defines how the main
    thread id is recorded.
  - Move / drop off-main (chosen, R8 re-checks): a non-static `MainThread<T>` is `Share` (rule 2) and would be
    movable to another thread if it were also `Transfer`, so `T`'s destructor (or a future `into_inner`) could run
    off-main with no thread check. Chosen: `MainThread<T>` is never `Transfer` (no `impl unsafe Transfer`; its
    layout must not derive `Transfer` structurally, R8 pins this with an E0863 test) and lives only in a
    `static`, which is never dropped. No `into_inner` / `Drop` path exists, so no thread check is needed there.
    If R8 ever allows a non-static `MainThread<T>` with a destructor, drop / `into_inner` must do the thread
    check first.
- **Corpus impact:** event_queue NOTES gains the planned `Shared<Cell<..>>` sketch (R5); asset_cache unchanged.
  GE.2 field-scoped receivers stay the zero-cost fix for event_queue; Cell / MainThread are for state that really
  is shared.

## File map

- `docs/architecture/game-ergonomics.md` (this doc).
- `tests/ergonomics/<pattern>/{crux.cx, natural.cx?, rust.rs, c.c, NOTES.md}` (10 patterns).
- `tests/test_ergonomics.py` runner; ctest `ergonomics-corpus` (label fast, ~3 s) in
  `CMakeLists.txt` beside `layout-vs-llvm`.
- `docs/friction-log.md` entries `2026-11-22 GE.0 ...`.

## Verification plan

- `ergonomics-corpus` ctest: every `crux.cx` builds and exits 0; every `natural.cx` fails
  `cruxc check` with the first diagnostic code on its NOTES.md `natural-fails: EXXXX` line; every
  `c.c` passes `clang -std=c11 -Wall -Wextra -Werror -fsyntax-only` (skipped without clang).
- A GE.1-GE.3 fix that makes a natural version build turns the ctest red on purpose: promote
  `natural.cx` to `crux.cx` (or keep both), drop the `natural-fails` line, re-score the row here
  (D-C119). GE.4 re-scores the table.
- `rust.rs` twins are reference text, not built in CI (no rustc requirement). GE.0 compiled and
  ran all ten once locally (rustc 2021 edition, exit 0 each).
- Gates: `gates.ps1 -Gates G1,G2` + the runner.

## Calls

- D-C117 Corpus collections are fixed arrays (`T[N]`, `Slice` / `SliceMut`) until R5
  `ArrayList`; Rust twins use `Vec` where idiomatic. Re-write the Crux side on R5 only if a
  pattern's score depends on growth (none does today).
- D-C118 [L] Candidate: field-scoped method receivers (a method declares the fields it borrows,
  e.g. `fn World.emit(self: &mut World.{events}, ..)`; like Rust's "view types" proposal). It
  would make ecs_two_stores and event_queue natural without runtime cost. Not built; user decides
  whether GE.2 / GE.3 weigh it against `Cell` / `RefCell`-like types.
- D-C119 Runner contract: only the FIRST diagnostic code is pinned (not the message or span), so
  wording / span changes do not churn the corpus; a natural version that starts building fails
  the ctest until promoted and re-scored.
- D-C120 GE.1 shape left to its planner; corpus wants `get_two_mut(i, j)` returning both `&mut`
  with a checked panic on i == j / out of range (one-liner call sites), plus `split_at_mut`.
- D-C121 three_borrows one-scope friction is unmeasurable before `ref struct` builds; GE.3 starts
  by adding the split-read natural version, not with a design note.
- D-C122 Line counts are code lines in each language's usual style; trend only, not a cost model.
- D-C123 GE.1a names: place swap = `memory::swap<T>(a: &mut T, b: &mut T)` (beside `Uninit`, like
  Rust `mem::swap`; any `T`, bitwise move); element swap = `slice::swap<T: Copy>(view, i, j)` in new
  module `std::slice` (Rust `slice::swap`). `T: Copy` because arrays of non-Copy elements are
  E0901 today, so the safe body indexes; drop the bound when such arrays land.
- D-C124 `get_two_mut` / `split_at_mut` blocked (slice 2): both return two borrows of one source,
  and today there is no type to return them in (`ref struct` = R4b b6-b7, tuples = L2) and no way,
  even in `unsafe`, to make two live views of one anchor (two `SliceMut.from_raw_parts_mut(view,
  ..)` = E0202). Minimal compiler change: (1) `ref struct` with `&mut T` / `SliceMut<T>` fields,
  generic; (2) a compiler-known `view.split_at_mut(mid)` view primitive (spec :540 list, like
  `slice`) whose two results carry disjoint loans of the operand (index-range sub-paths, as struct
  fields are disjoint today). `get_two_mut(i, j)` is then std on top of (2). Error model then:
  panic on i == j / out of range (spec section 8 programmer error) plus an optional-returning
  `try_get_two_mut`; std has no message-carrying panic call yet, so i == j needs one too.
- D-C125 `Cell.set` accepts any `T` (drops the old value, = Rust); only `get` needs Copy. D-C215
  said get / set for Copy; set for non-Copy is sound and saves a `replace` + discard.
- D-C126 `InteriorMut.get_ptr(&self)` is a safe fn returning `T*` (= Rust `UnsafeCell::get`);
  deref is already `unsafe`, so an `unsafe fn` would add friction, not safety.
- D-C127 `Cell<T>` is Copy when `T` is (plain struct rule; Rust's Cell is only Clone). A copy
  is a read under shared borrows on one thread, so sound; revisit if H4.1 `Share` wants it.
- D-C128 (SR-b, D-C214 shape) `MainThread.with<R, F: FnOnce(&mut T): R>(self: &Self, f: F): R` is the only
  accessor: no `get` / `get_mut` / shared-read form, one exclusive flag (reads re-enter = trap too). `R` stays a
  plain parameter (never `<ref R>`) so the `&mut T` cannot be returned out of `f`.
- D-C129 (SR-b) `with` checks the thread before the flag (off-main traps without touching it); re-entry trap
  P-code numbered with R8. Main-thread affinity of `&mut T` handed to scoped tasks + the library-host main
  thread, and move / drop of `MainThread<T>` off-main (chosen: never `Transfer`, static only), are R8
  safety-review items, not claimed here.

## Implementation notes (GE.0)

- Compiler limits hit while writing (not borrow rules): fn pointer types in type slots do not
  parse (E0003); `ref struct` does not parse (E0003 + E0204); unknown generic types report E0901
  first; `spawn` is reserved (pool method renamed `emit`); a field and a method cannot share a
  name (E0101, hit by `World.velocities()`); returning a `&mut` binding needs `move` (E0205).
- `cruxc run` / `build` find `std::memory` without `--std-root`; `cruxc check --format json` gives
  `diagnostics[].code`, which the runner reads.
- Not tried: a user-written generic `Store<T>` (generic methods need `fn Store.m` spelling and
  generic calls are partly E0901, see friction-log S1 slice 3); revisit with R5.

## Implementation notes (GE.1a)

- Landed: `memory::swap<T>` (`stdlib/std/memory.cx`, raw read / write in `unsafe` behind the
  safe two-`&mut` signature: the caller's borrows already prove disjointness) and
  `slice::swap<T: Copy>(view, i, j)` (`stdlib/std/slice.cx`, safe body; checked indexes give
  P0006 out of range; `i == j` is a no-op). D-C123. No compiler change.
- Tests: `test_compiler.py` `test_std_swap` (O0 + O2 values, drop type swapped without early
  drop, P0006, E0202 for `swap(&mut a, &mut a)` / `swap(&mut arr[0], &mut arr[1])` / source used
  while a view is live). Corpus: double_buffer promoted (natural = two states + `memory::swap`).
- Friction found: a generic `SliceMut<T>` parameter does not take `&mut array` / `arr.slice(..)`
  without an explicit type argument (`slice::swap<i32>(&mut arr, 0, 1)`; inferred form = E0102,
  `slice` then gives `Slice<T>`). Debt row in hardening-debt.md.
- Not landed (slice 2, D-C124): `get_two_mut`, `split_at_mut`, pair / chunk iteration ->
  pairwise_collision stays E0202. ASan run skipped (no new raw-pointer arithmetic: swap reads /
  writes two valid `&mut` targets).

## Implementation notes (GE.1b)

- `InteriorMut<T>` = `pub struct` in `stdlib/std/memory.cx`, compiler-known by name (like `Uninit`):
  `TypeTraits::interior_root` on its instances, `interior` settled with copyable / cleanup / results
  (struct + enum fixpoint in `traits()`, `settle_traits` for instances); query
  `Type::contains_interior_mut()` (skips references / raw pointers).
- Lowering: only Indirect by-value parameters carried `noalias readonly captures(none)`
  (`src/lowering/abi.cpp` begin_function); a type holding InteriorMut now gets none. `&` params
  were already bare `ptr`; no `!invariant.load` is emitted anywhere. Generic instances checked by hand.
- `Cell<T>` = `stdlib/std/cell.cx`; `Cell.get` needs Copy through the bounded member `fn Cell<T: Copy>.get`
  (SA.6 dropped the checker's name check; E0102 from the bound, hint from its `/// help:` doc line).
  `into_inner` = read + `forget` (field move out of a generic `self` is E9000 in lowering, debt). std::memory
  bodies may name their operations unqualified.
- Tests: `test_cell` (O0 + O2 run, aliasing two `&Cell`, non-Copy payloads, IR scan incl. nested
  + plain twin), `test_cell_rejections` (non-Copy get both forms, `&mut` exclusive E0202, private
  E0111, raw deref E0830). Manual chapter 15 (decision table). Corpus not rescored: event_queue /
  asset_cache hold non-Copy lists behind `&` (RefCell-like / `Shared<Cell<..>>`, GE.2 / R5); Cell
  alone does not make them natural; GE.4 rescores.

## Implementation notes (GE.1 slice 2 / `three_borrows` fix, GE.2, GE.3, GE.4)

- **GE.1 slice 2 (`TwoMut<T>`, `get_two_mut`, `split_at_mut`, `ArrayList` pair):**
  - Added `pub ref struct TwoMut<ref T> { pub first: &mut T; pub second: &mut T; }` and `get_two_mut` / `try_get_two_mut` (`std::slice`, `SliceMut`, `ArrayList`) plus sealed `SliceMut.{split_first_mut, split_last_mut, split_at_mut, get_two_mut, try_get_two_mut}` in `stdlib/std/slice.cx` & `array_list.cx`, built on `SliceMut.from_raw_parts_split`.
  - Updated `pairwise_collision/crux.cx` to use `slice::get_two_mut` (checked panic on `i == j` or out of bounds).
- **`three_borrows` (`ref struct` `&mut` field reborrow):**
  - Extended `&mut` field reborrow root walk in `src/borrowing.cpp` and `compiler/src/borrow/flow.cx` through `Expr::Dereference` when `mutable_place` holds (`&mut RefStruct` / `own RefStruct`), unblocking `ctx.events.push(1)`. Promoted `tests/ergonomics/three_borrows/crux.cx`.
- **GE.2 (D-C118 field-scoped method receivers):**
  - AST + parser + `frontend-cx` ABI (`CxfTag_*` / `compiler/src/syntax/grammar.cx`) + checker (`resolve_receiver_view`, `format_receiver_view`, interface hash `rview=`) + borrow checker (`infer_receiver_views` same-unit fixpoint, body E0201 enforcement, call-site narrowing for direct `&`/`&mut`, reborrow roots, and shared refs) + formatters (`src/formatter.cpp`, `tools/fmt-cx/layout.cx`, `writer.cx`) + `W0929` lint + LSP hover (`receiver view:`) & code actions (`"Write inferred receiver view"`, `"Narrow receiver view"`) + `borrow_model` (`RV1`–`RV7`, 0 unsound).
  - Promoted `ecs_two_stores` and `event_queue` to natural method forms (and fixed `preserve_type_metadata` in `src/frontend_cx/program_import.cpp` so constant array fields keep folded lengths in Clynx frontend).
- **GE.3 (`natural_split.cx` measurement):**
  - Added `tests/ergonomics/three_borrows/natural_split.cx`: reading `world.events.len` while `ctx: Ctx` is live fails `E0202` (matching Rust `struct Ctx<'a>` `E0502`), confirming one-scope `ref struct` behavior without adding multi-lifetime syntax (D-C121).
