# Async: `std::task`, `async fn`, `await`

An operation is a value that finishes by being polled (docs/architecture/async.md). `poll`
returns `Poll.ready` with the result, or `Poll.pending` after arranging for the context's
`Waker` to fire. Nothing runs by itself: an executor polls. `std::task::block_on(op)` busy-polls
on this thread; `std::task::reactor::OsReactor.block_on(op)` sleeps in the OS between polls
(Windows `WaitForMultipleObjectsEx`, Linux epoll). Nothing here is linked unless a program
imports it.

## Leaves: `task::Operation`

A leaf implements `task::Operation` by hand. A native wake source registers through the
context (`cx.register(&handle)`); dropping the returned registration deregisters it, so
cancelling an operation is dropping it. `timer::sleep(d)` is such a leaf:

```crux run expect-exit=0
module manual::async_leaf;

import std::task;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    // No reactor in the context: the sleep blocks in place.
    if (task::block_on(timer::sleep(Duration.from_millis(1))) != null) {
        return 1;
    }
    match OsReactor.new() {
        ok(reactor) => {
            var r = move reactor;
            match r.block_on(timer::sleep(Duration.from_millis(1))) {
                ok(error) => {
                    if (error != null || r.len() != 0) {
                        return 2;
                    }
                },
                err(e) => {
                    return 3;
                },
            }
        },
        err(e) => {
            return 4;
        },
    }
    return 0;
}
```

## `async fn` and `await`

A call of an `async fn` returns a noncopyable operation and runs nothing. `await op` inside an
`async fn` finishes `op`: an `async fn` call or any `task::Operation` value. A fallible
operation (`R fails E`) awaits to a result, so `try await f()` propagates its error. `build`
compiles an `async fn` to a state machine: its locals live in the operation frame, each `await`
is a resume point. Dropping an operation before it is ready (cancellation) drops exactly the
locals and pending child operation alive at its last suspension; polling one again after it
returned `ready` panics (P0012).

```crux
module manual::async_fn;
import std::task;

enum LoadError { missing }

async fn size(n: u32): u32 fails LoadError {
    if (n == 0) {
        return err(.missing);
    }
    return ok(n * 2);
}

async fn total(): u32 fails LoadError {
    let a = try await size(20);
    let b = try await size(1);
    return ok(a + b);
}

fn main() {}
```

`await` outside an `async fn` is E0920; awaiting something that is not an operation is E0921:

```crux expect-error=E0920
module manual::await_sync;
import std::task;

async fn one(): u32 {
    return 1;
}

fn main() {
    let x = await one();
}
```

```crux expect-error=E0921
module manual::await_value;
import std::task;

async fn twice(n: u32): u32 {
    return await n;
}

fn main() {}
```

A program with an `async fn` imports `std::task` (its operations implement `task::Operation`;
E0901 otherwise). Not yet (E0901): an `async fn main` (write `fn main()` that runs an executor), generic `async fn`s
and borrowed parameters (R9 step 5), recursive `async fn`s, and an `await` inside `&&`/`||`, a
`match` arm expression, a loop condition, a `defer` or after a call in the same expression (bind
it with `let` first).
