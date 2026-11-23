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
- Arrays can be struct fields, nested (`i32[4][4]`) or optional. Elements must be copyable, cleanup-free
  values today; an array of owners or results is `E0901`.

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
    fill(row.slice(2, 8), 4);
    let head: View = row.slice(0, 4);
    return (sum(head) + sum(&row)) as i32;
}
```

- `&array` where a `Slice<T>` is expected forms a shared view of the whole array; `&mut array` (of a `var`)
  forms a `SliceMut<T>`.
- `x.slice(start, end)` is the half-open subview `start..end` of an array or view; it traps (`P0006`) unless
  `start <= end <= len`. On a `var` array it gives a `SliceMut<T>`, which also passes where a `Slice<T>` is
  expected.
- Indexing a `Slice<T>` only reads; writing through one is `E0104`. `SliceMut<T>` allows `view[i] = v`.
- Views are borrows: the loan rules of chapter 6 apply. While a `SliceMut<T>` of `row` is live, `row` cannot be
  read or written another way (`E0202`), and a view cannot outlive its array (`E0204`).
- `type Name = Type;` is a transparent alias (both names are the same type); `pub type` exports it.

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

## Swapping

Two `&mut` into one array (`&mut a[i]`, `&mut a[j]`) conflict (`E0202`): dynamic indexes may be equal.
The std swaps split the borrow for you:

- `memory::swap(&mut a, &mut b)` exchanges two whole places of any type (like Rust `mem::swap`), so
  double-buffered state is two variables and a swap.
- `slice::swap<T>(view, i, j)` exchanges two elements of an array (`&mut array`) or view; an index past
  the end traps (`P0006`), `i == j` changes nothing. Elements must be `Copy`. Write the element type
  (`slice::swap<i32>(..)`) until generic calls infer it from an array.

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
    slice::fill<i32>(row.slice(3, 5), 0);
    slice::copy_within<i32>(&mut row, 0, 3, 2);
    return row[2] + row[3] + row[4] + 36 + (mapped[3] as i32) - 63;
}
```

## Growable lists: `ArrayList`

`std::collection::ArrayList<T>` is a contiguous list that grows. It owns its elements and keeps its
allocator as an `AllocRef` (chapter 14): `ArrayList.new()` uses the system heap,
`ArrayList.using(a)` any allocator. Nothing is allocated until the first push.

- `push(v)` grows the block when full; allocation failure stops the program (`P0009`).
  `try_push(v)` returns the `AllocError` instead (the list is unchanged, `v` is dropped).
  `push_within_capacity(v)` never allocates: on a full list it stops the program.
- `reserve(n)` / `try_reserve(n)` make room for `n` more, so a loop of pushes after it allocates
  nothing. `pop()` gives the last element back, or `null`.
- `list[i]` / `list[i] = v` / `&mut list[i]` are bounds-checked (`P0006`). For `Copy` elements,
  `collection::as_slice(&list)` / `as_mut_slice(&mut list)` give a view of all of them.
- A view or element borrow borrows the list, so a push while one lives is `E0202` (the push may
  move the block).
- Dropping the list drops each element once, first to last, then frees the block. A zero-sized
  `T` never allocates.

```crux run expect-exit=42
module arrays::lists;

import std::collection;
import std::collection::ArrayList;

fn total(s: Slice<i32>): i32 {
    var t: i32 = 0;
    var i: usize = 0;
    while (i < s.len()) {
        t = t + s[i];
        i = i + 1;
    }
    return t;
}

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    xs.reserve(8);
    var i: i32 = 1;
    while (i <= 8) {
        xs.push(i);
        i = i + 1;
    }
    xs[0] = 10;
    let last = xs.pop() ?? 0;
    if (xs.len() != 7 || last != 8) {
        return 1;
    }
    return total(collection::as_slice(&xs)) + 5;
}
```

Changing the middle of a list:

- `insert(i, v)` shifts the elements from `i` on one place right (`i <= len()`); `try_insert`
  returns the `AllocError` instead of stopping the program.
- `remove(i)` gives the element at `i` back and shifts the rest left (order kept, O(len));
  `swap_remove(i)` moves the last element into the hole instead (O(1), order not kept). An index
  past the end stops the program (`P0009`).
- `truncate(n)` drops every element from `n` on, first to last; `clear()` drops them all. Both keep
  the capacity; `shrink_to_fit()` then gives the unused part back (an empty list frees its block).
- For `Copy` elements, `collection::extend_from_slice(&mut list, view)` appends a copy of a whole
  view with one copy (`try_extend_from_slice` too). `collection::equal(&a, &b)` compares two lists
  element by element (`T: ops::Eq`); `a == b` on lists waits for conditional conformance.

```crux run expect-exit=42
module arrays::edits;

import std::collection;
import std::collection::ArrayList;

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    let start: i32[4] = [1, 2, 4, 5];
    collection::extend_from_slice(&mut xs, &start);
    xs.insert(2, 3);
    let first = xs.remove(0);
    let moved = xs.swap_remove(0);
    xs.truncate(2);
    xs.shrink_to_fit();
    var want = ArrayList<i32>.new();
    want.push(5);
    want.push(3);
    if (!collection::equal(&xs, &want) || xs.capacity() != 2) {
        return 1;
    }
    return first + moved * 10 + 21;
}
```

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
`ref struct`, ROADMAP GE.1 slice 2). Growable arrays and owned buffers (std collections, ROADMAP R5),
range `for` loops over views (spec open question; use the C `for` above), and text views (ROADMAP R2).
