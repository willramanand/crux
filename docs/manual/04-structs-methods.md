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

## Expression bodies

A function or method whose body is one expression may write `=> expression;` instead of a block. It
means exactly `{ return expression; }`, or `{ expression; }` when the result is `void`:

```crux run expect-exit=7
module structs::expression_bodies;

enum ParseError {
    empty,
}

struct Player {
    health: i32;
}

fn Player.is_alive(self: &Player): bool => self.health > 0;

fn Player.heal(self: &mut Player) => self.add(2);

fn Player.add(self: &mut Player, amount: i32) {
    self.health += amount;
}

fn checked(value: i32): i32 fails ParseError => ok(value);

fn doubled(value: i32): i32 fails ParseError => checked(value * 2);

fn main(): i32 {
    var player = Player { health: 1 };
    player.heal();
    if (!player.is_alive()) {
        return 0;
    }
    return match doubled(2) {
        ok(value) => value + player.health,
        err(_) => 0,
    };
}
```

- The return type is still written; `=>` never infers it.
- A `fails` function returns its result as with `return`: `=> ok(value)` or `=> other_fallible_call()`.
- Blocks never return a value implicitly: a body that needs statements, `defer` or several exits uses a
  block with `return`. `=> { ... }` is an error (E0003).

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

Not yet: `=> expression` bodies for short methods (spec §4; ROADMAP R4). Interfaces have their own
section below.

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
generic alias (`Twin<u8>.make(..)`). The definition never repeats them: `fn Pair<A, B>.make`,
`fn Holder<T>.I<A>.m` and `type Holder<T>.I<A>.Name` are `E0419` (write `fn Pair.make`).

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

The one exception is a *bounded member*: re-spelling every parameter, in order, to add bounds.
`fn Cell<T: ops::Eq>.same` exists only on instances whose `T` implements `ops::Eq`; a call on
another instance is `E0414`, with a hint naming the statement and method to add. Renaming,
dropping or adding a parameter is still `E0419`. Std uses the same form for view methods
(`fn Slice<T: ops::Eq>.contains`, so `view.contains(&x)` after `import std::slice`).

```crux run expect-exit=0
module structs::bounded_member;
import std::ops;

struct Cell<T> {
    v: T;
}

fn Cell<T: ops::Eq>.same(self: &Self, other: &Self): bool {
    return self.v.eq(&other.v);
}

fn main(): i32 {
    let a = Cell<u32> { v: 7 };
    let b = Cell<u32> { v: 8 };
    if (!a.same(&a) || a.same(&b)) {
        return 1;
    }
    return 0;
}
```

An instance nests at most 256 levels of generic type arguments: a generic fn or destructor that
instantiates itself with ever larger arguments (`f<T>` calling `f<Holder<T>>`) stops with `E0002`.

A literal or variant payload that names the template bare (`Pair { .. }`, `Opt.some { .. }`)
with no expected instance infers the arguments from its field values, like a generic call
infers from its arguments (`2` alone is `i32`); a parameter no field determines is `E0102`.

A bounded parameter's associated types work in the template as in a generic fn: with
`struct Core<B: Backend> { raw: B.Device; }`, a method writes `fn Core.get(self: &Core<B>): &B.Device`,
and `Core<Null>` stores `Null`'s `Device` in `raw`.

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

### Phantom type parameters

A type parameter no field uses is a phantom: a compile-time tag that costs nothing at run time
(R4-3, D-C318). `Pipeline<Bind, Push, Vert>` holds one `u32`, so it is 4 bytes for every
argument set, yet `Pipeline<NoGroups, Push, Vertex>` and `Pipeline<NoGroups, u8, u8>` are
different types: passing one where the other is expected is `E0102`. Nothing is inferred from
fields (there are none to infer from), so a literal names its arguments, or a call takes them
from its signature, an argument, or the expected type. Bounds and receiver-less calls on a
phantom work as on any parameter (`Bind.slots()`). A phantom follows the usual admission rules:
a borrowed argument needs `<ref T>` (E0213), `<linear T>` with a linear argument makes the instance
linear (it must be consumed like the argument, `E0208`), and a plain `T` given a linear argument
is `E0126`.

```crux run expect-exit=0
module structs::phantom;

import std::memory;

interface Layout {
    fn slots(): u32;
}

struct NoGroups impl Layout { }

fn NoGroups.slots(): u32 {
    return 0;
}

struct Vertex {
    x: f32;
    y: f32;
}

struct Pipeline<Bind: Layout, Push, Vert> {
    key: u32;
}

fn Pipeline.groups(self: &Pipeline<Bind, Push, Vert>): u32 {
    return Bind.slots() + self.key;
}

fn make<G: Layout, P, V>(key: u32): Pipeline<G, P, V> {
    return Pipeline<G, P, V> { key: key };
}

fn draw(p: &Pipeline<NoGroups, u32, Vertex>): u32 {
    return p.groups();
}

fn main(): u32 {
    let tri: Pipeline<NoGroups, u32, Vertex> = make(3);
    if (memory::size_of<Pipeline<NoGroups, u32, Vertex>>() != 4) {
        return 1;
    }
    return draw(&tri) - 3;
}
```

## Interfaces

An `interface` lists requirements: method signatures and associated `type` names. A type
promises an interface in its declaration head, `struct Sprite impl Drawable, Debug { .. }` (also
`enum Shape impl Drawable { .. }` and `c enum Color: u32 impl Hash { .. }`, where `:` is only the
representation), and meets each requirement with ordinary module-scope members: `fn T.m` for a
method and `type T.Name = X;` for an associated type. There is no separate implementation block;
the inherent method *is* the implementation, and one `fn T.m` meets every same-named requirement
of T's conformances. `Self` is the conforming type inside every `fn T.m`, and `Self.Name` reads
its associated type.

A type from another module, or a primitive, conforms through a statement `T impl I;` in a module
that defines one of the parts: the interface, or a type named in its arguments. `u32 impl Hash;`
lives in `Hash`'s module, next to its `fn u32.hash`. In T's own module the list on the
declaration is the only spelling (a statement there is `E0415`), a module owning none of the
parts may not declare the conformance (`E0415`), and one (interface, arguments, type) conforms at
most once across the program (`E0418`). A generic bound `T: Hash` is met only by a declared
conformance, never by a matching method alone (`E0414`).

```crux run expect-exit=12
module structs::interfaces;

interface Area {
    type Unit;
    fn area(self: &Self): Self.Unit;
}

interface Hash {
    fn hash(self: &Self): u64;
}

struct Rect impl Area, Hash {
    w: i32;
    h: i32;
}

type Rect.Unit = i32;

fn Rect.area(self: &Rect): i32 {
    return self.w * self.h;
}

fn Rect.hash(self: &Rect): u64 {
    return (self.w as u64) * 31 + (self.h as u64);
}

u32 impl Hash;

fn u32.hash(self: &u32): u64 {
    return ((*self) as u64) * 31;
}

fn spread<T: Hash>(item: &T): u64 {
    return item.hash() % 10;
}

fn main(): i32 {
    let r = Rect { w: 2, h: 3 };
    let k: u32 = 1;
    return r.area() + (spread(&r) as i32) + (spread(&k) as i32);
}
```

When two conformances of one type declare the same member, say `Mul<i32>` and `Mul<Vec3>`
both requiring `mul` and `Output`, the short `fn Vec3.mul` / `type Vec3.Output` would be
ambiguous (`E0416`). Qualify the member with the conformance: `type Vec3.Mul<i32>.Output = Vec3;`
and `fn Vec3.Mul<i32>.mul(..)`. A call to a qualified method names it the same way.

```crux run expect-exit=20
module structs::qualified;

interface Mul<R> {
    type Output;
    fn mul(self: Self, rhs: R): Self.Output;
}

struct Vec3 impl Mul<i32>, Mul<Vec3> {
    x: i32;
    y: i32;
    z: i32;
}

type Vec3.Mul<i32>.Output = Vec3;
type Vec3.Mul<Vec3>.Output = i32;

fn Vec3.Mul<i32>.mul(self: Vec3, rhs: i32): Vec3 {
    return Vec3 { x: self.x * rhs, y: self.y * rhs, z: self.z * rhs };
}

fn Vec3.Mul<Vec3>.mul(self: Vec3, rhs: Vec3): i32 {
    return self.x * rhs.x + self.y * rhs.y + self.z * rhs.z;
}

fn main(): i32 {
    let v = Vec3 { x: 1, y: 2, z: 3 };
    let scaled = Vec3.Mul<i32>.mul(v, 2);
    let dot = Vec3.Mul<Vec3>.mul(v, v);
    return scaled.z + dot;
}
```

A generic struct's list covers every instance: `struct Holder<T: Score> impl Score` makes each
`Holder<X>` conform, and its methods use `T` through the bound. Each instance is bound-checked
when it is formed.

```crux run expect-exit=10
module structs::holder;

interface Score {
    fn score(self: &Self): i32;
}

struct Points impl Score {
    n: i32;
}

fn Points.score(self: &Points): i32 {
    return self.n;
}

struct Holder<T: Score> impl Score {
    item: T;
}

fn Holder.score(self: &Self): i32 {
    return self.item.score() + 1;
}

fn best<T: Score>(item: &T): i32 {
    return item.score();
}

fn main(): i32 {
    let h = Holder<Points> { item: Points { n: 5 } };
    let twice = Holder<Holder<Points>> { item: Holder<Points> { item: Points { n: 2 } } };
    return best(&h) + best(&twice);
}
```

When the interface and the type are both `pub`, the methods that meet it must be `pub` too
(`E0417`); `pub` on a `T impl I;` statement is a syntax error, since exposure follows the
interface and the type. `unsafe` before an interface in a list (`struct Foo impl unsafe Alloc`)
or a statement (`u8 impl unsafe Alloc;`) is required exactly when the interface is an
`unsafe interface` ([chapter 14](14-unsafe-raw-memory.md#unsafe-blocks-and-functions); missing:
`E0422`, on a safe interface: `E0102`); the `Share` / `Transfer` markers land with atomics
(`E0901` today). The old `impl I for T { .. }` block is removed: it is `E0003` with a note naming
the form above. The interface errors `E0412`-`E0418` and `E0423` have examples in
[Diagnostics](13-diagnostics.md#interface-and-conformance-errors).

### Interface functions without `self`

A requirement may leave out `self`: `fn make(v: i32): Self;` is a factory every implementor
provides as `fn T.make`. Concrete code calls it on the type (`Counter.make(1)`). Generic code
holds no value to call it on, so it names the type parameter instead: `T.make(1)` calls the
requirement of `T`'s bound, and each instance calls its own type's fn directly (static
dispatch, no table). When two bounds declare the same name, qualify the call with the
interface, `T.Maker.make(1)` (`E0416` otherwise). A `self` requirement can be called the same
way (`T.get(&t)` is `t.get()`). Calling a receiver-less requirement on a value is `E0102`, and
through `&I` it is `E0421`: there is no value to find the table.

```crux run expect-exit=21
module structs::factories;

interface Maker {
    fn make(v: i32): Self;
    fn get(self: &Self): i32;
}

struct Counter impl Maker {
    n: i32;
}

fn Counter.make(v: i32): Counter {
    return Counter { n: v };
}

fn Counter.get(self: &Counter): i32 {
    return self.n;
}

struct Doubler impl Maker {
    n: i32;
}

fn Doubler.make(v: i32): Doubler {
    return Doubler { n: v * 2 };
}

fn Doubler.get(self: &Doubler): i32 {
    return self.n;
}

fn build<T: Maker>(v: i32): i32 {
    let made = T.make(v);
    return made.get();
}

fn main(): i32 {
    return build<Counter>(5) + build<Doubler>(5) + Counter.make(6).get();
}
```

### Interface references

`&I` and `&mut I` borrow any value whose type implements `I` and call its methods through a
table chosen at run time (dynamic dispatch). `&T` converts to `&I` where an `&I` is expected,
and `&mut T` to `&mut I`. One function then serves every implementor:

```crux run expect-exit=42
module structs::shapes;

interface Shape {
    fn area(self: &Self): i32;
    fn grow(self: &mut Self, by: i32);
}

struct Square impl Shape {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return self.side * self.side;
}

fn Square.grow(self: &mut Square, by: i32) {
    self.side = self.side + by;
}

struct Rect impl Shape {
    w: i32;
    h: i32;
}

fn Rect.area(self: &Rect): i32 {
    return self.w * self.h;
}

fn Rect.grow(self: &mut Rect, by: i32) {
    self.w = self.w + by;
}

fn measure(shape: &Shape): i32 {
    return shape.area();
}

fn main(): i32 {
    var s = Square { side: 3 };
    let r = Rect { w: 2, h: 4 };
    let grown: &mut Shape = &mut s;
    grown.grow(1);
    return measure(&s) + measure(&r) + 18;
}
```

An interface reference is two pointers: the value and the table of `T`'s methods for `I`
(`memory::size_of<&I>()` is 16). It borrows the value exactly like `&T`, so the value cannot
change while the reference is live (`E0202`). It has no readable referent: `*r` is `E0102`; call
its methods instead.

Each method is checked on its own (spec §11 Object safety). A requirement that takes no `self`,
takes `self` by value, is generic, or mentions `Self` in a parameter or the result cannot be
called through `&I` (`E0421` at the call); `&I` stays usable for the other methods. A
`self: &mut Self` method needs `&mut I`.

Inside a generic function, `&T` converts to `&I` when `T` is bounded by `I` (`fn f<T: Shape>(t: &T)
{ let s: &Shape = t; }`): each instance gets the table of its own `T`. A generic type instance
converts too (`&Holder<u8>` to `&Shape`, `&Failing<Heap>` to `&Allocator`); each instance has its own table.

Arrays of `&I` work like any array of borrowed elements (`let xs: (&Shape)[2] = [&a, &b];`):
the array holds every element's loans.

Not yet: owned interface values (`Box<I>`), `&I` for a generic interface (`&I<A>`), interfaces whose
methods come from default bodies or built-in operators, and conditional conformances
(`Holder<T: X> impl I;` for some instances only).

## Unsafe code

`unsafe fn`, `unsafe { }` blocks, raw pointers, layout queries and byte-level operations have
their own chapter: [Unsafe and raw memory](14-unsafe-raw-memory.md).
