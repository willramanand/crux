# Crux for agents (and anyone who knows Rust / C / Zig)

You have no training data on Crux. Read this page first: it maps the spellings you already know onto the
ones `cruxc` accepts today. Every ` ```crux ` block below is compiled by the `agents-doctest` ctest (same
runner as the manual), so the page cannot drift from the compiler. The spec
(`docs/Crux_Language_Spec.md`) stays the authority on edge rules; the manual (`docs/manual/`) teaches each
topic; `docs/std-index.md` lists every public std item.

## Translation table

| You would write (Rust / C / Zig) | Crux writes | Where |
|---|---|---|
| `fn f(x: i32) -> i32` | `fn f(x: i32): i32` | spec 4 |
| `let mut x = 1;` | `var x = 1;` (`let` never reassigns) | spec 4, manual 01 |
| last expression as the result | `return value;` always (or an `=> expr` body) | spec 4 |
| `impl I for T { fn m(..) }` | `struct T impl I { .. }` + module-scope `fn T.m(self: &T, ..)` | spec 11, manual 04 |
| `impl T { fn new() }` | `fn T.new(): T` or `fn T.create(): T`, called `T.create()` | spec 4 |
| `T::create()` / `String::new()` | `T.create()` (`.` for type members, `::` only for modules) | spec 4 |
| `unsafe impl Send for T` | `struct T impl unsafe I` (only for an `unsafe interface`) | spec 11, manual 14 |
| `impl I for u32` (foreign type) | statement `u32 impl I;` in the interface's module | spec 11 |
| `Result<T, E>` + `?` | `fn f(): T fails E` + prefix `try f()`; `return ok(v);` / `err(e)` | spec 8, manual 09 |
| `From<E>` error conversion | error enum variant `io wraps IoError` | spec 8 |
| `fn f<'a>(a: &'a T, b: &T) -> &'a U` | `fn f(a: &T, b: &T): &U from a` (`from a, b` for both) | spec 6, manual 06 |
| struct holding `&'a T` | `ref struct S { r: &T; }` | spec 6, manual 06 |
| `Box<T>` / `Box::new(v)` | `own T` / `new T { .. }` | manual 05 |
| `drop(x)` implicit / `Drop` | `move x` for consuming calls, optional for a legal return transfer. Destructor `drop fn T(self: &mut T) { }` | manual 05, 07 |
| `\|x\| x + 1`, `move \|\| ..` | `fn(x: i32): i32 => x + 1`, `fn [move x]() { .. }` | spec 11, manual 18 |
| `impl Fn(i32) -> i32`, `&dyn Fn` | bound `F: Fn(i32): i32`, reference `&Fn(i32): i32` | manual 18 |
| `Box<dyn FnMut()>` | `own FnMut()` made with `new fn [move x]() { .. }` | manual 18 |
| `fn(i32) -> bool` pointer | `fn(i32): bool` | manual 18 |
| C varargs / `&[T]` arg packs | `params values: Slice<i32>` (last parameter) | spec 4, manual 11 |
| `Vec<T>` | `std::collection::ArrayList<T>` (`ArrayList<i32>.new()`, `push`, `pop(): T?`) | manual 19 |
| `&str` / `String` | `StringView` / `std::string::String` (`String.from("a")`); naming the type needs `import std::string::StringView;` | manual 03 |
| `impl<T> S<T> { fn get(&self) }` | `fn S.get(self: &S<T>)`: methods of `S<T>` already have `T` and its bounds (`fn S.get<T>` is E0101); call statics as `S<u32>.make(x)` | spec 11 |
| `fn f(mut self)` | `fn T.f(var self: T)` (`var` on any parameter) | spec 4 |
| `&[T]` / `&mut [T]` | `Slice<T>` / `SliceMut<T>`; `&arr`, `arr[a..b]` | manual 11 |
| `[T; N]` | `T[N]`, literal `[0; 8]` | manual 11 |
| Zig `Allocator`, arena | `std::memory::AllocRef`, `std::memory::arena::Arena` | manual 14, 19 |
| `T: Trait + Other` | `T: Trait + Other` (same) | manual 04 |
| `T::new()` in a generic body | `T.make(v)` (receiver-less requirement in `T`'s bound) | spec 11 |
| `Option<T>`, `Some(x)`, `None` | `T?`, plain `x`, `null`; `v ?? d`, `if let x = v { }` | manual 08 |
| `match e { E::A => .. }` | `match e { .a => .., .b { x } => .., }` | manual 08 |
| `defer` (Zig) / RAII | `defer call();` (no `errdefer`: `drop`, flag + `defer`, or `linear` guard) | manual 07 |
| `unsafe { *p }`, `*mut T` / `*const T` | `unsafe { *p }`, `T*` / `const T*`, `&raw mut x` | manual 14 |
| `extern "C" fn` / `#[link_name]` | `extern C fn f(x: c_int): c_int;` + `@link::name("sym")` | manual 17 |
| `#[inline]`, `#[repr(C)]` | keyword `inline`, `c struct`; directives `@target::..`, `@link::..`, `@build::..` | spec 13 |
| `println!("..")` | no macros; `var out = io::stdout(); try io::write_all(&mut out, "hi\n".bytes());` (`import std::io`), `process::exit(n)` | manual 20 |
| `for x in xs` | `for (var i: usize = 0; i < xs.len(); i += 1)` or `while` | spec 7 |

## Functions, `var`, explicit `return`

```crux run expect-exit=42
module agents::basics;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn double(x: i32): i32 => x * 2;

fn main(): i32 {
    var total = 0;
    for (var i: i32 = 0; i < 3; i += 1) {
        total += i;
    }
    return add(double(total), 36);
}
```

A body ending in a bare expression is a syntax error with a note (no implicit tail return):

```crux expect-error=E0003
module agents::tail;

fn add(a: i32, b: i32): i32 {
    a + b
}

fn main() {}
```

## Structs, methods, interfaces

Methods are module-scope `fn Type.name`; conformance is declared on the type head.

```crux run expect-exit=42
module agents::interfaces;

interface Shape {
    fn area(self: &Self): i32;
}

interface Maker {
    fn make(v: i32): Self;
}

struct Square impl Shape, Maker {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return self.side * self.side;
}

fn Square.make(v: i32): Square {
    return { side: v };
}

fn total<T: Shape>(item: &T): i32 {
    return item.area();
}

fn build<T: Maker>(v: i32): T {
    return T.make(v);
}

fn main(): i32 {
    let s: Square = build(6);
    return total(&s) + 6;
}
```

```crux expect-error=E0003
module agents::impl_block;

interface Shape {
    fn area(self: &Self): i32;
}

struct Square {
    side: i32;
}

impl Shape for Square {
}

fn main() {}
```

An `unsafe interface` (like `std::memory::Allocator`) is implemented with `impl unsafe`; a plain `impl` is
`E0422`, and Rust's `impl I for T` / `unsafe impl I for T` block is a parse error (`E0003`) with a note.

```crux run expect-exit=3
module agents::unsafe_interface;

/// `width` is at most 4.
unsafe interface Narrow {
    fn width(self: &Self): usize;
}

/// Unsafe impl: always 3.
struct Three impl unsafe Narrow {}

fn Three.width(self: &Self): usize {
    return 3;
}

fn main(): i32 {
    let t = Three {};
    return t.width() as i32;
}
```

## Errors: `fails` + `try`

```crux run expect-exit=42
module agents::errors;

enum ParseError {
    empty,
}

enum LoadError {
    missing,
    parse wraps ParseError,
}

fn parse(n: i32): i32 fails ParseError {
    if (n == 0) {
        return err(.empty);
    }
    return ok(n * 2);
}

fn load(n: i32): i32 fails LoadError {
    let v = try parse(n); // ParseError -> LoadError.parse
    return ok(v + 2);
}

fn main(): i32 {
    return match load(20) {
        ok(v) => v,
        err(e) => 1,
    };
}
```

Postfix `?` is a syntax error with a note naming `try`:

```crux expect-error=E0003
module agents::question;

enum E {
    bad,
}

fn f(): i32 fails E {
    return ok(1);
}

fn g(): i32 fails E {
    let x = f()?;
    return ok(x);
}

fn main() {}
```

## Ownership: `own`, `new`, `move`

```crux run expect-exit=42
module agents::ownership;

struct Counter {
    value: i32;
}

fn consume(c: own Counter): i32 {
    return c.value;
}

fn main(): i32 {
    let c = new Counter { value: 42 };
    let moved = move c;
    return consume(move moved);
}
```

## Borrows: `from` instead of lifetimes, `ref struct`

```crux run expect-exit=42
module agents::borrows;

struct Item {
    cost: i32;
}

fn pricier(a: &Item, b: &Item): &Item from a, b {
    if (a.cost > b.cost) {
        return a;
    }
    return b;
}

ref struct Cursor {
    items: Slice<i32>;
    pos: usize;
}

fn Cursor.next(self: &mut Cursor): i32 {
    let v = self.items[self.pos];
    self.pos += 1;
    return v;
}

fn main(): i32 {
    let a = Item { cost: 30 };
    let b = Item { cost: 10 };
    let data: i32[2] = [1, 1];
    var cursor = Cursor { items: &data, pos: 0 };
    return pricier(&a, &b).cost + cursor.next() + cursor.next() + 10;
}
```

## Closures

```crux run expect-exit=42
module agents::closures;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn run(f: &Fn(i32): i32): i32 {
    return f(1);
}

fn make(base: i32): own Fn(i32): i32 {
    return new fn [move base](k: i32): i32 => base + k;
}

fn main(): i32 {
    let offset = 10;
    let add = fn(v: i32): i32 => v + offset;
    let boxed = make(20);
    return apply(add, 1) + run(&add) + boxed(0);
}
```

## Generic types and bounds

```crux run expect-exit=42
module agents::generic_types;

interface Source {
    type Item;
    fn next(self: &mut Self): Self.Item?;
}

struct Counter<T: Copy> impl Source {
    value: T;
    left: u32;
}

type Counter.Item = T;

fn Counter.start(value: T, left: u32): Counter<T> {
    return { value: value, left: left };
}

fn Counter.next(self: &mut Counter<T>): T? {
    if (self.left == 0) {
        return null;
    }
    self.left -= 1;
    return self.value;
}

fn total<S: Source, F: Fn(&S.Item): i32>(var s: S, weigh: F): i32 {
    var sum = 0;
    while (true) {
        if let item = s.next() {
            sum += weigh(&item);
        } else {
            break;
        }
    }
    return sum;
}

fn main(): i32 {
    let c = Counter<i32>.start(6, 7);
    return total(c, fn(x: &i32): i32 => *x);
}
```

## Collections, text, views, `params`, arenas

```crux run expect-exit=42
module agents::collections;

import std::memory::arena::Arena;
import std::collection;
import std::collection::ArrayList;
import std::memory::AllocRef;
import std::string::String;

struct Point {
    x: i32;
}

fn sum(params values: Slice<i32>): i32 {
    var t = 0;
    for (var i: usize = 0; i < values.len(); i += 1) {
        t += values[i];
    }
    return t;
}

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    xs.push(10);
    xs.push(20);
    let last = xs.pop() ?? 0;
    let name = String.from("abc");
    var arena = Arena.new(AllocRef.heap());
    let p = arena.create(Point { x: 6 });
    let row: i32[3] = [1, 2, 3];
    return last + xs[0] + p.x + (name.len() as i32) + sum(&row) - sum(1, 2) - 0 * sum();
}
```

## Optionals, enums, `match`, `defer`

```crux run expect-exit=42
module agents::control;

enum Event {
    quit,
    damage { amount: i32 },
}

struct Log {
    count: i32;
}

fn Log.bump(self: &mut Log) {
    self.count += 1;
}

fn amount(e: Event): i32 {
    return match e {
        .quit => 0,
        .damage { amount } => amount,
    };
}

fn find(ok: bool): i32? {
    if (ok) {
        return 30;
    }
    return null;
}

fn main(): i32 {
    var log = Log { count: 0 };
    {
        defer log.bump();
    }
    var total = amount(Event.damage { amount: 10 }) + log.count;
    if let v = find(true) {
        total += v;
    }
    return total + (find(false) ?? 1);
}
```

## Modules and re-exports

`module a::b;` is the first line of every file and must match its path under the module root. `import a::b;`
binds `b` (use `b::item`); `import a::b::Item;` binds `Item`; `pub import a::b::Item;` re-exports.

```crux file=geo/shapes.cx
module geo::shapes;

pub fn area(w: i32, h: i32): i32 {
    return w * h;
}
```

```crux file=geo.cx
module geo;

pub import geo::shapes::area;
```

```crux run expect-exit=42 file=main.cx
module agents::app;

import geo;
import geo::shapes;

fn main(): i32 {
    return geo::area(5, 8) + shapes::area(1, 2);
}
```

## Unsafe, raw memory, C

```crux run expect-exit=7
module agents::unsafe_c;

@link::name("abs")
extern C fn c_abs(x: c_int): c_int;

fn bump(p: i32*) {
    unsafe {
        *p = *p + 1;
    }
}

fn main(): i32 {
    var x: i32 = 2;
    bump(&raw mut x);
    var r: c_int = 0;
    unsafe {
        r = c_abs(-4);
    }
    return x + r;
}
```

## Common agent mistakes

- Rust spellings: `->`, `let mut`, `impl I for T`, `unsafe impl`, postfix `?`, `'a`, `|x|`, `S::new()`,
  `name!()`, `Vec` / `str` / `Box` / `Option`. Each is rejected with a `note:` naming the Crux form
  (manual ch 13).
- Forgetting `move`: passing or assigning a move type (`own T`, a struct with a destructor, `String`,
  `ArrayList`) without `move` is `E0205`; a fresh value (`new T { .. }`) needs none.
- Return an owned binding or field directly when `move` would be legal. For example, `return self.field;`
  works for a movable field of by-value `self`. A returned reference must still satisfy the origin rules.
  Use `return ok(x);` for a built-in result payload and `return consume(move x);` for a consuming call.
- A fallible body returns `ok(v)` / `err(e)`, never a bare `v` (`E0102`); every result is used or
  `discard`ed.
- `match` on optionals is not implemented: use `if let` / `??`.
- No `for x in list`: use a counted `for` / `while` with `list[i]`.
- `defer f(&mut x)` holds its loan to block exit: a second `defer` on `x` is `E0202` (friction log).
- Known bug: `match` on a generic call returning `&T fails E` is `E9000` (internal); use `try` (debt row
  R5.6b).
- Known bug: tools/fmt-cx refuses a generic method call `p.cast<H>()` that `crux fmt` accepts; std code uses
  `transmute` there (debt row R5.6b).
- Field and method names share one namespace: `fn W.items()` beside field `items` is `E0101`.
- Generic dogfood gaps (friction log `R4d d5`): no `<ref T>` / `linear struct` / `const N` params yet;
  `&mut x` where `&T` is wanted: write `&*x`; `&Point { .. }` is `E0106` (bind a `let` first); a
  `Result` has no methods (`match` or `discard`); integers have no `.compare()` (write `<` / `>`);
  a generic `SliceMut<T>` param needs `let v: SliceMut<u32> = &mut arr;` first; an `own FnMut` reached
  through `&mut` is called as `(*h)(e)`; `&&T` lexes as `&&` (write `& &T`).
- Suspected compiler or std bug: write a minimal repro (<= 15 lines) first, then a friction-log entry or a
  debt row with it. Never silently work around it (docs/agents/brief.md).

## Where to look

| Topic | Spec section | Manual chapter |
|---|---|---|
| syntax, `let` / `var`, methods, imports | 4 | 01, 04, 10 |
| types, numbers, text | 5, 10 | 03 |
| ownership, borrows, `from`, `ref struct` | 6 | 05, 06 |
| control flow, optionals, enums | 7 | 08 |
| errors | 8 | 09 |
| destructors, `defer` | 9 | 07 |
| generics, interfaces, closures, operators | 11 | 04, 16, 18 |
| unsafe, raw memory, allocators | 15 | 14 |
| C interop | 14 | 17 |
| collections | (std) | 19 |

- `crux explain E0205` prints the code's meaning and the manual section; `docs/manual/13-diagnostics.md`
  "Code index" lists every code.
- `docs/std-index.md`: every public std item (module, kind, signature, first doc line), generated by
  `scripts/gen_std_index.py`.
- Check `docs/Crux_Language_Spec.md` and `docs/std-index.md` for language rules and exported stdlib symbols.

## Maintenance notes (AX, D-C250)

- D-C250 (user-overridable): foreign spellings keep their existing code and add one related `note:` (no new
  E-codes); `unsafe impl I for T` moved from E0901 to E0701 (same as `impl I for T`). Notes live in
  `src/parser.cpp` (`fail_note`, `foreign_token_note`, `validate_identifier`, tail `;`, `|x|`, `unsafe impl`),
  `src/source.cpp` (`'a` in `scan_char_literal`), `src/checker.cpp` (`foreign_type_note`: `Vec`, `str`, `String`
  unimported, `Box`, `Option`). Test: `tests/test_compiler.py` `test_foreign_spelling_notes`.
- This page: ctest `agents-doctest` (`tests/test_manual.py --docs docs/agents`). A language change that breaks a
  block fails there: fix the block in the same commit.
- `docs/std-index.md`: rerun `python scripts/gen_std_index.py` after any `stdlib/` `pub` change (ctest
  `std-index` = `--check`). Interface requirements and compiler-provided functions are not listed yet.
