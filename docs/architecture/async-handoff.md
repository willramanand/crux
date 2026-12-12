# Async operation handoff

An unpolled operation owns every argument, including values the body has yet
to read. The checker used to expose only borrowed parameters to marker checks.
That allowed an operation holding a clone of a non-atomic Shared handle to
cross a thread boundary even though the same closure capturing the clone
directly failed with E0863.

## Contract

Compute Transfer and Share independently from every parameter, including the
receiver. A marker is promised when every parameter has that marker. The result
is delivered to the poller, so it is outside this test. A function annotated
with `@task::local` promises neither marker. A function annotated with
`@task::no_share` suppresses just Share. Transfer still depends on the
parameters and every retained slot. Neither annotation grants a marker.
Callers see this in the signature even when no poll has been lowered.

SQL operations retain exclusive handles in frames that must be movable
into the existing executor. Their arguments can all be shared even though
these handles cannot. Requiring a local operation here would also prevent
ownership transfer. Each SQL function with this constraint declares
`@task::no_share` on its signature.

The pool used to unwrap a boxed connection into a raw pointer at dequeue
and reconstruct it in a later step. Keep the existing owning idle wrapper
through the transition. Its drop function remains armed until unboxing and
its existing Transfer contract covers the whole value.

Verify each promise at suspension. The transform checks slots retained in the
current lexical scope, including locals that still need cleanup, and the
pending child. A binding initialized from the result of an await becomes live
only after that await. A value scoped entirely between polls can stay local.
Check concrete generic frames after substitution. Fail at the suspension with
E0865 and name the slot and marker. A handoff that fails a caller bound keeps
the usual E0863.

## Implementation and checks

The parser and annotation table validate the policy. The checker records it
in the public surface, derives operation markers from the signature and
substitutes generic parameter types. The async transform checks local storage
before sealing the frame. Neither the executor nor the frame layout changes.

Use compiler tests for direct and wrapped handoff, independent markers, local
operations, retained children, generic calls, bounded scopes and successful
thread execution. Check cold, warm and edited callers. Check standard modules
and consumer builds for operations that need an explicit local policy.

## Implementation notes

The constructor still stores every argument before the first poll. The checker
reads declared types for ordinary operations. Generic operations use substituted
parameter fields until frame layout, then read the corresponding parameter slots.
The declaration owns the policy in both cases. It participates in the public
interface fingerprint and uses the existing annotation encoding in snapshots.
Diagnostics from imported frames are merged into the entry stream.

The transform treats a binding as retained until the end of its lexical scope.
This includes drops after a last read and can conservatively reject a binding
that has already been moved. Nested scopes let callers make the lifetime clear.
No marker depends on how many times a child is polled or whether a specific
poll happened to return ready. There is no runtime synchronization or unchecked
exception for a raw pointer.
