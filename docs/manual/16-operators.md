# Operators on your own types

Built-in numeric types keep their section 5 operators. A struct or enum gets an operator only by
implementing the matching interface from `std::ops` (spec section 11 Operators): `a + b` on a `Vec2`
calls `fn Vec2.add`. Nothing else is overloadable: `&&`, `||`, `??`, assignment, `move`, `&`, `as`
and the wrapping operators (`+%` ..) stay built in.

| Operators | Interface | Method |
|---|---|---|
| `+ - * / %` | `Add<Rhs = Self>`, `Sub`, `Mul`, `Div`, `Rem` | `add(self: Self, rhs: Rhs): Self.Output` .. |
| unary `-` | `Neg` | `neg(self: Self): Self.Output` |
| `& \| ^` | `BitAnd`, `BitOr`, `BitXor` | `bitand` / `bitor` / `bitxor` |
| `<< >>` | `Shl<Rhs = Self>`, `Shr` | `shl` / `shr` |
| unary `~` | `BitNot` | `bitnot` |
| `== !=` | `Eq` | `eq(self: &Self, other: &Self): bool` |
| `< <= > >=` | `Order` (requires `Eq`) | `compare(self: &Self, other: &Self): Ordering` |

## Arithmetic and equality

The left operand's type picks the conformance; `Output` names the result type.

```crux run expect-exit=42
module manual::ops_add;
import std::ops;

struct Vec2 impl ops::Add, ops::Eq { x: i32; y: i32; }
type Vec2.ops::Add.Output = Vec2;

fn Vec2.add(self: Vec2, rhs: Vec2): Vec2 { return Vec2 { x: self.x + rhs.x, y: self.y + rhs.y }; }
fn Vec2.eq(self: &Vec2, other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn main(): i32 {
    var p = Vec2 { x: 20, y: 1 };
    p += Vec2 { x: 1, y: 1 };      // compound assignment: `p = p + ..`, needs a copyable type
    if (p != Vec2 { x: 21, y: 2 }) { return 1; }  // `!=` is `!p.eq(&..)`
    return p.x * p.y;
}
```

Mixed operand types are separate conformances (`impl ops::Mul<i32>, ops::Mul<Vec2>`), each with a
qualified method `fn Vec2.ops::Mul<i32>.mul(..)`; the right operand's type picks between them.

## Ordering

`a < b` is `a.compare(&b).is_lt()` (likewise `is_le`, `is_gt`, `is_ge`). `compare` returns
`ops::Ordering` (`less`, `equal`, `greater`). A type implementing `Order` must implement `Eq` too.
Floating-point types never implement `Order` (NaN has no place in a total order).

```crux run expect-exit=42
module manual::ops_order;
import std::ops::Eq;
import std::ops::Order;
import std::ops::Ordering;

struct Version impl Eq, Order { major: i32; minor: i32; }

fn Version.eq(self: &Version, other: &Version): bool {
    return self.major == other.major && self.minor == other.minor;
}
fn Version.compare(self: &Version, other: &Version): Ordering {
    if (self.major != other.major) {
        if (self.major < other.major) { return Ordering.less; }
        return Ordering.greater;
    }
    if (self.minor < other.minor) { return Ordering.less; }
    if (self.minor > other.minor) { return Ordering.greater; }
    return Ordering.equal;
}

fn main(): i32 {
    let old = Version { major: 1, minor: 9 };
    let next = Version { major: 2, minor: 0 };
    if (!(old < next) || next <= old || old >= next) { return 1; }
    return 42;
}
```

The second example imports the interfaces as symbols (`import std::ops::Order;`), so they are named
without the `ops::` prefix; `import std::ops::Mul as Times;` works too.

## Generic code

Inside a generic function an operator on a type parameter needs the matching bound:
`a + b` on `T: ops::Add` calls the bound's `add`, and the result type is `T.Output`. Built-in
types meet the `ops` bounds through their own operators: integers implement `Eq`, `Order`, the
arithmetic and the bit interfaces (`Neg` only when signed), floats `Eq`, `Add`, `Sub`, `Mul`,
`Div` and `Neg` (no `Order`, no `Rem`), `bool` only `Eq`. An instance for a built-in type compiles to
the plain operator, so generic code costs nothing over hand-written code.

```crux run expect-exit=42
module manual::ops_generic;
import std::ops;

fn total<T: ops::Add + Copy>(a: T, b: T): T.Output { return a + b; }
fn smaller<T: ops::Order + ops::Eq>(a: &T, b: &T): bool { return a < b; }

fn main(): i32 {
    let x: f32 = 0.5;
    let half = total(x, x);
    let low = 40;
    let high = 2;
    if (half != 1.0 || !smaller(&high, &low)) { return 1; }
    return total(low, high);
}
```

A bound names no interface arguments, so `T: ops::Mul` means `Mul<T>`; `T: ops::Mul<f32>` is not
supported yet.

## A built-in type on the left

`2.0 * v` has a built-in left operand, so the conformance lives on the scalar as a statement:
`f32 impl ops::Mul<Vec2>;` with its method `fn f32.ops::Mul<Vec2>.mul`. An untyped literal on the
left takes the statement's scalar type.

```crux run expect-exit=42
module manual::ops_scalar;
import std::ops;

struct Vec2 impl ops::Mul<f32> { x: f32; y: f32; }
type Vec2.ops::Mul<f32>.Output = Vec2;
fn Vec2.ops::Mul<f32>.mul(self: Vec2, k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }

f32 impl ops::Mul<Vec2>;
type f32.ops::Mul<Vec2>.Output = Vec2;
pub fn f32.ops::Mul<Vec2>.mul(self: f32, v: Vec2): Vec2 { return v * self; }

fn main(): i32 {
    let v = 2.0 * Vec2 { x: 10.0, y: 11.0 };
    return (v.x + v.y) as i32;
}
```

Not yet (ROADMAP R4c c7): `a[i]` through `Index` / `IndexMut`.
