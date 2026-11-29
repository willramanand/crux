"""Write tests/vectors/fmt_float.json: float interpolation hole conformance vectors (R5.9b, D1115).

Reference: CPython. `format(x, ".Nf")` is fixed notation correctly rounded half to even on the exact
binary value (David Gay's dtoa mode 3, the C `printf("%.Nf")` / Rust `{:.N}` result); an `f32` runs
through it as its exact value (struct round trip). Shortest: `repr(x)` digits for `f64`; for `f32`
the fewest significant digits whose decimal parses back to the same `f32`, closest to the exact
value (Ryu's choice), found by search here. Both shortest forms are laid out the way
std::string::float.format_f64 lays them out (ECMAScript ranges, `.0` on integral values, `e`
exponent without `+`). Non-finite values print the .NET invariant symbols (D1117).

Usage: python scripts/gen_fmt_float_vectors.py   (rewrites tests/vectors/fmt_float.json)
"""

import json
import math
import random
import struct
from decimal import Decimal
from fractions import Fraction
from pathlib import Path

OUT = Path(__file__).resolve().parents[1] / "tests/vectors/fmt_float.json"


def f64_bits(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def f32_bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def f32_value(bits):
    return struct.unpack("<f", struct.pack("<I", bits))[0]


def f64_value(bits):
    return struct.unpack("<d", struct.pack("<Q", bits))[0]


def special(x):
    if math.isnan(x):
        return "NaN"
    if math.isinf(x):
        return "-Infinity" if x < 0 else "Infinity"
    return None


def layout(negative, digits, point):
    """format_f64's layout of significant `digits` (no leading / trailing zeros) times
    10^(point - len(digits)): kk = point."""
    olen, kk = len(digits), point
    sign = "-" if negative else ""
    if olen <= kk <= 21:
        return sign + digits + "0" * (kk - olen) + ".0"
    if 0 < kk < olen:
        return sign + digits[:kk] + "." + digits[kk:]
    if -5 <= kk <= 0:
        return sign + "0." + "0" * (-kk) + digits
    body = digits[0] + ("." + digits[1:] if olen > 1 else "")
    return sign + body + "e" + str(kk - 1)


def decimal_parts(text):
    """('1.25e-3') -> (digits '125', point -2) with no leading / trailing zeros."""
    _, digits, exponent = Decimal(text).as_tuple()
    digits = "".join(map(str, digits)).lstrip("0")
    return digits.rstrip("0"), len(digits) + exponent


def shortest_f64(x):
    if x == 0:
        return "-0.0" if math.copysign(1, x) < 0 else "0.0"
    digits, point = decimal_parts(repr(abs(x)))
    return layout(x < 0, digits, point)


def shortest_f32(x):
    if x == 0:
        return "-0.0" if math.copysign(1, x) < 0 else "0.0"
    bits = f32_bits(x)
    exact = Fraction(abs(x))
    for precision in range(1, 10):
        nearest = Decimal(f"{abs(x):.{precision - 1}e}")
        sign, ds, exponent = nearest.as_tuple()
        unit = Decimal((0, (1,), exponent))
        found = []
        for candidate in (nearest - unit, nearest, nearest + unit):
            if candidate > 0 and f32_round(Fraction(candidate)) == bits & 0x7FFFFFFF:
                found.append(candidate)
        if found:
            best = min(found, key=lambda c: (abs(Fraction(c) - exact),
                                             int(c.as_tuple()[1][-1]) % 2))
            digits, point = decimal_parts(str(best))
            return layout(x < 0, digits, point)
    raise AssertionError(x)


def f32_round(value):
    """Bits of the f32 nearest the positive rational `value` (half to even), exactly."""
    lo, hi = 0, 0x7F7FFFFF
    # Binary search the largest finite f32 <= value.
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if Fraction(f32_value(mid)) <= value:
            lo = mid
        else:
            hi = mid - 1
    below = lo
    if below == 0x7F7FFFFF:
        # Past max + half an ulp (2^128 - 2^103) rounds to infinity.
        return 0x7F800000 if value >= Fraction(2 ** 128 - 2 ** 103) else below
    if Fraction(f32_value(below)) == value:
        return below
    above = below + 1
    d_below = value - Fraction(f32_value(below))
    d_above = Fraction(f32_value(above)) - value
    if d_below < d_above or (d_below == d_above and below % 2 == 0):
        return below
    return above


def fixed(x, digits):
    return special(x) or format(x, f".{digits}f")


def case(kind, bits, hole, expected):
    return {"type": kind, "bits": f"{bits:X}", "hole": hole, "expected": expected}


def main():
    rng = random.Random(1115)
    cases = []
    edges = [0.0, -0.0, 0.5, 1.5, 2.5, -2.5, 0.125, 0.375, 2.675, 1.005, 0.05, 0.15, 0.25, 0.35,
             9.995, 99.5, 0.1, 0.2, 0.3, 1 / 3, 2 / 3, 123456.789, -0.001, -0.004, -0.005,
             1e-7, 1e21, 1e22, 1e23, 4503599627370496.5, 9007199254740993.0,
             1.7976931348623157e308, 5e-324, 2.2250738585072014e-308, 2.225073858507201e-308,
             math.pi, -math.e, 0.000123, 1234.5, 0.9999995, 999999.5]
    shortest_edges = edges + [1e20, 1e-6, 1.5e-7, 123e18, 1.2345678901234567e21, 5e-324]
    for x in shortest_edges:
        cases.append(case("f64", f64_bits(x), "", shortest_f64(x)))
    for _ in range(150):
        bits = rng.getrandbits(64)
        x = f64_value(bits)
        if not special(x):
            cases.append(case("f64", bits, "", shortest_f64(x)))
    for x in edges:
        for digits in (0, 1, 2, 3, 6, 10, 17, 20):
            cases.append(case("f64", f64_bits(x), f":F{digits}", fixed(x, digits)))
    for x in (0.1, 5e-324, 1.7976931348623157e308):
        for digits in (60, 1074, 1080):
            cases.append(case("f64", f64_bits(x), f":F{digits}", fixed(x, digits)))
    cases.append(case("f64", f64_bits(2.5), ":F", fixed(2.5, 2)))
    for _ in range(150):
        bits = rng.getrandbits(64)
        x = f64_value(bits)
        if not special(x):
            digits = rng.randrange(0, 31)
            cases.append(case("f64", bits, f":F{digits}", fixed(x, digits)))
    # Short decimals land on (or next to) halfway points: n / 10^k at k - 1 digits.
    for _ in range(120):
        k = rng.randrange(1, 6)
        x = rng.randrange(-10 ** 7, 10 ** 7) / 10 ** k
        cases.append(case("f64", f64_bits(x), f":F{k - 1}", fixed(x, k - 1)))
    f32_edges = [0.0, -0.0, 0.1, 0.5, 1.0, 1.5, 2.5, 3.4028234663852886e38, 1.401298464324817e-45,
                 1.1754943508222875e-38, 16777216.0, 16777217.0, 0.3, 1 / 3, 1e10, 1e-10, 123.456]
    for x in f32_edges:
        x32 = f32_value(f32_bits(x))
        cases.append(case("f32", f32_bits(x), "", shortest_f32(x32)))
        for digits in (0, 2, 9, 30):
            cases.append(case("f32", f32_bits(x), f":F{digits}", fixed(x32, digits)))
    for _ in range(150):
        bits = rng.getrandbits(32)
        x = f32_value(bits)
        if not special(x):
            cases.append(case("f32", bits, "", shortest_f32(x)))
    for _ in range(60):
        bits = rng.getrandbits(32)
        x = f32_value(bits)
        if not special(x):
            digits = rng.randrange(0, 13)
            cases.append(case("f32", bits, f":F{digits}", fixed(x, digits)))
    for kind, values in (("f64", (0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000,
                                  0xFFF8000000000001)),
                         ("f32", (0x7F800000, 0xFF800000, 0x7FC00000))):
        for bits in values:
            x = f64_value(bits) if kind == "f64" else f32_value(bits)
            for hole in ("", ":F2", ",10:F0", ",-10"):
                text = special(x)
                width = int(hole[1:].split(":")[0]) if hole.startswith(",") else 0
                text = text.rjust(width) if width > 0 else text.ljust(-width)
                cases.append(case(kind, bits, hole, text))
    # Alignment pads the whole text, including zeros past the exact digits.
    cases.append(case("f64", f64_bits(-1.25), ",8:F1", "    -1.2"))
    cases.append(case("f64", f64_bits(0.5), ",-6", "0.5   "))
    document = {
        "source": "CPython format(x, '.Nf') (exact, half to even) and shortest round trip "
                  "(repr / f32 search), laid out as std::string::float.format_f64; generated by "
                  "scripts/gen_fmt_float_vectors.py",
        "cases": cases,
    }
    OUT.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(cases)} cases -> {OUT}")


if __name__ == "__main__":
    main()
