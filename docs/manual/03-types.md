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

## `char`

`char` is one Unicode scalar value: `0..=0x10FFFF` minus the surrogates `0xD800..=0xDFFF`, 4 bytes, held
as a `u32`. Literals are `'a'`, `'\n'`, `'\''` and `'\u{1F600}'` (the text-literal escapes plus `\'`); a
literal holds exactly one scalar. `b'a'` is a byte literal: a `u8`, ASCII only.

`char` compares (`==`, `<`, ...) but has no arithmetic. `c as T` converts to any integer type through the
scalar (checked like `u32 as T`); the only way back is `char.from_u32(x)`, which gives a `char?` that is
`null` for a non-scalar.

```crux run expect-exit=3
module types::chars;

fn main(): i32 {
    let c = 'd';
    let offset = c as u32 - 'a' as u32;
    if let back = char.from_u32(0x41 + offset) {
        if (back == 'D' && b'A' == 65) {
            return offset as i32;
        }
    }
    return 100;
}
```

`'a' + 1` is an error (convert with `as u32`); `x as char` is too, so every `char` stays a valid scalar.

```crux expect-error=E0102
module types::char_math;

fn main(): i32 {
    let next = 'a' + 1;
    return 0;
}
```

A malformed literal (empty `''`, two scalars `'ab'`, a bad escape, a surrogate `'\u{D800}'`) is `E0008`;
a byte literal outside ASCII (`b'é'`) is `E0009`.

```crux expect-error=E0008
module types::char_bad;

fn main(): i32 {
    let c = 'ab';
    return 0;
}
```

## Text literals and `StringView`

A text literal `"..."` is a `std::string::StringView`: a read-only view of UTF-8 bytes stored in the
binary (like `Slice<u8>`: a pointer and a length, no allocation, Copy). Name the type with
`import std::string::StringView;` or spell it `std::string::StringView`. `.byte_len()` is the length in
bytes (not scalars) and `.bytes()` the bytes as a `Slice<u8>`.

```crux run expect-exit=5
module types::views;

import std::string::StringView;

fn width(text: StringView): usize {
    return text.byte_len();
}

fn main(): i32 {
    let greeting: StringView = "h\u{e9}!";   // 'h', two bytes for U+00E9, '!'
    return (width(greeting) + width("x")) as i32;
}
```

Not yet: `let b = s.bytes();` (the view's bytes as a named local; `E0902` until views carry their
origin). Pass `.bytes()` straight to a call, as the [UTF-8 section](#utf-8-stdstringutf8) does. Not yet: an
owned `String` (`E0901`), text literals in `const`.

### Raw text literals

A raw literal opens with three or more quotes and closes at the next run of exactly as many; its
content may hold any shorter run of quotes, and has no escapes (`\n` is two bytes). It is the same
static `StringView` as `"..."`.

- Single-line: opening and closing quotes on one line (`"""She said "hi" """`).
- Multi-line: the opening quotes end their line and the closing quotes start their own line. The
  closing line's leading whitespace is removed from every content line; a non-blank line that does
  not start with exactly that whitespace is `E0007` (blank lines may be shorter). The first and the
  last line break are not part of the value, and every line break reads as LF, even in a CRLF
  checkout (a lone CR is `E0007`).

```crux run expect-exit=31
module types::raw_text;

fn main(): i32 {
    let quote = """She said "hi" \n""";   // 16 bytes: `\n` stays a backslash and an n
    let poem = """
        roses
          violets
        """;                                  // "roses\n  violets": 15 bytes
    return (quote.byte_len() + poem.byte_len()) as i32;
}
```

Interpolated text `$"..."` (and raw `$"""..."""`) puts expressions in `{...}` holes; `{{` and `}}`
are literal braces. Today every hole must be constant text: the compiler folds the whole literal,
and `"a" + "b"` on constant text, into one static `StringView` (D601, D607). A runtime value in a
hole, or a hole alignment / format such as `{x,5}` / `{x:X4}`, is `E0901` until the owned `String`
lands (R5, D600, D562).

```crux run expect-exit=12
module types::interpolated;

fn main(): i32 {
    let greeting = $"he{"ll" + "o"} {{x}}";   // "hello {x}": 9 bytes
    let joined = "ab" + "c";                  // folded at compile time: 3 bytes
    return (greeting.byte_len() + joined.byte_len()) as i32;
}
```

```crux expect-error=E0901
module types::runtime_hole;

fn main(): i32 {
    let n = 3;
    let s = $"n = {n}";   // E0901: runtime holes need R5 `String`
    return 0;
}
```

## UTF-8: `std::string::utf8`

`std::string::utf8` checks and walks UTF-8 bytes (RFC 3629: no overlong forms, no surrogates, nothing
above U+10FFFF):

| Function | Result |
|---|---|
| `validate(bytes: Slice<u8>): bool` | the bytes are well-formed UTF-8 |
| `first_error(bytes): Utf8Error?` | `{offset, kind}` of the first bad sequence, `null` when valid |
| `scalar_count(bytes): usize?` | number of scalars, `null` when not well-formed |
| `decode_next(bytes, at: usize): Decoded?` | `{scalar: char, length: usize}` at `at`; `null` at the end or on a bad sequence |
| `encoded_len(c: char): usize` | 1 to 4 |
| `encode(c: char, out: SliceMut<u8>): usize` | writes `c` at `out[0..]`, returns its length, or 0 (nothing written) when `out` is too short |

```crux run expect-exit=7
module types::utf8_count;

import std::string::utf8;

fn main(): i32 {
    if (!utf8::validate("h\u{e9}llo \u{1F600}".bytes())) {
        return 100;
    }
    if let n = utf8::scalar_count("h\u{e9}llo \u{1F600}".bytes()) {
        return n as i32;   // h é l l o space 😀
    }
    return 101;
}
```

Decoding walks the bytes one scalar at a time; encoding writes into a buffer you own:

```crux run expect-exit=4
module types::utf8_walk;

import std::string::utf8;

fn main(): i32 {
    var out: u8[4] = [0, 0, 0, 0];
    let written = utf8::encode('\u{1F600}', &mut out);
    if (written != utf8::encoded_len('\u{1F600}')) {
        return 100;
    }
    if let step = utf8::decode_next(&out, 0) {
        if (step.scalar == '\u{1F600}') {
            return step.length as i32;
        }
    }
    return 101;
}
```

`first_error` says where and why bytes are not UTF-8 (`kind` is a `Utf8ErrorKind`: `stray_continuation`,
`invalid_lead`, `overlong`, `surrogate`, `too_large`, `bad_continuation`, `truncated`):

```crux run expect-exit=2
module types::utf8_error;

import std::string::utf8;

fn main(): i32 {
    var bytes: u8[4] = [0x61, 0x62, 0xC0, 0x80];   // "ab" then an overlong NUL
    if let bad = utf8::first_error(&bytes) {
        return match bad.kind {
            .overlong => bad.offset as i32,
            _ => 100,
        };
    }
    return 101;
}
```

## Evaluation order

Operands, function arguments and initializer fields evaluate left to right, always. Precedence follows C's
arithmetic hierarchy.
