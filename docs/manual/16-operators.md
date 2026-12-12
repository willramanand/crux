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
| `== !=` | `Eq<Rhs = Self>` | `eq(self: &Self, other: &Rhs): bool` |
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

The second example imports the interfaces as symbols (`import std::ops::Order;`) so it can omit the
`ops::` prefix. Imports and re-exports preserve the operator even under a different name. After
`import std::ops::Mul as Times;`, a statement such as `f32 impl Times<Vec2>;` can provide
`f32 * Vec2`. A locally declared interface named `Mul` gives you ordinary methods only.

## Generic code

Inside a generic function an operator on a type parameter needs the matching bound:
`a + b` on `T: ops::Add` calls the bound's `add`. An operator bound means `Output = T` inside the
body, so `a + b` is a `T` (and `T.Output` is another name for `T`). Built-in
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

A bound without interface arguments takes the defaults, so `T: ops::Mul` means `Mul<T>`. Write the
arguments to ask for another conformance: `T: ops::Mul<f32>` is met by a type that declares exactly
`Mul<f32>` (a `Vec3` with only `Mul<i32>` is `E0414`). A built-in type meets it when every argument
is the type itself (`f32` meets `Mul<f32>`), or through a statement conformance
(`f32 impl ops::Mul<V>;` meets `T: ops::Mul<V>`).
Bound arguments are concrete types for now; one naming a type parameter (`T: ops::Mul<T>`) is
`E0901`.

### Chains on `T`

Every `std::ops` bound with an `Output` (`Add`, `Sub`, `Mul`, `Div`, `Rem`, `Neg`, the bit
interfaces and the shifts, with or without arguments; not `Index`) means `Output = T` in the
generic body. So operator results chain: `a + b + c`, `-a * b` and, with `T: ops::Mul<f32>`,
`v * 2.0 * 3.0` are all `T`. A type whose conformance has another `Output` (`Mul<f32>.Output = W`)
still conforms and works outside generic code, but using it for such a `T` is `E0420` at the call
(or the generic type) that picks it. There is no `Output = X` bound syntax yet.

```crux run expect-exit=42
module manual::ops_chains;
import std::ops;

struct Vec2 impl ops::Add, ops::Mul<f32>, ops::Eq { x: f32; y: f32; }
type Vec2.ops::Add.Output = Vec2;
type Vec2.ops::Mul<f32>.Output = Vec2;
fn Vec2.add(self: Vec2, o: Vec2): Vec2 { return Vec2 { x: self.x + o.x, y: self.y + o.y }; }
fn Vec2.ops::Mul<f32>.mul(self: Vec2, k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }
fn Vec2.eq(self: &Vec2, other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn sum3<T: ops::Add + Copy>(a: T, b: T, c: T): T { return a + b + c; }
fn grow<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0 * 3.0; }

fn main(): i32 {
    let v = Vec2 { x: 1.0, y: 2.0 };
    let s: Vec2 = sum3(v, v, v);
    let g: Vec2 = grow(v);
    if (s != Vec2 { x: 3.0, y: 6.0 } || g != Vec2 { x: 6.0, y: 12.0 }) { return 1; }
    return sum3(40, 1, 1);
}
```

```crux expect-error=E0420
module manual::ops_output_other;
import std::ops;

struct Meters { v: f32; }
struct Feet impl ops::Mul<f32> { v: f32; }
type Feet.ops::Mul<f32>.Output = Meters;
fn Feet.ops::Mul<f32>.mul(self: Feet, k: f32): Meters { return Meters { v: self.v * k * 0.3048 }; }

fn twice<T: ops::Mul<f32> + Copy>(a: T): T { return a * 2.0; }

fn main() {
    let m = twice(Feet { v: 1.0 });
}
```

```crux run expect-exit=42
module manual::ops_bound_args;
import std::ops;

struct Vec2 impl ops::Mul<f32>, ops::Eq { x: f32; y: f32; }
type Vec2.ops::Mul<f32>.Output = Vec2;
fn Vec2.ops::Mul<f32>.mul(self: Vec2, k: f32): Vec2 { return Vec2 { x: self.x * k, y: self.y * k }; }
fn Vec2.eq(self: &Vec2, other: &Vec2): bool { return self.x == other.x && self.y == other.y; }

fn scaled<T: ops::Mul<f32> + Copy>(a: T, k: f32): T.Output { return a * k; }

fn main(): i32 {
    let v = scaled(Vec2 { x: 1.0, y: 2.0 }, 3.0);
    let f: f32 = 2.0;
    if (v != Vec2 { x: 3.0, y: 6.0 } || scaled(f, 4.0) != 8.0) { return 1; }
    return 42;
}
```

An operator's result type is its method's result (`Output`), not the left operand's type: with
`type V.ops::Mul<f32>.Output = W;`, `v * 2.0 == w` compares two `W`s (outside generic code). Operator methods cannot
declare `fails` (`E0413`); they may trap like built-in arithmetic.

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

## Indexing: `a[i]`

`ops::Index` gives `a[i]` to reads and `ops::IndexMut` to writes. `a[i]` is the place
`*a.index(i)`: copy it out, borrow it (`&a[i]`) or read a field (`a[i].x`). Assignment,
compound assignment (`a[i] += v`), `&mut a[i]` and a `&mut self` method call use
`*a.index_mut(i)` instead. `Idx` defaults to `usize`; one `type T.Output = X;` serves both
interfaces. Built-in arrays and views keep their own indexing.

```crux run expect-exit=42
module manual::ops_index;
import std::ops;

struct Scores impl ops::Index, ops::IndexMut { items: i32[3]; }
type Scores.Output = i32;
fn Scores.index(self: &Scores, i: usize): &i32 { return &self.items[i]; }
fn Scores.index_mut(self: &mut Scores, i: usize): &mut i32 { return &mut self.items[i]; }

fn first<T: ops::Index>(t: &T): &T.Output { return &t[0]; }

fn main(): i32 {
    var s = Scores { items: [10, 20, 30] };
    s[0] = 2;
    s[1] += 10;
    let top: i32 = *first(&s);
    return top + s[1] + s[2] - 20;
}
```

The result borrows `a`: shared for a read, exclusive for a write. A live `&a[0]` blocks
`a[1] = v` (E0202), and a type without `IndexMut` cannot be written through `a[i]` (E0104).
A write evaluates the right side and the index before it borrows `a`, so `a[0] = a[1]`,
`a[0] += a[1]` and `a[a[0]] = v` work. A negative literal index (`ring[-1]`) takes the signed `Idx`.

```crux expect-error=E0202
module manual::ops_index_alias;
import std::ops;

struct Scores impl ops::Index, ops::IndexMut { items: i32[3]; }
type Scores.Output = i32;
fn Scores.index(self: &Scores, i: usize): &i32 { return &self.items[i]; }
fn Scores.index_mut(self: &mut Scores, i: usize): &mut i32 { return &mut self.items[i]; }

fn main() {
    var s = Scores { items: [1, 2, 3] };
    let r = &s[0];
    s[1] = 5;
    let z = *r;
}
```
