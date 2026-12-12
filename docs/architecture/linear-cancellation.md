# Linear values in cancellable frames

Dropping an operation before its first poll or while a child is pending can end
an owned linear value without executing the code that would consume it.
Generators have the same problem before the first call to `next` and after
each yield. Dropping the frame runs synchronous cleanup and cannot suspend.

Treat cancellation as an error exit. Require a destructor for every live
linear obligation at each cancellation point. A destructor on an unrelated
field does not provide rollback. An empty optional and a value already moved
out have no such obligation. The success path still requires consumption.

## Checking the frame

The constructor owns its by-value parameters immediately. The transform in
`src/async_transform.cpp` lifts suspension points into separate statements.
Use the resulting order to check pending obligations with the control flow
and projection facts in `src/borrowing.cpp`. For example, in
`take(move t, await child())`, the suspension precedes the move in the frame.
Check each concrete generic instance after substitution. Report E0208 at the
parameter or suspension. Leave the guarded cleanup in `src/lowering/async.cpp`
in charge of destruction.

Replay the ordinary borrow analysis only on normalized bodies with linear
slots. Check the constructor before granting a consumer's exemption, and
check pending paths after evaluating the operand of each suspension. At
`yield` the caller owns the yielded value. At `await` the frame still owns a
temporary child until the child completes. A summarized payload can hide
several linear roots, so inspect each distinct type in the summary. Charge
the same work meter as the rest of borrow analysis. Preserve the original
body's inferred replacement facts.

## Keeping cleanup available

An operation with no arguments can create a transaction and then await a
pending child. At revision `f0363e1d4` a native probe polled two such operations
once each. Ordinary scope exit printed the rollback message. Calling
`memory::forget` on the second operation skipped rollback. Passing the
operation to an ordinary generic helper that used `forget` or a safe
`Uninit.write` also skipped rollback.

Callers see an opaque frame. The signature and type stay the same as the
frame acquires or releases values. Mark all generated operations and
generators as potentially releasing linear values, including trivial frames.
This conservative rule keeps changes to the body from changing what callers
can do. The marker propagates through owning fields and existing checks
reject both ways of skipping cleanup. Check these sites again when a generic
function gets a concrete type. An unsafe write still requires the caller to
recover the initialized value. Ordinary generic containers and executors can
own the frame. Hand-written operations keep their ordinary field rules.

An owned callback can erase the type of a capture. A native probe boxed a
polled operation in an `own FnOnce` and skipped rollback by forgetting the
box. The same happened with a generic helper and a safe `Uninit.write`.
Treat all owned callback interfaces as potentially releasing linear values.
The callback can still be stored, called or dropped. Borrowed callbacks
and function pointers own no environment. The compiler rejects other
owned interfaces with E0901.

The scoped thread and job APIs move the closure into a raw slot before the
worker takes it. Write the value into the slot directly so that a scoped
worker can receive a frame without using `memory::forget` on a second copy.

## Generic owners

A container can own elements in a separate allocation. Looking only at its
fields misses those elements when the allocation is represented by a pointer.
An array list of suspended operations and an array list of boxed callbacks
both need their cleanup. Preserve the restriction through type arguments of
generic owners with a destructor. Borrowing views and uninitialized storage
keep their existing rules.

A linear parameter also gives its owning instance a linear obligation even
when the concrete element is absent from the visible fields. In that case
check the element for rollback at cancellation. When a field holds the
argument by value, use the existing projection facts. An empty optional
field can then stay empty across suspension. This rule uses declarations,
so a dynamically allocated list can require element rollback even when
the list happens to be empty.

When a concrete argument makes a generic struct a linear root, a by-value
`self` method in its defining module consumes that root under the same rule
as a declared linear struct. Instantiation in `src/codegen/instances.cpp`
uses the substituted receiver's root flag. A borrowed receiver cannot end
the root, and the method must still consume all linear fields.

For storage behind a raw pointer, the defining module must uphold the
container contract. For example, `ArrayList.destroy_empty` checks that the
caller has removed every element. Cancellation and error exits instead
run the list destructor. It destroys each remaining initialized slot in
order before freeing the block. Destruction in place avoids moving a
linear element into a fresh local during rollback.

The sealed `memory::Uninit<T>` slot can be empty even when `T` is linear.
The slot itself carries no obligation. Writing a linear value requires
unsafe code, which must account for the initialized contents. Taking a
value out with `assume_init` restores all obligations of `T`. An owning
list that uses these slots still has its own root and its own destructor.

## Measuring frames inside generic values

The checker can instantiate a container before the async transform has
collected a child operation's fields. Give the child a provisional layout
so the checker can validate storage such as a generic pointer's pointee.
The transform replaces this layout when the fields are known.

In `src/checker.cpp`, follow by-value fields from a changed frame back to
its parents. These include other frames, structs, tuples and enum payloads.
Follow arrays and optionals through to the element. Pointers, borrows and
owning indirection stop the walk. Clear cached sizes and depths for the
whole group before measuring any member. A parent declared before its child
then gets the same size and the same 1 MiB limit check as a parent declared
after it.

Run this pass after the ordinary transform and again after concrete generic
frames have their fields. Standalone generic arrays and optionals have no
record in the field graph. The instantiator in `src/codegen/instances.cpp`
checks their size as soon as it substitutes the element type. When generic
frames can change size, it keeps one use site per concrete storage type to
check again after the second pass.

## Verification

In `tests/test_compiler.py`, demonstrate the old compiler accepting a missing
rollback. Cover unpolled arguments, nested values, lifted awaits, branch
joins, consumption before suspension, concrete generic calls and generators.
Trace rollback before the first poll and at successive suspensions in debug
and release. Include completion and a move into a child to check for double
destruction. Check the cleanup and async chapters, the specification and
the migration guide together. Verify the size and alignment of a single-field
wrapper against its operation and run both operations to completion. Check
that two 600,000-byte payloads exceed the storage limit in either declaration
order and through generic containers.
