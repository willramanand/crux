"""H7.7 (simd.md D-H7.10, D924): reference vectors for the f32 / f64 math methods.

  gen_math_vectors.py [--count N] [--seed S] OUT.json

Inputs: seeded random values per function (its useful domain, spread over the exponent range)
plus fixed points. Expected = the exact value rounded to nearest-even in the result type,
computed with Python `decimal` at >= 70 significant digits (series / argument reduction with
enough digits of pi for the largest input), then rounded once through `fractions.Fraction`
(f64: CPython int / int division is correctly rounded; f32: explicit RNE incl. subnormals).
No mpmath needed; a case whose exact value lies within 10^-60 relative of a rounding boundary
would be rounded wrongly here (none of the committed cases is; CORE-MATH worst cases = debt).
Output: {"<method>.<type>": [[x_bits, (y_bits,) want_bits], ...]} as hex strings.
"""
import argparse
import decimal
import json
import random
import struct
from decimal import Decimal as D
from fractions import Fraction

PREC = 80
decimal.getcontext().prec = PREC
decimal.getcontext().Emin = -999999
decimal.getcontext().Emax = 999999
_PI_CACHE: dict[int, D] = {}


def pi(digits: int) -> D:
    """pi to `digits` significant digits (Machin)."""
    if digits not in _PI_CACHE:
        with decimal.localcontext() as ctx:
            ctx.prec = digits + 10

            def arctan_inv(n: int) -> D:
                total, term, k, x2 = D(0), D(1) / n, 0, n * n
                while term != 0:
                    total += term / (2 * k + 1) * (-1 if k % 2 else 1)
                    term /= x2
                    k += 1
                return total

            _PI_CACHE[digits] = +(4 * (4 * arctan_inv(5) - arctan_inv(239)))
    return _PI_CACHE[digits]


def series(x: D, first: D, ratio) -> D:
    """sum of terms t_0 = first, t_{k+1} = t_k * ratio(k); stops below 10^-(PREC+5) relative."""
    total, term, k = D(0), first, 0
    while term != 0 and abs(term) > abs(total) * D(10) ** -(PREC + 5) or k == 0:
        total += term
        term = term * ratio(k)
        k += 1
    return total


def d_sin_cos(x: D) -> tuple[D, D]:
    digits = max(PREC, x.adjusted() + PREC + 10)
    with decimal.localcontext() as ctx:
        ctx.prec = digits + 10
        half_pi = pi(digits) / 2
        k = int((x / half_pi).to_integral_value(rounding=decimal.ROUND_HALF_EVEN))
        r = x - k * half_pi
    r2 = r * r
    s = series(r, r, lambda n: -r2 / ((2 * n + 2) * (2 * n + 3)))
    c = series(r, D(1), lambda n: -r2 / ((2 * n + 1) * (2 * n + 2)))
    return [(s, c), (c, -s), (-s, -c), (-c, s)][k % 4]


def d_atan(x: D) -> D:
    if x < 0:
        return -d_atan(-x)
    if x > 1:
        return pi(PREC) / 2 - d_atan(1 / x)
    halvings = 0
    while x > D("0.05"):
        x = x / (1 + (1 + x * x).sqrt())
        halvings += 1
    x2 = x * x
    return series(x, x, lambda n: -x2 * (2 * n + 1) / (2 * n + 3)) * (2 ** halvings)


def d_expm1(x: D) -> D:
    if abs(x) < D("0.001"):
        return series(x, x, lambda n: x / (n + 2))
    return x.exp() - 1


def d_log1p(x: D) -> D:
    if abs(x) < D("0.001"):
        return series(x, x, lambda n: -x * (n + 1) / (n + 2))
    return (1 + x).ln()


def d_sinh(x: D) -> D:
    if abs(x) < D("0.01"):
        x2 = x * x
        return series(x, x, lambda n: x2 / ((2 * n + 2) * (2 * n + 3)))
    return (x.exp() - (-x).exp()) / 2


def d_asinh(x: D) -> D:
    if x < 0:
        return -d_asinh(-x)
    if x < D("0.001"):
        x2 = x * x
        return series(x, x, lambda n: -x2 * (2 * n + 1) ** 2 / ((2 * n + 2) * (2 * n + 3)))
    return (x + (x * x + 1).sqrt()).ln()


def d_atanh(x: D) -> D:
    if abs(x) < D("0.001"):
        x2 = x * x
        return series(x, x, lambda n: x2 * (2 * n + 1) / (2 * n + 3))
    return ((1 + x) / (1 - x)).ln() / 2


def d_pow(x: D, y: D):
    if x == 0:
        return None  # zero bases: special values, not vectors
    if x < 0:
        if y != y.to_integral_value():
            return None
        magnitude = d_pow(-x, y)
        return -magnitude if int(y) % 2 else magnitude
    with decimal.localcontext() as ctx:
        ctx.prec = PREC + 10
        return (y * x.ln()).exp()


def d_atan2(y: D, x: D) -> D:
    if x > 0:
        return d_atan(y / x)
    if x < 0:
        return d_atan(y / x) + (pi(PREC) if y >= 0 else -pi(PREC))
    return pi(PREC) / 2 if y > 0 else -pi(PREC) / 2


LN2 = D(2).ln()
LN10 = D(10).ln()
UNARY = {
    "sqrt": lambda x: x.sqrt(),
    "cbrt": lambda x: (x.copy_abs().ln() / 3).exp().copy_sign(x),
    "exp": lambda x: x.exp(),
    "exp2": lambda x: (x * LN2).exp(),
    "exp_m1": d_expm1,
    "ln": lambda x: x.ln(),
    "log2": lambda x: x.ln() / LN2,
    "log10": lambda x: x.log10(),
    "ln_1p": d_log1p,
    "sin": lambda x: d_sin_cos(x)[0],
    "cos": lambda x: d_sin_cos(x)[1],
    "tan": lambda x: (lambda s, c: s / c)(*d_sin_cos(x)),
    "asin": lambda x: d_atan(x / (1 - x * x).sqrt()),
    "acos": lambda x: 2 * d_atan(((1 - x) / (1 + x)).sqrt()),
    "atan": d_atan,
    "sinh": d_sinh,
    "cosh": lambda x: (x.exp() + (-x).exp()) / 2,
    "tanh": lambda x: d_sinh(x) / ((x.exp() + (-x).exp()) / 2),
    "asinh": d_asinh,
    "acosh": lambda x: (x + ((x - 1) * (x + 1)).sqrt()).ln() if x - 1 > D("0.001")
    else d_log1p((x - 1) + ((x - 1) * (x + 1)).sqrt()),
    "atanh": d_atanh,
}
BINARY = {
    "hypot": lambda x, y: (x * x + y * y).sqrt(),
    "powf": d_pow,
    "atan2": d_atan2,
}


def to_f64_bits(value: D) -> int:
    fr = Fraction(value)
    try:
        f = float(fr)
    except OverflowError:
        f = float("inf") if fr > 0 else float("-inf")
    if f == 0 and value.is_signed():
        f = -0.0
    return struct.unpack("<Q", struct.pack("<d", f))[0]


def to_f32_bits(value: D) -> int:
    fr = Fraction(value)
    sign = 0x80000000 if value.is_signed() else 0
    fr = abs(fr)
    if fr == 0:
        return sign
    e = fr.numerator.bit_length() - fr.denominator.bit_length()
    if Fraction(2) ** e > fr:
        e -= 1
    e = max(e, -126)
    q = fr / Fraction(2) ** (e - 23)
    n = q.numerator // q.denominator
    rest = q - n
    if rest > Fraction(1, 2) or (rest == Fraction(1, 2) and n % 2):
        n += 1
    if n == 1 << 24:
        n >>= 1
        e += 1
    if e > 127:
        return sign | 0x7F800000
    if n < 1 << 23:
        return sign | n  # subnormal (e == -126)
    return sign | ((e + 127) << 23) | (n - (1 << 23))


def f32_of(v: float) -> float:
    return struct.unpack("<f", struct.pack("<f", v))[0]


def bits_of(v: float, single: bool) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0] if single else \
        struct.unpack("<Q", struct.pack("<d", v))[0]


def domain(name: str, single: bool, rng: random.Random):
    big = 88.0 if single else 709.0
    log_range = (-140, 127) if single else (-1070, 1023)
    def spread(lo_exp, hi_exp, signed=True):
        v = rng.uniform(1, 2) * 2.0 ** rng.randint(lo_exp, hi_exp)
        return -v if signed and rng.random() < 0.5 else v
    pick = {
        "sqrt": lambda: spread(*log_range, signed=False),
        "cbrt": lambda: spread(*log_range),
        "exp": lambda: rng.uniform(-big - 15, big + 0.5) if rng.random() < 0.8 else spread(-60, 0),
        "exp2": lambda: rng.uniform(-(149 if single else 1074), 127 if single else 1023)
        if rng.random() < 0.8 else spread(-60, 0),
        "exp_m1": lambda: rng.uniform(-30, big) if rng.random() < 0.6 else spread(-80, 0),
        "ln": lambda: spread(*log_range, signed=False) if rng.random() < 0.7 else rng.uniform(0.5, 2),
        "log2": lambda: spread(*log_range, signed=False) if rng.random() < 0.7 else rng.uniform(0.5, 2),
        "log10": lambda: spread(*log_range, signed=False) if rng.random() < 0.7 else rng.uniform(0.5, 2),
        "ln_1p": lambda: rng.uniform(-0.999, 10) if rng.random() < 0.5 else spread(-80, 40),
        "sin": lambda: rng.uniform(-10, 10) if rng.random() < 0.6 else spread(-30, 100),
        "cos": lambda: rng.uniform(-10, 10) if rng.random() < 0.6 else spread(-30, 100),
        "tan": lambda: rng.uniform(-10, 10) if rng.random() < 0.6 else spread(-30, 100),
        "asin": lambda: rng.uniform(-1, 1) if rng.random() < 0.8 else spread(-60, -1),
        "acos": lambda: rng.uniform(-1, 1) if rng.random() < 0.8 else spread(-60, -1),
        "atan": lambda: spread(-60, 60),
        "sinh": lambda: rng.uniform(-big - 0.5, big + 0.5) if rng.random() < 0.7 else spread(-60, 0),
        "cosh": lambda: rng.uniform(-big - 0.5, big + 0.5) if rng.random() < 0.7 else spread(-60, 0),
        "tanh": lambda: rng.uniform(-20, 20) if rng.random() < 0.7 else spread(-60, 0),
        "asinh": lambda: spread(-60, 60),
        "acosh": lambda: 1 + spread(-50, 30, signed=False),
        "atanh": lambda: rng.uniform(-1, 1) if rng.random() < 0.8 else spread(-60, -1),
        "hypot": lambda: (spread(-60, 60), spread(-60, 60)),
        "powf": lambda: (rng.uniform(0.01, 100), rng.uniform(-20, 20)) if rng.random() < 0.7
        else (-rng.uniform(0.5, 4), float(rng.randint(-30, 30))),
        "atan2": lambda: (spread(-40, 40), spread(-40, 40)),
    }[name]
    while True:
        v = pick()
        if isinstance(v, tuple):
            pair = tuple(f32_of(c) if single else c for c in v)
            if all(c == c for c in pair) and not (name == "powf" and pair[0] == 0):
                return pair
        else:
            v = f32_of(v) if single else v
            if name in ("asin", "acos", "atanh") and not -1 < v < 1:
                continue
            if name == "acosh" and v < 1:
                continue
            if name == "ln_1p" and v <= -1:
                continue
            if v == v and abs(v) != float("inf"):
                return v


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("out")
    parser.add_argument("--count", type=int, default=160)
    parser.add_argument("--seed", type=int, default=7707)
    args = parser.parse_args()
    rng = random.Random(args.seed)
    table = {}
    for single in (True, False):
        type_name = "f32" if single else "f64"
        width = 8 if single else 16
        for name in list(UNARY) + list(BINARY):
            cases = []
            while len(cases) < args.count:
                v = domain(name, single, rng)
                if name in BINARY:
                    exact = BINARY[name](D(v[0]), D(v[1]))
                    if exact is None:
                        continue
                    inputs = [bits_of(c, single) for c in v]
                else:
                    exact = UNARY[name](D(v))
                    inputs = [bits_of(v, single)]
                want = to_f32_bits(exact) if single else to_f64_bits(exact)
                cases.append([f"{b:0{width}x}" for b in inputs + [want]])
            table[f"{name}.{type_name}"] = cases
    with open(args.out, "w", encoding="ascii", newline="\n") as out:
        out.write("{\n")
        keys = sorted(table)
        for i, key in enumerate(keys):
            out.write(f'  "{key}": {json.dumps(table[key], separators=(",", ":"))}')
            out.write(",\n" if i + 1 < len(keys) else "\n")
        out.write("}\n")
    print(f"{len(table)} functions x {args.count} cases -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
