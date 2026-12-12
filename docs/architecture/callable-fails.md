# Fallible callable types

## Problem

The grammar in section 20 permits `fails E` after the result type of a
function pointer or call interface. The parser currently accepts that suffix
on declarations and closure literals only. A generic bound or callback
parameter must repeat `Result<R, E>`.

## Approach

Parse the suffix once where a callable spells its result. Construct the same
result type as `Result<R, E>`. An omitted result still means `void`, and a
callable type needs an explicit `: void` to use the suffix. Declarations retain
their existing shorthand.

An enclosing signature has priority over its unparenthesized result. In
`fn make(): fn(): i32 fails E`, the factory can fail. In
`fn make(): (fn(): i32 fails E)`, the returned function can fail. Delimiters
around parameters, type arguments and grouped types start a new scope. The
same rule handles a callable type whose own result is another callable.

## Implementation and verification

Use the type parser in `src/parser.cpp` and mirror the binding rule in
`tools/fmt-cx/layout.cx`. Keep the existing depth guard and single-pass
type-argument scan. Give the scanner enough information to recognize explicit
arguments such as `own FnMut(i32): void fails E`. Keep ordinary calls in
comparisons out of the type grammar.

Only `own` before `Fn`, `FnMut` or `FnOnce` commits the expression scan to a
call interface. The name alone can be a function call and even `&Fn(x)` can
borrow a call result in `f(a < b, &Fn(x), c > (d))`. Two tokens of lookbehind
at the opening parenthesis distinguish the owned form. Borrowed callable
types can use a type alias in explicit expression type arguments.

Exercise the checker and native calls in `tests/test_compiler.py`. Cover
signature mismatches, missing error types and the existing factory syntax.
Check both layout and rendering against the C++ formatter through
`tests/test_fmt_cx.py`. The event dispatcher in `tests/ergonomics` exercises
owned callbacks in explicit type arguments.
