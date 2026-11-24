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

fn main(): i32 {
    let n: u64 = 8;
    let worker = thread::start(fn [move n](): u64 { return sum(n); });
    thread::sleep(Duration.from_millis(1));
    let total = (move worker).join();
    if (thread::available_parallelism() < 1) {
        return 1;
    }
    return (total + 6) as i32;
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
- `thread::current_id()`: the calling thread's id (`u64`, unique among live threads).
- `thread::yield_now()`, `thread::sleep(d)` (rounded up to whole milliseconds),
  `thread::available_parallelism()` (online processors, at least 1).
- `Duration.from_secs` / `from_millis` / `from_micros` / `from_nanos`, `as_secs`,
  `subsec_nanos`, `as_millis`, `is_zero`.
- An OS refusal to start a thread stops the program. Threads get a 2 MiB stack on Windows (the
  libc default on Linux for now).

Not yet: `thread::Builder` (names, stack size, `io::Error` on refusal), thread names in panic
messages, scoped threads that borrow (`thread::scope`, R8.3), locks and channels (R8.4, R8.6).
