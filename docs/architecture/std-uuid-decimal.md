# G1.3 Design: `std::uuid` and `std::math::decimal`

Status: design (2026-12-10). Scope: `stdlib/std/uuid.cx`, `stdlib/std/math/decimal.cx`,
`stdlib/std/random/os.cx` (`OsRng` / `try_fill`), and transition re-exports in
`stdlib/std/sql/types.cx`.

Vocabulary targets: V6, V7, V23, V28, E4.

---

## 1. Motivation & Layering

Previously `Uuid` and `Decimal` lived only inside `std::sql::types`:

- Callers outside SQL had to import `std::sql` for UUIDs or exact decimals.
- Both parsers failed `SqlError` instead of domain-specific errors (`UuidError`, `DecimalError`).
- `Uuid` lacked generation (`v4`, `v7`), RFC 9562 `urn:uuid:` parsing, `Order`, `Hash`, and
  `version()` / `variant()` inspection.
- `Decimal` lacked arithmetic (`add`, `sub`, `mul`, `div`, `rem`, `neg`, `abs`), rounding modes,
  `Order`, `Hash`, `i128` constructors, and `string::Parse`.

Moving both types to canonical homes (`std::uuid` and `std::math::decimal`) establishes a single
vocabulary across `std` and packages without duplicating representations.

### Dependency & Layering Rules

- `std::math::decimal`: `Layer: coll` (imports only `std::collection::ArrayList`, `std::fmt`,
  `std::hash`, `std::ops`, `std::string`). Deliberately NOT re-exported from `std::math`
  (`Layer: core`) so core numeric programs never pull in `ArrayList` or `String`.
- `std::uuid`: `Layer: os` (uses `std::random::os` and `std::time::system` only in `Uuid.v4()`
  and `Uuid.v7()`). Dead-code elimination / reachability ensures programs using only
  `Uuid.parse`, `Uuid.v4_with`, `Uuid.v7_at`, or `Uuid.to_string` do not link `crux_rt_os_random`
  (`bcrypt` on Windows).
- `std::fmt::Display` note: `std::fmt` currently provides `fmt::Describe` (`&Self -> StringView`),
  while `fmt::Display` is scheduled for Phase 3 (V28). `Decimal`, `DecimalError`, `RoundingMode`,
  `UuidError`, `Version`, and `Variant` implement `fmt::Describe`; `Uuid` and `Decimal` provide
  `to_string()`, `format_to(&mut String)`, `write_to<ref W: io::Write>(&mut W)`, and stack buffer
  helpers (`format_hyphenated_buf`, `format_simple_buf`).

---

## 2. `std::uuid` (`stdlib/std/uuid.cx`)

### 2.1 Types

```crux
/// RFC 9562 UUID (128-bit value in big-endian byte order).
pub struct Uuid impl ops::Eq, ops::Order, hash::Hash, string::Parse {
    /// The 16 bytes in RFC 9562 network (big-endian) byte order.
    pub bytes: u8[16];
}

pub enum UuidError impl ops::Eq, fmt::Describe {
    empty,
    invalid_format,
    invalid_hex,
    rng_failed,
    timestamp_out_of_range,
}

pub enum Variant impl ops::Eq, fmt::Describe {
    ncs,
    rfc,
    microsoft,
    future,
}

pub enum Version impl ops::Eq, fmt::Describe {
    nil,
    v1,
    v2,
    v3,
    v4,
    v5,
    v6,
    v7,
    v8,
    max,
    other { pub raw: u8 },
}
```

Keeping `pub bytes: u8[16]` preserves 16-byte value semantics (`Copy`) and keeps existing `std::sql`
wire codecs (`Uuid { bytes: ... }`) working with zero layout changes.

### 2.2 Construction, Inspection & Conversions

- `Uuid.nil(): Uuid` — all-zero bytes (`00000000-0000-0000-0000-000000000000`).
- `Uuid.max(): Uuid` — all-`0xFF` bytes (`ffffffff-ffff-ffff-ffff-ffffffffffff`).
- `Uuid.from_bytes(bytes: u8[16]): Uuid`
- `Uuid.from_slice(bytes: Slice<u8>): Uuid fails UuidError` (`invalid_format` if `bytes.len() != 16`).
- `Uuid.as_bytes(self: &Self): Slice<u8> from self`
- `Uuid.to_bytes(self: &Self): u8[16]`
- `Uuid.from_u128(v: u128): Uuid` / `Uuid.to_u128(self: &Self): u128` (big-endian).
- `Uuid.from_fields(d1: u32, d2: u16, d3: u16, d4: u8[8]): Uuid` /
  `Uuid.to_fields(self: &Self): (u32, u16, u16, u8[8])` (RFC 9562 big-endian fields; supports
  mixed-endian COM `Guid` interoperability without importing `std::os::windows::com` — `com::Guid`
  itself exposes raw fields and `equals` without `from_uuid`/`to_uuid` wrappers).
- `Uuid.is_nil(self: &Self): bool` / `Uuid.is_max(self: &Self): bool`
- `Uuid.variant(self: &Self): Variant` — decodes RFC 9562 §4.1 variant bits in `bytes[8]`.
- `Uuid.version(self: &Self): Version` and `Uuid.version_num(self: &Self): u8` — returns `.nil`
  for all-zero, `.max` for all-`0xFF`, `v1..v8` when `variant() == .rfc` and nibble is `1..=8`,
  otherwise `.other { raw }`.

### 2.3 Parsing & Formatting (RFC 9562)

`Uuid.parse(text: StringView): Uuid fails UuidError` (and `string::Parse.parse_str`) accepts:

1. **Hyphenated** (36 bytes): `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` (hyphens strictly at indices
   8, 13, 18, 23).
2. **Simple** (32 bytes): `xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx` (no hyphens).
3. **Braced** (38 bytes): `{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}`.
4. **URN** (45 bytes): `urn:uuid:xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` (`urn:uuid:` matched
   ASCII case-insensitively per RFC 8141 / RFC 9562).

Hex digits are case-insensitive (`0-9`, `a-f`, `A-F`). Invalid length or delimiter placement returns
`UuidError.invalid_format`; empty input returns `UuidError.empty`; any non-hex digit returns
`UuidError.invalid_hex`.

Formatting methods:
- `to_string(self: &Self): String` — canonical lowercase hyphenated (36 bytes).
- `to_hyphenated(self: &Self): String` — lowercase `8-4-4-4-12`.
- `to_hyphenated_upper(self: &Self): String` — uppercase `8-4-4-4-12`.
- `to_simple(self: &Self): String` — lowercase 32 hex digits.
- `to_urn(self: &Self): String` — `urn:uuid:...`.
- `to_braced(self: &Self): String` — `{...}`.
- `format_hyphenated_buf(self: &Self, out: &mut u8[36])` / `format_simple_buf(self: &Self, out: &mut u8[32])`
- `format_to(self: &Self, out: &mut String)` / `write_to<ref W: io::Write>(self: &Self, out: &mut W): void fails io::Error`

### 2.4 Generation (`v4` and Monotonic `v7`)

To support fallible OS entropy without panicking, `std::random::os` adds:
- `pub fn try_fill(out: SliceMut<u8>): bool` (returns `false` if `crux_rt_os_random` fails)
- `pub struct OsRng impl Rng` (`OsRng.new()`, `next_u64`, `try_fill_bytes`)

`Uuid` provides:
- `Uuid.v4(): Uuid fails UuidError` — draws 16 bytes from `os::try_fill` (returning `.rng_failed` on
  OS RNG failure), sets version 4 (`0x40`) and RFC 9562 variant (`0b10`).
- `Uuid.v4_with<ref R: Rng>(rng: &mut R): Uuid` — draws 16 bytes from `rng`, sets version 4 and
  variant `0b10`.
- `Uuid.v7(): Uuid fails UuidError` — RFC 9562 §5.7 + §6.2 monotonic timestamp-ordered UUID:
  - Reads `SystemTime.now()` as 48-bit Unix milliseconds (`0..=2^48-1`; fails
    `.timestamp_out_of_range` if before 1970 or overflow).
  - Draws 10 CSPRNG bytes via `os::try_fill` (`err(.rng_failed)` on error).
  - Packs `(last_ts_ms << 12) | seq` into a single lock-free `static V7_STATE: Atomic<u64>`:
    - When `now_ms > prev_ts`: resets `seq` to a 10-bit random offset `(rand_16 & 0x03FF)` (leaving
      at least 3072 monotonic increments per millisecond before counter rollover).
    - When `now_ms <= prev_ts` (same millisecond or clock regression): increments `seq` by 1; on
      12-bit rollover (`prev_seq == 0xFFF`), advances `ts_ms = prev_ts + 1` and resets `seq` to
      the 10-bit random offset.
  - Emits 48-bit `unix_ts_ms`, `ver = 7`, 12-bit `rand_a = seq`, `var = 0b10`, and 62-bit
    CSPRNG `rand_b`. Every sequential or concurrent call produces `u_prev < u_next`.
- `Uuid.v7_at<ref R: Rng>(at: SystemTime, rng: &mut R): Uuid fails UuidError` — pure deterministic
  RFC 9562 v7 for a given timestamp and `Rng` (does not touch global `V7_STATE`).

### 2.5 Ordering & Hashing

- `Eq`: byte-wise equality across `bytes[0..16]`.
- `Order`: unsigned big-endian lexicographical comparison across `bytes[0..16]`, so `Uuid.v7()`
  values sort in chronological creation order.
- `Hash`: feeds `bytes[0..16]` into `SipHash13`.

---

## 3. `std::math::decimal` (`stdlib/std/math/decimal.cx`)

### 3.1 Representation & SQL Compatibility

`Decimal` preserves the canonical arbitrary-scale representation lifted from `std::sql::types::Decimal`:

```crux
pub const MAX_SCALE: usize = 131072;

pub struct Decimal impl ops::Eq, ops::Order, hash::Hash, fmt::Describe, string::Parse {
    /// Canonical text: optional `-`, integer digits without leading zeros (`0` alone allowed),
    /// optional `.` and at least one fractional digit. Never `-0`.
    text: String;
}
```

Why canonical text rather than a fixed `i128` + `u8` scale:
1. Existing `std::sql` wire codecs (`pg`, `mysql`, `tds`, `odbc`) and conformance tests rely on
   zero-copy `d.view(): StringView from self`, scales up to `131072` (PostgreSQL `NUMERIC`), and
   40+ digit magnitudes (`123456789012345678901234567890.0123456789`) that exceed `i128`.
2. Trailing fractional zeros are preserved (`"1.50".scale() == 2`, `"1.50" == "1.5"`), while `-0`
   and `-0.00` normalize to `"0"` and `"0.00"`.
3. Arithmetic (`add`, `sub`, `mul`, `div`, `rem`) uses an allocation-minimal `u128` fast path
   when operands fit within 37 decimal digits and falls back to exact base-$10^9$ (`ArrayList<u32>`)
   limb arithmetic for arbitrary precision up to `MAX_SCALE`.

### 3.2 Error & Rounding Types

```crux
pub enum DecimalError impl ops::Eq, fmt::Describe {
    empty,
    invalid_syntax,
    exponent_out_of_range,
    overflow,
    division_by_zero,
    invalid_scale,
}

pub enum RoundingMode impl ops::Eq, fmt::Describe {
    half_even,
    half_up,
    half_down,
    floor,
    ceil,
    trunc,
}
```

Rounding semantics (for a discarded remainder `r` relative to `0.5` ULP):
- `half_even`: nearest neighbor; exact `.5` ties round toward an even last kept digit.
- `half_up`: nearest neighbor; exact `.5` ties round **away from zero** (`2.5 -> 3`, `-2.5 -> -3`).
- `half_down`: nearest neighbor; exact `.5` ties round **toward zero** (`2.5 -> 2`, `-2.5 -> -2`).
- `floor`: toward $-\infty$.
- `ceil`: toward $+\infty$.
- `trunc`: toward $0$.

### 3.3 Public API

- **Constructors & Conversions**:
  - `Decimal.zero(): Decimal` / `Decimal.one(): Decimal`
  - `Decimal.from_i64(v: i64): Decimal` / `Decimal.from_u64(v: u64): Decimal`
  - `Decimal.from_i128(v: i128): Decimal` / `Decimal.from_u128(v: u128): Decimal`
  - `Decimal.from_parts(mantissa: i128, scale: usize): Decimal fails DecimalError`
  - `Decimal.from_unsigned_parts(negative: bool, mantissa: u128, scale: usize): Decimal fails DecimalError`
  - `Decimal.parse(text: StringView): Decimal fails DecimalError` (also `string::Parse`)
  - `Decimal.to_i64(self: &Self): i64 fails DecimalError` / `Decimal.to_i128(self: &Self): i128 fails DecimalError`
    (exact integer conversion; fails `.invalid_syntax` or `.overflow` if fractional part is non-zero
    or value exceeds the target integer range — call `.trunc()` first when truncation is desired).
- **Inspection & Formatting**:
  - `view(self: &Self): StringView from self`
  - `description(self: &Self): StringView` (`fmt::Describe`)
  - `to_string(self: &Self): String`
  - `format_to(self: &Self, out: &mut String)` / `write_to<ref W: io::Write>(self: &Self, out: &mut W): void fails io::Error`
  - `scale(self: &Self): usize` / `precision(self: &Self): usize`
  - `is_zero(self: &Self): bool` / `is_negative(self: &Self): bool` / `is_positive(self: &Self): bool` / `is_integer(self: &Self): bool`
  - `clone(self: &Self): Decimal`
  - `normalize(self: &Self): Decimal` (strips trailing fractional zeros; `"2.00"` -> `"2"`, `"0.00"` -> `"0"`)
- **Arithmetic & Rounding**:
  -Note: `std::ops::{Add, Sub, Mul, Div, Rem}` cannot declare `fails`, so exact fallible arithmetic
   uses `&Self` methods returning `Decimal fails DecimalError`.
  - `neg(self: &Self): Decimal` / `abs(self: &Self): Decimal`
  - `add(self: &Self, other: &Self): Decimal fails DecimalError` (result scale = `max(s1, s2)`)
  - `sub(self: &Self, other: &Self): Decimal fails DecimalError` (result scale = `max(s1, s2)`)
  - `mul(self: &Self, other: &Self): Decimal fails DecimalError` (result scale = `s1 + s2`, failing `.overflow` if `> MAX_SCALE`)
  - `div(self: &Self, other: &Self): Decimal fails DecimalError` (exact terminating division or rounded `.half_even` at `max(s1, s2) + b_digits + 28` fractional digits — or `max(s1, s2) + 28` when `other.precision() == 1` — clamped to `MAX_SCALE`, trailing fractional zeros beyond `max(s1, s2)` trimmed; fails `.division_by_zero` on zero divisor)
  - `div_with(self: &Self, other: &Self, scale: usize, mode: RoundingMode): Decimal fails DecimalError`
  - `rem(self: &Self, other: &Self): Decimal fails DecimalError` (`self - (self / other).trunc() * other`, result scale = `max(s1, s2)`)
  - `round(self: &Self, scale: usize, mode: RoundingMode): Decimal fails DecimalError` (rounds only when `self.scale() > scale`; leaves smaller scales untouched)
  - `rescale(self: &Self, scale: usize, mode: RoundingMode): Decimal fails DecimalError` (always produces exact `scale`, padding trailing zeros or rounding)
  - `floor(self: &Self): Decimal` / `ceil(self: &Self): Decimal` / `trunc(self: &Self): Decimal` (scale 0)
- **Traits**:
  - `Eq`: numeric equality (`"1.50" == "1.5"`, `"0.00" == "0"`).
  - `Order`: numeric total order (zero-allocation sign + integer-length + digit-by-digit comparison).
  - `Hash`: feeds the trimmed canonical slice (`bytes[0..trimmed_len()]`) + `0xFF` sentinel into
    `SipHash13`, preserving `a == b => hash(a) == hash(b)`.

---

## 4. Transition Re-exports in `std::sql::types`

`stdlib/std/sql/types.cx` re-exports the canonical types:

```crux
pub import std::uuid::Uuid;
pub import std::math::decimal::Decimal;
pub import std::math::decimal::RoundingMode;
```

and keeps `SqlError`-returning SQL parse helpers that delegate to the canonical parsers:

```crux
pub fn parse_decimal(text: StringView): Decimal fails SqlError
pub fn parse_uuid(text: StringView): Uuid fails SqlError
```

Internal `std::sql` callers that propagate `SqlError` via `try` (`sql::value`, `sql::pg::codec`,
`sql::pg::conn`) call `types::parse_decimal` / `types::parse_uuid`. `Uuid.to_text` was removed in
favor of `Uuid.to_string()` (and SQL/test callers were updated accordingly), while `Date.to_text`,
`Time.to_text`, and `Timestamp.to_text` remain on `std::sql::types` until V28 (`to_text` -> `to_string`).

---

## 5. Benchmarks (Release `-O2`)

These historical Windows x64 measurements used `cruxc build --opt-level=2 --frontend=clynx`
with `--target=windows-x64`. Omit the retired `--frontend` option for new measurements.

| Operation | Iterations | Total Time (us) | Latency (ns/op) | Notes |
|---|---:|---:|---:|---|
| `Uuid.parse` (hyphenated) | 1,000,000 | 60,612 | 60 | Zero heap allocation |
| `Uuid.format_hyphenated_buf` | 5,000,000 | 110,322 | 22 | Zero heap allocation |
| `Uuid.to_string` | 500,000 | 63,735 | 127 | Includes `String` heap alloc |
| `Uuid.v4_with` (`SplitMix64`) | 5,000,000 | 25,678 | 5 | Deterministic `Rng` |
| `Uuid.v4` (OS CSPRNG) | 100,000 | 8,172 | 81 | `BCryptGenRandom` |
| `Uuid.v7` (OS CSPRNG + monotonic) | 100,000 | 10,568 | 105 | `SystemTime.now()` + `BCryptGenRandom` + lock-free CAS |
| `Decimal.parse` (`"1234567890.123456"`) | 500,000 | 46,910 | 93 | Canonical fast path (`String.from`) |
| `Decimal.add` (`123456.7890 + 987654.3210`) | 500,000 | 144,362 | 288 | `u128` fast path + `String` alloc |
| `Decimal.mul` (`123456.7890 * 98.7654`) | 500,000 | 158,751 | 317 | `u128` fast path + `String` alloc |
| `Decimal.div_with` (`123456.7890 / 3.5`, scale 6) | 500,000 | 149,677 | 299 | `u128` fast path + `String` alloc |
| `Decimal.round` (scale 8 -> 2, `half_even`) | 500,000 | 86,633 | 173 | Digit slice + carry |
| `Decimal.eq` (`123456.7890 == 123456.789000`) | 5,000,000 | 104,243 | 20 | Zero heap allocation |

