# Interior mutability

A shared `&T` normally means "nobody writes this while the borrow lives". Some state wants to change
behind shared borrows anyway: a counter bumped from several places, a cached value, a dirty flag. Crux
has exactly one primitive that allows a write through `&`: `std::memory::InteriorMut<T>`. Every safe
type that mutates through `&` (`Cell` today; `Atomic`, `Mutex`, `Once` later) is built on it, so the
compiler has one fact to track (spec section 12, Atomics rule 6).

## Which one to use

| Type | Use it for | Threads | Cost |
|---|---|---|---|
| `memory::InteriorMut<T>` | building a new safe wrapper (unsafe building block) | one | none |
| `cell::Cell<T>` | small values copied in and out (`get` / `set`), or swapped whole (`replace` / `swap`) | one | none, no flag |
| `Atomic<T>` | a counter or flag shared across threads | many | atomic ops (H4) |
| `Mutex<T>` | a larger value shared across threads | many | lock (later) |
| `Once<T>` | lazy one-time init | many | one check (later) |
| `MainThread<T>` | state only the main thread may touch | main only | re-entry flag (later, D-C214) |
| `Shared<T>` / `Weak<T>` | a refcounted owner; payload mutable only through the types above | one | refcount (R5) |
| `Store<T>` / `Handle` | graphs and cross-links; reach for these first | one | index check |

Not yet: `Atomic`, `Mutex`, `Once`, `MainThread`, `Shared` and the `Share` check that keeps `Cell` on
one thread land in later phases (ROADMAP H4, R5, R8). `Cell` is already not `Share`; the check that
enforces it is H4.1.

## `Cell<T>`

`cell::Cell<T>` never hands out a reference to its contents, so no runtime flag is needed:

- `Cell.new(v)` wraps a value; `into_inner()` unwraps it.
- `get()` returns a copy; `T` must be Copy (E0102 otherwise).
- `set(v)` stores a value and drops the old one; `replace(v)` stores and returns the old one.
- `swap(&other)` exchanges two cells (the same cell twice is fine).

Two `&Cell` of one cell may be live at once; a write through one is seen through the other.

```crux run expect-exit=42
module interior::counter;

import std::cell::Cell;

struct Stats {
    hits: Cell<i32>;
    misses: Cell<i32>;
}

fn record(stats: &Stats, hit: bool) {
    if (hit) {
        stats.hits.set(stats.hits.get() + 1);
    } else {
        stats.misses.set(stats.misses.get() + 1);
    }
}

fn add_both(a: &Cell<i32>, b: &Cell<i32>) {
    a.set(a.get() + 10);
    b.set(b.get() + 20);
}

fn main(): i32 {
    let stats = Stats { hits: Cell.new(0), misses: Cell.new(0) };
    record(&stats, true);
    record(&stats, true);
    record(&stats, false);
    add_both(&stats.hits, &stats.hits);
    let old = stats.misses.replace(10);
    return stats.hits.get() + stats.misses.get() + old - 1;
}
```

`get` copies out, so a non-Copy payload uses `replace` / `swap` / `into_inner` instead:

```crux expect-error=E0102
module interior::not_copy;

import std::cell::Cell;

struct Name {
    id: i32;
}

drop fn Name(self: &mut Name) {}

fn main() {
    let c = Cell.new(Name { id: 1 });
    let n = c.get();
}
```

A `&mut` of a cell is still exclusive: no `&` of it while the `&mut` lives (E0202).

## `InteriorMut<T>`

`memory::InteriorMut<T>` is the raw building block. `get_ptr()` gives a writable `T*` from a shared
`&`; getting it is safe, reading or writing through it needs `unsafe { }`, and the wrapper's author
promises no other live `&` / `&mut` into the contents during the access (D-C126). The compiler never
gives a value that holds an `InteriorMut` (directly, in a field, an array element or a generic
argument) LLVM `noalias` / `readonly` promises, so the write is defined.

```crux run expect-exit=7
module interior::raw;

import std::memory::InteriorMut;

fn poke(slot: &InteriorMut<i32>) {
    unsafe {
        *slot.get_ptr() = 7;
    }
}

fn main(): i32 {
    let slot = InteriorMut<i32>.new(0);
    poke(&slot);
    return slot.into_inner();
}
```
