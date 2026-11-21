# Array/view completion (R1c)

Spec: `docs/archive/spec/Crux_Arrays_Text_Amendment.md` (hash-pinned, never edit; ambiguities resolved here). R1 design:
`arrays-slices.md`. Backend base: `aggregate-memory.md` (R1b, branch `r1b-harness-frame`, unmerged).
Seams cite main @026eb30 unless prefixed `r1b:` (= `r1b-harness-frame`; lines shift after R1b steps 7-8).

## Problem

R1 shipped `T[N]` (literal N only), `[a, b]`, `Slice<T>`, `.len()`. Amendment adds: `[v; N]`, constant-expression
lengths, `SliceMut<T>`, `x.slice(s, e)`, transparent `type` aliases, plus three audit items: per-code panic text,
float-cast truncate-then-check, `while (true)` divergence. Today all new syntax = E0901/E0003:
`parser.cpp:341` (length = literal|path), `checker.cpp:110-116` (path lengths E0901), `parser.cpp:400-402`
(SliceMut E0901), `parser.cpp:1027` (`type` item E0901), `parser.cpp:596-608` (no `;` form).
Float rule inverted today: `source.cpp:451-460` + `llvm_backend.cpp:308-324` trap `255.5 as u8`, `-0.5 as u8`.
`checker.cpp:1873-1889` never says a loop diverges -> E0108 at `:1945`.

## Approach

### Constant lengths

- Parser: `[` suffix (`parser.cpp:327-346`) parses full `expr()` up to `]` -> `Type::length_expr`
  (`std::shared_ptr<const Expr>`; forward-declare `Expr` above `Type`). `length_text` keeps source spelling for the
  unresolved display name (`source.cpp:373-385`).
  - GOTCHA: `Type::operator=` swaps fields by hand (`crux.hpp:190-199`). Every new Type field goes there or is
    silently dropped.
- Folding order: consts folded only in `Checker::run` (`checker.cpp:1913-1927`), after field/param lengths resolved
  (`:2019`, `:2078`).
  - New hoisted pass between declare (`:1960-2008`) and signatures (`:2010`), over `program.order` (deps first):
    resolve const types (moved from `:2069-2075`), fill `functions` map (so `const X = f()` keeps today's code),
    check initializers.
  - `run()` then binds without re-checking (symbol from `run`'s `bind`, as today). Forward const-to-const refs stay
    unsupported, as today.
- `fold_length(program, unit, expr, span) -> uint64_t`, free fn near `resolve_type_shape` (`:60-131`):
  - Integer literal: reuse digit parser at `:100-129`.
  - Const name: local / imported / qualified via `module_member` (`:40-57`) + const lookup `:789-821`. Must be
    integer-typed and already checked.
  - `+ - * /` and parens. Every operand and intermediate in `[0, 2^64)`. Overflow, div0, negative -> E0501.
  - Call -> E0901 ("const fn evaluation not implemented"). Other operator/form -> E0102.
  - Result > 2^31 -> E0002 (existing).
- In bodies: length name that is a local binding in scope -> E0102 ("lengths name const items").

### Repeat literal `[v; N]`

- Parser `:596-608`: after first element, `;` -> `Expr::ArrayRepeat`, `args = {v}`, count in new `Expr::count`
  (shared_ptr), outside `args` so borrow/liveness/lowering walkers never evaluate it.
- Checker (beside `ArrayLiteral` `:1309-1325`): needs expected `T[M]` (E0102); `fold_length(count) == M` (E0102);
  `v` checked against T; copyable required (E0102; unreachable via R1 element rule, kept for owning arrays).
- Borrow: evaluate `v` once, then `unknown(type)` (mirror `borrowing.cpp:1275-1282`).
- Lowering (post-merge): `into(v, elem0)` once, then loop copy; all-zero constant -> `zero()`. IR O(1) in N.

### SliceMut<T>

- Representation: `MutableReference` to unsized array (`&mut T[]`), mirroring Slice. Name from `Type::compose`
  (`source.cpp:390-391`). Parser `:400-402` mirrors `:392-399`.
- `Type::slice()` (`crux.hpp:218`) broadened to "any view" (shared or mutable). Fat `{ptr,i64}` sites:
  `checker.cpp:227`, `llvm_backend.cpp:33/518`, `r1b:src/lowering/types.cpp:9`, `r1b:src/lowering/expressions.cpp:406`,
  R1b `storage_layout`. Broadened predicate = no lowering diff, no R1b conflict. Only form-sensitive site:
  `checker.cpp:1405` must match `expected->form == e->type.form`.
- Creation: `&mut place` of mutable array place where SliceMut<T> expected (retype like `:1404-1409`); existing
  SliceMut; `&mut *view`. `&a` where SliceMut expected -> E0102.
- Coercion to Slice: `coerce()` (`:836-859`; all expected-type sites end there, `:1769`) wraps SliceMut->Slice of same
  element as `Borrow(Dereference(e))`, typed Slice<T>, place mutable. Borrow checker sees an ordinary shared reborrow
  through `places(Dereference)` (`borrowing.cpp:971-995`): parent writes conflict while child live.
- Moves and call reborrows exactly like `&mut T` (`borrowing.cpp:1313-1326`).

### `x.slice(start, end)`

- New `Expr::Subslice`, `args = {base, start, end}`. Dispatch: generalize `array_length_method`
  (`checker.cpp:1031-1036`) + call site `:1546`. `hint()` (`:1058`) returns view type so `.slice().len()` and
  `.slice()[i]` chain. `array_base` (`:1039-1057`) derefs views and refs. start/end `usize`.
- Result mutability: shared view or `&T[N]` -> Slice. SliceMut or `&mut T[N]` -> SliceMut unless Slice expected
  (shared reborrow). Array place -> Slice unless SliceMut expected AND place mutable.
- Constant failure on fixed length (`end > N`, `start > N`, both constant with `start > end`) -> E0501; else
  runtime P0006.
- Borrow (new case beside `borrowing.cpp:1269`):
  1. `places(args[0])`, hold shared reservation on base paths while start/end run (copy Index pattern `:996-1010`;
     closes R1 use-after-free class).
  2. Release reservation.
  3. Form result; loan AFTER args, so `m.slice(1, m.len())` passes.
     - Shared result from shared-view operand: inherit operand's references, no new loan (`s = s.slice(1, s.len())`
       in a loop passes; needed for R2 decode loops).
     - Exclusive result from consumed operand (`(move m)` / rvalue): inherit references, no new loan.
     - Otherwise (array place, SliceMut name): `borrow(e, place, mut)` (`:847-871`); SliceMut name = reborrow with
       parent permits -> parent frozen while child live.
- Paths stay whole-array: two live mutable subslices of one array -> E0202 (intended; `split_at_mut` later).
- Temporary bases (`make().slice(..)` stored) -> existing E0204 at `store` (`:929-931`).
- Lowering (post-merge): base storage via `array_storage` (`r1b:expressions.cpp:50-60`), then start, then end. Guard
  `start > end | end > len` (unsigned) -> P0006 before `end - start`. Then `gep inbounds` + build view.

### Type aliases

- Parser: `type` reserved (`parser.cpp:253`). Item `[pub] [@target] type Name = Type;` replaces E0901 at `:1027`.
  `Module::aliases` (`crux.hpp:484-492`), `TypeAlias { name, target, span, public_symbol, target_conditions,
  resolved, active }`.
- Wiring: `target.cpp:121/152` filter/declarations; `modules.cpp:234-237` new `ImportedSymbol::Alias`
  (`crux.hpp:500`), `:263-266` collisions; `checker.cpp:1963-1993` declare (reserved names already include
  Slice/SliceMut/Result); `formatter.cpp:64/78` annotation ends.
- Resolve in `resolve_type_shape` named branch (`:171-201`): alias in target module -> privacy E0111 -> resolve target
  in DECLARING unit. Memoized in `resolved`; `active` -> E0102 "cyclic type alias" (also `A = A[2]`, `A = own A`).
  Bound: `Type::name` built eagerly (`source.cpp:373-399`), `type A1 = Result<A0, A0>` doubles per level -> resolved
  name > 64 KiB or alias depth > 64 -> E0002.
- Identity = canonical name (`crux.hpp:257-263`). Alias spelling in new display-only `Type::spelling` (swap list).
  `display(t)` = `"Bytes (= u8[4])"` in mismatch texts (`checker.cpp:858` + siblings), top level only.
- Initializers and variant qualifiers already go through `resolve_type` (`:1484`, `:672`).
- `fn Alias.m` / `drop Alias` -> E0111 (`:2108-2118`, destructor `:2086-2093`).
- `interface_text` (`:2366`): `type Name=<canonical>` for pub aliases.

### Divergent `while (true)`

- Checker `loops` counter -> stack of `broke` flags; `Break` marks top. `While` with literal `true` condition
  (parenthesized ok) and not broken counts as "returns" -> no E0108.
- Borrow checker already ends normal flow on constant-true (`borrowing.cpp:1780`). Lowering ends non-void fn with
  `unreachable` (`llvm_backend.cpp:1187-1189`). No backend change.

### Float casts (truncate, then check)

- Valid iff `trunc(v)` in `[min, max]` <=> `v > min-1 && v < 2^value_bits`, NaN invalid. Lower bound `fcmp ole v,
  min-1` when `min-1` exact in source float, else `fcmp olt v, min`; upper `fcmp oge v, 2^value_bits`.
- Constant fold: `floating_in_integer_range` (`source.cpp:451`) applies `std::trunc`, compares as Wide. Runtime:
  `r1b:expressions.cpp` cast (~`:75-90`). Both in one step -> constant and runtime never disagree.

### Panic messages

- `guard()` (`r1b:src/lowering/ir.cpp:93-106`) emits one global per check -> one `@.panic.Pxxxx` per category per
  module with fixed text: P0001 integer overflow, P0002 division by zero, P0003 shift count out of range, P0004
  conversion out of range, P0006 index out of bounds. P0005 stays in runtime (`main.cpp:43-53`).
- Source global (`r1b:module.cpp:94`): path relative to module root (`load_program` root), `/` separators; units in
  other packages -> `<package_id>/<path rel. to its source_root>`. Compile-time diagnostics keep today's paths.

## File map

- `src/crux.hpp`: `Type` (`length_expr`, `spelling`, swap list, `slice()` doc); `Expr` kinds `ArrayRepeat`,
  `Subslice`, field `count`; `TypeAlias`, `Module::aliases`, `ImportedSymbol::Alias`. Avoid `:537-541` (R1b).
- `src/parser.cpp`: length expr, repeat, SliceMut, `type` item, layout marks.
- `src/source.cpp`: compose name (SliceMut), `Type::array` text, float range helper (post-merge).
- `src/checker.cpp`: hoisted const pass, `fold_length`, repeat, SliceMut retype/coerce, Subslice, aliases, loop
  divergence, `interface_text`. Avoid `:213-340`, `:2188-2264` (R1b).
- `src/borrowing.cpp`: ArrayRepeat, Subslice.
- `src/modules.cpp`, `src/target.cpp`: alias items.
- `src/formatter.cpp`: `;` inside List (`:343-348` breaks line today), alias items.
- Post-merge: `src/lowering/expressions.cpp` (repeat, Subslice, cast), `src/lowering/ir.cpp` (guard dedupe),
  `src/lowering/module.cpp` (relative path), `src/main.cpp` (capabilities features).
- `tests/test_compiler.py`, `tests/formatter/*.cx`, `examples/` (fuzz seeds). NOT `docs/conformance_cases.json`
  (sha-pinned).
- Docs: `IMPLEMENTATION.md:38/97/102`, `arrays-slices.md:85-86`, ROADMAP.

## Steps

Branch `r1c` from main. One R1c builder at a time while R1b holds the other slot.
Phase R1c-1 (frontend, before R1b merges) touches no lowering file; `build` of repeat/`slice()` programs throws an
internal error until R1c-2, so those tests use `check` only. Phase R1c-2 after R1b merges: rebase `r1c` onto main,
merge after R1c-2.

Phase R1c-1:

1. [O] Constant lengths (hoisted const pass, `length_expr`, `fold_length`). Check `test_constant_array_lengths`
   native O0+O2: `const N: usize = 4; struct S { a: u8[N * 2]; }` with `len() == 8`; imported `pub const`; struct
   declared before const. Rejections: `u8[N - 5]` (N=4) E0501, `u8[N / 0]` E0501, `u8[M]` with `M: i32 = -1` E0501,
   `u8[f()]` E0901, `u8[N << 1]` E0102, local `let N` as length E0102, `u8[0x8000_0001]` E0002. Old: E0901.
2. [S] Repeat literal frontend. Check (`check`): `let a: u8[4] = [7; 4];`, `[[0; 4]; N]`, `u8[4]?` expected.
   Rejections: count mismatch, no expected type, non-const count (E0102); overflowing count E0501. Old: E0003.
3. [O] SliceMut + coercion (soundness core). Rejections: `let m: SliceMut<u8> = &mut a; let x = a[0]; m[0] = 1;`
   E0202; two live SliceMut of `a` E0202; `let s: Slice<u8> = m; m[0] = 1; read(s);` E0202; write via Slice from
   SliceMut E0104; `&mut` of `let` array E0104; SliceMut from `&a` E0102; return SliceMut of local E0204. Positives
   (`check`): `fill(m)` reborrow then reuse `m`; `m` used after `s`'s last use; returned SliceMut via `from` contract.
   Native O0+O2 only if green on main's backend with zero backend edits, else step 9. Old: E0901.
4. [O] `slice()` frontend. Rejections: `a.slice(0, 5)` on `u8[4]` E0501; shared-from-array then write `a` E0202;
   `m.slice(0, 2)` live then `m[0] = 1` E0202; two live mutable subslices E0202; `let s = make().slice(0, 1);`
   E0204; `x.slice(0, f(&mut a))` E0202. Positives (`check`): `s = s.slice(1, s.len())` in `while`;
   `m.slice(1, m.len())`; `a.slice(1, 3)[0]`; `.slice().len()`; `fn head(s: Slice<u8>): Slice<u8> { return
   s.slice(0, 1); }`; SliceMut variant via contract. Record outcome of `m = (move m).slice(1, n)` in loop; E0902 ->
   doc note + R4. Old: E0100/E0102.
5. [O] Type aliases (security review here). Native O0+O2: alias to scalar / array / struct / Slice; `pub` +
   `import m::Alias`; `m::Alias`; initializer `P { .. }`; `const N: Size = 4`. Rejections: cycle E0102, `A = own A`
   E0102, collision with struct / import E0101, private alias import E0111, `fn Alias.m` E0111. Bounds: 70-deep
   chain E0002; doubling `Result` chain E0002 within 2 s. Mismatch text has both spellings; `interface_text` changes
   when alias target changes. Old: E0901.
6. [S] `while (true)` divergence. `fn f(): i32 { while (true) {} }` passes `check` (old E0108); native return from
   inside loop O0+O2; break in nested inner loop still diverges. Still E0108: `break` in `if` inside loop,
   `while (1 == 1)`. `Result` fn with `while (true) { return ok(1); }` passes borrow check.
7. [S] Formatter + phase-1 gate. `;` inside List -> space, `u8[N * 2]` spacing, `type` items with `@target`.
   Fixtures: `tests/formatter/arrays.*` extended, new `aliases.*`, seed `examples/arrays_views.cx`. Idempotence +
   fuzz self-check ctest. Full Win Debug; Release + Linux. Old: formatter refuses (parse error).

Phase R1c-2 (after R1b merged + rebase):

8. [O] Repeat lowering (`construct` beside ArrayLiteral). Native O0+O2: `[next(); 4]` and `[next(); 0]` call `next`
   exactly once; nested repeats; struct element; `[7u8; 1048576]` < 5 s O0 and O2, `module.ll` < 64 KiB. Old: E0003.
9. [O] Subslice + SliceMut lowering. Native O0+O2: write through SliceMut visible in array, subslice of subslice,
   `s.slice(n, n)` empty. P0006 for `start > end`, `end > len`, huge wrapping `start`. O2 aliasing vs R1b step 7
   attributes: `copy(dst: SliceMut<u8>, src: Slice<u8>)` over two arrays; caller reads after callee writes through
   SliceMut. Old: no `slice()`.
10. [S] Float casts + panic text. Flip `test_compiler.py:2703-2704` to value tests (`255.5 -> 255`, `-0.5 -> 0`); new
    traps `256.0`, `-1.0`, `-129.0 as i8`; constants `-0.5 as u8 == 0`, `256.0 as u8` E0501 stays. Panic stderr =
    `main.cx:L:C: P0006: index out of bounds`; binary bytes contain no absolute fixture dir (fails on old); one
    `@.panic.P0001` in a module with 3 adds.
11. [S] Phase end: docs + capabilities features `repeat_literals`, `constant_lengths`, `mutable_slices`,
    `subslicing`, `type_aliases`; Win + Linux Debug + Release full ctest; review (high: borrow/security), verifier
    only if review fixes touch borrow/security code; ROADMAP ticks; version bump.

## Verification

- Every new rejection test shown failing on the pre-step binary (private copy, never `build/cruxc.exe`).
- Soundness matrix (steps 3-4, 9): alias via parent / shared reborrow / subslice x read / write / call / return /
  defer / loop. Expected codes fixed in tests.
- Runtime: P0006 guards O0 = O2; float trap set identical constant vs runtime.
- Compile-time budget: repeat IR O(1) in N; alias / length bounds E0002 fast.

## Risks

- `Type` field dropped by hand-written swap -> silent wrong length/spelling. Swap-list test: resolve `u8[N]` field
  through `operator=`.
- `slice()` broadening misses a site -> thin pointer for fat view. Grep all `slice()` after rebase; R1b IR gate covers
  views.
- Hoisted const pass changes symbol ids / diagnostics for bad consts. Keep `run` binding; existing const tests
  unchanged.
- Inherit-without-loan unsound if operand not really consumed. Restrict to `Move` / rvalue / shared-view operands;
  test each.
- Reborrow from call-returned SliceMut keeps call loan exclusive -> source reads rejected while child lives
  (conservative, documented).
- SliceMut subview inside its own bound or index: `m[m.slice(0, 1).len()]` and `m.slice(0, m.slice(0, 1).len())`
  give E0202 (the inner subview takes a mutable reborrow of `m` while the outer shared reservation is held).
  Conservative, pinned by rejected rows; workaround: bind the length first, or index through a shared view
  (`let v: Slice<u8> = m;`).
- Rebase conflicts with R1b and LSP branch (`checker.cpp`, `crux.hpp`, `modules.cpp`, `parser.cpp`).

## Bump plan

- No persisted format change: cache key `crux-cache-3` hashes compiler identity -> no bump; `crux.lock` v1, envelope
  schema 1.0, capabilities schema 0.1 (additive). `interface_text` gains `type` lines -> fingerprints shift only for
  modules with pub aliases (intended).
- CMake patch bump at step 11, after R1b step 8's bump. Hash-pinned docs untouched.

## Security review point

Steps 5 + 9 (untrusted source): alias depth / name-size E0002; `fold_length` checked u64 arithmetic, recursion bounded
by parser nesting guard (256); repeat N <= 2^31 and value <= 1 MiB (`storage_layout`), IR O(1) in N; slice guards
compare unsigned before subtracting. Each mitigation tested.

## Calls (lead accepted planner defaults; user may overrule)

1. Array place `a.slice()` -> Slice; SliceMut only when expected and place mutable. View operands keep mutability;
   Slice expectation turns SliceMut into shared reborrow.
2. Statically bad slice range on fixed array -> E0501 (matches constant index); else P0006.
3. `[v; 0]` still evaluates `v` once.
4. Lengths accept consts of any integer type; every operand/intermediate in `[0, 2^64)`; locals never.
5. Diagnostics show `Alias (= canonical)` top level only. `pub type X = Private` allowed until R4 (audit #10 checks
   through aliases). Methods/destructors via alias -> E0111.
6. Only literal `while (true)` diverges; `for (;;)` not (spec silent).
7. Panic path relative to module root, `/` separators; other packages `<package_id>/...`.
8. `Type::slice()` broadened to cover SliceMut, not a new predicate.
9. Grammars + LSP deferred to R3 merge, not edited on their unmerged branches.
10. SliceMut loop re-slice `m = (move m).slice(..)`: support via inherit; if still E0902, document + move to R4.
11. (builder, step 1) Const initializer call: unknown callee -> E0100 first; resolvable callee -> E0901 (const fn).
    Const diagnostics now precede signature diagnostics (hoisted pass).
12. (builder, step 5) Alias bounds, all E0002: chain level > 64 (order independent: level = 1 + deepest alias the
    target names), resolved type name > 64 KiB (checked every `resolve_type` level), structural depth / resolve
    recursion > 512 levels (alias depth checked at each use site too), total alias expansion > 64 MiB of type text
    per program (superseded: P1 step 1b scales it to max(64 MiB, 16 B per source byte), see
    `fast-builds.md` Step 1b). Last one added after measuring: 2000 fns x 4 params of a 49 KiB alias took 18.7 s / 381 MB
    Debug; with the budget it stops in 0.25 s.
13. (builder, step 5) `Alias.variant` works for enum aliases (`enum_named` resolves aliases). Result alias
    `R.ok(..)` not supported (E0110); bare `ok(..)` with expected `R` works.
14. (builder, review fix) Constants: non-scalar const type or any struct / variant / `new` / array value in the
    initializer -> E0901 before checking it (hoisted pass runs before fields resolve). `[1, 2][0]` moves from
    E0102 to E0901.

## R3 merge checklist (grammars + LSP)

- Tree-sitter / TextMate: `type` item, `SliceMut` builtin, `[expr; expr]`, expressions inside type `[...]` suffix;
  `scripts/check-editor-grammars.py` cases.
- LSP: `resolution.cpp` alias symbols (definition, hover with both spellings); `display_type` cases `Type::Array` +
  SliceMut.
- Merge R1c to main first; LSP branch rebases (edits `checker.cpp`, `crux.hpp`, `modules.cpp`, `parser.cpp`).
- ROADMAP R1c item 7 -> "Formatter accepts new syntax"; grammars/LSP line moves to R3.

## Implementation notes

### Phase R1c-1 (steps 1-7, frontend)

Commits (replayed onto Crux main ea4b7ed): 6217c34 lengths, 039142b repeat, fb0a314 SliceMut, ac6c27b
slice(), ecbe936 aliases, 3bb3618 while (true), 5677652 formatter. No `src/lowering/*` / `llvm_backend.cpp` edits.

- Lengths: `Type::length_expr` keeps the parsed expression; `fold_length` (checked u64, + - * /, consts any integer
  type) runs in `resolve_type`. Const pass hoisted before signatures (`Checker::constants()`, `program.order`), so const
  diagnostics now precede signature diagnostics. Const initializer call: unknown callee E0100, known callee E0901
  (Calls #11).
- Repeat `[v; N]`: `Expr::ArrayRepeat` + `count`; needs an expected fixed `T[N]` (else E0102), copyable T. Borrow
  checker evaluates `v` once. Building one gave E9000 "unchecked literal reached LLVM lowering" until step 8.
- SliceMut: `Type::slice()` = any reference to an unsized array. SliceMut -> Slice coercion = `&*e` shared reborrow, so
  the borrow checker freezes the mutable view while the shared one lives. Native SliceMut needed no backend change.
- `x.slice(s, e)`: `Expr::Subslice`. Result inherits the operand's loans when the base is a view (deref of a
  reference) and the result is shared or not a place; otherwise a new loan on the base place. Start/end run while the
  base reservation is held. Findings: `m = (move m).slice(1, n)` in a loop passes (Calls #10 satisfied);
  `m = m.slice(..)` in a loop is E0902 (reborrow of itself). Return elision follows existing rules (one view param ->
  elided `from`). `slice()` with no args is E0102.
- Aliases: resolved once in the declaring unit, memoized (`TypeAlias::resolved`), pre-resolved at the end of each
  unit's const pass so unused aliases still report cycles. Display-only `Type::spelling`; mismatch text
  `Bytes (= u8[4])`. `Alias.variant` works via `enum_named`. Bounds + measurements: Calls #12. `interface_text`
  emits `type Name=<canonical>` for pub aliases (fingerprint changes when the target does; tested).
- `while (true)`: per-loop break-flag stack; break inside an `if` still counts. Native O0/O2 return from inside the loop
  works; result obligations and drops behave (lowering already tolerates the unreachable exit block).
- Formatter: `;` in a List -> space; no inserted trailing comma in a repeat literal. Pre-existing bug fixed: signature
  ignored trailing commas only before `)`/`}`, so `trailing_commas="multiline"` refused every wrapped array literal
  (`]` added). arrays + aliases joined the config matrix; `examples/arrays_views.cx` seeds idempotence + fuzz
  replay.
- Verification: every new test shown failing on the previous step's binary. Row-level count (failfast off) for
  `test_array_slice_method` on the step-3 binary: 35 of 40 rows fail; 5 pass because the old binary already gave
  the same code (SliceMut from a fixed array / shared view E0102, one-argument and `i32` bounds E0102, returning a
  local's view E0204). An earlier step-4 note gave a different count from a failfast run. Ad hoc formatter fuzz
  (token re-spacing, comments, 3 configs, 450 cases on the new fixtures): 0 crashes, 0 unstable outputs; 56 safe
  refusals (E0902), fewer than the same fuzz on the old scalars/results fixtures (148/300), so not new-syntax
  specific.
- Review fixes: subslice and index bound reservations pop by stack position (erase-by-value also dropped equal
  outer entries -> E9000 on `two(s, s.slice(0, 1))`); composite constants E0901 (Calls #14); per-module name
  maps for constants and aliases (30k aliases 16 s -> ~1 s Debug; scaling test compares against a baseline
  program). Module-import lookups in modules.cpp still scan per imported name (pre-existing).
- Not validated: grammars + LSP (R3 merge checklist); `R.ok(..)` through a Result alias (E0110, Calls #13).

### Phase R1c-2 (steps 8-11, lowering)

Commits (on ea4b7ed; backups `r1c-pre-step9-rebase` = bb881c6, `r1c-phase2-pre-crux` = a19c7a3): 4feb619 repeat
lowering, 4165622 subslice, 2380e66 float casts + panic text, 42c7bc3 phase end (capabilities, 0.3.10, docs), bd2f41d
clang-format (steps 9-10 commits are not format-clean alone; HEAD is). No new builder
escapes (`check_lowering_escapes.py`: assume 5, constant 0, raw 0, value 4, unchanged).

- Repeat `[v; N]` (`Backend::repeat`, `construct` beside ArrayLiteral): an all-zero constant element folds to
  `zeroinitializer` / `zero(dest)` (memset); otherwise `v` is evaluated once, then a scalar is stored by
  `counter_loop(N)` (N = 1 stores directly), and a memory element is built into element 0 and copied to 1..N-1 by
  `counter_loop(N - 1)`. N = 0 still evaluates `v` once (memory elements into a scratch slot). IR O(1) in N: 1 MiB
  `[7; 1048576]` builds well under 5 s, `module.ll` < 64 KiB (tested).
- `x.slice(start, end)` (`Backend::subslice`): base storage via `array_storage` (fixed arrays and Slice/SliceMut
  share `{ptr, i64}`); guard `start > end || end > len` (unsigned, before subtracting) -> P0006; data = `offset` /
  `element` at `start`, length `end - start`. SliceMut needed no further backend change. O2 alias test (copy between
  two arrays via SliceMut/Slice, caller reads after callee write) passes against R1b step 7 attributes.
- Float casts: constant (`floating_in_integer_range`, source.cpp) and runtime checks now truncate first:
  `trunc(v) >= min` and `trunc(v) < 2^bits`. Runtime lower bound = `v <= min - 1` when `min - 1` is exact in the
  source float type, else `v < min` (e.g. i64 from f64: `min - 1` rounds to `min`). `-128.5 as i8` = -128 is a value
  row; `-129.0 as i8` traps. The plan's `-0.5 as u8` constant and the `255.5`/`-0.5` flips are value rows.
- Panic text: `@.panic.<code>` (`P0001` overflow, `P0002` division by zero, `P0003` shift count, `P0004`
  conversion, `P0006` index out of bounds) is created once per LLVM module on first use; unknown categories are
  a `logic_error`. All loaded units share one module, so "per module" = per program today.
- Runtime paths: `Unit::runtime_path` = path relative to the package `source_root`, else relative to the root
  module dir; fallback to the file name when relativizing fails or would leave the root (`..`). Other packages are
  prefixed with a label: the package name, `name@version` when two packages share a name, else the identity
  (`p_<hex>`). The project tool writes `name` / `version` into the source plan (optional fields, schema still 1);
  text outside a bounded label charset (<= 64 bytes, no `.` / `..`) is dropped, never rejected. The binary
  contains no absolute fixture dir (both slash spellings tested; `--module-root` sibling and dependency rows).
- IR snapshot gate (1890 frozen fixtures, 3780 builds, debug + release): step 8: 2114 IR files byte-identical, 12
  fixtures E9000 -> ok (repeat programs); step 9: 2126 identical, 40 E9000 -> ok (subslice programs); step 10: all
  2166 differ raw (source path + panic globals) and all are equal after masking those globals, panic operands and
  float-cast bound constants (52 files change bounds).
- Every new test shown failing on the previous step's binary (private copies, not `build/cruxc.exe`).
- Review fixes (PASS with SHOULD/NIT): privacy fallback rows (`..` mutant fails), dependency label (old binaries
  print `p_<hex>/`), inexact float lower-bound traps (mutant without the `v < min` check fails), `[-0.0; 2]` sign
  check (`1.0 / x`; mutant folding -0.0 to zero fails).
- Capabilities gain `repeat_literals`, `constant_lengths`, `mutable_slices`, `subslicing`, `type_aliases`; CMake
  0.3.10.
