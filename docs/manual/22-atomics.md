# Atomics and statics: `std::atomic`, `static`

`Atomic<T>` is a value several threads may read and write at once without a lock. Each operation
is one hardware atomic instruction; the compiler provides them (there is no Crux body to step
into), and the memory model is C11 / C++20's as LLVM implements it (spec section 12 Atomics, memory
model and statics). `Atomic<T>` is `Share` and `Transfer` ([chapter 15](15-interior-mutability.md)),
so a `&Atomic<T>` may cross threads: [chapter 23](23-threads.md) starts them, and its locks and
channels are built from these operations. `std::atomic` imports nothing from the OS and never
allocates: a signal handler may use it. A program-wide atomic is a `static` (below).

## Operations

`T` is `bool`, `u8`-`u64`, `i8`-`i64`, `usize`, `isize` or a raw pointer. The layout is `T`'s, with
alignment equal to the size: the same bytes as C `_Atomic T`. Every operation takes `&self`:

| Operation | Result | `T` |
| --- | --- | --- |
| `load()` | the value | all |
| `store(v)` | none | all |
| `swap(v)` | the old value | all |
| `compare_exchange(expected, desired)` | `T fails T`: `ok(old)` when it stored, `err(current)` when not | all |
| `compare_exchange_weak(expected, desired)` | same; may fail spuriously (use it in a retry loop) | all |
| `fetch_add_wrapping(v)`, `fetch_sub_wrapping(v)` | the old value; wraps on overflow | integers |
| `fetch_and(v)`, `fetch_or(v)`, `fetch_xor(v)` | the old value | integers, `bool` |
| `fetch_nand(v)`, `fetch_min(v)`, `fetch_max(v)` | the old value | integers |

`Atomic<T>.new(v)` makes one, `into_inner()` unwraps it, `as_ptr()` gives the address for C (access
through it is `unsafe` and must stay atomic). Arithmetic says `wrapping` because the hardware wraps,
and Crux never wraps silently elsewhere.

```crux run expect-exit=42
module manual::atomics;

import std::atomic::Atomic;

struct Stats {
    hits: Atomic<u32>;
}

fn record(stats: &Stats): u32 {
    return stats.hits.fetch_add_wrapping(1);
}

fn main(): i32 {
    let stats = Stats { hits: Atomic<u32>.new(40) };
    record(&stats);
    record(&stats);
    let flag = Atomic<bool>.new(false);
    flag.store(true);
    match stats.hits.compare_exchange(42, 0) {
        ok(old) => { return old as i32; }
        err(current) => { return 1; }
    }
}
```

## Orderings: the `_explicit` forms

The plain forms are sequentially consistent (`seq_cst`). Each operation also has an `_explicit`
form that takes `std::atomic::MemoryOrder` values after its other arguments: `.relaxed`,
`.acquire`, `.release`, `.acq_rel`, `.seq_cst` (no `consume`). `compare_exchange_explicit` takes two:
the order when it stores and the order of the load when it fails.

```crux run expect-exit=7
module manual::orders;

import std::atomic;
import std::atomic::Atomic;

fn main(): i32 {
    let ready = Atomic<bool>.new(false);
    let data = Atomic<i32>.new(0);
    data.store_explicit(7, .relaxed);
    ready.store_explicit(true, .release); // publishes the relaxed store above
    if (ready.load_explicit(.acquire)) {  // pairs with the release store
        return data.load_explicit(.relaxed);
    }
    atomic::fence(.seq_cst);
    return 0;
}
```

An order is written at the call, as a `MemoryOrder` case; anything else is E0861, and so is an
order the operation cannot have:

| Operation | Invalid orders |
| --- | --- |
| `load_explicit` | `.release`, `.acq_rel` (a load cannot release) |
| `store_explicit` | `.acquire`, `.acq_rel` (a store cannot acquire) |
| `compare_exchange*_explicit` failure order | `.release`, `.acq_rel` (a failed exchange only loads) |
| `fence`, `compiler_fence` | `.relaxed` (orders nothing) |

```crux expect-error=E0861
module manual::bad_order;

import std::atomic::Atomic;

fn peek(a: &Atomic<u32>): u32 {
    return a.load_explicit(.release);
}
```

## Exclusive access: `get_mut`

With a `&mut Atomic<T>` no other thread can see the atomic, so `get_mut()` hands out a plain
`&mut T` (no atomic instruction). `is_lock_free()` is always `true`: an `Atomic<T>` that would need
a lock is rejected where it is written ([Widths](#widths-e0860) below).

```crux run expect-exit=42
module manual::atomic_get_mut;

import std::atomic::Atomic;

fn main(): i32 {
    var counter = Atomic<u32>.new(40);
    let value = counter.get_mut();
    *value = *value + 2;
    if (!counter.is_lock_free()) {
        return 1;
    }
    return counter.load() as i32;
}
```

## Fences

`atomic::fence(order)` orders the thread's relaxed accesses around it (a release fence before a
relaxed store pairs with an acquire fence after a relaxed load that reads it).
`atomic::compiler_fence(order)` emits no instruction: it only stops the compiler from moving memory
accesses across it, which is what a signal handler and the code it interrupts need (both run on one
thread). Both can be imported by name and called bare:

```crux run expect-exit=3
module manual::fences;

import std::atomic::Atomic;
import std::atomic::fence;

fn main(): i32 {
    let data = Atomic<i32>.new(0);
    data.store_explicit(3, .relaxed);
    fence(.release); // orders the relaxed store before any later flag store
    return data.load_explicit(.relaxed);
}
```

## Widths: E0860

Only lock-free atomics exist. A `T` outside the list above is E0860, and so is a 128-bit integer on
x86-64 today: it needs the `cx16` instruction, which the default CPU baseline does not assume yet.
The message names the target and the missing feature.

```crux expect-error=E0860
module manual::wide;

import std::atomic::Atomic;

fn read(a: &Atomic<u128>): u128 {
    return a.load();
}
```

Pointer atomics have `load`, `store`, `swap` and `compare_exchange` only (no pointer arithmetic);
`bool` has no arithmetic, `nand`, `min` or `max` (E0102). An optional pointer `T*?` is one word
(`null` is the null pointer), so `Atomic<T*?>` works the same way and matches C `_Atomic(T *)`:

```crux run expect-exit=0
module atomics::optional_pointer;
import std::atomic::Atomic;

static HEAD: Atomic<i32*?> = Atomic.new(null);

fn main(): i32 {
    var x: i32 = 7;
    if (HEAD.load() != null) { return 1; }
    HEAD.store(&raw mut x);
    if let p = HEAD.swap(null) {
        unsafe { return p.read() - 7; }
    }
    return 2;
}
```

## Statics: `static`

`static NAME: T = value;` is one object for the whole program, shared by every thread. Its
initializer is a constant (a literal, a `const`, `Atomic.new(c)`, the std lock constructors, a
struct or array literal of constant parts): the value is in the program's data from the start, and
nothing runs before `main` or after it. `@layout::align(N)` raises its alignment, for example to give
a hot counter its own cache line.

```crux run expect-exit=42
module manual::statics;

import std::atomic::Atomic;
import std::thread;

static HITS: Atomic<u64> = Atomic.new(0);
@layout::align(64) // its own cache line: no false sharing with HITS
static FAST: Atomic<u64> = Atomic.new(0);
static LIMIT: u64 = 1000;

fn count() {
    var i: u64 = 0;
    while (i < LIMIT) {
        HITS.fetch_add_wrapping(1);
        FAST.fetch_add_wrapping(2);
        i += 1;
    }
}

fn main(): i32 {
    thread::scope(fn(s: &thread::Scope) {
        let a = s.start(fn(): u32 { count(); return 0; });
        let b = s.start(fn(): u32 { count(); return 0; });
    });
    if (HITS.load() != 2000 || FAST.load() != 4000) {
        return 1;
    }
    return 42;
}
```

Every thread may reach a static, so its type must be `Share` (E0862): an `Atomic`, a `Mutex`, plain
data that never changes. A `Cell` is not:

```crux expect-error=E0862
module manual::static_cell;

import std::cell::Cell;

static COUNT: Cell<u32> = Cell.new(0);
```

A static is never assigned (E0862 again); it changes only through its type's own API, so every
write is an atomic operation or happens under a lock:

```crux expect-error=E0862
module manual::static_assign;

static LIMIT: u32 = 10;

fn raise() {
    LIMIT = 20;
}
```

Per-thread globals (`thread_local static`), lock statics and `MainThread` are in
[chapter 23](23-threads.md) (Globals).

## Sharing an atomic with C

`Atomic<T>` has the layout of C `_Atomic T` (the size of `T`, aligned to its size) and the same
instructions, so C and Crux may work on one object at once: hand C the address from `as_ptr()`, and
C declares the parameter `_Atomic uint32_t *` (spec section 14, Foreign storage: C atomics are
`Atomic<T>`). The `c-atomic-twins` test runs exactly this against clang-compiled C.

```crux
module manual::atomic_c;

import std::atomic::Atomic;

// C: uint32_t c_bump(_Atomic uint32_t *p) { return atomic_fetch_add(p, 1); }
extern C fn c_bump(p: u32*): u32;

static TICKS: Atomic<u32> = Atomic.new(0);

fn tick(): u32 {
    // SAFETY: TICKS lives for the whole program; C touches it only through atomics.
    unsafe {
        return c_bump(TICKS.as_ptr());
    }
}
```

Not yet: `crux bind-c` leaves an `_Atomic` field or parameter in its "not bound" list instead of
writing `Atomic<T>` (ROADMAP R6a, `_Atomic` import); declare those by hand as above.

## Tested on real threads

The `litmus` test runs the classic shapes on real threads, a million rounds each, through a C
thread driver and again on Crux threads (under ThreadSanitizer on Linux): message passing
(release / acquire), store buffering (`seq_cst`), load buffering (release / acquire), read-read
coherence (relaxed) and IRIW (`seq_cst`, four threads). The forbidden outcome never appears; store
buffering with release / acquire, which is allowed to show both loads `0`, must show it at least
once, so a harness that sees no reordering fails instead of passing.
