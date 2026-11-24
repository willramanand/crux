# Atomics: `std::atomic`

`Atomic<T>` is a value several threads may read and write at once without a lock. Each operation
is one hardware atomic instruction; the compiler provides them (there is no Crux body to step
into), and the memory model is C11 / C++20's as LLVM implements it (spec section 12 Atomics, memory
model and statics). `Atomic<T>` is `Share` and `Transfer` ([chapter 15](15-interior-mutability.md)),
so a `&Atomic<T>` can cross threads once threads land (R8). `std::atomic` imports nothing from the OS
and never allocates: a signal handler may use it.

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
`bool` has no arithmetic, `nand`, `min` or `max` (E0102). An optional pointer `T*?` is E0860 for
now (it is two words, not one); use `Atomic<T*>` with `null` as the empty value.
