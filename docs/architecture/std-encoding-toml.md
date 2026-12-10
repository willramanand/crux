# std::encoding::toml Design (G2.3)

Scope: `stdlib/std/encoding/toml.cx`, submodules under `stdlib/std/encoding/toml/`, and facade
re-exports in `stdlib/std/encoding.cx`.
Follows `std::encoding::{csv,base32}` and `std::json::typed` idioms (`fails`/`try`, `ref struct`
borrows, `<ref T: Text>` string parameters, `std::io::Write` streaming, `Eq` + `fmt::Describe`
errors, compile-time `meta` + `const for` typed struct codecs, and `Layer: coll`
pay-for-what-you-use with zero OS, network, or crypto linkage).

---

## 1. Module Structure

```
stdlib/std/encoding.cx                  # facade re-exports: TomlDate, TomlTime, TomlDateTime, TomlDocument, TomlTable, TomlValue, TomlOptions, TomlError, TomlErrorKind
stdlib/std/encoding/toml.cx             # std::encoding::toml facade
stdlib/std/encoding/toml/error.cx       # TomlErrorKind, TomlError, TomlOptions (Layer: core)
stdlib/std/encoding/toml/value.cx       # Date, Time, DateTime, ValueKind, Value, TableEntry, Table, TableIter, Document (Layer: coll)
stdlib/std/encoding/toml/parser.cx      # TOML v1.0.0 parser: parse, parse_bytes, parse_with, parse_bytes_with (Layer: coll)
stdlib/std/encoding/toml/writer.cx      # TOML serializer: write_to, table/document formatting (Layer: coll)
stdlib/std/encoding/toml/typed.cx       # meta-driven Decode/Encode, @toml::{Rename, Skip, SkipIfNull, Default, DenyUnknown}, from_str<T>, to_string<T> (Layer: coll)
```

`std::encoding::toml` imports only `std::collection`, `std::fmt`, `std::hash::SipHash13`,
`std::io` (`ByteWriter`, `Error`, `Write`, `WriteRef`, `write_all`), `std::iter::Iterator`,
`std::memory::core`, `std::meta`, `std::ops`, `std::slice`, and `std::string` (`ascii`, `float`,
`utf8`). Notice that temporal values use TOML-native `Date`, `Time`, and `DateTime` value structs
rather than `std::time::system` (`Layer: os`) and `Table` uses `SipHash13` with non-OS per-table
seeds rather than `HashMap.new()` (`crux_rt_os_random`), so executables using `std::encoding::toml`
link zero AWS-LC, TLS, bcrypt, or OS filesystem/socket symbols.

---

## 2. Configuration & Security Bounds (`TomlOptions`)

All parsing entry points enforce explicit trust-boundary limits via `TomlOptions`:

```crux
pub const DEFAULT_MAX_INPUT_BYTES: usize = 16777216;  // 16 MiB
pub const DEFAULT_MAX_DEPTH: u32 = 128;
pub const DEFAULT_MAX_KEYS: usize = 65536;
pub const DEFAULT_MAX_STRING_BYTES: usize = 4194304;  // 4 MiB
pub const DEFAULT_MAX_NUMBER_BYTES: usize = 4096;

pub struct TomlOptions impl ops::Eq {
    /// Maximum nesting depth of tables, dotted keys, arrays, and inline tables (default 128).
    pub max_depth: u32;
    /// Maximum total key-value entries and array elements created in a document (default 65,536).
    pub max_keys: usize;
    /// Maximum input byte length accepted by parse entry points (default 16 MiB).
    pub max_input_bytes: usize;
    /// Maximum decoded byte length of a single key or string value (default 4 MiB).
    pub max_string_bytes: usize;
    /// Maximum raw byte length of a single numeric or temporal literal (default 4096).
    pub max_number_bytes: usize;
}

pub fn TomlOptions.defaults(): Self
```

### Invariants & DoS Defenses

1. **Config validation**: `max_depth == 0`, `max_keys == 0`, `max_input_bytes == 0`,
   `max_string_bytes == 0`, or `max_number_bytes == 0` fails immediately with
   `TomlErrorKind.invalid_config`.
2. **Input & allocation bounds**: `max_input_bytes` is checked before scanning; `max_string_bytes`
   is enforced while accumulating basic/literal/multiline strings and keys; `max_number_bytes`
   rejects pathological numeric literals before stack scratch buffering.
3. **Nesting & element bounds**: `max_depth` bounds total structural depth across dotted keys,
   table headers, arrays, and inline tables (eliminating stack overflow on `[ [ [ ... ] ] ]` or
   `{ a = { b = ... } }`); `max_keys` bounds total entries and array items across the document
   (defeating key/element-flood memory exhaustion).
4. **No OOB indexing & strict UTF-8**: Every byte read uses explicit bounds checks; input is
   validated as well-formed UTF-8 (BOM rejected per TOML v1.0.0 grammar) and `\uXXXX` /
   `\UXXXXXXXX` escapes validate non-surrogate Unicode scalar values `<= 0x10FFFF`.
5. **Deterministic lookup without HashDoS**: `Table` stores entries contiguously in
   `ArrayList<TableEntry>` (preserving insertion order) and builds an open-addressed `SipHash13`
   index when `len > 8` using a per-table seed mixed from input/entry state, avoiding O(N^2) lookup
   on large tables with zero OS RNG calls.

---

## 3. Error Model (`TomlError` & `TomlErrorKind`)

Every parse, serialization, and typed decode/encode failure returns `TomlError` with location and
classification context:

```crux
pub enum TomlErrorKind impl ops::Eq, fmt::Describe {
    io_error,
    invalid_config,
    invalid_utf8,
    unexpected_end,
    unexpected_byte,
    invalid_key,
    invalid_string,
    invalid_escape,
    invalid_unicode_scalar,
    invalid_number,
    number_out_of_range,
    invalid_datetime,
    duplicate_key,
    table_redefined,
    inline_table_immutable,
    dotted_key_conflict,
    expected_newline,
    too_deep,
    too_many_keys,
    input_too_large,
    string_too_long,
    out_of_memory,
    missing_field,
    unknown_field,
    type_mismatch,
}

pub struct TomlError impl ops::Eq, fmt::Describe {
    pub kind: TomlErrorKind;
    pub line: u64;        // 1-based physical line number (0 if pre-parse/N/A)
    pub column: u64;      // 1-based byte column on `line` (0 if N/A)
    pub offset: usize;    // 0-based byte offset in source (0 if N/A)
    pub io: io::Error?;   // underlying std::io::Error when kind == .io_error
}
```

---

## 4. TOML v1.0.0 Data Model & Parser Semantics

### 4.1 Value Representation

```crux
pub struct Date impl ops::Eq, ops::Order { pub year: i32; pub month: u8; pub day: u8; }
pub struct Time impl ops::Eq, ops::Order { pub hour: u8; pub minute: u8; pub second: u8; pub nanosecond: u32; }
pub struct DateTime impl ops::Eq {
    pub date: Date;
    pub time: Time;
    /// East of UTC in minutes (-1439..=1439), or `null` for TOML local date-time.
    pub offset_minutes: i16?;
}

pub enum ValueKind impl ops::Eq {
    string, integer, float, boolean,
    offset_datetime, local_datetime, local_date, local_time,
    array, table,
}

pub enum Value impl ops::Eq {
    string { pub value: String },
    integer { pub value: i64 },
    float { pub value: f64 },
    boolean { pub value: bool },
    offset_datetime { pub value: DateTime },
    local_datetime { pub value: DateTime },
    local_date { pub value: Date },
    local_time { pub value: Time },
    array { pub items: ArrayList<Value> },
    table { pub entries: Table },
}
```

`Document` owns the root `Table` and exposes `root()`, `root_mut()`, `get(key)`, `get_path("a.b.c")`,
`to_string()`, and `write_to(out)`.

### 4.2 TOML v1.0.0 Grammar & Structural Rules

1. **Comments & whitespace**: `ws` accepts only `' '` (`0x20`) and `'\t'` (`0x09`). Comments begin
   with `#` and run until `\n` or `\r\n`, rejecting non-tab ASCII control chars (`0x00..0x08`,
   `0x0A..0x1F`, `0x7F`). Bare `\r` not followed by `\n` is rejected everywhere.
2. **Keys**: Bare keys (`[A-Za-z0-9_-]+`), basic quoted keys (`"..."`), literal quoted keys
   (`'...'`), and dotted chains (`k1.k2.k3`) with optional horizontal `ws` around `.`. Multiline
   strings are forbidden in keys.
3. **Strings**:
   - Basic (`"..."`): single-line, escapes `\b`, `\t`, `\n`, `\f`, `\r`, `\"`, `\\`, `\uXXXX`,
     `\UXXXXXXXX`.
   - Multiline basic (`"""..."""`): trims one immediate opening newline (`\n` or `\r\n`), normalizes
     internal `\r\n` to `\n`, handles line-ending backslash (`\<ws/newline>*`), allows up to 2
     consecutive `"` internally and up to 2 extra `"` immediately before closing `"""`.
   - Literal (`'...'`): single-line, no escapes, forbids control characters other than `\t`.
   - Multiline literal (`'''...'''`): trims one immediate opening newline, normalizes `\r\n` to
     `\n`, no escapes, allows up to 2 extra `'` before closing `'''`.
4. **Numbers & booleans**:
   - Signed 64-bit decimal integers (no leading zeros except `0`/`+0`/`-0`), plus unsigned-syntax
     `0x` (hex), `0o` (octal), `0b` (binary) up to `i64::MAX`. Single `_` separators strictly
     between digits.
   - IEEE 754 `f64` floats with integer/fraction/exponent rules (digits required on both sides of
     `.`, no leading zero in integer part) plus lowercase `inf`, `+inf`, `-inf`, `nan`, `+nan`,
     `-nan`.
   - Strict lowercase `true` and `false`.
5. **Temporal types**:
   - RFC 3339 offset date-time (`YYYY-MM-DD[T|t| ]HH:MM:SS[.frac](Z|z|[+-]HH:MM)`), local
     date-time (without offset), local date (`YYYY-MM-DD`), and local time (`HH:MM:SS[.frac]`)
     with full calendar leap-year and day-of-month validation (`00..=59` seconds, `00..=23` hours).
6. **Arrays & inline tables**:
   - Arrays allow multiline layout, comments, trailing commas, and heterogeneous elements.
   - Inline tables `{ k = v, ... }` follow TOML v1.0.0 strictly: single-line between `{` and `}`
     (newlines allowed only inside nested multiline strings or nested arrays, trailing comma
     forbidden), supporting dotted keys within the inline table, and sealed as immutable once `}`
     closes.
7. **Tables, dotted keys, and arrays of tables**:
   Each `Table` tracks its origin (`root`, `explicit`, `implicit`, `dotted`, `inline`) and each
   `TableEntry` tracks whether an array was created by `[[array_of_tables]]`:
   - Duplicate keys in the same table fail with `duplicate_key`.
   - Reopening an `explicit` table `[a]` fails with `table_redefined`.
   - Opening a super-table `[a]` after `[a.b]` created `a` as `implicit` succeeds and promotes `a`
     to `explicit` (unless `a` was touched by dotted keys).
   - Extending a `dotted`-created table via `[a]` fails with `dotted_key_conflict`; extending an
     `explicit` table via dotted keys from a parent scope fails with `dotted_key_conflict`.
   - Extending or reopening an `inline` table fails with `inline_table_immutable`.
   - `[[a]]` creates or appends to an AoT entry (rejecting non-AoT arrays or tables with
     `table_redefined`); subsequent `[a.sub]` targets the most recently appended element of `a`.

---

## 5. Serializer (`to_string`, `write_to`)

```crux
pub fn write_to<ref W: Write>(doc: &Document, out: &mut W) fails TomlError
pub fn encode_to<T: Encode, ref W: Write>(value: &T, out: &mut W) fails TomlError
pub fn to_string<T: Encode>(value: &T): String fails TomlError
```

`Document` and `Table` also expose `.write_to(&mut out)` and `.to_string()`, and implement
`Encode` so `toml::to_string(&doc)`, `toml::to_string(&table)`, and `toml::to_string(&my_struct)`
share one uniform API.

### Serialization Rules

1. **Key-ordering invariant**: Within every table, Pass 1 emits all scalar values, inline tables (if
   not section-emitted), empty arrays, and non-table/mixed arrays *before* Pass 2 emits `[subtable]`
   and `[[array_of_tables]]` sections, guaranteeing that subsequent keys are never accidentally
   scoped under an earlier `[table]` header.
2. **Minimal valid key quoting**: Keys matching `[A-Za-z0-9_-]+` (non-empty) emit bare; all others
   emit as escaped basic quoted keys.
3. **Strings & numbers**: Control characters (`\b`, `\t`, `\n`, `\f`, `\r`, and `< 0x20` / `0x7F`),
   `"`, and `\` are escaped cleanly in `"..."`; `inf`, `-inf`, and `nan` emit as lowercase TOML
   float tokens; finite floats emit shortest round-trip notation via `std::string::float::format_f64`
   (ensuring `.0` or exponent so floats never deserialize back as integers!).

---

## 6. Typed `meta` Decode / Encode

Matches `std::json::typed` and `std::encoding::csv` idioms (`static_assert(!meta::has_hidden<Self>())`,
`const for` over `meta::fields<Self>()`, `FieldMask` + `memory::Uninit<Self>` initialization with
partial-field drop cleanup on error):

### 6.1 Annotations

```crux
@meta::annotation("field", "variant")
pub ref struct Rename { pub name: StringView; } // wire key override (defaults to field name)

@meta::annotation("field")
pub struct Skip {}                              // omit on encode; populate via Default on decode

@meta::annotation("field")
pub struct SkipIfNull {}                        // omit on encode when absent (implicit for Option<T>)

@meta::annotation("field")
pub struct Default {}                           // populate via Default when key is absent on decode

@meta::annotation("struct")
pub struct DenyUnknown {}                       // reject unknown keys on struct decode
```

### 6.2 Interfaces, Built-in Conformances, and Top-Level Helpers

- `Decode` / `Encode` implemented for: `bool`, `i8`, `i16`, `i32`, `i64`, `isize`, `u8`, `u16`,
  `u32`, `u64`, `usize`, `f32`, `f64`, `String`, `Date`, `Time`, `DateTime`, `Value`, `Table`,
  `Option<T>`, `ArrayList<T>`, `hash_map::Map<K, V>` (`K: Hash + Eq + TomlKey`), and
  `ordered_map::OrderedMap<K, V>` (`K: Eq + Order + TomlKey`).
- `Option<T>`: absent key decodes to `null`; `null` is omitted from serialized tables since TOML has
  no `null` literal.
- Unsigned integer encode (`u64`/`usize`) rejects values `> i64::MAX` with `number_out_of_range`.

```crux
pub fn from_str<T: Decode>(src: StringView): T fails TomlError
pub fn from_str_with<T: Decode>(src: StringView, options: &TomlOptions): T fails TomlError
pub fn from_bytes<T: Decode>(bytes: Slice<u8>, options: &TomlOptions): T fails TomlError
pub fn from_value<T: Decode>(val: &Value): T fails TomlError
pub fn from_table<T: Decode>(table: &Table): T fails TomlError
pub fn to_string<T: Encode>(value: &T): String fails TomlError
pub fn encode_to<T: Encode, ref W: Write>(value: &T, out: &mut W) fails TomlError
```

---

## 7. Easy Default Path

```crux
import std::encoding::toml;

struct Package impl toml::Decode, toml::Encode {
    pub name: String;
    pub version: String;
    pub edition: String?;
}

struct Manifest impl toml::Decode, toml::Encode {
    pub package: Package;
}

// 1-line typed decode & encode (clynx.toml-style manifest)
let manifest = try toml::from_str<Manifest>("[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
let text     = try toml::to_string(&manifest);

// Untyped DOM lookup
let doc = try toml::parse("[server]\nhost = \"127.0.0.1\"\nport = 8080\n");
let port = doc.get_path("server.port");
```

---

## 8. Cross-Platform & Benchmark Targets

- **Cross-platform**: Pure Clynx code in `Layer: core`/`coll`; identical behavior on Windows and
  Linux over UTF-8 inputs with `\n` or `\r\n` line endings.
- **Benchmark results** (Release `--release --opt-level=2` using `std::time::Instant` on Windows x64,
  300 iterations over a 34,465-byte multi-section manifest with 400 `[[targets]]` tables, 9.86 MiB total):

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `toml::parse` (full DOM `Table` + `String` allocation, 9.86 MiB total) | >= 25 MiB/s | **29.4 MiB/s** (9.86 MiB in 335 ms) |
| `toml::to_string(&doc)` (DOM serialization -> `ByteWriter`, 9.86 MiB total) | >= 120 MiB/s | **214.4 MiB/s** (9.86 MiB in 46 ms) |
| `toml::from_str<T>` (typed `meta` struct manifest decode, 9.86 MiB total) | >= 25 MiB/s | **28.7 MiB/s** (9.86 MiB in 343 ms) |
