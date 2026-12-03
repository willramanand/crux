# Formatting text: `$".."` holes and `std::fmt`

An interpolated literal `$"..{expr}.."` formats straight into a target: `io::println($"..")` writes to
standard output, `buf.try_write($"..")` into a `std::fmt::Buffer` over caller storage. Nothing is
allocated and no intermediate string is built: the compiler lowers each literal piece and each hole to
one call on the target, left to right (design: `docs/architecture/string-format.md`).

## Holes

A hole is `{expr[,alignment][:format]}`. The format is checked at compile time (`E0125`), so a typo
never reaches run time.

| Hole type | Format | Example | Output |
|---|---|---|---|
| integers | `D[n]` decimal (default), `X[n]` / `x[n]` hex, `B[n]` binary; `n` = minimum digits | `{255:X4}` | `00FF` |
| `f64`, `f32` | none = shortest round trip; `F[n]` = fixed, `n` fraction digits (`F` alone = `F2`) | `{x:F3}` | `3.142` |
| `bool` | none | `{ok}` | `true` |
| `char`, `StringView`, `String`, `fmt::Describe` types | none | `{name}` | the text |

`,n` pads with spaces to `n` characters, right-aligned; `,-n` left-aligns; nothing is ever truncated.

## Floats

The default float hole prints the shortest text that parses back to the very same value (Ryu): `0.1`
prints `0.1`, not `0.1000000000000000055511151231257827`. An `f32` hole uses the `f32`'s own shortest
digits (`0.1f32` -> `0.1`). Integral values keep a `.0` (`42.0`), large and tiny magnitudes switch to
an exponent (`1e21`, `1e-7`), and `-0.0` keeps its sign.

`F[n]` prints exactly `n` fraction digits, rounded half to even on the value's exact binary expansion,
the result C `printf("%.3f")`, Rust `{:.3}` and Python `format(x, ".3f")` give. Values that look like a
tie usually are not one: `2.675` is stored as 2.67499999.., so `{2.675:F2}` is `2.67`. True ties go to
the even digit: `{0.125:F2}` is `0.12`, `{2.5:F0}` is `2`. A negative value keeps its `-` when it
rounds to zero (`-0.001` -> `-0.00`).

Non-finite values print `NaN`, `Infinity` and `-Infinity` (with or without `F`).

```crux run expect-output
module formatting::floats;

import std::io;

fn main(): i32 fails io::Error {
    let x: f64 = 3.14159;
    let speed: f32 = 0.1;
    try io::println($"{x} {x:F2} [{x,8:F1}] [{x,-6:F0}]");
    try io::println($"{speed} {speed:F9} {2.675:F2} {0.125:F2} {-0.001:F2}");
    return ok(0);
}
```

```output
3.14159 3.14 [     3.1] [3     ]
0.1 0.100000001 2.67 0.12 -0.00
```

`E`, `e` and `G` (scientific and general notation, spec D611) are not built yet (`E0901`).

## `std::fmt::Buffer`

`Buffer.over(&mut storage)` formats into a fixed byte array: `try_write($"..")` appends a whole
interpolation or, when it does not fit, nothing (it fails `FormatOverflow` and the buffer is as before).
Every hole still runs exactly once. For a value in a variable precision, the method forms take the
digits at run time:

| Method | Writes |
|---|---|
| `write_bytes(bytes)` | raw bytes (all-or-nothing, `FormatOverflow`); `Buffer` also implements `io::Write` |
| `write_f64(v)` / `write_f32(v)` | shortest round-trip text, like `{v}` |
| `write_f64_fixed(v, digits)` / `write_f32_fixed(v, digits)` | fixed text, like `{v:F<digits>}` |

```crux run expect-exit=42
module formatting::buffer;

import std::fmt::Buffer;
import std::fmt::FormatOverflow;

fn wrote(r: Result<void, FormatOverflow>): bool {
    return match r { ok() => true, err(e) => false, };
}

fn hud(buf: &mut Buffer, fps: f64, digits: u32): bool {
    buf.clear();
    return wrote(buf.try_write($"fps ")) && wrote(buf.write_f64_fixed(fps, digits));
}

fn main(): i32 {
    var storage: u8[16] = [0; 16];
    var buf = Buffer.over(&mut storage);
    if (!hud(&mut buf, 59.94, 1) || buf.len() != 8) {             // "fps 59.9"
        return 1;
    }
    if (hud(&mut buf, 59.94, 20)) {                               // 27 bytes do not fit
        return 2;
    }
    return 42;
}
```

The free functions behind the holes live in `std::string::float`: `format_f64` / `format_f32`
(shortest, finite values) and `format_f64_fixed` / `format_f32_fixed` (`out` holds at least
`fixed_len_bound(digits)` bytes).
