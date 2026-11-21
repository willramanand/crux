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
