# std::encoding G2.4 Design: Base32, PEM, and HTML/XML Escape Primitives

Scope: `stdlib/std/encoding.cx` and leaves `stdlib/std/encoding/{base32,pem,escape}.cx`.
Follows the existing `std::encoding::{base64,hex}` idioms (`fails`/`try`, `ref struct` borrows,
`<ref T: Text>` string parameters, `SliceMut<u8>` buffer forms, `std::io::Write` streaming,
`Eq` + `fmt::Describe` errors, and pay-for-what-you-use `Layer: core`/`coll` dependencies with
zero OS or vendor C linkage).

## 1. Module Structure

```
stdlib/std/encoding.cx          # facade: keeps base64 top-level re-exports + re-exports Error/Block types & escape helpers
stdlib/std/encoding/base64.cx   # existing RFC 4648 Base64 / Base64URL
stdlib/std/encoding/hex.cx      # existing RFC 4648 Base16
stdlib/std/encoding/base32.cx   # NEW: RFC 4648 Base32 / Base32hex
stdlib/std/encoding/pem.cx      # NEW: RFC 7468 PEM parser / iterator / encoder
stdlib/std/encoding/escape.cx   # NEW: HTML / XML escape & unescape primitives
```

### Why `std::encoding::escape` instead of `std::encoding::html` / `std::encoding::xml`

1. **Disjointness with G2.2 (`std::encoding::xml`)**: Roadmap G2.2 introduces a full streaming
   XML pull reader and writer under `std::encoding::xml`. Putting shared escaping primitives in
   `std::encoding::escape` avoids namespace and file collisions now and lets `std::encoding::xml`
   re-export or call `escape::*` directly without duplicating code.
2. **Shared fast-path engine**: HTML and XML escaping scan for the same 5 ASCII special bytes
   (`&`, `<`, `>`, `"`, `'`), differing only in whether `'` encodes as `&#39;` (HTML-4/5 and
   XML-1.0 compatible) or `&apos;` (XML-1.0 canonical) and whether quotes are escaped (attribute
   mode vs text mode).
3. **Clean facade**: `std::encoding` can re-export `EscapeError`, `escape_text`, `escape_attr`,
   `write_escaped_text`, and `write_escaped_attr` with no naming collisions against `base64::encode`
   or `hex::encode`.

---

## 2. `std::encoding::base32` (RFC 4648 §6 & §7)

### 2.1 Alphabets & Strictness

- **Standard Base32 (RFC 4648 §6)**: `ABCDEFGHIJKLMNOPQRSTUVWXYZ234567` (padding `=`).
- **Extended Hex Base32 (RFC 4648 §7)**: `0123456789ABCDEFGHIJKLMNOPQRSTUV` (padding `=`).
- **Strict canonical decoding**:
  - Uppercase alphabet only (`A-Z2-7` or `0-9A-V`); lowercase or whitespace bytes fail with
    `Base32Error.invalid_byte` (callers normalizing human-entered codes can call `.to_ascii_uppercase()`).
  - Padding rules (RFC 4648 §3.2):
    - Padded mode (`decode`, `decode_hex`, `decode_to`, `decode_hex_to`): input length must be a
      multiple of 8 (`invalid_length` otherwise). Padding `=` may appear only in the final 8-byte
      quantum, and only in valid counts `0`, `1` (`xxxxxxx=`), `3` (`xxxxx===`), `4` (`xxxx====`),
      or `6` (`xx======`). Any `=` in earlier quanta, invalid counts (`2`, `5`, `7`, `8`), or
      non-`=` after `=` fails with `Base32Error.invalid_padding`.
    - Unpadded mode (`decode_nopad`, `decode_hex_nopad`, `decode_nopad_to`, `decode_hex_nopad_to`):
      remainder `n % 8` must be `0`, `2`, `4`, `5`, or `7`. Remainder `1`, `3`, or `6` fails with
      `Base32Error.invalid_length`. Any `=` byte fails with `Base32Error.invalid_padding`.
  - Canonical trailing-bit check (RFC 4648 §3.5): unused low bits in the last data character of a
    partial quantum must be zero, otherwise `Base32Error.non_canonical`:
    - 2 data chars (1 byte, 10 bits): `(v1 & 0x03) == 0`
    - 4 data chars (2 bytes, 20 bits): `(v3 & 0x0F) == 0`
    - 5 data chars (3 bytes, 25 bits): `(v4 & 0x01) == 0`
    - 7 data chars (4 bytes, 35 bits): `(v6 & 0x07) == 0`

### 2.2 Public API

```crux
pub enum Base32Error impl Eq, fmt::Describe {
    invalid_length,
    invalid_byte,
    invalid_padding,
    non_canonical,
    buffer_too_small,
}

// Length helpers (null on usize overflow)
pub fn encoded_len(src_len: usize, padded: bool): usize?
pub fn decoded_max_len(src_len: usize): usize

// Allocating String / ArrayList<u8> forms (matching base64.cx)
pub fn encode(src: Slice<u8>): String
pub fn encode_nopad(src: Slice<u8>): String
pub fn encode_hex(src: Slice<u8>): String
pub fn encode_hex_nopad(src: Slice<u8>): String

pub fn decode<ref T: Text>(src: T): ArrayList<u8> fails Base32Error
pub fn decode_nopad<ref T: Text>(src: T): ArrayList<u8> fails Base32Error
pub fn decode_hex<ref T: Text>(src: T): ArrayList<u8> fails Base32Error
pub fn decode_hex_nopad<ref T: Text>(src: T): ArrayList<u8> fails Base32Error

// Zero-alloc buffer forms (matching hex.cx)
pub fn encode_to(src: Slice<u8>, dst: SliceMut<u8>): usize fails Base32Error
pub fn encode_nopad_to(src: Slice<u8>, dst: SliceMut<u8>): usize fails Base32Error
pub fn encode_hex_to(src: Slice<u8>, dst: SliceMut<u8>): usize fails Base32Error
pub fn encode_hex_nopad_to(src: Slice<u8>, dst: SliceMut<u8>): usize fails Base32Error

pub fn decode_to<ref T: Text>(src: T, dst: SliceMut<u8>): usize fails Base32Error
pub fn decode_nopad_to<ref T: Text>(src: T, dst: SliceMut<u8>): usize fails Base32Error
pub fn decode_hex_to<ref T: Text>(src: T, dst: SliceMut<u8>): usize fails Base32Error
pub fn decode_hex_nopad_to<ref T: Text>(src: T, dst: SliceMut<u8>): usize fails Base32Error

// Zero-alloc streaming onto std::io::Write (batches 640-byte chunks -> 1024-byte stack buffer)
pub fn write_to<ref W: Write>(w: &mut W, src: Slice<u8>) fails io::Error
pub fn write_nopad_to<ref W: Write>(w: &mut W, src: Slice<u8>) fails io::Error
pub fn write_hex_to<ref W: Write>(w: &mut W, src: Slice<u8>) fails io::Error
pub fn write_hex_nopad_to<ref W: Write>(w: &mut W, src: Slice<u8>) fails io::Error
```

### 2.3 Overflow & Memory Safety

- `encoded_len(src_len, padded)` computes `full = src_len / 5`, `rem = src_len % 5` and checks
  `full > (usize::MAX - tail) / 8` before multiplying, returning `null` on overflow (`encode_to`
  maps `null` to `Base32Error.buffer_too_small`, matching `hex::encode_to`).
- Decoding uses a constant 256-entry lookup table (`0xFF` sentinel for invalid bytes) so digit
  decoding is branch-minimal and O(1).

---

## 3. `std::encoding::pem` (RFC 7468)

### 3.1 Grammar & Scope

Supports RFC 7468 textual encodings (`-----BEGIN <LABEL>-----` ... `-----END <LABEL>-----`) with
either LF (`\n`) or CRLF (`\r\n`) line endings:
- Explanatory text outside encapsulation boundaries is skipped per RFC 7468 §2.
- Legacy RFC 1421 pre-encapsulation headers (`Proc-Type:`, `DEK-Info:`) are outside RFC 7468 and
  are rejected as `PemError.invalid_base64` (since `:` is not in the Base64 alphabet).
- Inside a block body, ASCII whitespace (`' '`, `'\t'`, `'\r'`, `'\n'`, `'\x0B'`, `'\x0C'`) is
  stripped per RFC 7468 lax base64 rules, and the compacted base64 stream is decoded with strict
  RFC 4648 validation (standard alphabet, length divisible by 4, valid trailing padding, canonical
  zero trailing bits).

### 3.2 Security & DoS Bounds

All parsing entry points enforce explicit bounds via `Limits`:

| Bound | Default | Rationale |
| --- | --- | --- |
| `max_input_bytes` | `4 * 1024 * 1024` (4 MiB) | Prevents multi-hundred-MB text scans / OOM |
| `max_block_bytes` | `1 * 1024 * 1024` (1 MiB) | Caps single-block base64 buffer allocation |
| `max_label_len` | `128` bytes | Caps label string allocation and header scan |
| `max_blocks` | `1024` blocks | Caps `parse_all` / `PemIter` against empty-block floods |

Additional invariants:
- **Valid label charset**: `[A-Z0-9 -]` only (RFC 7468 §2), non-empty (`1..=max_label_len`),
  first and last byte in `[A-Z0-9]`, and no adjacent separator characters (`--`, `  `, `- `, ` -`).
  This prevents ambiguity with the surrounding `-----` delimiters and rejects control characters,
  lowercase letters, or injection characters.
- **Boundary rules**:
  - Lines starting at column 0 with `"-----BEGIN "` must close with `"-----"` followed only by
    optional horizontal whitespace (`' '` / `'\t'`) up to EOL; malformed boundaries fail with
    `PemError.invalid_label`.
  - A `"-----BEGIN "` line encountered while already inside a block fails with `PemError.nested_begin`.
  - Reaching EOF before a matching `"-----END "` fails with `PemError.truncated_block`.
  - A `"-----END "` line whose label differs from the opening BEGIN label fails with
    `PemError.label_mismatch`.
  - A `"-----END "` line outside any open block fails with `PemError.unexpected_end`.
- **Integer overflow**: Input length, block byte span, and decoded reserve estimates (`(b64_len / 4) * 3`)
  use division-first / subtraction-safe checks (`max_input_bytes`, `max_block_bytes`) so no
  `usize` addition or multiplication can wrap.

### 3.3 Public API

```crux
pub const DEFAULT_MAX_INPUT_BYTES: usize = 4194304;
pub const DEFAULT_MAX_BLOCK_BYTES: usize = 1048576;
pub const DEFAULT_MAX_LABEL_LEN: usize = 128;
pub const DEFAULT_MAX_BLOCKS: usize = 1024;

pub struct Limits {
    pub max_input_bytes: usize;
    pub max_block_bytes: usize;
    pub max_label_len: usize;
    pub max_blocks: usize;
}
pub fn Limits.defaults(): Self

pub enum PemError impl Eq, fmt::Describe {
    input_too_large,
    block_too_large,
    too_many_blocks,
    no_block,
    invalid_label,
    nested_begin,
    label_mismatch,
    truncated_block,
    unexpected_end,
    invalid_base64,
    alloc_failed,
}

pub struct PemBlock impl Eq {
    pub label: String;
    pub data: ArrayList<u8>;
}

pub ref struct PemIter { ... }
pub fn PemIter.next(self: &mut Self): PemBlock? fails PemError
pub fn PemIter.bytes_consumed(self: &Self): usize
pub fn PemIter.remaining(self: &Self): StringView from self

pub fn iter(src: StringView): PemIter fails PemError from src
pub fn iter_with_limits(src: StringView, limits: Limits): PemIter fails PemError from src
pub fn parse<ref T: Text>(src: T): PemBlock fails PemError
pub fn parse_with_limits<ref T: Text>(src: T, limits: Limits): PemBlock fails PemError
pub fn parse_all<ref T: Text>(src: T): ArrayList<PemBlock> fails PemError
pub fn parse_all_with_limits<ref T: Text>(src: T, limits: Limits): ArrayList<PemBlock> fails PemError

// Encodes with validated RFC 7468 label, 64-char base64 lines, LF (`\n`) endings.
pub fn encode<ref T: Text>(label: T, data: Slice<u8>): String fails PemError
pub fn write_to<ref T: Text>(w: &mut Write, label: T, data: Slice<u8>) fails PemWriteError
```

Note on `write_to`: wraps `PemError` (`label` validation) or `io::Error` (`sink`) cleanly in
`PemWriteError`, and encodes 48 raw bytes -> 64 base64 chars per line directly into a small
stack buffer (`u8[65]`) with zero heap allocation.

---

## 4. `std::encoding::escape` (HTML / XML Escape Primitives)

### 4.1 Escaping Modes

| Function | Escaped bytes | Replacement | Intended context |
| --- | --- | --- | --- |
| `escape_text` / `write_escaped_text` | `&`, `<`, `>` | `&amp;`, `&lt;`, `&gt;` | HTML/XML element text nodes |
| `escape_attr` / `write_escaped_attr` | `&`, `<`, `>`, `"`, `'` | `&amp;`, `&lt;`, `&gt;`, `&quot;`, `&#39;` | HTML quoted attributes (and safe in XML) |
| `escape_xml_attr` / `write_escaped_xml_attr` | `&`, `<`, `>`, `"`, `'` | `&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;` | Canonical XML 1.0 quoted attributes |

### 4.2 Zero-Allocation Hot Path

`write_escaped_text`, `write_escaped_attr`, and `write_escaped_xml_attr` write directly to any
`w: &mut std::io::Write` (including `fmt::Buffer`, `io::ByteWriter`, `io::BufWriter`, sockets, files;
taking `&mut Write` via `WriteRef` matches `io::write_str` / `json::encode_to` and allows
borrowing `ref struct` sinks like `fmt::Buffer` alongside `<ref T: Text>` sources):
- Scans input bytes for the first escapable byte (`&`, `<`, `>`, or quotes).
- **Zero-escape fast path**: if no escapable byte is present, issues a single `io::write_all(w, bytes)`
  call with zero allocations and zero intermediate copies.
- **Chunked span copy**: when escapable bytes exist, flushes each contiguous safe slice
  `bytes[run_start..i]` with one `write_all` call followed by the static entity slice.
- `escape_text_to`, `escape_attr_to`, and `escape_xml_attr_to` write into a caller-provided
  `SliceMut<u8>` with zero heap allocation, failing `EscapeError.buffer_too_small` if insufficient.
- Allocating `escape_text`, `escape_attr`, and `escape_xml_attr` pre-reserve `src.byte_len()` in
  `ArrayList<u8>` and copy safe spans via `extend_from_slice` (one allocation for clean strings).

### 4.3 `unescape` & Security Bounds

```crux
pub enum EscapeError impl Eq, fmt::Describe {
    buffer_too_small,
    invalid_entity,
    invalid_codepoint,
    io { pub error: io::Error },
}

pub fn unescape<ref T: Text>(src: T): String fails EscapeError
pub fn write_unescaped<ref T: Text>(w: &mut Write, src: T) fails EscapeError
```

Security invariants for `unescape` / `write_unescaped`:
1. **Single-pass, non-recursive**: entity replacements are emitted directly to the output and never
   re-scanned (`&amp;lt;` -> `&lt;`, never `<`). Output byte length is always `<= src.byte_len()`,
   preventing expansion / Billion Laughs amplification.
2. **Scoped entity set**: supports the 5 XML 1.0 predefined entities (`&amp;`, `&lt;`, `&gt;`,
   `&quot;`, `&apos;`) plus decimal (`&#D;`) and hexadecimal (`&#xH;` / `&#XH;`) numeric character
   references. Arbitrary HTML5 named entities (2,200+ names) are intentionally out of scope for
   `std` and fail `EscapeError.invalid_entity`.
3. **O(1) bounded lookahead**: an `&` token scans at most `MAX_ENTITY_LEN = 12` bytes (`&#x10FFFF;`
   is 10 bytes) for `;`, preventing O(N^2) scanning on malformed inputs with many `&` characters.
4. **Scalar & NUL validation**: numeric references must parse within `1..=0x10FFFF` and exclude
   UTF-16 surrogates (`0xD800..=0xDFFF`). `&#0;` / `&#x0;`, empty digits, overflow, or invalid
   digits fail `EscapeError.invalid_codepoint`.

---

## 5. Pay-for-What-You-Use & Layering

- `base32.cx`, `pem.cx`, and `escape.cx` import only `std::collection::ArrayList`, `std::fmt`,
  `std::io` (`stream` / `error`), `std::ops`, `std::string`, and `std::encoding::base64`.
- None of them import `std::crypto`, `std::sys::vendor::awslc`, or OS networking/filesystem modules.
- Executables importing `std::encoding::{base32, pem, escape}` link zero AWS-LC / OpenSSL symbols.

---

## 6. Benchmark Plan & Throughput Targets

Microbenchmarks run in Release mode (`--release --opt-level=2`) over in-memory buffers
(`bench_g24.cx` using `std::time::Instant` on Windows x64):

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `base32::encode_to` (64 KiB raw -> buf, 2000 iters) | >= 400 MiB/s | **907.2 MiB/s** (137 ms / 125 MiB) |
| `base32::decode_to` (105 KiB b32 -> buf, 2000 iters) | >= 300 MiB/s | **947.1 MiB/s** (211 ms / 200 MiB) |
| `pem::encode` (3 KiB DER -> PEM, 10000 iters) | >= 300 MiB/s | **511.0 MiB/s** (57 ms / 29.3 MiB) |
| `pem::parse` (4.2 KiB PEM -> block, 10000 iters) | >= 150 MiB/s | **236.0 MiB/s** (170 ms / 40.2 MiB) |
| `escape::write_escaped_text` (64 KiB clean -> `ByteWriter`, 4000 iters) | >= 2,000 MiB/s | **1,952.3 MiB/s** (128 ms / 250 MiB) |
| `escape::write_escaped_attr` (64 KiB ~10% special -> `ByteWriter`, 4000 iters) | >= 500 MiB/s | **535.5 MiB/s** (466 ms / 250 MiB) |
| `escape::unescape` (85 KiB ~10% entities -> `String`, 4000 iters) | >= 400 MiB/s | **945.7 MiB/s** (370 ms / 350 MiB) |
