# Types and numeric checks

Crux's scalar types are the ones you know from C and Rust, with fixed widths and no implicit lossy
conversions. Integer arithmetic is checked: a result that does not fit is a panic at run time or an error at
compile time, never a silent wrap and never undefined behavior.

## Scalar types

| Type | Meaning |
|---|---|
| `i8` `i16` `i32` `i64` | signed integers, two's complement |
| `u8` `u16` `u32` `u64` | unsigned integers |
| `isize` `usize` | pointer-width integers (64-bit on every target today) |
| `f32` `f64` | IEEE binary floating point |
| `bool` | `true` / `false`; not an integer |
| `void` | "no result"; only as a return type |

Not yet: `i128` / `u128` (spec §5; ROADMAP R1d). Not yet: `distinct Id: u64;` nominal wrappers (spec §5,
rejected with `E0901` today).

Literals: decimal `42`, hex `0xFF`, binary `0b1010`, digit separators `1_000_000`, floats `1.5` and `1.5e3`.
A literal takes its type from context (the declared type, the parameter, the other operand); with no context
an integer literal is `i32` and a float literal `f64`. A literal that does not fit its type is an error:

```crux expect-error=E0501
module types::literal;

fn main(): i32 {
    let small: u8 = 300;
    return 0;
}
```

`type Name = Other;` declares an alias: another name for the same type, interchangeable with it.

```crux run expect-exit=12
module types::alias;

type Meters = i32;

fn perimeter(side: Meters): Meters {
    return side * 4;
}

fn main(): i32 {
    let side: i32 = 3;
    return perimeter(side);
}
```

## Conversions

Widening that keeps every value and the same signedness is implicit: `i32` to `i64`, `u8` to `u32`. That
also applies to mixed operands: `a + b` with `a: i32` and `b: i64` is an `i64`.

```crux run expect-exit=9
module types::widen;

fn total(small: i32, large: i64): i64 {
    return small + large;
}

fn main(): i32 {
    let sum = total(4, 5);
    return sum as i32;
}
```

Everything else needs `as`: narrowing (`i64` to `i32`), a signedness change (`u32` to `i64`), integer to
float, float to integer, and `f32` to `f64`. Without it the type checker rejects the program and suggests
the cast:

```crux expect-error=E0102
module types::narrow;

fn main(): i32 {
    let big: i64 = 5;
    let small: i32 = big;
    return small;
}
```

`as` is checked, unlike a C cast. If the value does not fit the target type, the program panics with
`P0004: conversion out of range`. Float to integer rejects NaN, infinities and out-of-range values the same
way.

```crux run expect-panic="conversion out of range"
module types::cast;

fn to_byte(value: i32): u8 {
    return value as u8;
}

fn main(): i32 {
    return to_byte(300) as i32;
}
```

A cast of a constant that cannot fit (`300 as u8`) is a compile-time error (`E0501`). `as` only converts
between numeric types: `true as i32` is rejected (`E0102`); write `if (flag) { ... }` instead.

Not yet: fallible conversion functions that return an error instead of trapping (spec §5; needs the standard
library, ROADMAP R5).

## Checked arithmetic

`+`, `-`, `*`, `/`, `%` and unary `-` on integers trap when the true result does not fit the type:

| Panic | When |
|---|---|
| `P0001: integer overflow` | result out of range, including `i32` minimum `/ -1` |
| `P0002: division by zero` | `/` or `%` by zero |
| `P0003: shift count out of range` | `<<` / `>>` by a negative count or one >= the bit width |
| `P0004: conversion out of range` | a checked `as` that does not fit |

A panic prints `file:line:col: PNNNN: category` on stderr and exits with code 3. Debug and release builds
behave the same.

```crux run expect-panic="division by zero"
module types::divide;

fn ratio(total: i32, parts: i32): i32 {
    return total / parts;
}

fn main(): i32 {
    return ratio(10, 0);
}
```

Unsigned subtraction below zero is an overflow too, not a wrap:

```crux run expect-panic="integer overflow"
module types::underflow;

fn remaining(budget: u32, cost: u32): u32 {
    return budget - cost;
}

fn main(): i32 {
    return remaining(5, 6) as i32;
}
```

```crux run expect-panic="shift count out of range"
module types::shift;

fn bit(index: u32): u32 {
    return 1 << index;
}

fn main(): i32 {
    return bit(32) as i32;
}
```

When every operand is a constant, the compiler evaluates the operation and reports the problem as `E0501`
instead of building a program that would trap:

```crux expect-error=E0501
module types::constant;

const LIMIT: u8 = 200;

fn main(): i32 {
    let doubled: u8 = LIMIT + LIMIT;
    return 0;
}
```

Bitwise `&`, `|`, `^`, `~` and the shifts work on integers as in C. `<<` discards bits shifted out; `>>` on a
signed type is arithmetic (sign-extending).

Not yet: wrapping operators `+%`, `-%`, `*%` and their compound forms (spec §5; ROADMAP R1d). Not yet:
wrapping and saturating library functions (ROADMAP R5).

## Floating point

`f32` and `f64` follow IEEE 754. There are no float traps: `1.0 / 0.0` is infinity, and invalid operations
give NaN. The compiler never enables fast-math reassociation, but bit-identical results across platforms are
not promised. `f32` and `f64` do not mix implicitly; convert with `as`.

```crux run expect-exit=7
module types::floats;

fn scale(value: f32): f64 {
    return (value * 2.5) as f64;
}

fn main(): i32 {
    let count: usize = 3;
    return scale(count as f32) as i32;
}
```

## `bool` and comparisons

`==`, `!=`, `<`, `<=`, `>`, `>=` give a `bool`. `&&` and `||` short-circuit; `!` negates. Conditions must be
`bool` (no integer truthiness), and chained comparisons are an error rather than C's surprising meaning:

```crux expect-error=E0004
module types::chained;

fn between(low: i32, value: i32, high: i32): bool {
    return low < value < high;
}

fn main(): i32 {
    return 0;
}
```

Write `low < value && value < high`.

## Evaluation order

Operands, function arguments and initializer fields evaluate left to right, always. Precedence follows C's
arithmetic hierarchy.
