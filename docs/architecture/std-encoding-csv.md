# std::encoding::csv Design (G2.1)

Scope: `stdlib/std/encoding/csv.cx` and facade re-exports in `stdlib/std/encoding.cx`.
Follows `std::encoding` and `std::json::typed` idioms (`fails`/`try`, `ref struct` borrows,
`<ref T: Text>` parameters, `std::io::{Read, Write}` streaming, `Eq` + `fmt::Describe` errors,
compile-time `meta` + `const for` typed row codecs, and `Layer: coll` pay-for-what-you-use with
zero OS/net/crypto linkage).

---

## 1. Module Structure

```
stdlib/std/encoding.cx       # facade re-exports: CsvConfig, CsvError, CsvErrorKind, CsvRecord, CsvReader, CsvWriter
stdlib/std/encoding/csv.cx   # RFC 4180 streaming Reader/Writer, Record, CsvConfig, CsvError, typed meta Decode/Encode
```

`std::encoding::csv` imports only `std::collection::ArrayList`, `std::fmt`, `std::io`,
`std::memory::core`, `std::meta`, `std::ops`, `std::slice`, and `std::string` (`float`, `utf8`).
Executables using `std::encoding::csv` link zero AWS-LC, TLS, or OS filesystem/socket symbols.

---

## 2. Configuration & Security Bounds (`CsvConfig`)

All parsing and serialization behavior is governed by `CsvConfig`:

```crux
pub const DEFAULT_MAX_FIELD_BYTES: usize = 1048576;   // 1 MiB
pub const DEFAULT_MAX_RECORD_BYTES: usize = 4194304;  // 4 MiB
pub const DEFAULT_MAX_FIELDS: usize = 4096;

pub struct CsvConfig {
    pub delimiter: u8;          // field separator byte (default b',')
    pub quote: u8;              // quote byte (default b'"')
    pub has_headers: bool;      // true: row 1 is header row (default true)
    pub flexible_fields: bool;  // false: enforce consistent column count across rows (default false)
    pub crlf: bool;             // true: Writer emits "\r\n" per RFC 4180 (default true; false emits "\n")
    pub max_field_bytes: usize; // max decoded bytes in a single field
    pub max_record_bytes: usize;// max raw input bytes consumed by a single record
    pub max_fields: usize;      // max fields per record
}

pub fn CsvConfig.defaults(): Self
pub fn CsvConfig.no_headers(): Self
pub fn CsvConfig.tsv(): Self
```

### Invariants & DoS Defenses

1. **Config validation**: `Reader.with_config` and `Writer.with_config` reject invalid configs
   (`delimiter == quote`, either byte is `\r` or `\n`, or any `max_* == 0`) with
   `CsvErrorKind.invalid_config`.
2. **Bounded memory**: `max_field_bytes` is checked before appending to a field; `max_record_bytes`
   tracks raw input bytes consumed for the current record (defeating both huge unescaped payloads
   and `""""...` / delimiter-only expansion); `max_fields` caps columns per record before pushing.
3. **Uniform column count**: when `flexible_fields == false` (default), the first record (header
   when `has_headers == true`, else row 1) fixes `expected_fields`; any subsequent record with a
   different count fails with `CsvErrorKind.field_count_mismatch`.

---

## 3. Error Model (`CsvError` & `CsvErrorKind`)

Every reader, writer, and typed row error carries structural location context:

```crux
pub enum CsvErrorKind impl ops::Eq, fmt::Describe {
    io_error,
    invalid_config,
    unterminated_quote,
    unexpected_quote,
    bare_carriage_return,
    field_count_mismatch,
    field_too_large,
    record_too_large,
    too_many_fields,
    invalid_utf8,
    out_of_memory,
    missing_header,
    missing_field,
    unknown_field,
    duplicate_header,
    type_mismatch,
    number_out_of_range,
}

pub struct CsvError impl fmt::Describe, ops::Eq {
    pub kind: CsvErrorKind;
    pub line: u64;        // 1-based physical line number (0 for pre-read config errors)
    pub column: u64;      // 1-based byte column on `line` (0 if N/A)
    pub record: u64;      // 1-based logical record index (0 if before first record)
    pub field: usize;     // 0-based field index within the record
    pub io: io::Error?;   // underlying io::Error when kind == .io_error
}
```

---

## 4. `Record` & Streaming `Reader<ref R: io::Read>`

### 4.1 `Record` Layout

`Record` stores all decoded field bytes contiguously in one `buf: ArrayList<u8>` (validated UTF-8)
with end offsets in `ends: ArrayList<usize>`. Accessing field `i` (`rec.get(i): StringView?`) or
iterating fields (`rec.fields()`) is zero-copy. Reusing a single `Record` across `read_record`
calls amortizes heap allocations to zero in steady state.

### 4.2 Streaming `Reader<ref R: io::Read>`

Using `ref R: io::Read` allows `Reader` to wrap both owned streams (`fs::File`, `io::BufReader`)
and borrowed `ref struct` readers (`io::SliceReader`, `io::ReadRef`):

```crux
pub ref struct Reader<ref R: io::Read> { ... }

pub fn Reader.new(inner: R): Self from inner
pub fn Reader.with_config(inner: R, config: CsvConfig): Self fails CsvError from inner
pub fn Reader.from_str(src: StringView): Reader<io::SliceReader> from src
pub fn Reader.from_bytes(bytes: Slice<u8>): Reader<io::SliceReader> from bytes
pub fn Reader.from_str_with(src: StringView, config: CsvConfig): Reader<io::SliceReader> fails CsvError from src
pub fn Reader.from_bytes_with(bytes: Slice<u8>, config: CsvConfig): Reader<io::SliceReader> fails CsvError from bytes

pub fn Reader.headers(self: &mut Self): (&Record)? fails CsvError from self
pub fn Reader.read_record(self: &mut Self, out: &mut Record): bool fails CsvError
pub fn Reader.next(self: &mut Self): Record? fails CsvError
pub fn Reader.decode_row<T: Decode>(self: &mut Self): T? fails CsvError
pub fn Reader.decode_all<T: Decode>(self: &mut Self): ArrayList<T> fails CsvError
```

Convenience helpers:

```crux
pub fn from_str(src: StringView): Reader<io::SliceReader> from src
pub fn from_bytes(bytes: Slice<u8>): Reader<io::SliceReader> from bytes
pub fn from_str_with(src: StringView, config: CsvConfig): Reader<io::SliceReader> fails CsvError from src
pub fn from_bytes_with(bytes: Slice<u8>, config: CsvConfig): Reader<io::SliceReader> fails CsvError from bytes
pub fn parse_all(src: StringView): ArrayList<Record> fails CsvError
pub fn parse_all_with(src: StringView, config: &CsvConfig): ArrayList<Record> fails CsvError
```

Note on `has_headers`:
- When `config.has_headers == true` (the default for `Reader` and `decode<T>`), row 1 is parsed as
  the header record (accessible via `headers()`) and `read_record` / `next` / `decode_row` yield
  data records starting at row 2.
- When `config.has_headers == false`, `headers()` returns `null` and `read_record` / `next` /
  `decode_row` yield all records starting at row 1.
- `parse_all(src)` defaults to `has_headers = false` so untyped callers receive all rows; use
  `parse_all_with(src, &config)` for custom `CsvConfig`.

### 4.3 RFC 4180 Parsing & Chunk Boundary Rules

- **Line terminators**: Accepts both CRLF (`\r\n`) and LF (`\n`) outside quotes; optional trailing
  line terminator at EOF. Bare `\r` outside quotes (not followed by `\n`) fails with
  `CsvErrorKind.bare_carriage_return`.
- **Quoted fields**: Opening `quote` at field start enters quoted mode; `delimiter`, `\r`, `\n`, and
  UTF-8 bytes are preserved literally. Doubled quotes (`""`) unescape to one `quote` byte. A closing
  `quote` must be immediately followed by `delimiter`, `\r\n`, `\n`, or EOF (`unexpected_quote`
  otherwise). Reaching EOF inside quotes fails with `unterminated_quote`.
- **Unquoted fields**: Any `quote` byte inside an unquoted field fails with `unexpected_quote`. Spaces
  are preserved per RFC 4180 §2 rule 4.
- **Arbitrary chunking**: An internal 8 KiB read buffer with `peek_byte`/`next_byte` refill logic
  handles `io::ErrorKind.interrupted` retries and 1-byte `io::Read` chunks identically to full
  buffers (including `\r\n` and `""` split across chunk boundaries). Inside a buffered chunk, an
  unquoted span scanner copies runs up to `{delimiter, quote, '\r', '\n'}` in bulk via
  `try_extend_from_slice`.

---

## 5. Streaming `Writer<ref W: io::Write>` & Helpers

```crux
pub ref struct Writer<ref W: io::Write> { ... }

pub fn Writer.new(inner: W): Self from inner
pub fn Writer.with_config(inner: W, config: CsvConfig): Self fails CsvError from inner
pub fn Writer.write_record(self: &mut Self, fields: Slice<StringView>) fails CsvError
pub fn Writer.write_record_of(self: &mut Self, rec: &Record) fails CsvError
pub fn Writer.write_field<ref T: Text>(self: &mut Self, text: T) fails CsvError
pub fn Writer.write_field_view(self: &mut Self, text: StringView) fails CsvError
pub fn Writer.end_record(self: &mut Self) fails CsvError
pub fn Writer.finish(self: &Self) fails CsvError

pub fn writer_to(out: &mut io::Write): Writer<io::WriteRef> from out
pub fn writer_to_with(out: &mut io::Write, config: CsvConfig): Writer<io::WriteRef> fails CsvError from out
pub fn to_string(records: Slice<Record>): String fails CsvError
pub fn to_string_with(records: Slice<Record>, config: &CsvConfig): String fails CsvError
```

Design notes:
- Formats each complete record into a reusable `row_buf: ArrayList<u8>` and issues one
  `io::write_all` per record at `end_record` / `write_record` (batching fields and avoiding partial
  buffered state across records).
- Minimal RFC 4180 quoting: scans field bytes once; fields free of `{delimiter, quote, '\r', '\n'}`
  are copied verbatim without quotes; fields containing any special byte are wrapped in `quote` with
  internal `quote` bytes doubled.
- Enforces `flexible_fields == false` column count consistency and `max_fields` / `max_field_bytes`
  / `max_record_bytes` symmetry.

---

## 6. Typed Row Decode / Encode via `meta`

Matches `std::json::typed` idioms (`static_assert(!meta::has_hidden<Self>())`, `const for` over
`meta::fields<Self>()`, `FieldMask` + `memory::Uninit<Self>` slot initialization with drop cleanup on
error):

### 6.1 Annotations

```crux
@meta::annotation("field")
pub ref struct Column { pub name: StringView; } // wire column name override (defaults to field name)

@meta::annotation("field")
pub struct Skip {}                              // omit from CSV encode; populate via Default on decode

@meta::annotation("field")
pub struct Default {}                           // populate via Default when header column is absent

@meta::annotation("struct")
pub struct DenyUnknown {}                       // reject unknown header columns (or extra positional cols)
```

### 6.2 Interfaces & Primitives

- **Field codecs** (`DecodeField`, `EncodeField`): implemented for `bool`, `i8`, `i16`, `i32`, `i64`,
  `isize`, `u8`, `u16`, `u32`, `u64`, `usize`, `f32`, `f64`, `std::string::String`, and `Option<T>`.
  - `Option<T>`: decodes empty cell `""` as `null` and non-empty cells via `T.decode_csv_field`;
    encodes `null` as `""`.
  - Integers & floats: parsed strictly via `StringView.parse<T>()` and formatted with
    `fmt` / `std::string::float::format_f{32,64}`. Invalid syntax fails `type_mismatch`; integer
    overflow fails `number_out_of_range`. Non-finite floats fail `type_mismatch` on encode.
  - `bool`: strict `"true"` / `"false"` (fails `type_mismatch` otherwise).
- **Row codecs** (`Decode`, `Encode`): structs declaring `struct Row impl csv::Decode, csv::Encode`
  derive both header-mapped (`has_headers == true`) and positional (`has_headers == false`)
  decode/encode automatically:
  - **Header-mapped mode**: builds a `ColumnMap` once from the header row (mapping each struct field
    to its header column index), rejecting duplicate headers (`duplicate_header`), missing required
    fields (`missing_field`), and unknown columns when `@csv::DenyUnknown` is set (`unknown_field`).
    Data rows index directly into `rec.get(col)` with zero string comparisons per row.
  - **Positional mode**: maps non-`Skip` struct fields in declaration order to columns `0, 1, ...`.

### 6.3 Top-Level Typed Helpers

```crux
pub fn decode<T: Decode>(src: StringView): ArrayList<T> fails CsvError
pub fn decode_with<T: Decode>(src: StringView, config: &CsvConfig): ArrayList<T> fails CsvError
pub fn encode<T: Encode>(rows: Slice<T>): String fails CsvError
pub fn encode_with<T: Encode>(rows: Slice<T>, config: &CsvConfig): String fails CsvError
pub fn encode_to<T: Encode, ref W: io::Write>(w: &mut Writer<W>, rows: Slice<T>) fails CsvError
```

---

## 7. Easy Default Path

```crux
import std::encoding::csv;

struct User impl csv::Decode, csv::Encode {
    pub name: String;
    pub age: i32;
    pub note: String?;
}

// 1-line typed decode & encode (header-mapped RFC 4180)
let users = try csv::decode<User>("name,age,note\r\nAlice,30,hi\r\nBob,25,\r\n");
let text  = try csv::encode(users.as_slice());

// Streaming untyped read (reusable Record, zero steady-state allocations)
var r = csv::from_str("a,b\n1,2\n");
var rec = csv::Record.new();
while (try r.read_record(&mut rec)) {
    // rec.get(0), rec.get(1)
}
```

---

## 8. Cross-Platform & Benchmark Targets

- **Cross-platform**: Pure Clynx code in `Layer: coll`; operates identically on Windows and Linux over
  UTF-8 byte streams with either `\r\n` or `\n` line endings.
- **Benchmark results** (Release `--release --opt-level=2` using `std::time::Instant` on Windows x64,
  200 iterations over 2,000-row / 1,000-row synthetic RFC 4180 payloads):

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `Reader.read_record` (unquoted 10-col short ~5B fields, 21 MiB total, reused `Record`) | >= 150 MiB/s | **177.9 MiB/s** (21 MiB in 122 ms) |
| `Reader.read_record` (quoted 10-col w/ commas & `""` escapes, 25 MiB total) | >= 120 MiB/s | **163.4 MiB/s** (25 MiB in 156 ms) |
| `Writer.write_record` (mixed plain & quoted 10-col rows -> `ByteWriter`, 28 MiB total) | >= 200 MiB/s | **386.7 MiB/s** (28 MiB in 72 ms) |
| `csv::decode<T>` (typed `meta` header-mapped 4-col struct rows, 4 MiB total) | >= 40 MiB/s | **86.9 MiB/s** (4 MiB in 57 ms) |
