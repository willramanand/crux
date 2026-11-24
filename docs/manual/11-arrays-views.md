# Arrays and views

`T[N]` is a fixed-size array stored inline, like a C array but a real value: it copies by value, knows its
length and never decays to a pointer. A *view* is a borrowed window onto elements: `Slice<T>` reads,
`SliceMut<T>` writes. Views are Rust's `&[T]` and `&mut [T]`, spelled as types. Every index is checked.

## Fixed arrays

```crux run expect-exit=18
module arrays::basics;

const WIDTH: usize = 4;

fn main(): i32 {
    var cells: i32[WIDTH] = [1, 2, 3, 4];
    let saved = cells;
    cells[0] = 10;
    var total = 0;
    for (var i: usize = 0; i < cells.len(); i += 1) {
        total += cells[i];
    }
    return total - saved[0];
}
```

- `T[N]`: `N` is a constant `usize` expression (`const` names and `+ - * /`), checked at compile time.
- `[a, b, c]` takes its type from context and must have exactly `N` elements. `[value; N]` repeats one value
  (evaluated once): `var row: u8[64] = [0; 64];`.
- `let saved = cells;` copies the whole array; later writes to `cells` do not touch `saved`.
- `.len()` is the length as `usize`; indexes are `usize` too (cast with `as usize` from other integers).
- Arrays can be struct fields, nested (`i32[4][4]`) or optional.

### Arrays of owned elements

Elements may own resources (`own T`, a struct with a destructor, an `own FnMut` handler):

```crux run expect-exit=42
module arrays::owned;

struct Coin {
    value: i32;
}

struct Job {
    cost: own Coin;
}

drop fn Job(self: &mut Job) {}

fn job(cost: i32): Job {
    return { cost: new Coin { value: cost } };
}

fn main(): i32 {
    var jobs: Job[3] = [job(1), job(2), job(3)];
    jobs[1] = job(30); // the old jobs[1] drops after job(30) is built
    let last: &Job = &jobs[2];
    var slots: ((own Coin)?)[4] = [null; 4]; // each slot starts as a fresh null
    slots[0] = new Coin { value: 9 };
    var total = jobs[1].cost.value + last.cost.value;
    if let s = &slots[0] {
        total += s.value;
    }
    return total;
}
```

- At scope end the elements drop in reverse index order (`jobs[2]`, `jobs[1]`, `jobs[0]`). A literal left by
  `try` midway drops the elements already built, in reverse.
- `jobs[i] = v` builds `v` first, then drops the old element, then stores.
- A noncopyable element is borrowed (`&jobs[i]`, `jobs[i].method()`) or replaced, never copied out
  (`let j = jobs[0];` is `E0205`) or moved out (`move jobs[0]` is `E0206`; take it with
  `let old = memory::replace(&mut jobs[0], fresh);` instead, or exchange two with `slice::swap<Job>(&mut jobs, i, j)`).
- `[value; N]` needs a copyable `value`, or `null` for an optional element type.
- An element holding a result (`Result<i32, E>[2]`) is `E0301`: handle each result where it is made. Arrays of
  linear elements are not implemented yet (`E0901`).

## Bounds checks

A constant index outside the array is a compile error (`E0501`):

```crux expect-error=E0501
module arrays::constant_index;

fn main(): i32 {
    let cells: i32[3] = [1, 2, 3];
    return cells[3];
}
```

A runtime index outside the array traps with `index out of bounds` (`P0006`), in debug and release builds:

```crux run expect-panic="index out of bounds"
module arrays::runtime_index;

fn pick(cells: Slice<i32>, index: usize): i32 {
    return cells[index];
}

fn main(): i32 {
    let cells: i32[3] = [1, 2, 3];
    return pick(&cells, 5);
}
```

## Views

```crux run expect-exit=36
module arrays::views;

type Byte = u8;
type View = Slice<Byte>;
type Edit = SliceMut<Byte>;

fn fill(view: Edit, value: Byte) {
    for (var i: usize = 0; i < view.len(); i += 1) {
        view[i] = value;
    }
}

fn sum(view: View): u32 {
    var total: u32 = 0;
    for (var i: usize = 0; i < view.len(); i += 1) {
        total += view[i] as u32;
    }
    return total;
}

fn main(): i32 {
    var row: Byte[8] = [1; 8];
    fill(row[2..8], 4);
    let head: View = row[0..4];
    return (sum(head) + sum(&row)) as i32;
}
```

- `&array` where a `Slice<T>` is expected forms a shared view of the whole array; `&mut array` (of a `var`)
  forms a `SliceMut<T>`.
- `x[start..end]` is the half-open subview `start..end` of an array or view; it traps (`P0006`) unless
  `start <= end <= len`. On a `var` array it gives a `SliceMut<T>`, which also passes where a `Slice<T>` is
  expected.
- Indexing a `Slice<T>` only reads; writing through one is `E0104`. `SliceMut<T>` allows `view[i] = v`.
- Views are borrows: the loan rules of chapter 6 apply. While a `SliceMut<T>` of `row` is live, `row` cannot be
  read or written another way (`E0202`), and a view cannot outlive its array (`E0204`).
- `type Name = Type;` is a transparent alias (both names are the same type); `pub type` exports it.
- The element type is any `T`, including noncopyable and destructor types (`Slice<Job>`, an `ArrayList<Job>`'s
  `list.as_slice()`). Such an element follows the array rules above: borrowed (`&view[i]`, `view[i].m()`),
  stored (`view[i] = v` drops the old one after `v`), or taken with `memory::replace`; never moved out. Views of
  linear elements are not implemented yet (`E0901`).

```crux run expect-exit=12
module arrays::owned_views;

import std::memory;

struct Job { id: i32; }
drop fn Job(self: &mut Job) {}

fn total(view: Slice<Job>): i32 {
    var sum = 0;
    for (var i: usize = 0; i < view.len(); i += 1) {
        sum += view[i].id;
    }
    return sum;
}

fn main(): i32 {
    var jobs: Job[2] = [Job { id: 1 }, Job { id: 2 }];
    let edit: SliceMut<Job> = &mut jobs;
    let old = memory::replace(&mut edit[0], Job { id: 7 });
    return total(&jobs) + old.id + 2;
}
```

Reading the array while a mutable view of it is still used later:

```crux expect-error=E0202
module arrays::view_conflict;

fn main(): i32 {
    var row: i32[4] = [0; 4];
    let edit: SliceMut<i32> = &mut row;
    let peek = row[0];
    edit[1] = 2;
    return peek;
}
```

## Loops over ranges and views

`for (x in a..b)` counts from `a` up to, not including, `b`; `a..=b` includes `b`. A literal
bound takes the other bound's type, so `0..view.len()` counts in `usize`. `for (x in xs)` over an
array or a view binds `x: &T` to each element; the loop borrows `xs` until it ends, so the body
cannot change `xs` (E0202). `xs[a..b]`, `xs[..b]`, `xs[a..]` and `xs[..]` slice; there is no
`slice` method. `while let` loops while a pattern matches:

```crux run expect-exit=42
module arrays::loops;

fn sum(view: Slice<i32>): i32 {
    var total = 0;
    for (x in view) {
        total += *x;
    }
    return total;
}

fn at(view: Slice<i32>, i: usize): i32? {
    if (i < view.len()) {
        return view[i];
    }
    return null;
}

fn main(): i32 {
    let row: i32[5] = [1, 2, 3, 4, 5];
    var count = 0;
    for (i in 0..row.len()) {
        count += 1;
    }
    for (i in 1..=3) {
        count += i;
    }
    var i: usize = 0;
    var odd = 0;
    while let v = at(row[1..], i) {
        odd += v % 2;
        i += 1;
    }
    return count + sum(row[..2]) + sum(row[3..]) + odd + 17;
}
```

A range is also a value: `let r = 0..n;` is a `std::ops::Range<T>` (`0..=n` a
`RangeInclusive<T>`) with public `start` and `end` fields, no import needed. A `for` over it
counts a copy, so the range can be looped again or passed on:

```crux run expect-exit=42
module arrays::range_values;

fn window(n: u32): std::ops::Range<u32> {
    return 2..n;
}

fn main(): i32 {
    let r = window(5);
    var total: u32 = 0;
    for (i in r) {
        total += i;
    }
    for (i in r) {
        total += i;
    }
    let digits: std::ops::RangeInclusive<u32> = 1..=4;
    for (d in digits) {
        total += d;
    }
    return (total + r.start + digits.end) as i32 + 8;
}
```

`for (x in &mut xs)` binds `x: &mut T`, so the body can write each element. A list (`ArrayList`)
loops the same way, by `&T` or `&mut T`, and the same loan rule holds: pushing to the list inside
its own loop is E0202, with a note naming the loop's borrow. Any type implementing
`std::iter::Iterator` (`next(self: &mut Self): Self.Item?`) works too: the loop calls `next` until
it returns `null`. `for (x in it)` takes `it` by value: a copyable iterator is copied (the original
stays as it was), a non-copyable one is written `for (x in move it)` (without `move`, E0205).
`for (x in &mut it)` borrows it, so it can be inspected after the loop:

```crux run expect-exit=42
module arrays::iterate;

import std::collection::ArrayList;
import std::iter;

struct Countdown impl iter::Iterator {
    n: i32;
}
type Countdown.Item = i32;

fn Countdown.next(self: &mut Self): i32? {
    if (self.n == 0) {
        return null;
    }
    self.n -= 1;
    return self.n + 1;
}

fn main(): i32 {
    var list = ArrayList<i32>.new();
    list.push(10);
    list.push(20);
    for (x in &mut list) {
        *x += 1;
    }
    var total = 0;
    for (x in list) {
        total += *x;
    }
    var down = Countdown { n: 3 };
    for (n in &mut down) {
        total -= n;
    }
    return total + down.n + 16;
}
```

The C-style `for (init; condition; step)` stays for loops that are not plain counting. A loop
that only counts, `for (var i = a; i < b; i += 1)` (or `<=`), whose body changes neither `i` nor
`b`, says the same as `for (i in a..b)`: `cruxc check FILE --lint` and the editor report it as
warning `W0920`, and the editor's quick fix rewrites the head. The lint stays quiet when the range
would count in another type (`var i: u8 = 0; i < 4` counts in `u8`, `0..4` in `i32`). Both loops
below run the same steps:

```crux run expect-exit=20
module arrays::counting;

fn main(): i32 {
    var a = 0;
    for (var i = 0; i < 5; i += 1) {
        a += i;
    }
    var b = 0;
    for (i in 0..5) {
        b += i;
    }
    return a + b;
}
```

## Variadic `params`

A last parameter written `params name: Slice<T>` takes any number of trailing arguments. The caller packs
them into a stack array and passes its view: no allocation, and `f()` passes an empty view. A view you
already have (`Slice<T>`) or an array written `&arr` passes through unchanged:

```crux
module arrays::params;

fn total(params values: Slice<i32>): i32 {
    var sum = 0;
    var i: usize = 0;
    while (i < values.len()) {
        sum += values[i];
        i += 1;
    }
    return sum;
}

fn main(): i32 {
    let rest: i32[2] = [10, 20];
    return total(1, 2, 3) + total() + total(&rest) - 24;
}
```

`params` must be the last parameter, its type must be `Slice<T>` (not `SliceMut<T>`: the caller's array is
invisible, so writes would be lost), and closures cannot take one (`E0124`). Passing a bare array
(`total(rest)`) is `E0102` with the fix "write `&rest`": a borrow is always written.

`params` is a keyword only right before a parameter name, so `fn f(params: i32)` still names a
parameter `params`. Generic elements work too: `fn first<T: Copy>(fallback: T, params xs: Slice<T>): T`
binds `T` from the packed arguments. Editors show the whole `params xs: Slice<T>` in hover and
signature help, and every argument from its position on highlights it.

## Swapping

Two `&mut` into one array (`&mut a[i]`, `&mut a[j]`) conflict (`E0202`): dynamic indexes may be equal.
The std swaps split the borrow for you:

- `memory::swap(&mut a, &mut b)` exchanges two whole places of any type (like Rust `mem::swap`), so
  double-buffered state is two variables and a swap.
- `memory::replace(&mut place, value)` stores `value` and returns the old value (like Rust `mem::replace`):
  the way to take a noncopyable element out of an array or view.
- `slice::swap<T>(view, i, j)` exchanges two elements of an array (`&mut array`) or view, any element type
  (moved bitwise, nothing dropped); an index past the end traps (`P0006`), `i == j` changes nothing. Write the
  element type (`slice::swap<i32>(..)`) when passing an array until generic calls infer it from one.

```crux run expect-exit=42
module arrays::swaps;

import std::memory;
import std::slice;

fn main(): i32 {
    var front: i32[2] = [1, 2];
    var back: i32[2] = [40, 2];
    memory::swap(&mut front, &mut back);
    slice::swap<i32>(&mut back, 0, 1);
    return front[0] + back[1] + 1;
}
```

## Splitting

`slice::split_first<T>(view)` gives `{ first: &T, rest: Slice<T> }` and `slice::split_at<T>(view, mid)`
gives `{ left, right }` (elements `0..mid` and `mid..len`), like Rust `split_first` / `split_at`. Both
parts borrow the view's elements, so the array stays read-only while either lives (`E0202`). An empty view
(`split_first`) or `mid > len` (`split_at`) traps (`P0006`), like indexing: check `len()` first where
Rust would match on `None`.

The exclusive forms take a `SliceMut`: `slice::split_first_mut<T>(view)` gives `{ first: &mut T, rest:
SliceMut<T> }` and `slice::split_at_mut<T>(view, mid)` gives two `SliceMut` halves. Both parts can be
written while both live (they never overlap); the array itself is blocked until neither is used
(`E0202`). To keep one part past the struct, bind it and `move s.right` out (a field of a call result
cannot be taken directly yet).

```crux run expect-exit=42
module arrays::splits_mut;

import std::slice;

fn main(): i32 {
    var xs: u32[4] = [1, 2, 3, 4];
    let s = slice::split_at_mut<u32>(&mut xs, 2);
    s.left[0] = s.right[1] * 10;
    s.right[0] = 0;
    return (xs[0] + xs[1] + xs[2]) as i32;
}
```

```crux run expect-exit=42
module arrays::splits;

import std::slice;

fn main(): i32 {
    let xs: u32[4] = [30, 2, 3, 7];
    let s = slice::split_first<u32>(&xs);
    let halves = slice::split_at<u32>(s.rest, 2);
    return (*s.first + halves.left[0] + halves.right[0] + 3) as i32;
}
```

## Copying and filling

`std::slice` has the safe bulk copies (no `unsafe` at the call; each checks its lengths first, then does
one raw copy). Elements must be `Copy`.

- `slice::copy_from<T>(dest, source)` copies every element of `source` into `dest` (one `memcpy`). The
  lengths must match, else `P0009` "copy_from: length mismatch". The views cannot overlap: `dest` is an
  exclusive borrow, so `copy_from(&mut a, &a)` is `E0202`.
- `slice::fill<T>(dest, value)` stores `value` in every element (one `memset` for a one-byte `T`).
- `slice::copy_within<T>(view, start, end, dest)` copies elements `start..end` to `dest..` in the same
  view (one `memmove`, so the ranges may overlap). `P0009` unless `start <= end <= view.len()` and the
  destination range fits.

Uploading vertices to a mapped GPU buffer is `copy_from` over bytes: `memory::bytes_of(&verts)` views
the array's bytes, the mapped buffer is a `SliceMut<u8>`.

```crux run expect-exit=42
module arrays::copies;

import std::memory;
import std::slice;

struct Vertex {
    x: f32;
    y: f32;
}

fn main(): i32 {
    let verts: Vertex[2] = [Vertex { x: 1.0, y: 2.0 }, Vertex { x: 3.0, y: 4.0 }];
    var mapped: u8[16] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
    slice::copy_from<u8>(&mut mapped, memory::bytes_of(&verts));
    var row: i32[5] = [1, 2, 3, 4, 5];
    slice::fill<i32>(row[3..5], 0);
    slice::copy_within<i32>(&mut row, 0, 3, 2);
    return row[2] + row[3] + row[4] + 36 + (mapped[3] as i32) - 63;
}
```

## Growable lists

`std::collection::ArrayList<T>`, the growable list (push / pop / insert / remove, `try_` forms, allocators), has its own chapter: [Collections: `ArrayList`](19-collections.md).

## Embedding files

`@build::embed("path")` puts a file's bytes into the program at compile time as a static, read-only
`Slice<u8>` (no allocation, no file read at run time; Zig `@embedFile`, Rust `include_bytes!`, C23
`#embed`). `@build::embed_text("path")` gives a `StringView` instead and fails the build when the file is
not valid UTF-8 (`E0894`). The path is relative to the source file.

```crux file=greeting.txt
hello
```

```crux run expect-exit=6 file=main.cx
module arrays::embedded;

fn main(): i32 {
    let bytes = @build::embed("greeting.txt");
    let text = @build::embed_text("greeting.txt");
    if (bytes[0] != b'h') {
        return 1;
    }
    return text.byte_len() as i32;
}
```

Build inputs are trusted only inside the package, so the path must stay in it: no absolute path, `/`
separators only, no device names (`NUL`, `COM1`) or `:` streams, and the file it resolves to, after every `..`,
symlink or junction, must lie inside the package root (`E0890`). A file in `src/` can embed
`"../assets/logo.png"` from the package root; `"../../secret.txt"` past the root is refused. A missing file or a directory is
`E0891`; a file over 4 GiB - 1 bytes is `E0892`. Editing an embedded file rebuilds what uses it, like editing
source.

```crux expect-error=E0890
module arrays::escape;

fn main(): i32 {
    let secret = @build::embed("../../secret.txt");
    return secret.len() as i32;
}
```

Not yet: `align = N` (aligned GPU / SIMD data, L4 slice 2), and returning an embed from a function
without a borrowed parameter (`E0204`: a signature cannot name the static lifetime yet).

Not yet: `get_two_mut(i, j)` and `split_at_mut(mid)` (two live `&mut` into one array; they need
`ref struct`, ROADMAP GE.1 slice 2). Range `for` loops over views (spec open question; use the C `for` above).
