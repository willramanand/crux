# std::encoding::xml Design (G2.2)

Scope: `stdlib/std/encoding/xml.cx`, submodules under `stdlib/std/encoding/xml/`, and facade
re-exports in `stdlib/std/encoding.cx`.
Follows `std::encoding::{csv,toml,escape}` and `std::json::reader` idioms (`fails`/`try`,
`ref struct` borrows, `<ref T: Text>` string parameters, `std::io::{Read, Write}` streaming,
`Eq` + `fmt::Describe` errors, and `Layer: coll` pay-for-what-you-use with zero OS, network,
or crypto linkage).

---

## 1. Module Structure

```
stdlib/std/encoding.cx              # facade re-exports: XmlReader, XmlWriter, XmlEvent, XmlEventKind, XmlAttribute, XmlOptions, XmlError, XmlErrorKind
stdlib/std/encoding/xml.cx          # std::encoding::xml facade + convenience helpers (from_str, from_bytes, writer_to, to_string, escape re-exports)
stdlib/std/encoding/xml/error.cx    # XmlOptions, XmlErrorKind, XmlError, default DoS bounds (Layer: core)
stdlib/std/encoding/xml/chars.cx    # XML 1.0 Char, NameStartChar, NameChar, whitespace & UTF-8 validators (Layer: core)
stdlib/std/encoding/xml/event.cx    # EventKind, Attribute, Event (Layer: coll)
stdlib/std/encoding/xml/reader.cx   # Streaming pull Reader<ref R: io::Read> + zero-alloc next_event() + owned next() (Layer: coll)
stdlib/std/encoding/xml/writer.cx   # Streaming Writer<ref W: io::Write> + well-formedness validation + std::encoding::escape reuse (Layer: coll)
```

`std::encoding::xml` imports only `std::collection`, `std::encoding::escape`, `std::fmt`,
`std::hash::SipHash13`, `std::io`, `std::ops`, `std::slice`, and `std::string` (`utf8`, `view::Text`).
Executables using `std::encoding::xml` link zero AWS-LC, TLS, or OS filesystem/socket symbols.

---

## 2. Security & Trust Boundaries (`XmlOptions`)

XML parsers are a classic high-risk attack surface (XXE, SSRF, billion-laughs entity expansion,
deep-recursion stack overflow, attribute/token floods). `std::encoding::xml` is secure by default
with explicit, overflow-safe limits in `XmlOptions`:

```crux
pub const DEFAULT_MAX_DEPTH: u32 = 128;
pub const DEFAULT_MAX_ATTRIBUTES: usize = 256;
pub const DEFAULT_MAX_TOKEN_BYTES: usize = 4194304;  // 4 MiB
pub const DEFAULT_MAX_INPUT_BYTES: usize = 67108864; // 64 MiB
pub const DEFAULT_MAX_NAME_BYTES: usize = 4096;      // 4 KiB

pub struct XmlOptions impl ops::Eq {
    /// Maximum element nesting depth (default 128).
    pub max_depth: u32;
    /// Maximum attributes allowed on a single start element (default 256).
    pub max_attributes: usize;
    /// Maximum decoded byte length of a single text, CDATA, comment, PI data, or attribute value (default 4 MiB).
    pub max_token_bytes: usize;
    /// Maximum total raw input bytes consumed by `Reader` (default 64 MiB).
    pub max_input_bytes: usize;
    /// Maximum byte length of an element, attribute, or PI target name (default 4 KiB).
    pub max_name_bytes: usize;
    /// Permit an empty `<!DOCTYPE RootName>` with no internal subset (`[...]`) and no `SYSTEM`/`PUBLIC` external DTD (default `false`).
    pub allow_empty_doctype: bool;
    /// Skip whitespace-only `text` events inside elements (default `false`).
    pub ignore_whitespace_text: bool;
}

pub fn XmlOptions.defaults(): Self
pub fn XmlOptions.new(): Self
```

### Mandatory Security Invariants

1. **Zero DTD external fetch & zero custom entity expansion**:
   - By default (`allow_empty_doctype: false`), any `<!DOCTYPE` fails immediately with
     `XmlErrorKind.dtd_forbidden`.
   - Even when `allow_empty_doctype: true`, only bare `<!DOCTYPE Name>` is accepted; any
     `SYSTEM`, `PUBLIC`, `[...]` internal subset, `<!ENTITY`, `<!ELEMENT`, `<!ATTLIST`, or
     `<!NOTATION` fails immediately with `XmlErrorKind.dtd_forbidden`.
   - **Zero** file reads, **zero** network/URL fetches, and **zero** custom entity tables exist.
2. **Bounded predefined & numeric entity decoding (zero billion-laughs)**:
   - Only the 5 XML 1.0 predefined entities (`&lt;`, `&gt;`, `&amp;`, `&apos;`, `&quot;`) and
     numeric character references (`&#D;` and lowercase `&#xH;` per XML 1.0 §4.1) are accepted,
     decoded in a single non-recursive pass with a fixed `MAX_ENTITY_SCAN = 32` byte lookahead.
   - Numeric references validate `is_xml_char(cp)`: rejecting `0`, forbidden ASCII control
     characters (`0x01..0x08`, `0x0B`, `0x0C`, `0x0E..0x1F`), UTF-16 surrogates (`0xD800..0xDFFF`),
     non-characters `0xFFFE` / `0xFFFF`, and values `> 0x10FFFF` with `invalid_codepoint`.
   - Unknown or unterminated entities (`&foo;`, `&amp`, `&;`) fail with `invalid_entity`.
3. **DoS & overflow bounds**:
   - `max_depth == 0`, `max_attributes == 0`, `max_token_bytes == 0`, `max_input_bytes == 0`, or
     `max_name_bytes == 0` is rejected with `XmlErrorKind.invalid_config`.
   - `Reader` tracks open elements iteratively in one contiguous `stack_buf: ArrayList<u8>` +
     `stack_ends: ArrayList<usize>` (zero OS stack recursion, bounded by `max_depth`).
   - All byte-budget checks use subtraction (`len > limit - used`) so `usize` addition cannot wrap.
   - Duplicate attribute detection uses an inline check for small counts and switches to a
     deterministic `SipHash13` hash check when an element has `> 16` attributes, preventing
     quadratic $O(A^2)$ DoS when `max_attributes` is configured high.
4. **XML 1.0 Well-Formedness**:
   - Strict UTF-8 validation (optional leading UTF-8 BOM `0xEF 0xBB 0xBF` skipped at byte 0).
   - Rejects forbidden XML 1.0 characters (`\x00`, non-XML ASCII controls, `\uFFFE`, `\uFFFF`)
     anywhere in input or writer payloads.
   - Enforces XML 1.0 §2.3 `NameStartChar` and `NameChar` across ASCII and Unicode scalar ranges.
   - Enforces single root element, balanced `</name>` matching, no duplicate attributes, no `<` in
     attribute values, no `--` (or trailing `-` before `-->`) in comments, no `]]>` in `Text`,
     and reserved `xml` PI target rules (`<?xml ...?>` allowed only at byte 0 after optional BOM).
   - Normalizes `\r\n` and bare `\r` to `\n` in parsed text, CDATA, comments, PIs, and attributes
     (with literal `\t`/`\n`/`\r` normalized to `' '` in attribute values per XML 1.0 §3.3.3).

---

## 3. Error Model (`XmlError` & `XmlErrorKind`)

```crux
pub enum XmlErrorKind impl ops::Eq, fmt::Describe {
    io_error,
    invalid_config,
    invalid_utf8,
    unexpected_eof,
    unexpected_token,
    invalid_name,
    invalid_char,
    invalid_entity,
    invalid_codepoint,
    mismatched_tag,
    unclosed_tag,
    duplicate_attribute,
    missing_root,
    multiple_roots,
    invalid_xml_decl,
    invalid_comment,
    invalid_cdata,
    invalid_pi,
    dtd_forbidden,
    too_deep,
    too_many_attributes,
    token_too_large,
    name_too_long,
    input_too_large,
    writer_state_error,
    out_of_memory,
}

pub struct XmlError impl ops::Eq, fmt::Describe {
    pub kind: XmlErrorKind;
    pub line: u64;
    pub column: u64;
    pub offset: usize;
    pub io: io::Error?;
}
```

---

## 4. Pull `Reader<ref R: io::Read>` & `Event`

### 4.1 Event Model

```crux
pub struct Attribute impl ops::Eq {
    pub name: String;
    pub value: String;
}

pub enum EventKind impl ops::Eq {
    xml_decl,
    start_element,
    end_element,
    text,
    cdata,
    comment,
    processing_instruction,
    eof,
}

pub enum Event impl ops::Eq {
    xml_decl {
        pub version: String,
        pub encoding: String?,
        pub standalone: bool?,
    },
    start_element {
        pub name: String,
        pub attributes: ArrayList<Attribute>,
    },
    end_element {
        pub name: String,
    },
    text {
        pub content: String,
    },
    cdata {
        pub content: String,
    },
    comment {
        pub content: String,
    },
    processing_instruction {
        pub target: String,
        pub data: String,
    },
    eof,
}
```

Self-closing tags (`<item id="1"/>`) yield `.start_element` followed on the next pull by
`.end_element` (and `reader.is_empty_element()` reports `true` during that `start_element`),
guaranteeing balanced start/end pairing for every consumer.

### 4.2 Streaming `Reader<ref R: io::Read>` API

`Reader` supports both an ergonomic owned-event API (`next()`) and a zero-steady-state-allocation
borrowed-view API (`next_event()` + accessors) backed by the exact same parser state machine:

```crux
pub ref struct Reader<ref R: io::Read> { ... }

// Constructors
pub fn Reader.new(inner: R): Self from inner
pub fn Reader.with_options(inner: R, options: XmlOptions): Self fails XmlError from inner
pub fn Reader.from_str(src: StringView): Reader<io::SliceReader> from src
pub fn Reader.from_bytes(bytes: Slice<u8>): Reader<io::SliceReader> from bytes
pub fn Reader.from_str_with(src: StringView, options: XmlOptions): Reader<io::SliceReader> fails XmlError from src
pub fn Reader.from_bytes_with(bytes: Slice<u8>, options: XmlOptions): Reader<io::SliceReader> fails XmlError from bytes

// Top-level convenience helpers
pub fn from_str(src: StringView): Reader<io::SliceReader> from src
pub fn from_bytes(bytes: Slice<u8>): Reader<io::SliceReader> from bytes
pub fn from_str_with(src: StringView, options: XmlOptions): Reader<io::SliceReader> fails XmlError from src
pub fn from_bytes_with(bytes: Slice<u8>, options: XmlOptions): Reader<io::SliceReader> fails XmlError from bytes

// Ergonomic owned Event pull
pub fn Reader.next(self: &mut Self): Event fails XmlError

// Zero-steady-state-allocation pull + borrowed accessors
pub fn Reader.next_event(self: &mut Self): EventKind fails XmlError
pub fn Reader.name(self: &Self): StringView from self
pub fn Reader.text(self: &Self): StringView from self
pub fn Reader.attr_count(self: &Self): usize
pub fn Reader.attr_name(self: &Self, idx: usize): StringView? from self
pub fn Reader.attr_value(self: &Self, idx: usize): StringView? from self
pub fn Reader.attr(self: &Self, name: StringView): StringView? from self
pub fn Reader.decl_version(self: &Self): StringView from self
pub fn Reader.decl_encoding(self: &Self): StringView? from self
pub fn Reader.decl_standalone(self: &Self): bool?
pub fn Reader.is_empty_element(self: &Self): bool

// Diagnostics / state
pub fn Reader.depth(self: &Self): usize
pub fn Reader.line(self: &Self): u64
pub fn Reader.column(self: &Self): u64
pub fn Reader.offset(self: &Self): usize
```

### 4.3 Chunked `io::Read` Handling

- Internal 8 KiB read buffer (`io_buf`) with `fill_buf` retrying `io::ErrorKind.interrupted`.
- Multi-byte constructs (`<?xml`, `<!--`, `<![CDATA[`, `<!DOCTYPE`, `-->`, `]]>`, `\r\n`,
  `&entity;`, and multi-byte UTF-8 sequences in names/text) work identically across arbitrary
  1-byte `io::Read` boundaries and full-slice reads.
- An error is sticky: once `Reader` returns an `XmlError`, subsequent calls return that error
  rather than continuing from a half-consumed construct.

---

## 5. Streaming `Writer<ref W: io::Write>` & Escape Reuse

`Writer` enforces XML 1.0 well-formedness and trust-boundary limits on output and delegates all
text and attribute escaping to `std::encoding::escape` (`escape::write_escaped_text` and
`escape::write_escaped_xml_attr`), avoiding duplicate escape engines:

```crux
pub ref struct Writer<ref W: io::Write> { ... }

pub fn Writer.new(inner: W): Self from inner
pub fn Writer.with_options(inner: W, options: XmlOptions): Self fails XmlError from inner
pub fn writer_to(out: &mut io::Write): Writer<io::WriteRef> from out
pub fn writer_to_with(out: &mut io::Write, options: XmlOptions): Writer<io::WriteRef> fails XmlError from out

pub fn Writer.write_decl(self: &mut Self, version: StringView, encoding: StringView?, standalone: bool?) fails XmlError
pub fn Writer.start_element<ref T: Text>(self: &mut Self, name: T) fails XmlError
pub fn Writer.attr<ref K: Text, ref V: Text>(self: &mut Self, name: K, value: V) fails XmlError
pub fn Writer.end_element(self: &mut Self) fails XmlError
pub fn Writer.end_element_named<ref T: Text>(self: &mut Self, expected: T) fails XmlError
pub fn Writer.write_text<ref T: Text>(self: &mut Self, text: T) fails XmlError
pub fn Writer.write_cdata<ref T: Text>(self: &mut Self, text: T) fails XmlError
pub fn Writer.write_comment<ref T: Text>(self: &mut Self, text: T) fails XmlError
pub fn Writer.write_pi<ref K: Text, ref V: Text>(self: &mut Self, target: K, data: V) fails XmlError
pub fn Writer.write_event(self: &mut Self, ev: &Event) fails XmlError
pub fn Writer.finish(self: &Self) fails XmlError

pub fn to_string(events: Slice<Event>): String fails XmlError
pub fn to_string_with(events: Slice<Event>, options: &XmlOptions): String fails XmlError
```

`std::encoding::xml` also re-exports `escape::escape_text`, `escape::escape_xml_attr` (as
`escape_attr`), `escape::write_escaped_text`, and `escape::write_escaped_xml_attr` (as
`write_escaped_attr`) for direct string-level escaping without duplicating logic.

### Writer Invariants

- Empty elements written as `start_element("x")` followed immediately by `end_element()` emit
  compact `<x/>` (or `<x k="v"/>`).
- `attr()` outside an open start tag fails `writer_state_error`; duplicate attribute names on the
  same element fail `duplicate_attribute`.
- `write_text()` / `write_cdata()` outside an element fails `writer_state_error`.
- `start_element()` after the root element closed fails `multiple_roots`; exceeding `max_depth`
  fails `too_deep`.
- `end_element_named(expected)` verifies the closing tag matches the top of the open-tag stack
  (`mismatched_tag` otherwise).
- `finish()` fails `missing_root` if no root element was written or `unclosed_tag` if any open
  element remains unclosed.

---

## 6. Easy Default Path

```crux
import std::encoding::xml;
import std::io::buffered::ByteWriter;

// Streaming pull parse in a few lines
var r = xml::from_str("<book id=\"1\"><title>Clynx &amp; XML</title></book>");
while (true) {
    match try r.next() {
        .start_element { name, attributes } => { /* ... */ },
        .text { content } => { /* ... */ },
        .end_element { name } => { /* ... */ },
        .eof => { break; },
        _ => {},
    }
}

// Streaming write with automatic escaping & well-formedness checks
var bw = ByteWriter.new();
{
    var w = xml::writer_to(&mut bw);
    try w.write_decl("1.0", "UTF-8", null);
    try w.start_element("book");
    try w.attr("id", "1");
    try w.start_element("title");
    try w.write_text("Clynx & XML");
    try w.end_element();
    try w.end_element();
    try w.finish();
}
```

---

## 7. Cross-Platform & Benchmark Targets

- **Cross-platform**: Pure Clynx code in `Layer: core`/`coll`; identical behavior on Windows and
  Linux over UTF-8 streams with `\n`, `\r\n`, or `\r` line endings.
- **Benchmark results** (Release `--release --opt-level=2` using `std::time::Instant` on Windows x64,
  400 iterations over a 46,857-byte structured XML catalog with 400 `<item>` elements, 17.87 MiB total):

| Workload | Target (Release `-O2`) | Measured (Release `-O2`) |
| --- | --- | --- |
| `Reader.next_event` (zero-alloc pull over structured XML, 17.87 MiB total) | >= 100 MiB/s | **182.3 MiB/s** (17.87 MiB in 98.1 ms) |
| `Reader.next` (owned `Event` pull, 17.87 MiB total) | >= 40 MiB/s | **61.9 MiB/s** (17.87 MiB in 288.6 ms) |
| `Writer` (`start_element`/`attr`/`write_text`/`end_element` -> `ByteWriter`, 17.87 MiB total) | >= 150 MiB/s | **236.7 MiB/s** (17.87 MiB in 75.5 ms) |
