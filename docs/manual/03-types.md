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
Static calls go through it too: with `type FeatureSet = Flags<Feature>;`, `FeatureSet.empty()` is
`Flags<Feature>.empty()` and `let s: FeatureSet = .depth | .compute;` builds the flag set.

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

Widening that keeps every value is implicit: `i32` to `i64`, `u8` to `u32`, and unsigned to a wider signed
type (`u8` to `i16`, `u32` to `i64`). That also applies to mixed operands: `a + b` with `a: i32` and
`b: i64` is an `i64`, and so is `a: u32` plus `b: i64`. `cruxc check --lint` flags an `as` that only
widens an argument or a returned value (`W0921`, `f(n as u64)` for a `u64` parameter and `n: u32`).

```crux run expect-exit=9
module types::widen;

fn total(small: i32, large: i64): i64 {
    return small + large;
}

fn main(): i64 {
    let sum = total(4, 5);
    return sum;
}
```

Everything else needs `as`: narrowing (`i64` to `i32`), a signedness change (`i32` to `u64`, `u32` to `i32`), integer to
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
    return to_byte(300);
}
```

A cast of a constant that cannot fit (`300 as u8`) is a compile-time error (`E0501`). `as` only converts
between numeric types: `true as i32` is rejected (`E0102`); write `if (flag) { ... }` instead.

To keep the bits instead of the value, `std::math` has same-width reinterprets (Rust names, D1112). They
never fail:

| Call | Result |
|---|---|
| `x.cast_unsigned()` on `i8` .. `i128`, `isize` | the two's-complement bits as `u8` .. `u128`, `usize` (`-1` -> max) |
| `x.cast_signed()` on `u8` .. `u128`, `usize` | the bits read as the signed type of the same width |
| `x.to_bits()` on `f32` / `f64` | the IEEE 754 bits as `u32` / `u64` (a NaN keeps its payload) |
| `f32.from_bits(b)` / `f64.from_bits(b)` | the float with those bits |

```crux run expect-exit=42
module types::bit_casts;

import std::math;

fn main(): i32 {
    let byte: u8 = 0xFF;
    let signed = byte.cast_signed();              // -1, where `byte as i8` panics P0004
    let back = signed.cast_unsigned();            // 255
    let one = f32.from_bits(0x3F800000);          // 1.0
    if (signed != -1 || back != 255 || one != 1.0 || (0.5 as f64).to_bits() != 0x3FE0000000000000) {
        return 1;
    }
    return 42;
}
```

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

fn main(): u32 {
    return remaining(5, 6);
}
```

```crux run expect-panic="shift count out of range"
module types::shift;

fn bit(index: u32): u32 {
    return 1 << index;
}

fn main(): u32 {
    return bit(32);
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

`f16` (IEEE binary16, max 65504) and `bf16` (bfloat16: f32 range, 8-bit significand) are 2-byte storage
floats for GPU data, ML weights and compact tables. Each operation widens to `f32`, computes and rounds back
once, so `+ - * /` give the correctly rounded result. Literals and casts round once too (no double rounding
through `f64`); a finite value too large for the target traps (P0004) or is refused when constant (E0501).
On C boundaries they are `_Float16` / `__bf16`.

`f32` and `f64` have math methods built in: `sqrt`, `exp`, `ln`, `powf`, `powi`, `sin`, `cos`, `sin_cos`,
`atan2`, `hypot`, `floor`, `round_ties_even`, `clamp`, `mul_add` and the rest of the list in the spec. They need
no import and are correctly rounded, so a result has the same bits on Windows, Linux and macOS, in debug and
release builds. Bad inputs give NaN or infinity, never an error, except `x.clamp(lo, hi)`, which panics
P0011 when `lo > hi` or a bound is NaN (a NaN `x` stays NaN). Only programs that call them link the math
code. Constants such as `PI` and `TAU` live in `std::math` (they are `f64`; `as f32` rounds them once).

```crux run expect-exit=5
module types::math;

import std::math;

fn main(): i32 {
    let quarter = math::TAU / 4.0;
    let x: f64 = 3.0;
    let length = x.hypot(4.0);
    let one = quarter.sin();
    return (length * one).round() as i32;
}
```

When a few ulp of error buy speed (graphics, audio, physics), `std::math::fast` has `sin`, `cos`,
`sin_cos`, `tan`, `atan`, `atan2`, `exp`, `exp2`, `ln`, `log2`, `pow`, `rsqrt` and `recip` for `f32` and
`Simd<f32, N>`. They are inline polynomials with no FMA and no library call, so they still give the same
bits everywhere, and lane `i` of `fast::sin(v)` equals `fast::sin(v[i])`. The error table (1-8 ulp, with
domains such as `abs(x) <= 8192` for `sin`) is in `stdlib/std/math/fast.cx`. A float `Simd` also has the
correctly rounded methods (`v.sin()`, `v.powf(w)`), one scalar call per lane.

```crux run expect-exit=1
module types::fast_math;

import std::math::fast;

fn main(): i32 {
    let angles: f32x4 = [0.0, 0.5, 1.0, 1.5];
    let (s, c) = fast::sin_cos(angles);
    let unit = s * s + c * c;
    return (unit.reduce_add() / 4.0).round() as i32;
}
```

```crux run expect-exit=0
module types::halves;

fn main(): i32 {
    let a: f16 = 1.5;
    let b: bf16 = 0.25;
    let sum = a + (b as f16);
    if (sum as f32 != 1.75) {
        return 1;
    }
    return 0;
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
literal holds exactly one scalar. `b'a'` is a byte literal: a `u8`, ASCII only, plus `b'\xNN'` for any
byte (see [Byte literals](#byte-literals-and-byte-strings)).

`char` compares (`==`, `<`, ...) but has no arithmetic. `c as T` converts to any integer type through the
scalar (checked like `u32 as T`); the only way back is `char.from_u32(x)`, which gives a `char?` that is
`null` for a non-scalar.

```crux run expect-exit=3
module types::chars;

fn main(): u32 {
    let c = 'd';
    let offset = c as u32 - 'a' as u32;
    if let back = char.from_u32(0x41 + offset) {
        if (back == 'D' && b'A' == 65) {
            return offset;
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

## Byte literals and byte strings

`b'a'` is a `u8`: one ASCII character or one of the escapes `\n \t \r \0 \\ \' \"`, or `\xNN` (exactly two
hex digits) for any byte `0x00..=0xFF`. `b"..."` is a static, read-only `Slice<u8>` with the same escapes:
the bytes as written, no NUL added. Neither takes `\u{...}` (write UTF-8 bytes as `\xNN`), and a non-ASCII
source character inside either is `E0009`. Byte literals read well where a `u8` meets ASCII, such as a lexer
comparing `c == b'_'` instead of `c == 0x5F`.

```crux run expect-exit=42
module types::bytes;

fn digit(c: u8): bool {
    return c >= b'0' && c <= b'9';
}

fn main(): i32 {
    let line = b"GET /\r\n\xFF";
    if (line.len() != 8 || line[7] != 0xFF || !digit(b'7')) {
        return 1;
    }
    var spaces = 0;
    var i: usize = 0;
    while (i < line.len()) {
        if (line[i] == b' ') {
            spaces += 1;
        }
        i += 1;
    }
    return match line[0] { b'G' => 41 + spaces, _ => 2, };
}
```

A bad byte escape (`b"\x4"`, `b"\q"`, `b"\u{41}"`) is `E0007`, like a bad text escape; `b'\x4'` is `E0008`.

```crux expect-error=E0009
module types::bytes_bad;

fn main(): i32 {
    let s = b"café";
    return 0;
}
```

## Text literals and `StringView`

A text literal `"..."` is a `std::string::StringView`: a read-only view of UTF-8 bytes stored in the
binary (like `Slice<u8>`: a pointer and a length, no allocation, Copy). Name the type with
`import std::string::StringView;` or spell it `std::string::StringView`. `.byte_len()` is the length in
bytes (not scalars) and `.bytes()` the bytes as a `Slice<u8>`. `StringView` is plain std source: a
`ref struct` holding one `Slice<u8>`, in the small module `std::string::view` that the compiler loads for any
file with a text literal. A plain `struct` cannot hold one as a field (E0207); a `ref struct` can.

```crux expect-error=E0207
module types::view_field;

import std::string::StringView;

struct Name {
    text: StringView;
}
```

```crux run expect-exit=5
module types::views;

import std::string::StringView;

fn width(text: StringView): usize {
    return text.byte_len();
}

fn main(): usize {
    let greeting: StringView = "h\u{e9}!";   // 'h', two bytes for U+00E9, '!'
    return width(greeting) + width("x");
}
```

A view carries the loans of the bytes it views, so `let b = s.bytes();` names the view's bytes as a local
(a literal's bytes live for the whole program). Owned text is [`String`](#owned-text-string). Not yet: text
literals in `const`.

### Slicing text

`s[a..b]` (and `s[a..=b]`, `s[..b]`, `s[a..]`, `s[..]`) is the `StringView` of bytes `a` up to `b`,
viewing the same bytes. The bounds are byte offsets: a bound past the end, a reversed range or an
end inside a multi-byte scalar panics `P0006`. Text views are read-only, so `&mut s[a..b]` is
`E0104`.

```crux run expect-exit=4
module types::text_slices;

fn main(): usize {
    let word = "h\u{e9}llo";          // U+00E9 takes bytes 1 and 2
    let accent = word[1..3];         // "\u{e9}"
    let rest = word[3..];            // "llo"
    return accent.byte_len() + rest.byte_len() - word[..1].byte_len();
}
```

```crux run expect-panic="index out of bounds"
module types::text_split;

fn main(): usize {
    let word = "h\u{e9}llo";
    let half = word[0..2];           // ends inside U+00E9
    return half.byte_len();
}
```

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

fn main(): usize {
    let quote = """She said "hi" \n""";   // 16 bytes: `\n` stays a backslash and an n
    let poem = """
        roses
          violets
        """;                                  // "roses\n  violets": 15 bytes
    return quote.byte_len() + poem.byte_len();
}
```

### C string literals: `c"..."` and `w"..."`

`c"..."` is a static `CStr` (`std::ffi::CStr`): the UTF-8 bytes plus a NUL that C reads as the end.
`w"..."` is a static `WStr`: the same text as NUL-terminated UTF-16 units, for Win32 `*W` functions.
Escapes are those of `"..."`; there is no raw form. A NUL inside (`\0`, `\u{0}`) is `E0010`, since
C would stop there. Neither converts on its own: `.ptr()` gives the C pointer (`const c_char*` /
`const u16*`), `.len()` the length without the NUL, `.bytes()` (CStr) / `.units()` (WStr) the view
without the NUL. A `CStr` is not a `StringView` (`E0102`). `import std::ffi::CStr;` names the type.
Like `StringView`, both are std `ref struct`s that borrow the data they view: a generic function takes
one as `<ref T>`, and a plain struct field cannot hold one.

```crux run expect-exit=7
module types::c_text;

fn main(): usize {
    let name = c"crux";          // 4 bytes + NUL
    let wide = w"\u{1F600}!";    // 3 UTF-16 units (a surrogate pair, '!') + NUL
    if (name.bytes()[0] != 99) { // 'c'
        return 1;
    }
    let p: const c_char* = name.ptr();
    discard p;
    return name.len() + wide.len();
}
```

```crux expect-error=E0010
module types::c_text_nul;

fn main() {
    let bad = c"a\0b";
}
```

Interpolated text `$"..."` (and raw `$"""..."""`) puts expressions in `{...}` holes; `{{` and `}}`
are literal braces. When every hole is constant text the compiler folds the whole literal, and
`"a" + "b"` on constant text, into one static `StringView` (D601, D607). A runtime value in a
hole has no allocation-free value on its own: it needs a handler target such as
`buf.try_write($"...")` (below), else `E0901` (D600).

```crux run expect-exit=12
module types::interpolated;

fn main(): usize {
    let greeting = $"he{"ll" + "o"} {{x}}";   // "hello {x}": 9 bytes
    let joined = "ab" + "c";                  // folded at compile time: 3 bytes
    return greeting.byte_len() + joined.byte_len();
}
```

```crux expect-error=E0901
module types::runtime_hole;

fn main(): i32 {
    let n = 3;
    let s = $"n = {n}";   // E0901: runtime holes need a handler target
    return 0;
}
```

### Formatting into a `Buffer`

`std::fmt::Buffer` formats into caller storage without allocating. `buf.try_write($"...")` runs one
append per literal piece and per hole, left to right; every hole runs exactly once, even after the
buffer is full (D608). A write that does not fit leaves the buffer as it was before the call and
fails `FormatOverflow` (D842). A hole is `{expr[,alignment][:format]}`:

| Hole type | Formats | Example |
|-----------|---------|---------|
| integers (8 to 64 bits) | `D` decimal (default), `X` / `x` hex, `B` binary, each with optional minimum digits; signed `X` / `x` / `B` print the two's-complement bits of the type's width | `{n:X4}` -> `00FF` |
| `f32`, `f64` | shortest round-trip text (default), `F` fixed with `n` fraction digits (`F` = `F2`) | `{x:F3}` -> `3.142` |
| `bool` | `true` / `false` | `{ok}` |
| `char` | the scalar | `{c}` |
| `StringView`, `String` | the text | `{name}` |

`,n` pads with spaces to `n` scalars, right-aligned; `,-n` left-aligns; nothing is truncated. The
format is checked at compile time (`E0125`: unknown specifier, bad digits or alignment, a specifier on
a hole of the wrong type). Integer output is .NET invariant-culture compatible
(`tests/vectors/fmt_int.json`); float holes are covered in [Formatting](29-formatting.md).
`String.format` and writing into a `String` come in later R5.9 steps.

```crux run expect-exit=42
module types::buffer_format;

import std::fmt::Buffer;
import std::fmt::FormatOverflow;

fn wrote(r: Result<void, FormatOverflow>): bool {
    return match r { ok() => true, err(e) => false, };
}

fn main(): i32 {
    var storage: u8[32] = [0; 32];
    var buf = Buffer.over(&mut storage);
    let n: i32 = -42;
    if (!wrote(buf.try_write($"n={n,5}|{255:X4}|{true}"))) {   // "n=  -42|00FF|true"
        return 1;
    }
    let before = buf.len();
    if (wrote(buf.try_write($"{"too long",40}"))) {             // does not fit
        return 2;
    }
    if (buf.len() != before || before != 17) {
        return 3;
    }
    return 42;
}
```

```crux expect-error=E0125
module types::bad_format;

import std::fmt::Buffer;

fn main() {
    var storage: u8[8] = [0; 8];
    var buf = Buffer.over(&mut storage);
    let r = buf.try_write($"{true:X}");   // E0125: specifiers apply to integer and float holes only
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

fn main(): usize {
    var out: u8[4] = [0, 0, 0, 0];
    let written = utf8::encode('\u{1F600}', &mut out);
    if (written != utf8::encoded_len('\u{1F600}')) {
        return 100;
    }
    if let step = utf8::decode_next(&out, 0) {
        if (step.scalar == '\u{1F600}') {
            return step.length;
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

## Owned text: `String`

`StringView` reads text that lives somewhere else; `std::string::String` owns its text. It is a growable
`ArrayList<u8>` (chapter [19](19-collections.md)) that only ever holds well-formed UTF-8, so every safe
operation appends whole scalars or validated bytes and `view()` never has to re-check.

| | `StringView` | `String` |
|---|---|---|
| owns the bytes | no (a borrowed pointer + length) | yes (frees them when dropped) |
| copyable | yes | no (moves; `String.from(view)` copies) |
| grows | no | `push(c)`, `push_str(view)`, `push_utf8_lossy(bytes)` |
| from a literal | `"text"` | `String.from("text")` |
| length | `byte_len()` | `len()` (also bytes, not scalars) |
| `==` | with a view | with a view or another `String` |

Functions that only read text (`String.from`, `push_str`, `env::var_os`, `out.write_str`, ..) accept any
`Text`: a `StringView`, a literal or a `&String`, so `s.push_str(&other)` needs no `.view()`.

Allocation follows `ArrayList`: `String.new()` and `String.from(..)` use the system heap and `String.using(alloc)`
takes an `AllocRef`. `new()` allocates nothing until the first push; `with_capacity(n)` and `reserve(n)` make room
ahead. Text equality is byte equality (no normalization).

```crux run expect-exit=42
module types::owned_text;

import std::string::String;
import std::string::StringView;

fn width(text: StringView): usize {
    return text.byte_len();
}

fn main(): i32 {
    var s = String.from("h");
    s.push('\u{e9}');          // appends the scalar's UTF-8 bytes: 2
    s.push_str("llo ");        // 4
    s.push('\u{1F600}');       // 4
    if (s != "h\u{e9}llo \u{1F600}" || s.len() != 11) {
        return 1;
    }
    return (width(s.view()) as i32) + 31;   // `view()` borrows the string, no copy
}
```

A view of a `String` borrows it: bind it to a local or return it from a function that takes the string by
reference, but the string cannot change or move while the view lives.

```crux expect-error=E0202
module types::bound_view;

import std::string::String;

fn main(): i32 {
    var s = String.from("abc");
    let v = s.view();     // borrows `s` while `v` lives
    s.push_str("d");      // E0202: `s` changes under the view
    return v.byte_len() as i32;
}
```

### Bytes in, text out

Bytes become a `String` two ways. `String.from_utf8(bytes: ArrayList<u8>)` checks them and takes the list
without copying; it fails with a `Utf8Error` (`offset` of the first bad sequence and its `kind`, as in
`utf8::first_error` above), and on failure the bytes are dropped. `String.from_utf8_lossy(bytes: Slice<u8>)` never
fails on content: each maximal ill-formed subpart becomes one U+FFFD (the Unicode 3.9 best practice, so
`F1 80 80` before a `62` is one replacement, not three). `push_utf8_lossy` appends the same way to an
existing string. Well-formed input comes out byte for byte.

```crux run expect-exit=42
module types::bytes_to_text;

import std::collection::ArrayList;
import std::string::String;

fn main(): i32 {
    var good = ArrayList<u8>.new();
    good.push(0x63);
    good.push(0xC3);
    good.push(0xA9);    // "c" and U+00E9
    let text = match String.from_utf8(move good) {
        ok(t) => move t,
        err(e) => String.new(),
    };
    if (text != "c\u{E9}") {
        return 1;
    }
    var bad = ArrayList<u8>.new();
    bad.push(0x61);
    bad.push(0xE2);
    bad.push(0x82);     // "a" then a truncated 3-byte sequence
    let offset = match String.from_utf8(move bad) {
        ok(t) => 0 as usize,
        err(e) => e.offset,
    };
    if (offset != 1) {
        return 2;
    }
    let raw: u8[5] = [0x61, 0xF1, 0x80, 0x80, 0x62];
    let lossy = String.from_utf8_lossy(raw[0..5]);
    if (lossy != "a\u{FFFD}b") {
        return 3;
    }
    return 42;
}
```

### When allocation fails

`push`, `push_str`, `push_utf8_lossy`, `reserve`, `from`, `with_capacity` and `from_utf8_lossy` stop the program
with `P0009` ("String: allocation failed") when the allocator cannot give the memory. Each has a `try_` twin
(`try_push`, `try_push_str`, `try_push_utf8_lossy`, `try_reserve`, `try_from`, `try_with_capacity`,
`try_from_utf8_lossy`) that returns `fails AllocError` and leaves the string unchanged. The lossy forms size the
result first and allocate at most once, so a failure never leaves half a replacement behind.

```crux run expect-exit=42
module types::try_text;

import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Failing;
import std::shared::Shared;
import std::sync::AtomicShared;
import std::string::String;

fn main(): i32 {
    let broken = AtomicShared.new(Failing.new(Heap {}, 0));
    var s = String.using(AllocRef.shared(broken.clone()));
    let failed = match s.try_push_str("hello") {
        ok() => false,
        err(e) => true,
    };
    if (!failed || s.len() != 0) {
        return 1;
    }
    return 42;
}
```

Not yet: `$"..."` with runtime holes, which builds a `String` (R5.9, so `{n}` above stays `E0901`), `chars()` /
scalar indexing and slicing by scalar boundaries, `+` on strings, and a `String` in a `const`.

## Evaluation order

Operands, function arguments and initializer fields evaluate left to right, always. Precedence follows C's
arithmetic hierarchy.
