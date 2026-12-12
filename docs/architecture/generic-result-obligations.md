# Result obligations in generic bodies

## Problem

Section 9 requires every result to be handled, propagated, returned or
explicitly discarded. A generic parameter can name an integer in one call
and a result in another. The generic body must remain usable for the first
call even when it does nothing with its argument.

For example, a generic owner with an optional field can hide a result in a
consuming method.

```crux
struct Holder<T> { item: T?; }
drop fn Holder(self: &mut Self) {}
fn Holder.finish(self: Self) {}
```

With `T = Result<i32, i32>` the method abandons a potential result. The
caller can construct an empty holder, but the callee accepts an unknown
holder. It must be valid for a populated one too. The same rule applies
when the owner admits linear values. The runtime guard on optional linear
fields does not handle results.

Ordinary checking currently sees a parameter with no result path. Forced
instance checking sees the substituted field and reports E9000 enclosing
E0301. The type checker, borrow checker and editor should agree on E0301 at
the call that supplies the incompatible argument.

## Alternatives

* Marking every parameter as a result would reject functions that correctly
  drop ordinary values. Banning result arguments would reject valid
  forwarding, explicit discard and wrappers that carry the result onward.
* Rechecking each concrete instance scales with the number of substitutions
  and leaves the editor dependent on a code generation pass.
* Marking the union of result-bearing substitutions before borrow checking
  avoids instance cloning. A new call could invalidate a cached library
  body. This also loses the source of individual duties when several
  parameters have different substitutions.
* Infer requirements on individual type parameters as part of the normal
  ownership analysis. A body that drops `T` requires a result-free `T`
  there. Returning `T` or explicitly discarding it imposes no such
  requirement. Validate summaries against calls after checking the bodies.

## Recommendation

Use the last approach. Keep existing definite result and linear duties
intact. Represent possible results in the existing sparse projections
during the check of an open body. When a projection is abandoned, record
which parameter must be result-free and the site of that loss. An opaque
linear parameter can carry both duties. An error exit or a guarded
destructor may release its linear duty, while a result still needs
handling. An optional known to be empty contributes no payload. A
reference, a raw pointer and the signature of a callback store no
result. A call returning a parameter produces the corresponding duty.

Propagate requirements back across generic calls using the checked type
arguments. A call that maps `U` to `Box<U>` carries a duty only through
the fields that actually store it. Follow the existing generic call edges
and stop once each function and parameter pair has been reached. A
concrete call whose argument contains a result is an E0301 at the call,
with the cause tied to the generic body. Preserve summaries across library
reuse, editor root rechecks and standard library snapshot hydration.

Keep work bounded by generic bodies, stored type positions and call edges.
Record summaries in unit-local storage while borrow checks run in parallel.
Propagate after joining workers. Measure the cost on code with no relevant
calls, many substitutions, recursive wrappers and standard library imports.

## Verification

Compare check, build, forced instance checks and editor diagnostics. Cover
ordinary and linear-admitting owners, optional, nested and distinct slots,
direct and forwarded calls, overwrites, error exits and live output from a
callback. Exercise valid explicit discard, moves, returns, known empty
locals and ordinary values. Verify warm imports and editing a call without
changing its provider. Keep the concrete instance check as an independent
oracle.
