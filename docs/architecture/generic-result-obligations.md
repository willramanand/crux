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

Previously ordinary checking saw a parameter with no result path. Forced
instance checking saw the substituted field and reported E9000 enclosing
E0301. The check command, build command and editor now agree on E0301 at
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

## Decision

The ownership analysis infers requirements. It keeps existing definite
result and linear duties intact. It represents possible results in the
existing sparse projections during the check of an open body. At a loss
site it records which parameters must be result-free. An opaque
linear parameter can carry both duties. An error exit or a guarded
destructor may release its linear duty, while a result still needs
handling. An optional known to be empty contributes no payload. A
reference, a raw pointer and the signature of a callback store no
result. A call returning a parameter produces the corresponding duty.

Earlier arguments stay live while a later `try` or a `return` in a
match arm can exit the function. A statement inside that arm ends its
own temporaries and leaves the outer argument duties in place.
An interned set of indices records their possible result duties beside
the definite result flag. Matching or propagating a result restores the
outer argument state. An array whose element could hold a result imposes
the same restriction when its layout is used, even if the array is moved.

A by-value match handles the outer tag. An ignored or omitted field can
still carry a result. Nested patterns record the fields they drop, and a
catch-all can discard payloads from variants that earlier arms did not
fully cover. A guard can fail, so a guarded arm leaves its variant open
to the catch-all. A borrowed match leaves the payload with its owner.

When every arm is a catch-all, the patterns alone do not identify the
scrutinee. Lowering uses the checked type to distinguish a struct or
tuple from an enum. A by-value catch-all drops the whole struct on exit
from the selected arm. Nested matches use separate drop flags so that
cleaning up an inner value leaves the outer cleanup active.

Each worker records generic calls in its unit. Calls use the resolved
declaration and type argument positions. A call that maps `U` to `Box<U>`
carries a duty only through fields that actually store it. The worker
follows stored types with a visited set and checks parameter scopes.
After the workers join, a queue propagates each requirement to callers
once, including across recursive calls. The checker reports E0301 on a
concrete call that violates a restriction. It names the callee, parameter
and actual type.

## Associated types

An empty reader can return a result. A reader storing a result might
instead produce an integer. The checker therefore tracks `I` and each
member such as `I.Item` separately. In this example `lose(&s)` reports
E0301 for `I.Item`. Changing the body to `discard x.get();` handles the
result and permits the call.

```crux
interface Get { type Item; fn get(self: &Self): Self.Item; }
struct S impl Get {}
type S.Item = Result<i32, i32>;
fn S.get(self: &Self): Result<i32, i32> { return ok(1); }
fn lose<I: Get>(x: &I) { let y = x.get(); }
fn main() { let s = S {}; lose(&s); }
```

The worker records calls with associated types even when the receiver
stores no result. After workers join, the checker resolves required
members against each implementation. A value stored in a generic wrapper
follows the same field checks as a direct argument.

When a function passes `T.Inner` to `lose`, its parameter records an edge
from `Inner` to the declaration of `I`. Resolving this edge can report a
loss of `T.Inner.Item`. Recursive calls can revisit the same declaration
with different receivers. The checker follows each distinct receiver
once per call and declaration, subject to the borrow work budget and a
limit of 256 forwarding steps for growing receivers.

A method call on `T.Inner` can also produce `T.Inner.Item` directly.
The checker resolves `Inner` first, then uses that member's bounds to
look up `Item`. When a wrapper depends on a single projection, the
forwarding edge retains the wrapper. For example, a recursive call on
`Wrap<I.Inner>` must check the item type that the wrapper exposes.
Specializing that edge lets the checker recognize a repeated receiver
without growing the path on every pass through the generic body.
Nested wrappers keep the full type expression on the edge. The checker
walks type arguments and composite types from their leaves upward. It
visits shared nodes once and rebuilds only the parts that contain the
selected projection. A callback signature or pointer can mention a
result type while the value itself stores no result.

Editor root checks reuse these requirements on imported declarations.
Editing a generic provider invalidates its dependent checks. Standard
library snapshot version 10 stores the direct requirement, projected
members and references to forwarding targets. Older snapshots are rejected.

## Verification

An associated type can also carry a loan. A forced check of
`iter::count(iter::once(1))` sees `i32?` as the return type of `next`,
so it needs no loans from the receiver. When the item borrows a slice
element, the check still follows the loans carried by the iterator.

The instance check also uses the same receiver views as the generic
body. Within the defining module it uses the fields a method reads or
writes. Across modules it uses the exported view. A method that writes
one field may take a shared reference to another field, but a reference
to the field it writes still conflicts.

Compare check, build, forced instance checks and editor diagnostics. Cover
ordinary and linear-admitting owners, optional, nested and distinct slots,
direct and forwarded calls, overwrites, error exits and live output from a
callback. Exercise valid explicit discard, moves, returns, known empty
locals and ordinary values. Verify warm imports and editing a call without
changing its provider. Keep the concrete instance check as an independent
oracle.
