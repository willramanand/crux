# Threads: `std::thread`

`thread::start(f)` runs the closure `f` on a new OS thread and returns a `JoinHandle<R>`;
`(move handle).join()` waits for the thread and returns what `f` returned. `std::time::Duration`
says how long `thread::sleep` blocks. Nothing here is linked unless a program imports it.

```crux run expect-exit=42
module manual::threads;

import std::thread;
import std::time::Duration;

fn sum(n: u64): u64 {
    var total: u64 = 0;
    var i: u64 = 0;
    while (i < n) {
        i = i + 1;
        total = total + i;
    }
    return total;
}

fn main(): u64 {
    let n: u64 = 8;
    let worker = thread::start(fn [move n](): u64 { return sum(n); });
    thread::sleep(Duration.from_millis(1));
    let total = (move worker).join();
    if (thread::available_parallelism() < 1) {
        return 1;
    }
    return total + 6;
}
```

## What may cross

The closure and its result move to the other thread, so both must be `Transfer`
([chapter 15](15-interior-mutability.md)); the closure is `Transfer` when every capture is. The
closure must also own its captures: a closure that borrows a local could run after the local is
gone (`E0204`, move them in with `fn [move x]`). A `Cell` capture or a `Shared` result is
`E0863`, naming the part that is not `Transfer`. The result type is read off the closure, so no
type arguments are written.

```crux expect-error=E0204
module manual::threads_borrow;

import std::thread;

fn main() {
    let x: i32 = 1;
    let r = &x;
    let worker = thread::start(fn (): i32 { return *r; });
}
```

Std's owned buffers (`String`, `ArrayList<T>`, `Path`, `Map`) are not `Transfer` yet: their
allocator handle may count references without atomics (memory-model.md D860). Pass numbers and
plain structs, or build the buffer on the child thread.

## Handles and the rest

- `join` consumes the handle (`(move h).join()`); dropping a handle detaches the thread, which
  runs on and ends with the process.
- Starting a thread happens before the thread runs; its end happens before `join` returns, so
  writes made by the thread are visible after `join` without atomics.
- `thread::current_id()`: the calling thread's `ThreadId` (`==` compares, `as_u64()` gives the OS
  number; unique among live threads, the OS may reuse it after one ends).
- `thread::current_name()`: the name a `Builder` gave the thread (`String?`; cut to 15 bytes on
  Linux, 4096 on Windows). The program's main thread is `"main"` (in a library, which has no
  Crux `main`: the thread that started the first thread).
- `thread::yield_now()`, `thread::sleep(d)` (sub-millisecond spans as finely as the OS timer
  allows), `thread::available_parallelism()` (online processors, at least 1).
- `Duration.from_secs` / `from_millis` / `from_micros` / `from_nanos`, `as_secs`,
  `subsec_nanos`, `as_millis`, `is_zero`. `Duration.parse("1m30s")` reads Go-style text (`ns`,
  `us`/`µs`, `ms`, `s`, `m`, `h`; fractions like `1.5s`) and fails with a `DurationParseError` on
  empty, negative, unitless, unknown-unit, overflowing or over-128-byte input.
- `thread::start` stops the program when the OS refuses a thread; threads get a 2 MiB stack.
- A handle over a linear result is linear itself (`JoinHandle<T>` in a `<linear T>` function):
  only `join` ends it, never a drop or `memory::forget`. This holds for any type that declares
  `<linear T>`, even when it keeps its `T` behind a pointer.

```crux run expect-exit=42
module manual::threads_linear;

import std::thread;
import std::thread::JoinHandle;

// `T` may be linear, so the handle may be too: `join` is the way to end it.
fn finish<linear T: Transfer>(handle: JoinHandle<T>): T {
    return (move handle).join();
}

fn main(): i32 {
    return finish(thread::start(fn (): i32 { return 42; }));
}
```

```crux expect-error=E0102
module manual::threads_linear_leak;

import std::memory;
import std::thread::JoinHandle;

// A linear handle cannot be forgotten (or detached by a drop into a plain `<U>`).
fn leak<linear T: Transfer>(handle: JoinHandle<T>) {
    memory::forget(move handle);
}

fn main() {}
```

## Names and stack size: `Builder`

`Builder.new().name("io").stack_size(bytes).start(f)` starts a named thread with its own stack
size and returns the handle, or an `io::Error` instead of stopping the program: the OS error when it
refuses, `invalid_input` for a name with a NUL. A stack size is at least 64 KiB (`0` included) and
rounds up to a 16 KiB multiple, the same on every OS. A `JoinHandle` is `Transfer` when its
result is, so another thread may join it.

```crux run expect-exit=42
module manual::threads_builder;

import std::thread;
import std::thread::Builder;
import std::thread::JoinHandle;

fn named(): bool {
    if let name = thread::current_name() {
        return name == "loader";
    }
    return false;
}

// Another thread joins the handle.
fn relay(handle: JoinHandle<bool>): bool {
    let joiner = thread::start(fn [move handle](): bool { return (move handle).join(); });
    return (move joiner).join();
}

fn main(): i32 {
    let settings = Builder.new().name("loader").stack_size(1048576);
    match (move settings).start(fn (): bool { return named(); }) {
        ok(handle) => {
            if (relay(move handle)) {
                return 42;
            }
            return 2;
        },
        err(e) => {
            return 1;
        },
    }
}
```

## Finding data races: `--sanitize=thread`

On Linux, `cruxc build|run FILE.cx --sanitize=thread` builds with ThreadSanitizer. Every Crux
function is instrumented, and the program reports each data race it runs into: two threads touch
the same memory, at least one writes, and nothing orders the two accesses. A report makes the
program exit with code 66. Start, join and `Atomic<T>` operations order accesses, so code that
shares data only through them runs clean. Safe Crux cannot share writable memory without one of
them; a race needs `unsafe`, like this one:

```crux
module main;
import std::thread;

/// Example only: points at a local of `main`, which joins the thread before it returns.
struct Racy impl unsafe Transfer { p: i64*; }

fn main(): i32 {
    var x: i64 = 0;
    let mine = Racy { p: &raw mut x };
    let theirs = Racy { p: &raw mut x };
    let h = thread::start(fn [move theirs](): i64 {
        unsafe {
            *theirs.p = *theirs.p + 1; // races with the write in main
        }
        return 0;
    });
    unsafe {
        *mine.p = *mine.p + 1;
    }
    let ignored = (move h).join();
    return 0;
}
```

Built with `--sanitize=thread`, it prints a report like this one and exits with code 66:

```
WARNING: ThreadSanitizer: data race
  Read of size 8 at 0x7ffe9242f0a0 by thread T1:
    #0 crux_fn_main$$closure0
  Previous write of size 8 at 0x7ffe9242f0a0 by main thread:
    #0 crux_fn_main$main
```

TSan is Linux only: LLVM has no ThreadSanitizer runtime for Windows or for this compiler's macOS
targets, so there `--sanitize=thread` is `E0816`. `cruxc capabilities` lists `thread` under
`sanitizers` where it builds.

## Panics in threads

A panic on any thread ends the whole process, with the same exit status as a panic on the main
thread; `join` never sees it. Once a program started a thread, the panic line names the thread:
`thread 'worker' panicked at main.cx:9:9: P0009: assertion failed: ...` (`'main'` for the main
thread, `'<unnamed>'` for a thread without a name). When several threads panic at once, exactly
one line is printed: the others wait for the abort, so lines never mix. A program that never
starts a thread prints the plain `main.cx:9:9: ...` line.

```crux run expect-panic="assertion failed: bad input"
module manual::threads_panic;

import std::thread::Builder;

fn check(value: i32): i32 {
    assert(value > 0, "bad input");
    return value;
}

fn main(): i32 {
    match Builder.new().name("worker").start(fn (): i32 { return check(-1); }) {
        ok(handle) => {
            return (move handle).join();
        },
        err(e) => {
            return 1;
        },
    }
}
```

## Scoped threads: `thread::scope`

`thread::scope(body)` runs the closure `body` with a `&thread::Scope`, then waits for every
thread started on it before it returns what `body` returned. `s.start(f)` starts a scoped thread;
unlike `thread::start`, `f` may borrow, because the scope outlives every thread it started:

```crux run expect-exit=42
module manual::threads_scope;

import std::thread;

fn sum(values: Slice<u64>): u64 {
    var total: u64 = 0;
    var i: usize = 0;
    while (i < values.len()) {
        total = total + values[i];
        i = i + 1;
    }
    return total;
}

fn main(): u64 {
    let data: u64[6] = [1, 2, 3, 4, 5, 27];
    let left: Slice<u64> = data[0..3];
    let right: Slice<u64> = data[3..6];
    var calls: u64 = 0;
    let total = thread::scope(fn(s: &thread::Scope): u64 {
        let a = s.start(fn(): u64 { return sum(left); });
        let b = s.start(fn(): u64 { return sum(right); });
        // Never joined: the scope still waits for it before it returns.
        let c = s.start(fn(): u64 { calls = calls + 1; return 0; });
        return (move a).join() + (move b).join();
    });
    if (calls != 1) {
        return 1;
    }
    return total;
}
```

The rules that keep it sound:

- A scoped thread may borrow only what the closure given to `thread::scope` captured (places that
  live outside the scope body) or globals. A local of the body dies before the scope waits, so
  borrowing one is `E0204`; move it in with `fn [move x]`. Start borrowing threads in that closure
  itself: a helper function, or a scoped thread that starts another one, may move values in but
  not borrow (`E0204`).
- What a scoped thread borrows stays borrowed until the scope body ends, joined or not: a second
  thread or the body itself writing the same place is a borrow error (`E0202`). After
  `thread::scope` returns, every place is free again.
- The closure and its result must be `Transfer`, as for `thread::start`: a `&Cell` capture or a
  `Cell` result is `E0863`.
- `&thread::Scope` is a parameter of the body: it cannot be stored or returned past the scope.
- `s.start` returns a plain `JoinHandle<R>`: `join` it, or drop it and let the scope wait. Over a
  linear `R` the handle is linear (only `join` ends it). The result type must not be empty
  (`fn(): u64`, not `fn()`), for now.

```crux expect-error=E0204
module manual::threads_scope_local;

import std::thread;

fn main() {
    thread::scope(fn(s: &thread::Scope) {
        let x: u64 = 5;
        let a = s.start(fn(): u64 { return x; }); // x dies before the scope waits
        let v = (move a).join();
    });
}
```

```crux expect-error=E0202
module manual::threads_scope_twice;

import std::thread;

fn main() {
    var n: u64 = 0;
    thread::scope(fn(s: &thread::Scope) {
        let a = s.start(fn(): u64 { n = n + 1; return 0; });
        let b = s.start(fn(): u64 { n = n + 1; return 0; }); // n is still lent to the first
    });
}
```

## Job pools: `std::jobs`

A scoped thread costs an OS thread start. For many short pieces of work, `jobs::scope(body)` runs
them on a pool of worker threads instead: `s.start(f)` queues `f` as a job, `join` waits for it,
and the scope waits for every job before it returns. The rules are the scoped-thread rules above
(borrow only what lives outside the body, loans held to its end, `Transfer` closure and result,
`&jobs::Scope` stays inside), checked the same way.

```crux run expect-exit=42
module manual::threads_jobs;

import std::jobs;

fn sum(values: Slice<u64>): u64 {
    var total: u64 = 0;
    var i: usize = 0;
    while (i < values.len()) {
        total = total + values[i];
        i = i + 1;
    }
    return total;
}

// Splits until the pieces are small; each level is its own scope.
fn parallel_sum(values: Slice<u64>): u64 {
    if (values.len() <= 2) {
        return sum(values);
    }
    let half = values.len() / 2;
    let low: Slice<u64> = values[0..half];
    let high: Slice<u64> = values[half..values.len()];
    return jobs::scope(fn(s: &jobs::Scope): u64 {
        let a = s.start(fn(): u64 { return parallel_sum(low); });
        let b = s.start(fn(): u64 { return parallel_sum(high); });
        return (move a).join() + (move b).join();
    });
}

fn main(): u64 {
    let data: u64[8] = [1, 2, 3, 4, 5, 6, 7, 14];
    return parallel_sum(data[0..8]);
}
```

- `jobs::scope` uses the shared pool: built on the first call, one worker per processor
  (`thread::available_parallelism()`). `jobs::Pool.new(n)` makes a private pool with `n` workers
  (`pool.scope(body)`); dropping it stops and joins them.
- A thread waiting in `join` or at the end of a scope runs queued jobs itself meanwhile, so nested
  scopes (as above) never deadlock, even on `Pool.new(0)`, where the waiting threads run every job.
- `s.start` returns a `jobs::Handle<R>`: `join` it, or drop it and let the scope wait (the result
  is dropped). Over a linear `R` the handle is linear: only `join` ends it.
- Jobs are for computing. A job that blocks for long (file or network I/O, a foreign call that
  waits) holds a worker: start an OS thread for that.

## Locks: `std::sync`

`Mutex<T>` owns a `T` and lets one thread at a time reach it. `m.lock()` blocks until the
calling thread holds the lock and returns a `MutexGuard<T>`: `get()` / `get_mut()` give the `T`,
and dropping the guard unlocks. `m.with(f)` runs `f(&mut T)` under the lock. Threads share the
mutex by borrowing it (a scoped thread) and need no `unsafe`:

```crux run expect-exit=42
module manual::threads_mutex;

import std::sync::Mutex;
import std::thread;

fn main(): i32 {
    let hits = Mutex<u64>.new(0);
    thread::scope(fn(s: &thread::Scope) {
        var k: u32 = 0;
        while (k < 4) {
            let h = s.start(fn(): u32 {
                var i: u32 = 0;
                while (i < 1000) {
                    var g = hits.lock();
                    *g.get_mut() += 1;
                    i += 1;
                } // each guard drops here: unlock
                return 0;
            });
            k += 1;
        }
    });
    let total = hits.with(fn(v: &mut u64): u64 { return *v; });
    if (total != 4000) {
        return 1;
    }
    return 42;
}
```

- `Mutex<T>` is `Share` and `Transfer` when `T` is `Transfer` (the `T` moves between threads, one
  at a time); a `Mutex<Shared<i32>>` cannot cross (`E0863`).
- `try_lock()` returns the guard or `null` without waiting; `get_mut()` (through `&mut Mutex`)
  and `into_inner()` need no lock, since nothing else can reach the mutex then.
- Locking a mutex again on the thread that holds it deadlocks. There is no poisoning: a panic
  ends the whole program.
- A guard borrows its mutex, so it cannot outlive it (`E0204`).

`Condvar` lets a thread sleep until another changes the locked state. `cv.wait(&mut guard)`
unlocks the guard's mutex, sleeps until `notify_one` / `notify_all`, and locks it again before it
returns; wakes can be spurious, so wait in a loop, or let `wait_while(&mut guard, condition)`
loop while `condition(&mut T)` holds. `wait_timeout(&mut guard, span)` returns false when the
time ran out.

```crux run expect-exit=42
module manual::threads_condvar;

import std::sync::Condvar;
import std::sync::Mutex;
import std::thread;

fn main(): u32 {
    let ready = Mutex<u32>.new(0);
    let changed = Condvar.new();
    thread::scope(fn(s: &thread::Scope) {
        let producer = s.start(fn(): u32 {
            var g = ready.lock();
            *g.get_mut() = 42;
            changed.notify_one();
            return 0;
        });
        var g = ready.lock();
        changed.wait_while(&mut g, fn(v: &mut u32): bool { return *v == 0; });
    });
    return (move ready).into_inner();
}
```

`Once<T>` makes a value once: the first `get_or_init(f)` runs `f`; threads racing it wait, and
every call returns the same `&T`. `Barrier.new(n)` holds threads at `wait()` until `n` have
arrived, then lets them all go (true for exactly one of them, the last); it can be reused, round
after round.

```crux run expect-exit=42
module manual::threads_once;

import std::sync::Barrier;
import std::sync::Once;
import std::thread;

fn main(): u64 {
    let table = Once<u64>.new();
    let start = Barrier.new(4);
    thread::scope(fn(s: &thread::Scope) {
        var k: u32 = 0;
        while (k < 4) {
            let h = s.start(fn(): u64 {
                start.wait(); // all four race the initializer
                return *table.get_or_init(fn(): u64 { return 40; });
            });
            k += 1;
        }
    });
    return *table.get_or_init(fn(): u64 { return 0; }) + 2;
}
```

The four are one 32-bit word each on top of their data, woken through the OS address wait
(`WaitOnAddress`, Linux `futex`); they allocate nothing. An uncontended `lock` + unlock is two
atomic operations.

## Channels: `sync::channel`

`sync::channel<T>(capacity)` makes a bounded queue and returns both ends in a `Channel<T>`
(fields `sender`, `receiver`; move them out). Several threads send (`sender.clone()` gives each
its own `Sender<T>`), one receives. `send(v)` blocks while the channel holds `capacity` values,
so a fast producer waits for the consumer; `recv()` blocks while it is empty and returns `null`
once it is empty and every sender is gone. Each sender's values arrive in the order it sent
them.

```crux run expect-exit=42
module manual::threads_channel;

import std::sync;
import std::thread;

fn main(): u32 {
    let ch = sync::channel<u32>(4);
    let rx = move ch.receiver;
    let tx = move ch.sender;
    let other = tx.clone();
    let a = thread::start(fn [move tx](): u32 {
        discard tx.send(10);
        discard tx.send(20);
        return 0;
    });
    let b = thread::start(fn [move other](): u32 {
        discard other.send(12);
        return 0;
    });
    var total: u32 = 0;
    while (true) {
        if let v = rx.recv() {
            total += v;
        } else {
            break; // both senders dropped and everything was received
        }
    }
    discard (move a).join() + (move b).join();
    return total;
}
```

`send` fails with a `SendError<T>` holding the value when the receiver is gone (also while it
waits on a full channel); `try_send` never blocks and fails with a `TrySendError<T>` (`value`,
`disconnected`: false = full right now); `try_recv` fails with `TryRecvError.empty` or
`.disconnected`. Values still queued drop with the last end. A capacity of 0 stops the
program. The ends cross threads only when `T` is `Transfer`.

## Shared ownership across threads: `AtomicShared`

`sync::AtomicShared<T>` is `std::shared::Shared<T>` with atomic counts: the same `new`, `get`,
`clone`, `downgrade`, `strong_count`, `weak_count`, `ptr_eq`, and `AtomicWeak<T>` with
`upgrade`. Clones may live on different threads (it is `Share` and `Transfer` when `T` is both);
the last one to drop, on whatever thread, drops the value. Reach the value by `&T` only: put a
`Mutex` or an `Atomic` inside to change it.

```crux run expect-exit=42
module manual::threads_atomic_shared;

import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::thread;

fn main(): u32 {
    let hits = AtomicShared.new(Atomic<u32>.new(0));
    let mine = hits.clone();
    let worker = thread::start(fn [move mine](): u32 {
        mine.get().fetch_add_wrapping(40);
        return 0;
    });
    hits.get().fetch_add_wrapping(2);
    discard (move worker).join(); // the worker's clone is gone now
    if (hits.strong_count() != 1) {
        return 1;
    }
    return hits.get().load();
}
```

A `Shared<T>` (plain counts) never crosses threads: moving one into `thread::start` is E0863.

## Globals: lock statics, `thread_local`, `MainThread`

A `static` may hold a lock: `Mutex.new(c)`, `Once.new()` and `Condvar.new()` are constant
initializers, as are struct and array literals of constant parts. The value is in the program's
data from the start; nothing runs before `main`.

`thread_local static` gives each thread its own copy, starting from the initializer. Its type need
not be shareable (a `Cell` works), but it must need no cleanup: no destructor runs when a thread
ends.

```crux run expect-exit=42
module manual::threads_globals;

import std::cell::Cell;
import std::sync::Mutex;
import std::thread;

static TOTAL: Mutex<u64> = Mutex.new(0);
thread_local static CALLS: Cell<u32> = Cell.new(0);

fn work(): u32 {
    var i: u32 = 0;
    while (i < 10) {
        CALLS.set(CALLS.get() + 1); // this thread's copy: no lock
        i += 1;
    }
    TOTAL.with(fn(t: &mut u64) { *t += CALLS.get() as u64; });
    return CALLS.get();
}

fn main(): i32 {
    thread::scope(fn(s: &thread::Scope) {
        let a = s.start(fn(): u32 { return work(); });
        let b = s.start(fn(): u32 { return work(); });
    });
    // Each thread counted its own 10; main's copy is untouched.
    let total = TOTAL.with(fn(t: &mut u64): u64 { return *t; });
    return (total as i32) + 22 + (CALLS.get() as i32);
}
```

`thread::MainThread<T>` holds state that only the main thread may touch (UI, a window, a
single-threaded engine system) without a lock. `with` hands the closure `&mut T`; called on another
thread, or again from inside its own closure, it panics. It is never `Transfer`, so it cannot be
moved to another thread either.

```crux run expect-exit=42
module manual::threads_main;

import std::thread::MainThread;

struct Ui {
    clicks: u32;
}

static UI: MainThread<Ui> = MainThread.new(Ui { clicks: 40 });

fn main(): u32 {
    UI.with(fn(ui: &mut Ui) { ui.clicks += 2; });
    return UI.with(fn(ui: &mut Ui): u32 { return ui.clicks; });
}
```

## Printing from threads

`print` / `println` share one buffered stdout behind a lock, so a line up to 1 KiB from one
thread never mixes with another thread's (a longer line goes out in 1 KiB pieces, and another
thread's line may land between two pieces). `eprint` first flushes stdout when the lock is free; it
never waits for the lock, so while another thread holds stdout (a `stdout().lock()` waiting on
this thread) stderr goes out without that flush.
`io::stdout().lock()` holds stdout for a run of writes: no other thread's output lands between
them, while `println` on the same thread still goes through. The lock stays on its thread (not
`Transfer`) and unlocks when it drops.

```crux run expect-exit=0
module manual::threads_stdout;

import std::io;
import std::io::Write;
import std::thread;

fn main() fails io::Error {
    thread::scope(fn(s: &thread::Scope) {
        let other = s.start(fn(): u32 {
            discard io::println("from a thread");
            return 0;
        });
    });
    var out = io::stdout();
    var lock = out.lock();
    try io::write_all(&mut lock, "table:\n".bytes());
    try io::println("  row 1"); // same thread: goes through
    try io::write_all(&mut lock, "  row 2\n".bytes());
    return ok();
}
```

Not yet: channels (R8.6).
