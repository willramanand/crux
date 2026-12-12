# Implicit moves on return

Returning a named owner used to require a different spelling from returning a
fresh value. Both transfer ownership to the caller. A return now supplies the
move for a noncopyable local, parameter or field rooted in an owned binding.
This includes a receiver taken by value. An explicit move remains valid.

## Implementation

In `src/checker.cpp`, normalize a checked return operand to the same move node
as an explicit move. The checked tree distinguishes result constructors from
calls, references from owners and copies from transfers. Visit only the values
delivered by a branch, a built-in result constructor or a transparent coercion.
Conditions, guards, ordinary arguments and initializers keep their usual rules.
Inferred expression bodies take the same path once their result type is known.

The borrow checker still validates each transfer. Lowering uses the existing
partial-move records and cleanup flags, so moving a field leaves its siblings
live and a branch moves only its selected value. A closure still needs an
explicit move capture to own an outer resource.

The closure environment parameter has to be chosen before checking the
closure body. During capture rewriting, inspect the projected type of any
returned move capture. A noncopyable result taken from that capture requires
a by-value environment and makes the closure `FnOnce`. Returning a copyable
field leaves the environment available for another call. The typed return
pass then handles the environment field just like any other owned field.

## Verification

Compare implicit and explicit transfers in compiler tests, including cleanup
traces from both native backends. Check invalid extractions, outstanding loans,
deferred reads and ordinary arguments. Exercise editor diagnostics, the generic
identity seed in the borrow model, and the original method and generic scenarios.
