# Linear parameters in generic bodies

## Problem

Section 9 requires a generic body that accepts a linear argument to consume it
on every successful exit. The admission checks for `<linear T>` knew that `T`
could be linear, but the borrow checker saw an opaque type without an
obligation. A function as small as `fn lose<linear T>(x: T) {}` passed
ordinary checking. The optional concrete instance check later reported an
internal error when a caller supplied a linear struct.

## Approach

Attach the obligation to the scoped parameter while resolving generic bounds
in `src/checker.cpp`. A body must be valid for every admitted argument, even
if its only caller supplies a plain integer. Use the existing type traits so
instances, projections, snapshots and nested owners can carry the same
information. Concrete substitution replaces the parameter with the actual
type, including its own obligations.

In `src/borrowing.cpp` an opaque linear parameter contributes one root path.
There are no visible fields to traverse. A by-value method in the defining
module of a linear owner can end the owner's root. It must still transfer or
consume each live field. A pointer or a borrowed reference adds no ownership
of its target. Error exits keep the existing rollback rules. Concrete async
frames still need to prove that rollback is available at cancellation.

Containers implementing ownership with raw storage must explicitly destroy
remaining initialized values as part of cleanup. Keep the lifetime of the
storage and the order of destruction intact when adapting these paths.
Thread and job packets move the optional result into a local slot on the
last release. The packet is freed before that slot is destroyed. The last
strong reference to an atomic shared value destroys it after the acquire
load and before releasing the weak share.

The root of a generic receiver depends on the method's actual owner
arguments. A member that narrows an owner parameter to non-linear values
retains that restriction. A generated closure inherits all parameters in
scope, so its obligations come from the fields it captures. An unused
parameter in the enclosing declaration supplies no storage.

A callback returning a linear value acquires no obligation from the
signature alone. Calling it creates a value that the caller must consume.
An unboxed closure still owns each value moved into its environment.
Boxing a closure with a live linear capture is E0208 under the same
section 9 rule as other heap allocations. A suspended operation already
owns its rollback and can still move into a callback. The restrictions
on bypassing cleanup of erased callbacks remain in force.

## Optional fields in consuming methods

Under D1092 the destructor can release a direct optional linear field.
The generated drop code traps with P0009 if the field is still set. Keep
all paths active while checking the body. At a successful exit only the
receiver's guarded fields can remain. Non-optional fields, the caller's
ownership of the root, overwrites and cancellation checks retain their
usual rules. A null niche represents a raw pointer or a C function pointer.
Neither type can contain a linear obligation.

## Existing limitation for hidden results

A result visible to the checker still needs handling on every exit. An
opaque parameter can also acquire a result obligation only after concrete
substitution. With a generic owner holding `item: T?`, an empty destructor
and an empty consuming method, `T = Result<i32, i32>` already passed normal
checking and building before this change. Forced instance checking reported
E9000 with an inner E0301. This issue needs separate work to propagate
result obligations back to the consuming call. It applies even if the
owner admits only non-linear arguments.

## Verification

Exercise unused parameters, discard, overwrite, nested ownership, borrowed
access, consuming methods and explicit error returns in `tests/test_compiler.py`.
Compare ordinary checking with forced instance checking. Test plain and
linear instantiations, scoped parameters with the same spelling, cache
hydration and standard library users. Check existing consumer packages for
new diagnostics before integration.
