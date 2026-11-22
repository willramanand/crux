# Structs and methods

A Crux struct is a plain value type, like a C struct: named fields, no hidden header, no inheritance. Methods
are ordinary functions whose first parameter is the receiver, declared with `fn Type.name`.

## Declaring and initializing

```crux run expect-exit=41
module structs::basics;

struct Position {
    x: i32;
    y: i32;
}

struct Player {
    position: Position;
    health: u8;
}

fn new_player(): Player {
    return { position: { x: 20, y: 21 }, health: 100 };
}

fn main(): i32 {
    var player = new_player();
    let saved = player;
    player.position.x += 1;
    return saved.position.x + saved.position.y;
}
```

- Fields end with `;` and always carry a type.
- `{ field: value, ... }` is a *contextual initializer*: its type comes from what is expected (the declared
  type, the return type, the enclosing field). The compiler never guesses a struct from the field names.
- `Player { ... }` names the type explicitly, for places with no expected type: `let p = Player { ... };`.
- Every field must be given exactly once. There is no zero initialization and no partially built value.
- `let saved = player;` copies here, because every field of `Player` is a copyable scalar. Structs that own
  resources move instead (chapter 5).

A missing field is an error (`E0103`); a field given twice is `E0101`:

```crux expect-error=E0103
module structs::missing;

struct Size {
    width: i32;
    height: i32;
}

fn main(): i32 {
    let size: Size = { width: 3 };
    return size.width;
}
```

## Methods

```crux run expect-exit=11
module structs::methods;

struct Counter {
    value: i32;
    step: i32;
}

fn Counter.create(step: i32): Counter {
    return { value: 0, step: step };
}

fn Counter.advance(self: &mut Counter) {
    self.value += self.step;
}

fn Counter.current(self: &Counter): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter.create(5);
    counter.advance();
    counter.advance();
    let other = Counter { value: 1, step: 2 };
    return counter.current() + other.value;
}
```

- `fn Counter.create(...)` has no `self`: it is a factory, called as `Counter.create(5)`. There are no
  constructors, overloads or implicit conversions; a factory is an ordinary function that returns the value.
- The receiver's type says how the method sees the value: `self: &Counter` reads it, `self: &mut Counter`
  may change it, `self: Counter` takes a copy (or the value itself, for move types).
- `counter.advance()` borrows `counter` automatically to match the receiver. Other arguments that are
  references need an explicit `&` or `&mut` (chapter 6).
- Method names are unique per type; there is no overloading.

A `&mut` receiver needs a mutable place, so calling `advance` on a `let` binding is an error:

```crux expect-error=E0104
module structs::receiver;

struct Counter {
    value: i32;
}

fn Counter.advance(self: &mut Counter) {
    self.value += 1;
}

fn main(): i32 {
    let counter: Counter = { value: 1 };
    counter.advance();
    return counter.value;
}
```

## Visibility

Structs, fields and methods are private to their module unless marked `pub`, and `pub struct` does not make
its fields public. Outside the module, a struct with a private field can only be built by a factory in its
own module:

```crux file=shapes/circle.cx
module shapes::circle;

pub struct Circle {
    pub radius: i32;
    id: i32;
}

pub fn Circle.create(radius: i32): Circle {
    return { radius: radius, id: 7 };
}

pub fn Circle.diameter(self: &Circle): i32 {
    return self.radius * 2;
}
```

```crux run expect-exit=10 file=main.cx
module structs::visibility;

import shapes::circle;

fn main(): i32 {
    let ring = circle::Circle.create(5);
    return ring.diameter();
}
```

Not yet: `=> expression` bodies for short methods (spec §4; ROADMAP R4). Not yet: interfaces (spec §11;
ROADMAP R4).

## Generics

Functions, structs, enums and `type` aliases take generic parameters after their name: type
parameters with optional `+`-joined interface bounds, and `const` parameters with an integer type.
Type arguments follow a type name (`Pair<u8, i32>`, `Mat<3, -4>`: a type, or an integer / char
literal for a `const` parameter). In an expression, `name<...>` reads as type arguments only when
the matching `>` is followed by `(`, `.`, `::` or `{` (`size_of<i32>()`); otherwise `<` is a
comparison.

Each argument set of a generic struct or enum is its own type (`Pair<u8, u16>`). A method
`fn Pair.make(..)` takes the struct's parameters; `Self` in its signature and body is
`Pair<A, B>`, and a call names the instance on the type (`Pair<u8, u16>.make(..)`) or through a
generic alias (`Twin<u8>.make(..)`).

```crux run expect-exit=7
module structs::generic_pair;

struct Pair<A, B> {
    first: A;
    second: B;
}

type Twin<T> = Pair<T, T>;

fn Pair.make(first: A, second: B): Self {
    return Self { first: move first, second: move second };
}

fn main(): i32 {
    let p = Pair<u8, u16>.make(1, 2);
    let t = Twin<i32>.make(3, 4);
    return (p.first as i32) + t.second - (p.second as i32) + 4;
}
```

An instance nests at most 256 levels of generic type arguments: a generic fn or destructor that
instantiates itself with ever larger arguments (`f<T>` calling `f<Holder<T>>`) stops with `E0002`.

A literal or variant payload that names the template bare (`Pair { .. }`, `Opt.some { .. }`)
with no expected instance infers the arguments from its field values, like a generic call
infers from its arguments (`2` alone is `i32`); a parameter no field determines is `E0102`.

A `const N: usize` parameter (any integer type) on a struct or enum takes an integer literal,
optionally negative, range-checked against its type, or an enclosing const parameter
(`Buf<T, N>` inside a template's own fields). It sizes array fields (`T[N]`), and each value is
its own instance with its own layout: `Buf<u8, 4>` and `Buf<u8, 5>` are different types. A type
where a constant belongs (or the reverse) is `E0102`.

```crux run expect-exit=26
module structs::generic_const;

import std::memory;

struct Buf<T, const N: usize> {
    items: T[N];
    used: usize;
}

struct Pair<A, B> {
    first: A;
    second: B;
}

fn main(): i32 {
    let b = Buf<u8, 4> { items: [1, 2, 3, 4], used: 2 };
    let p = Pair { first: 3 as u8, second: 5 };
    let size = memory::size_of<Buf<u8, 9>>() as i32;
    return (b.items[3] as i32) + (p.first as i32) + p.second + size - 10;
}
```

Not yet: `const` parameters on generic aliases and functions, and methods / conformances /
destructors on a type with `const` parameters (`E0901`); inference of `const` arguments from
field values.

## Unsafe code

`unsafe fn`, `unsafe { }` blocks, raw pointers, layout queries and byte-level operations have
their own chapter: [Unsafe and raw memory](14-unsafe-raw-memory.md).
