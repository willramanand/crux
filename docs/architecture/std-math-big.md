# std::math::big Design (G1.4)

Scope: `stdlib/std/math/big.cx` facade and leaves `stdlib/std/math/big/{error,uint,int}.cx`.
Follows Clynx stdlib idioms (`fails`/`try`, `ArrayList<u64>` owned limb storage with `clone()`,
`<ref T: Text>` parameters, `std::io::Write` streaming, `ops::{Eq, Order, Add, Sub, Mul, Div, Rem,
Neg, BitAnd, BitOr, BitXor, Shl, Shr}`, `hash::Hash`, `string::Parse`, `fmt::Describe` on error and
sign types, and `Layer: coll` pay-for-what-you-use with zero crypto, OS, or vendor C linkage).

`std::math` (`stdlib/std/math.cx`) remains `Layer: core` (zero heap allocation); callers import
`std::math::big` (or `std::math::big::{BigInt, BigUint}`) directly, matching `std::math::linalg` and
`std::math::fast`.

---

## 1. Module Structure & Layering

```
stdlib/std/math/big.cx        # facade: re-exports BigUint, BigInt, Sign, BigIntError, BigLimits, constants
stdlib/std/math/big/error.cx  # Sign, BigIntError, BigLimits, DEFAULT_MAX_BITS / DEFAULT_MAX_INPUT_BYTES (Layer: core)
stdlib/std/math/big/uint.cx   # BigUint arbitrary-precision unsigned integer + algorithms (Layer: coll)
stdlib/std/math/big/int.cx    # BigInt arbitrary-precision signed integer (Layer: coll)
```

### Consumers & Linkage Isolation
- **RSA / asymmetric crypto**: `BigUint.mod_pow` (4-bit windowed Montgomery modular exponentiation for
  odd moduli; windowed Knuth D fallback for even moduli) provides the core modular arithmetic building
  block (`std::math::big` itself is general-purpose and non-constant-time; side-channel-hardened
  private-key ops belong in `std::crypto`).
- **SQL `NUMERIC` / `DECIMAL` & general math**: `BigInt` and `BigUint` provide exact arbitrary-width
  integer arithmetic, radix 2..36 parsing/formatting, GCD/LCM, and deterministic hashing.
- **Pay-for-what-you-use**: imports only `std::collection::ArrayList`, `std::fmt`, `std::hash`,
  `std::io`, `std::memory::core`, `std::ops`, `std::slice`, and `std::string`. Executables using
  `std::math::big` link **zero** AWS-LC, TLS, OS RNG, filesystem, or socket symbols.

---

## 2. Limb Layout & Normalization Invariants

### 2.1 `BigUint` Limb Representation
- **Base $B = 2^{64}$**: `limbs: ArrayList<u64>` stored in **little-endian limb order** (`limbs[0]`
  is the least significant 64-bit word $2^0\dots 2^{63}$; `limbs[i]` contributes `limbs[i] * 2^(64*i)`).
- **Zero-normalization invariant**: No trailing zero limbs are ever retained:
  `limbs.len() == 0 || limbs[limbs.len() - 1] != 0`.
- **Zero allocation for `0`**: `BigUint.zero()` has `limbs.len() == 0` and allocates nothing on the heap.
- **Carry/borrow arithmetic**:
  - **Addition**: `sum: u128 = (a as u128) + (b as u128) + (carry as u128)`, output limb `sum as u64`,
    next carry `(sum >> 64) as u64`.
  - **Subtraction** (`a >= b`): explicit compare against `(b as u128) + borrow` (avoiding unsigned
    wraparound traps), subtracting with `B = 2^64` borrow propagation, followed by trailing-zero trim.
  - **Multiply-accumulate**: `prod: u128 = (a as u128) * (b as u128) + (acc as u128) + (carry as u128)`.
    Because $(2^{64}-1)^2 + 2(2^{64}-1) = 2^{128}-1$, `prod` never overflows `u128`.

### 2.2 `BigInt` Sign-Magnitude Representation
```crux
pub enum Sign impl ops::Eq, ops::Order, hash::Hash, fmt::Describe {
    negative,
    zero,
    positive,
}

pub struct BigInt {
    sign: Sign;
    mag: BigUint;
}
```
- **Zero-normalization invariant**: `mag.is_zero()` holds **if and only if** `sign == Sign.zero`.
  There is no `-0` representation: `-BigInt.zero() == BigInt.zero()`, `"-0".parse<BigInt>()` produces
  `Sign.zero`, and `Eq`, `Order`, `Hash`, and `to_string` treat all zeros identically.

---

## 3. Error Model & DoS / Security Bounds

### 3.1 `BigIntError`
```crux
pub enum BigIntError impl ops::Eq, fmt::Describe {
    empty,
    invalid_digit,
    invalid_radix,
    division_by_zero,
    negative_exponent,
    negative_value,
    overflow,
    limit_exceeded,
    out_of_memory,
    invalid_config,
    io_error,
}
```

### 3.2 `BigLimits` & Overflow-Safe Sizing
```crux
pub const DEFAULT_MAX_BITS: usize = 1048576;         // 1 MiBit = 16,384 u64 limbs (~315k decimal digits)
pub const DEFAULT_MAX_INPUT_BYTES: usize = 1048576;  // 1 MiB text / byte-slice input

pub struct BigLimits impl ops::Eq {
    pub max_bits: usize;
    pub max_input_bytes: usize;
}
```

Mandatory DoS & integer-overflow invariants:
1. **Invalid config rejection**: `max_bits == 0 || max_input_bytes == 0` fails immediately with
   `BigIntError.invalid_config`.
2. **Pre-allocation bound checks**:
   - `parse` / `parse_radix` / `from_be_bytes` / `from_le_bytes` check `bytes.len() > limits.max_input_bytes`
     before scanning and verify significant bit length `<= limits.max_bits` before allocating limbs.
   - `try_shl(bits)` on non-zero `self` checks `bits > limits.max_bits` and
     `self.bit_len() > limits.max_bits - bits` (subtraction-safe, zero wraparound) before allocating.
   - `try_pow(exp)` on `base >= 2` checks `(base.bit_len() - 1) > (limits.max_bits - 1) / exp` in O(1)
     before performing any multiplication, and enforces `result.bit_len() <= limits.max_bits` on products.
   - `try_set_bit(idx, true)` checks `idx >= limits.max_bits` before growing `limbs`.
   - `try_add`, `try_mul`, `try_bitand`, `try_bitor`, `try_bitxor` enforce `limits.max_bits` on results without
     `usize` overflow.
3. **Fallible vs trapping twins**:
   - Borrowing `try_*` / `div_rem` / `mod_pow` / `parse*` / `to_*` methods return `fails BigIntError`
     (including `.limit_exceeded` and `.out_of_memory`, mapping `AllocError` cleanly).
   - Value-consuming operator traits (`ops::Add`, `ops::Sub`, `ops::Mul`, `ops::Div`, `ops::Rem`,
     `ops::Shl`, `ops::Shr`, `ops::BitAnd`, `ops::BitOr`, `ops::BitXor`) cannot declare `fails` in
     Crux (`std::ops`) and trap via `assert` on division by zero, `BigUint` subtraction underflow,
     or limit/OOM failure — matching built-in integer operators and `ArrayList.push`.

---

## 4. Core Algorithms & Semantics

### 4.1 Multiplication (Schoolbook + Karatsuba + Dedicated Squaring)
- **Single-limb (`mul_u64`)**: $O(n)$ single pass with `u128` carry.
- **Schoolbook (`mul_schoolbook`)**: $O(n \cdot m)$ for `min(a.len(), b.len()) < KARATSUBA_THRESHOLD`
  (tuned threshold: 32 limbs = 2048 bits).
- **Karatsuba (`mul_karatsuba`)**: Recursive divide-and-conquer for `min(n_a, n_b) >= 32`.
  - When $n_a \ge 2 n_b$ (unbalanced), slices the longer operand into $n_b$-limb blocks so each block
    product is balanced.
  - Otherwise splits at $m = \lceil \max(n_a, n_b) / 2 \rceil$:
    $z_0 = a_0 b_0$, $z_2 = a_1 b_1$, $z_1 = (a_0 + a_1)(b_0 + b_1) - z_0 - z_2 \ge 0$,
    reassembling $z_0 + z_1 B^m + z_2 B^{2m}$.
- **Squaring (`sqr_limbs`)**: Exploits off-diagonal symmetry ($2 \sum_{i<j} a_i a_j B^{i+j} + \sum_i a_i^2 B^{2i}$)
  with Karatsuba squaring above the threshold.

### 4.2 Division & Remainder (Fast 1-Limb + Knuth Algorithm D)
- **Divisor `0`**: returns `BigIntError.division_by_zero`.
- **Single-limb (`v.len() == 1`)**: $O(n)$ `u128 / u64` pass from MSB to LSB.
- **Multi-limb (`v.len() >= 2`)**: Knuth TAOCP Vol. 2 §4.3.1 Algorithm D in base $2^{64}$:
  - D1: Left-shift $u$ and $v$ by `shift = v[n-1].leading_zeros()` so $v'[n-1] \ge 2^{63}$.
  - D3: Trial quotient $\hat{q} = \lfloor (u'[j+n] B + u'[j+n-1]) / v'[n-1] \rfloor$ (clamped to $B-1$),
    refined at most twice using `qhat * v'[n-2] > rhat * B + u'[j+n-2]` while `rhat < B`.
  - D4–D6: Multiply-subtract `qhat * v'`, adding back once if negative.
  - D8: Unnormalize remainder by `>> shift`.
- **Signed `BigInt` Division Conventions**:
  - `div_rem` / `/` / `%`: **Truncated division toward zero** (matches Crux `i64`/`i128` `/` and `%`):
    `a == q * b + r`, `sign(q) = sign(a) * sign(b)`, `sign(r) = sign(a)`, `0 <= |r| < |b|`.
  - `div_rem_euclid` / `div_euclid` / `rem_euclid`: **Euclidean division**:
    `a == q * b + r` with `0 <= r < |b|` (`(-7).rem_euclid(2) == 1`, `(-7).rem_euclid(-2) == 1`).

### 4.3 Exponentiation, Modular Exponentiation, and GCD
- **`pow(exp: u64)`**: Binary square-and-multiply using `sqr_limbs` + `mul_limbs`.
- **`mod_pow(exp, modulus)`**:
  - `modulus == 0` -> `err(.division_by_zero)`; `modulus == 1` -> `ok(0)`; `exp == 0` -> `ok(1)`.
  - **Odd modulus (`modulus.is_odd()`)**: 4-bit fixed-window **Montgomery modular exponentiation** (CIOS
    Montgomery multiplication with $n_0' = -n_0^{-1} \bmod 2^{64}$ computed in 6 Newton iterations) —
    eliminates division from the entire exponentiation loop.
  - **Even modulus**: 4-bit windowed `(a * b) % modulus` using Knuth D.
  - **`BigInt.mod_pow(exp, modulus)`**: rejects `exp < 0` (`negative_exponent`), `modulus == 0`
    (`division_by_zero`), `modulus < 0` (`negative_value`), and reduces negative `base` via Euclidean
    remainder modulo `modulus` before `BigUint.mod_pow`.
- **`gcd` / `lcm`**: Stein's binary GCD algorithm (shifts and subtractions only, zero divisions).

### 4.4 Bitwise Operations
- **`BigUint`**: standard unsigned bit operations (`bit`, `set_bit`, `bit_len`, `trailing_zeros(): usize?`,
  `bitand`, `bitor`, `bitxor`, `shl`, `shr`). `trailing_zeros()` returns `null` for `0` and the 0-based
  index of the lowest set bit otherwise.
- **`BigInt`**: infinite two's-complement semantics for `&`, `|`, `^`, `~` (`bitnot`), `<<`, `>>`, and
  `bit(idx)` (e.g. `(-1) & x == x`, `(-7) >> 1 == -4`, `~x == -(x + 1)`), matching Python `int`, Rust
  `num_bigint::BigInt`, and Java `BigInteger`. `bit_len()` and `trailing_zeros()` inspect magnitude.

### 4.5 Radix Parsing & Formatting
- **`parse(s)`** (and `StringView.parse<BigUint>()` / `StringView.parse<BigInt>()` via `std::string::Parse`):
  accepts optional `+` (and `-` for `BigInt`; `-` on `BigUint` returns `err(.negative_value)`), followed
  by optional radix prefix `0x`/`0X` (16), `0b`/`0B` (2), `0o`/`0O` (8), or decimal (10).
- **`parse_radix(s, radix)`**: accepts `radix` in `2..=36` without stripping `0x`/`0b`/`0o` prefixes.
  Uses base-$r^k \le 2^{64}$ chunk accumulation ($10^{19}$ for decimal) to minimize multi-limb multiplies.
- **`to_string()` / `to_radix_string(radix)` / `write_to` / `write_radix_to`**:
  - Power-of-two radices (`2`, `4`, `8`, `16`, `32`) extract digits directly from limbs in $O(n)$ with
    zero divisions.
  - General radices (`2..=36`, including `10`) extract $k$ digits per `div_rem_u64` pass using
    $r^k \le 2^{64}$ ($10^{19}$ for decimal).

### 4.6 Byte Serialization
- **`BigUint`**: `from_be_bytes` / `from_le_bytes` (accept empty slices as `0`; strip leading/trailing
  zero padding), `to_be_bytes` / `to_le_bytes` (canonical minimal non-empty bytes: `0` -> `[0]`), and
  `to_be_bytes_padded(len)` (fixed-width big-endian with zero-padding; fails `.overflow` if value
  exceeds `len` bytes).
- **`BigInt`**: `from_be_bytes` / `from_le_bytes` and `to_be_bytes` / `to_le_bytes` use minimal
  two's-complement signed representation (ASN.1 DER `INTEGER` convention: `0` -> `[0x00]`,
  `128` -> `[0x00, 0x80]`, `-1` -> `[0xFF]`, `-129` -> `[0xFF, 0x7F]`).

---

## 5. Performance (Release `--release` / `-O2`)

> Measured on Windows x64 (`cruxc build --release`, LLVM `-O2`, `std::time::Instant` over steady-state loops):

| Operation | Operand size | Mean Latency | Throughput / Notes |
| --- | --- | --- | --- |
| `BigUint.mod_pow` (RSA verify/enc) | 2048-bit (`e = 65537`) | 41.2 µs | ~24,290 ops/s (Montgomery binary scan) |
| `BigUint.mod_pow` (RSA sign/dec) | 2048-bit (full 2048-bit `d`) | 6.60 ms | ~151 ops/s (4-bit Montgomery window) |
| `BigUint.mul` (schoolbook / Karatsuba) | 4096-bit (64x64 limbs) | 5.25 µs / 6.81 µs | ~190k / ~147k ops/s |
| `BigUint.mul` (Karatsuba vs schoolbook) | 8192-bit (128x128 limbs) | 21.1 µs / 22.4 µs | Karatsuba wins by 128 limbs (~47.5k ops/s) |
| `BigUint.div_rem` (Knuth D) | 4096-bit / 2048-bit | 3.81 µs | ~262k ops/s (base $2^{64}$) |
| Decimal `BigUint.parse` | 4096-bit (1233 digits) | 13.7 µs | ~90 MB/s ($10^{19}$ chunked) |
| Decimal `BigUint.to_string` | 4096-bit (1233 digits) | 48.9 µs | ~25 MB/s ($10^{19}$ chunked) |
