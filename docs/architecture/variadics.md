# Variadic arguments

Design for functions taking a variable number of arguments. Models: C# 13 `params` collections (primary), Rust
(lessons, both ways), C (interop only). User 2026-11-21: support variadics properly; Rust's lack of them (macros +
`&[..]` noise) is not wanted. Calls D615-D624.

## Problem
- Spec defines none for Crux functions. C varargs: E0610 / C shim only (spec §14 Supported C surface and implementation order / §14 C interop diagnostics and verification).
- Crux has no macros (spec §10: format checking is compiler-supported, not macro expansion), so Rust's escape hatch
  (`println!`, `vec!`, `format_args!`) is unavailable; without variadics every `max(a, b, c)` / `log(...)` call
  needs a hand-built array.

## Prior art
- **C# `params`:** last parameter `params T[]` / (C# 13) `params ReadOnlySpan<T>`, `Span<T>`, collections.
  Call `f(1, 2, 3)` or `f(existingArray)`; zero args = empty. `ReadOnlySpan` form = stack, no allocation.
  `params object[]` boxes each value (heap) - the part not taken.
- **Rust:** no variadic fns. Users write `f(&[1, 2, 3])` (slice literal at call: works, noisy) or macros
  (`println!`, `vec!`, `max!` crates). Taken: (1) slices as the carrier, explicit slice still accepted;
  (2) `format_args!` = zero-allocation, compile-time-checked formatting (Crux: string-format.md handlers);
  (3) calling C variadics is stable (amendment §8.2 already covers it) (`extern "C" { fn printf(f: *const c_char, ...) -> c_int; }`);
  (4) defining C variadics (`c_variadic`, `VaList`) unstable for years -> not taken. Rejected: macro-only design.
- **C / C++:** `va_list` unchecked -> interop only. C++ parameter packs / Zig `anytype` tuples = typed
  heterogeneous variadics, generics-time (below).

## Approach
1. **Homogeneous `params` (D615):** `fn max(params values: Slice<i32>): i32`. Only the last parameter; at most one
   per function; type must be `Slice<T>` (read-only view). Call `max(3, 9, 4)`: compiler builds a stack array
   `i32[3]` in the caller frame, passes its view. No allocation, no hidden heap (spec §10 allocation visible).
2. **Explicit slice (D616, restricted by D-C208):** `max(values)` with a `Slice<i32>` argument, or `max(&arr)` with
   an array written `&arr`, passes it through (C# + Rust `&[..]` habit). Rule: exactly one argument already of type
   `Slice<T>` or written `&arr` -> pass-through; else every argument is an element. A bare `T[N]` argument
   (`max(arr)`) is an error with the fix "write `&arr`" (spec §4: a borrow is written, never implicit). Ambiguity
   when `T` itself is a slice type -> pass-through wins, element form needs `[x]` (C# rule).
3. **Zero args (D617):** empty slice, no array emitted.
4. **No `SliceMut` params (D618):** the caller's temporary array is invisible; mutation would be lost. Mutable
   in-place APIs take an explicit `SliceMut<T>`.
5. **Element conversion + borrowing (D619):** each argument checked against `T` like an ordinary parameter (literal
   typing, no extra implicit conversions). Elements are copied / moved into the temp array; the view borrows that
   array for the call only; `own T` elements move in and the callee's view cannot move them out (linear /
   destructor types: temp array elements destroyed after the call in reverse order, ordinary §9 rules). Borrow
   checker sees an array literal + call (no new rules).
6. **Overloading:** Crux has no overloading -> no C# "expanded vs normal form" tie-break rules needed (D620).
7. **Defaults + named arguments (D-C208, D-C200):** Crux has neither: L6 is cut (user 2026-11-22,
   core-ergonomics.md §6); optional inputs use an options struct with field defaults + the contextual initializer
   (`fn log(options: LogOptions, params bytes: Slice<u8>)`, `log({ level: 7 }, 8, 9)`). So no default-before-`params`
   ambiguity and no named `params` argument exist; D-C208's pass-through rule (item 2) is the remaining restriction.
   D-C209 is moot.
8. **Heterogeneous (D621):** no `params object[]` / `any`. Formatting = interpolation handlers (string-format.md).
   Typed packs (`fn log<..Ts: Format>(params args: Ts)`-style) deferred to generics (spec §11) and only if a real
   use beyond formatting appears; design then, not now.
9. **Calling C variadics (D622 = spec §14 C variadic imports, approved; this doc defers to it):**
   `extern C fn printf(format: const c_char*, ...): c_int;` imports only. Each variadic argument must already
   have its C default-promoted type (`c_int`+ integers, `f64`, raw pointers); `f32`, `bool`, 8/16-bit ints,
   aggregates -> E0870 with the explicit `as` fix (no implicit promotion, [T5]). Per-target variadic ABI [T6].
10. **Defining C variadics (D623 = amendment §8.2 E0871):** not supported (no `va_list` in safe Crux; Rust's
    `c_variadic` still unstable). C shim per interop addendum.
11. **ABI (D624):** a `params` function is an ordinary function taking `Slice<T>` (ptr + len) - C-callable
    through the existing slice ABI rules, stable in `crux abi` output; `params` is call-site sugar only.

## Phases + roadmap slots
- **V0 (R5, with first std APIs that want it; needs only `Slice<T>` + array literals):** parser (`params` keyword,
  last-param check), checker (D615-D620), lowering = stack array + view, formatter, grammars, LSP signature help
  (shows `params`, highlights the current element index), hover.
- **V1 (C interop M3):** amendment §8.2 as written (E0870 / E0871); nothing new here.
- **V2 (after spec §11 generics):** revisit D621 only with a concrete use case.

## File map (V0)
src/parser.cpp (parameter list); src/checker.cpp (call argument matching); src/lowering (call args -> stack array
+ view, reuse array-literal lowering); src/formatter.cpp; editors grammars (`params` keyword); src/lsp signature
help + hover; spec §4 (declarations) amendment line; manual chapter on functions.

## Verification plan
- Conformance cases: 0 / 1 / N elements, pass-through slice + array, slice-of-slice ambiguity, `params` not last,
  two `params`, `SliceMut` refused, `own T` elements moved + destroyed in order (destructor log), borrow error when an
  element borrows something the callee's other `&mut` param holds (E0202).
- Negative case `neg_params_bare_array` (D-C208): `max(arr)` with `arr: i32[3]` -> error with fix "write `&arr`";
  `max(&arr)` and `max(view)` (`view: Slice<i32>`) pass through.
- IR: no allocator calls; stack array sized N; zero-arg call emits no alloca.
- C interop (V1): amendment §8.2 checks (`printf` with c_int / f64 / pointer; f32 / bool / slice -> E0870); Win + Linux.
- Fuzz: parser harness seeds with `params`.
