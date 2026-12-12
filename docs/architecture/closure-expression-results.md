# Expression results in closures

## Decision

LD-032 makes a closure's signature local to the literal and its immediate
context. In `fn(v: i32) => v * 2` the expression supplies the result. A
later call cannot choose the type. Block bodies, named functions, an explicit
`: void` and an explicit `fails` keep their existing rules. Inferring the
types of unannotated parameters is separate work.

## Checking order

The parser lifts a literal to a function. Its body normally checks after the
enclosing function. Today the temporary `void` result can escape as a pointer
type or a generic argument before the expression is checked.

Mark an omitted result at the arrow. Once captures have types and their uses
have been rewritten, check that expression once in the lifted function's own
scope. Keep the module declarations and symbol numbering, and isolate the
enclosing function's locals, control flow and unsafe context. Publish the
result before pointer conversion, interface coercion or generic unification.
Keep a statement for an actual void expression. A value becomes a return, so
the ordinary rules for moves, cleanup and handling a `Result` apply.

An immediate callable signature can provide a concrete result type, for
example to type `ok(1)`. A call with no such context must stand on its own.
Borrowed results need the provenance checks of an explicit signature.

## Verification

Exercise typed and zero-argument literals, captures, generic bounds and
result constructors. Check explicit void and block controls, conflicting
later calls in both orders, missing result context, ownership and unhandled
results. Bound failures must identify the user's closure and its signature.
