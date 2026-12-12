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

Cancellation is an error exit for [linear values](07-cleanup.md#linear-types-cleanup-that-must-not-be-skipped).
An unpolled operation already owns its by-value arguments. At each suspension it
also owns any initialized locals and its pending child. Every live linear value
needs a synchronous rollback destructor (E0208). This rule also applies to local
operations and to generators before the first `next` and after each `yield`.

For example, `take(move ticket, await one())` suspends before `take` receives
the ticket. If rollback is impossible, finish the ticket in a separate statement
before awaiting, or create it after the await. Calling an async function that
takes the ticket by value also requires rollback because the caller can drop
the operation immediately.

An operation can acquire a linear value inside its body even when the caller
passes no arguments. Every generated operation and generator therefore reserves
its cleanup, including one with a trivial body. You can move it into a container
that drops its contents. You cannot pass it or that container to
`memory::forget` (E0102) or safely write it to `Uninit` (E0830).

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

### Moving an operation between threads

An async call stores its arguments immediately. A worker may receive the operation
before the first poll, so every parameter must implement `Transfer` for the operation
to implement it. The same rule applies independently to `Share`. A receiver counts as
a parameter. A call to `thread::start` that captures a non-transferable operation
fails with E0863.

The body must keep those promises whenever it can suspend. The compiler checks all
bindings still in scope at each `await`, including any that only need cleanup, and the
pending child. A mismatch produces E0865. End the binding's scope before suspension,
use a thread-safe value or declare the operation local. A local operation has neither
marker and can run on the calling thread.

Use `@task::no_share` for a frame that owns an exclusive resource, such as a SQL cursor,
and may still move between threads. This annotation withholds `Share` only. Every
parameter and retained value still needs `Transfer` for handoff. Choose at most one
of these annotations and place it before the declaration, including any `pub` modifier.

```crux
module manual::local_task;
import std::shared::Shared;
import std::task;

async fn one(): i32 { return 1; }

@task::local
async fn total(): i32 {
    let n = Shared.new(41);
    let delta = await one();
    return *n.get() + delta;
}

fn main() { discard task::block_on(total()); }
```

### Borrowed parameters

An `async fn` may take borrows. The operation a call returns holds every borrowed argument's
loans until it is finished or dropped, like a `ref struct`: the caller cannot touch the borrowed
place while the operation lives (E0202), and an executor takes it as a `ref` generic
(`block_on<ref O: Operation>`).

```crux
module manual::async_borrow;
import std::task;

struct Swapchain {
    frames: u32;
}

async fn present(s: &mut Swapchain, n: u32): u32 {
    s.frames = s.frames + n;
    return s.frames;
}

async fn twice(s: &mut Swapchain): u32 {
    let a = await present(s, 1);
    let b = await present(s, 10);
    return a + b;
}

fn main() {
    var s = Swapchain { frames: 0 };
    let op = twice(&mut s);
    let total = task::block_on(move op);
}
```

An operation may move after it suspends, so a borrow of its own frame (a local, a by-value
parameter, a `for` loop's view) must end before the next `await`; one still live across it is
E0209 at `build`. Borrows reached through a borrowed parameter (`&mut s.frames`) are fine.

## A frame-loop executor: `std::task::local`

`LocalExecutor` polls tasks that live in the caller's storage. Its entry table is allocated
once (`LocalExecutor.new(capacity)` or `.using(capacity, allocator)`); spawning, waking and
polling never allocate, so a frame loop that respawns into the same `Task` slots keeps a flat
allocation count. `run_until_stalled` polls each woken task once and returns how many it polled
(0: nothing ready, the frame moves on); `run` repeats it until no task is spawned.

```crux
module manual::local_executor;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;

struct Yield impl task::Operation {
    left: u32;
}

type Yield.Output = u32;

fn Yield.poll(self: &mut Self, cx: &mut task::Context): task::Poll<u32> {
    if (self.left == 0) {
        return task::Poll<u32>.ready { value: 1 };
    }
    self.left = self.left - 1;
    cx.waker().wake();
    return task::Poll<u32>.pending;
}

async fn frame_work(n: u32): u32 {
    let one = await Yield { left: 2 };
    return n + one;
}

fn main() {
    var executor = LocalExecutor.new(4);
    var slot = Task.new(frame_work(1));
    var total: u32 = 0;
    var frame: u32 = 0;
    while (frame < 10) {
        if (!slot.is_spawned()) {
            slot = Task.new(frame_work(frame));
            // SAFETY: neither `executor` nor `slot` moves while `slot` is spawned.
            unsafe {
                discard executor.spawn_in(&mut slot);
            }
        }
        discard executor.run_until_stalled();
        if let n = slot.take() {
            total = total + n;
        }
        frame = frame + 1;
    }
}
```

`spawn_in` is `unsafe`: neither the executor nor the slot may move while the task is spawned
(dropping either one first is fine; each unlinks the other). A waker names its entry and the
entry's generation, so a wake for a finished or dropped task is a no-op, even once a new task
holds the entry. A leaf wakes its waker before it returns `pending`, or the task is never polled
again; wakers must not outlive the executor.

For a fallible operation, bind the task and its executor to local variables.
Spawn the task directly, call that executor's `run()`, then take the output and
handle the result. An unsuccessful spawn can leave the output empty, so check
the optional even if the executor has finished. Taking before `run()` finishes
cannot discharge the obligation. Neither can polling until stalled. A pending
task can still produce a result later. If a call through an alias or a branch
leaves completion uncertain, the compiler keeps the obligation and reports
E0301 on an overwrite or unhandled exit.

A program with an `async fn` imports `std::task` (its operations implement `task::Operation`;
E0901 otherwise). An `async fn` may be generic (`async fn run<B: Backend>(dev: &B.Device)`): each
instance has its own operation type, and its body may await generic operations (`FenceWait<B>`)
or other generic `async fn`s. Not yet (E0901): a generic `gen fn`, an `async fn main` (write `fn main()` that runs an executor),
an `async fn` returning a borrow, recursive `async fn`s, and an `await` inside `&&`/`||`, a
`match` guard, a loop condition, a `defer` or after a call in the same expression (bind it with
`let` first). The arms of an `if`, `if let PATTERN` or `match` expression may await
(`let n = if fresh { await load(k) } else { cached };`, `match k { 0 => await load(0), _ => 1, }`):
the await runs only on its arm's path. A `match` (statement or expression) whose arms await needs
a place scrutinee or one that owns no resource.

## Cancel and deadlines: `std::context`

One type carries cancellation and deadlines for every blocking std op. A `CancelSource` owns a
cancel scope; its `Context` (passed as `&Context`) is what work checks or waits on. Cancel is
one-shot. A deadline lives in the `Context` value, so `ctx.with_timeout(d)` narrows it without
allocating; `Context.none()` is never done and `Context.timeout(d)` has only a deadline.
`CancelSource.child_of(&ctx)` makes a scope that ends with its parent. Dropping a source cancels
it (Go's `defer cancel()`). `canceller()` hands the trigger to another thread.

```crux run expect-exit=0
module manual::context;

import std::context::CancelSource;
import std::context::Context;
import std::context::Reason;
import std::thread;
import std::time::Duration;

fn main(): i32 {
    let src = CancelSource.new();
    let ctx = src.context().with_timeout(Duration.from_secs(30));
    let job = CancelSource.child_of(&ctx);
    let job_ctx = job.context();
    let hook = job_ctx.on_done(fn(r: Reason) {
        // Runs once, on the cancelling thread.
    });
    let trigger = src.canceller();
    let t = thread::start(fn [move trigger](): bool {
        trigger.cancel();
        return true;
    });
    // `wait(timeout)` returns the reason, or null when `timeout` (here: none) ran out first.
    if ((job_ctx.wait(null) ?? Reason.deadline_exceeded) != Reason.cancelled) {
        return 1;
    }
    discard (move t).join();
    match job_ctx.check() {
        ok() => {
            return 2;
        },
        err(e) => {}, // io::ErrorKind.cancelled
    }
    let soon = Context.timeout(Duration.from_millis(1));
    if ((soon.wait(null) ?? Reason.cancelled) != Reason.deadline_exceeded) {
        return 3;
    }
    return 0;
}
```

`ctx.check()` fails with `io::ErrorKind.cancelled` or `.timed_out`. Use `ctx.reason()`
to distinguish the two. Calling `on_done(f)` returns a `DoneHook`. Dropping it
deregisters the callback and waits for a callback running on another thread to
finish. A callback can drop its own hook. Deadline expiry alone never runs hooks.

Use `ctx.done()` to await either cancellation or a deadline. It owns a handle on
the scope. Cancellation marks the task ready and interrupts the reactor wait,
including during `OsReactor.run_local` on another thread. Dropping the operation
cancels its pending timer and removes the cancellation hook.

`OsReactor` shares a timer heap across pending deadlines and `timer::sleep`
operations. These consume no OS wait handles. The Windows limit of 63 raw
`WaitHandle` registrations still applies to `OsReactor.register`. Without a
reactor, `timer::sleep` blocks the polling thread and `ctx.done()` needs a polling
executor such as `task::block_on` to notice deadline expiry.

Blocking `std::net` operations and `std::http` servers and clients (`Server.serve*`,
`App.serve*`, `h3::serve*`, `Client`, `H3Client`) take `&Context` directly so the same scope
drives shutdown and request cancellation.

Signals end a scope through `os::signal::cancel_on(signals, canceller)`: Ctrl-C (`interrupt`),
SIGTERM or a console close (`terminate`), SIGHUP (`hangup`, POSIX only) cancel it. A watcher
thread runs the cancel, never the signal handler. Dropping the returned `SignalCancel` puts back
what each signal did before. A Windows service's main fn gets a `&Context` the same way:
`os::windows::service::run_service` cancels it on an SCM stop, and `run_service_or_console` in
console mode on Ctrl-C / console close.

```crux run expect-exit=0
module manual::signal_cancel;

import std::context::CancelSource;
import std::os::signal;

fn main(): i32 {
    let src = CancelSource.new();
    let ctx = src.context();
    let signals: signal::Signal[2] = [.interrupt, .terminate];
    let hook = match signal::cancel_on(&signals, src.canceller()) {
        ok(h) => move h,
        err(e) => {
            return 1;
        },
    };
    // ... serve until `ctx` is done (Ctrl-C / SIGTERM) ...
    discard move hook; // the signals act as before again
    if (ctx.is_done()) {
        return 2;
    }
    return 0;
}
```

## Generators: `gen fn` and `yield`

A `gen fn` is the same state machine without a waker: calling it returns a
`std::iter::Iterator` whose `next()` runs the body to the next `yield v;` and returns `v`.
When the body ends, `next()` returns `null`, and keeps returning `null` if asked again, so a
`for` loop takes a generator directly. Locals live in the generator between yields; dropping a
half-consumed generator drops the ones still live.

```crux
module manual::generators;
import std::iter;

gen fn countdown(from: u32): u32 {
    var n = from;
    while (n > 0) {
        yield n;
        n = n - 1;
    }
}

fn main(): i32 {
    var total: u32 = 0;
    for (n in countdown(4)) {
        total = total + n;
    }
    var steps = countdown(2);
    discard steps.next();
    if (total != 10) {
        return 1;
    }
    return 0;
}
```

A `gen fn` names the type it yields (`gen fn f(): T`) and ends with a plain `return;` or by
falling off its body. `yield` is a statement only inside a `gen fn`; elsewhere it is an ordinary
name. A `gen fn` cannot `await` (E0920): async generators come later.
