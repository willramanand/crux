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

Not yet: growable arrays and owned buffers (std collections, ROADMAP R5), range `for` loops over views (spec
open question; use the C `for` above), and text views (ROADMAP R2).
