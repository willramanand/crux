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

Not yet: `Atomic`, `Mutex`, `Once`, `MainThread` and `Shared` land in later phases (ROADMAP H4, R5,
R8). `Cell` is not `Share` (see [`Share` and `Transfer`](#share-and-transfer) below); threads that rely
on the check arrive with R8.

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

## `Share` and `Transfer`

Two properties say what may cross threads (spec section 12, rule 7). `Share`: a `&T` may be used from
several threads at once. `Transfer`: a value may move to another thread. Nobody writes them; the
compiler reads them off the type's parts:

| type | `Share` | `Transfer` |
| --- | --- | --- |
| integers, floats, `bool`, `char`, fn pointers, enums without payloads | yes | yes |
| raw pointers (`T*`, `const T*`), `InteriorMut<T>` and so `Cell<T>`, `Shared<T>` | no | no |
| `&T` | if `T: Share` | if `T: Share` |
| `&mut T` | if `T: Share` | if `T: Transfer` |
| `own T`, arrays, views, `T?`, results, struct fields, enum payloads, closures (their captures) | if every part has it | if every part has it |
| interface references, `own` interface values | no | no |

Private fields count too. A generic instance is checked with its arguments filled in, so
`Wrap<Cell<i32>>` is not `Share` while `Wrap<i32>` is. Generic code asks for the property with a bound;
inside the body a type parameter has it only when it carries the bound:

```crux run expect-exit=0
module interior::markers;

fn needs_share<T: Share>(value: &T) {}

struct Point {
    x: i32;
    y: i32;
}

fn forward<T: Share>(value: &T) {
    needs_share(value);
}

fn main(): i32 {
    let p = Point { x: 1, y: 2 };
    needs_share(&p);
    forward(&p);
    return 0;
}
```

A type whose parts fail the rule but which is still safe to share (a pointer only ever read, a count
kept by atomics) opts in with `impl unsafe Share` / `impl unsafe Transfer` on its declaration, and a
`///` comment directly above it states the invariant that makes it safe. Without that comment the
conformance is E0863; so is the safe spelling `impl Share`, and a bound the type does not meet. The
error names the path to the failing part (`Job.counter: Cell<i32>` -> `Cell<i32>.inner:
InteriorMut<i32>`). The list form covers every instance of a generic type; a conditional opt-in
is shown below.

```crux run expect-exit=0
module interior::opt_in;

fn needs_share<T: Share>(value: &T) {}

/// Invariant: `table` points to immutable static data; nothing writes through it.
struct Lookup impl unsafe Share, unsafe Transfer {
    table: const u8*;
}

fn main(): i32 {
    let byte: u8 = 7;
    let lookup = Lookup { table: &raw byte };
    needs_share(&lookup);
    return 0;
}
```

```crux expect-error=E0863
module interior::not_share;

import std::cell::Cell;

fn needs_share<T: Share>(value: &T) {}

struct Job {
    id: i32;
    counter: Cell<i32>;
}

fn main() {
    let job = Job { id: 1, counter: Cell.new(0) };
    needs_share(&job);
}
```

A generic type whose safety depends on its arguments opts in conditionally: a statement in the
type's own module whose head names the type's parameters with the bounds an argument needs, again
with a `///` invariant directly above it. `Lock<i32>` is then `Share`, `Lock<Cell<i32>>` is not (E0863
at the use, naming the argument's failing part). Elsewhere the statement is E0415. Std does this for
`ArrayList<T>` (`Share` iff `T: Share`, `Transfer` iff `T: Transfer`), so `String`, `OsString`,
`CString`, `WString`, `Path` and `DirEntry` are both. Inside generic code an instance over parameters
is checked on its parts, so `Wrap<T>` is `Share` under a `T: Share` bound:

```crux run expect-exit=0
module interior::conditional;

fn needs_share<T: Share>(value: &T) {}

struct Lock<T> {
    value: T*?;
}

/// Invariant: every access to `value` holds the lock, so threads share a `Lock<T>` when a `T`
/// may move between them.
Lock<T: Transfer> impl unsafe Share;

struct Wrap<T> {
    inner: T;
}

fn share_wrapped<T: Share>(value: &Wrap<T>) {
    needs_share(value);
}

fn main(): i32 {
    let lock = Lock<i32> { value: null };
    needs_share(&lock);
    let wrapped = Wrap<i32> { inner: 3 };
    share_wrapped(&wrapped);
    return 0;
}
```
