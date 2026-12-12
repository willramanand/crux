# Lowering a match with no continuing arm

The checker sets `Expr::terminates` when every arm exits. The integer, struct and
enum match emitters then finish the current block and produce no joined value.
That is enough for a statement or a direct return. In a larger expression, the
enclosing operation still needs a place to emit instructions. For example,
`f(match n { 0 => { return 1; }, _ => { return 2; }, })` must lower without
calling `f` on either path. Asking for a joined scalar here gives E9000.

## Approach

Keep statement matches and direct returns on their existing terminal path in
`src/lowering/statements.cpp`. At the expression boundary in
`src/lowering/expressions.cpp`, share one helper between scalar evaluation and
construction into memory. Declare it in `src/lowering/backend.hpp`.

After emitting a terminating value match, require the current block to have
ended. Begin a fresh block with no incoming edges. The enclosing expression
can finish lowering there. A scalar needs a typed poison value in this block.
An aggregate already has storage and a void expression needs no value. No
execution can reach these operations. Each returning arm runs its own cleanup.

The continuation has to be local to this expression. An enclosing short-circuit
operation or another match arm may still reach its own join. These live paths
keep their values and cleanup. Ordinary value matches keep their existing join
and result checks.

## Verification

Exercise typed bindings, arguments, arithmetic, nested arms and short-circuit
paths in debug and release builds. Check observable results and exact resource
cleanup. Repeat with both IR sinks, inspect the emitted control flow and verify
the fast backend runs without LLVM fallback on a scalar probe. Keep the
intentional IR type mismatch regression failing with E9000.

## Implementation notes

`Backend::match_expression` handles both representations after `matching`
emits the arms. Direct returns call `matching` itself. In the nested-arm test,
the live outer arm supplies its original value to the outer join. The other
input comes from the isolated block. Both inner branches end with their own
returns. The argument test checks that a temporary allocated before the match
is released once on either exit.
