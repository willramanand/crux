# Coval arrays, views, text conversion and type aliases

Approved user amendment, 16 November 2026. Fills gaps in sections 5 and 10 of `Coval_Language_Spec_v0.md` and in
`Coval_Std_Imports_Amendment.md`. Original attached artifacts remain unchanged.

## Array repeat literal

`[value; N]` creates an array of `N` copies of `value`. It requires an expected type `T[M]` with `N == M`. `value`
is checked against `T` and must be copyable; it is evaluated once. `N` follows the array-length rule below.
`[a, b, c]` keeps its existing meaning.

## Array lengths

An array length is a compile-time integer constant expression of type `usize`: integer literals, names of
declared integer `const` items, and `+ - * /` (plus parentheses) over them. Overflow, division by zero and
negative results are compile-time errors. `const fn` calls become valid lengths once constant evaluation of
`const fn` exists; until then they are rejected with an unsupported-feature diagnostic.

## Views

- `Slice<T>`: shared view of contiguous `T` (pointer + length). Created from a shared borrow of an array or an
  existing view where `Slice<T>` is expected.
- `SliceMut<T>`: exclusive mutable view of contiguous `T`. Created from `&mut` of a mutable array place or an
  existing `SliceMut<T>` where `SliceMut<T>` is expected. Follows exclusive-loan rules; a `SliceMut<T>` coerces to
  `Slice<T>` as a shared reborrow.
- Compiler-known operations on arrays and views: `x[i]` (bounds checked), `x.len()`, and `x.slice(start, end)`.
  `slice` checks `start <= end <= len` at run time (panic: index out of bounds), returns a view of the same
  mutability as its operand (a shared view from shared access), and carries the operand's loan. No range syntax.
- Both are compiler-known names available without import, like primitive types.

## Bytes to text

- `std::string::utf8::view(bytes: Slice<u8>): StringView fails Utf8Error` validates and returns a view carrying
  the loan of `bytes`. It is written in Coval: the validator is ordinary std code, followed by one reviewed
  `unsafe` primitive that retypes a validated byte view as `StringView` without checking.
- `Utf8Error` reports the byte offset of the first invalid sequence and its kind.
- Explicit lossy replacement (`U+FFFD`) arrives with owned `String` and allocators. Until then, std provides
  checked validation and a decode-next operation that reports each invalid sequence, so callers can replace it
  themselves.

## Imports for text types

String literals have type `std::string::StringView` without any import. Naming `StringView` or `String` in source
requires an explicit import (`import std::string::StringView;`) or a qualified path. The only implicit names are
primitive types and compiler-known views (`Slice<T>`, `SliceMut<T>`).

## Stack exhaustion

Stack exhaustion (deep recursion or large local values) is a panic category: `P0007 stack overflow`, reported with
a best-effort source location. Implementations must probe stack frames so exhaustion never skips a guard page or
corrupts memory. Until the runtime handler exists (OS layer), the probed OS fault ends the process without the
message. Maximum value size and default stack size are implementation limits, documented by each implementation and
diagnosed at compile time where static.

## Clarifications from the 2026-11-16 audit

- Float-to-integer `as`: the value is truncated toward zero first, then range-checked against the target type.
  `-0.5 as u8 == 0`, `255.5 as u8 == 255`; `256.0`, `-1.0`, NaN and infinities trap.
- Public interfaces: a `pub` function signature, `pub` struct field or `pub` enum payload must not mention a non-`pub`
  type (error). Aliases are checked through to their target.
- Divergent loops: `while (true)` (literal `true`) with no `break` targeting it never completes normally, so code after
  it is unreachable and a missing return after it is not an error.

## Transparent type aliases

`type Name = Type;` (optionally `pub`) declares a synonym: `Name` and `Type` are the same type in every check,
including identity, traits and diagnostics, which show both spellings. Aliases are items: they follow `pub`,
explicit-import and collision rules, and can be imported like other declarations. Cyclic aliases are errors.
Aliases do not create distinct types; use a wrapper struct for that. Generic aliases (`type Bytes<T> = ...`)
wait for general generics.
