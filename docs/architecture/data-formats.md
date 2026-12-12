# Data formats: json / toml / xml / csv as peers (G2.7)

Status: design. Roadmap: `clynx-packages:ROADMAP.md` G2.7 (decisions fixed, user-approved). Slot: after G0.10,
before warp/loom grow more format users. Caps: doc ≤ ~400 lines; ≤ 10 steps per phase → phase a (10) + phase b.
Open calls in §12: lead accepted all defaults (2026-12-11).

## 1. Problem

- Layout lies. `std::json` top-level; toml / xml / csv buried in `std::encoding` next to byte codecs
  (`stdlib/std/encoding.cx` facade re-exports `TomlDocument`, `XmlReader`, `CsvConfig`, ...).
- Same concepts named four ways → users relearn per format:
  - options: `json::Options` (`json/error.cx:145-164`, ctor `.new()` :168), `TomlOptions` (`encoding/toml/error.cx:23`),
    `XmlOptions` (`encoding/xml/error.cx:23-38`, `.defaults()` + `.new()` alias), `CsvConfig` (`encoding/csv.cx:41-58`).
  - errors: `json::Error` (line/col `u32`, no io, `json/error.cx:61-70`) + separate `WriteError<E>` (`json/writer.cx:46`)
    + `file::LoadError`; `TomlError` (:178) / `XmlError` / `CsvError` (`csv.cx:182-196`) use `u64` + io.
  - typed entry: json `decode` / `decode_bytes` / `encode` (panics, `json/typed.cx:1249`); toml `from_str` /
    `from_bytes` / `to_string` (`toml/typed.cx:1021-1064`); csv `decode` / `encode` (`csv.cx:2218-2246`); xml none.
  - limits: json has no count cap; toml has `max_keys`; xml has `max_attributes`; csv has `max_fields`.
    toml reports over-long number as `.invalid_number` (`toml/parser.cx:1110`) / `.invalid_datetime` (:830), not as a limit.
- Annotations copied per format: `@json::{Member, Skip, SkipIfNull, Default, DenyUnknown}` (`json/typed.cx:33-54`),
  `@toml::{Rename, Skip, SkipIfNull, Default, DenyUnknown}` (`toml/typed.cx:33-54`),
  `@csv::{Column, Skip, Default, DenyUnknown}` (`csv.cx:1364-1381`). A struct used with json + toml needs `@json::Skip`
  and `@toml::Skip` on the same field. Forgetting one → the field silently gets serialized.
- xml: no typed mapping, no DOM (events only), event struct `Attribute` (`xml/event.cx:11`) takes the natural annotation name.
- `@toml::SkipIfNull` redundant: `Option.should_skip_toml` already skips null (`toml/typed.cx:814-818`).
- Dangling: json module headers link docs/architecture/std-json.md (deleted 76cfb9886).

## 2. Decisions (fixed by G2.7)

1. `std::json`, `std::toml`, `std::xml`, `std::csv` = top-level peers. `std::encoding` = byte/text codecs only
   (base64, base32, hex, pem, escape/percent).
2. Shared `@serial::{Skip, Default, Rename, DenyUnknown}`; format-only stay per format (`@json::SkipIfNull`,
   `@csv::Column`, `@xml::Attribute`, ...). Format-specific beats shared. Each format declares supported shared set →
   unsupported use = compile error, never ignored. New formats (yaml, msgpack, shuttle protobuf) read the shared set via `meta`.
3. Same shape per format: `Reader` / `Writer` / DOM `Document` / `decode<T>` / `encode<T>` / one error shape
   (kind + line/col) / one `Limits`. xml gains typed mapping.
4. Sweep cairn + clynx-packages in same step (G0.10 migrate-on-change); migration rows; no aliases.

Derived calls (default taken; user may overrule, see §12):

- Home of shared vocabulary = new `std::serial` (`stdlib/std/serial.cx`, layer core). `serial` not in reserved
  namespaces (`src/annotations.hpp`: target build link codegen layout runtime meta).
- DOM name = `Document` everywhere: owning parse result. json + toml already use `Document` for the owner and
  `Value` for the node view → `Value` stays the node name, never the root. xml and csv gain `Document`.
- Errors: per-format `Error` + `ErrorKind` (prefix dropped: `TomlError` → `toml::Error`). Overrides std-vocabulary OC5
  (std-wide error names untouched) only inside these four modules: module path already disambiguates.
- Ctor = `Options.default()` (std-vocabulary N2, `clynx-packages:docs/architecture/std-vocabulary.md:80`).

## 3. Current → target API

Legend: `—` = absent today. Rename = migration row.

| Concept | json | toml | xml | csv | Target (all) |
|---|---|---|---|---|---|
| module | `std::json` | `std::encoding::toml` | `std::encoding::xml` | `std::encoding::csv` | `std::{json,toml,xml,csv}` |
| options | `Options` `.new()` | `TomlOptions` `.defaults()`/`.new()` | `XmlOptions` `.defaults()`/`.new()` | `CsvConfig` `.defaults()` `.no_headers()` `.tsv()` | `Options` `.default()` (+ csv `.no_headers()` `.tsv()`) holding `limits: serial::Limits` |
| limit consts | — | `DEFAULT_MAX_*` (`toml/error.cx:12-20`) | `DEFAULT_MAX_*` | `DEFAULT_MAX_*` | removed → `Options.default().limits` |
| error | `Error` + `WriteError<E>` + `LoadError` | `TomlError` | `XmlError` | `CsvError` | `Error` (one per format) |
| error kind | `ErrorKind` | `TomlErrorKind` | `XmlErrorKind` | `CsvErrorKind` | `ErrorKind` + `.class(): serial::ErrorClass` |
| line/col | `u32` | `u64` | `u64` | `u64` | `u64` |
| io field | — | `io` | `io` | `io` | `io: io::Error?` |
| pull reader | `Reader.new(bytes,&opts)` (`json/reader.cx:399`) | — (n/a, §12) | `Reader.new/with_options/from_str/from_bytes/_with` + free `from_*` dups | `Reader.new/with_config/from_*` + free dups (`csv.cx:448-465`) | `Reader.new(inner)`, `.with_options(inner, Options)`, `.from_str`, `.from_bytes`, `.from_str_with`, `.from_bytes_with`; free dups removed |
| writer | `Writer.new(out, Format)` | free `write_to` / `write_table` / `write_value` | `Writer` | `Writer` | `Writer` (toml streaming Writer → phase b) |
| DOM | `Document` + `Value` + `Kind` | `Document` + `Table` + `Value` | — | `parse_all` → `ArrayList<Record>` | `Document`; json `Kind` → `ValueKind` |
| DOM parse | `parse(text)`, `parse_bytes(bytes,&opts)` | `parse`, `parse_with`, `parse_bytes(bytes)`, `parse_bytes_with` | — | `parse_all`, `parse_all_with` | `parse(text)`, `parse_with(text,&opts)`, `parse_bytes(bytes,&opts)` |
| DOM write | `write_document`, `to_string`, `try_to_string` | `write_to`, `document_to_string`, `table_to_string`, `value_to_string` | `to_string(events)` | `to_string(records)` | `write_document(w,&doc)`, `Document.to_string()` |
| typed decode | `decode`, `decode_with`, `decode_text`, `decode_bytes`, `decode_value(&mut Reader)` | `from_str`, `from_str_with`, `from_bytes`, `from_value`, `from_table` | — | `decode`, `decode_with`, `Reader.decode_row/decode_all` | `decode<T>(text)`, `decode_with<T>(text,&opts)`, `decode_bytes<T>(bytes,&opts)` + format extras: json `decode_text`, `decode_reader`; toml `decode_value`, `decode_table`; csv `Reader.decode_row/decode_all`; xml `decode_element` |
| typed encode | `encode` (panics), `try_encode`, `encode_to` | `to_string` (fails), `encode_to` | — | `encode`, `encode_to` | `encode<T>(&T): String fails Error`, `encode_to<T>(w,&T)`; json `encode_with<T>(&T, Format)` |
| file | `file::load_file/load_reader` + `LoadError` | — | — | — | kept; fail `json::Error` (kind `io_error`) |

Annotation rename list:

| Today | Target |
|---|---|
| `@json::Member{name}` | `@json::Rename{name}` (json-only override) |
| `@json::Skip` `@toml::Skip` `@csv::Skip` | `@serial::Skip` |
| `@json::Default` `@toml::Default` `@csv::Default` | `@serial::Default` |
| `@json::DenyUnknown` `@toml::DenyUnknown` `@csv::DenyUnknown` | `@serial::DenyUnknown` |
| `@toml::SkipIfNull` | removed (always skips null; behaviour row) |
| `@json::SkipIfNull`, `@toml::Rename`, `@csv::Column` | kept (format overrides) |
| — | `@serial::Rename`, `@xml::{Rename, Root, Attribute, Text, Wrapper}` |
| `xml::Attribute` (event struct, `xml/event.cx:11`) | `xml::Attr` (matches `attr_*` methods; frees annotation name) |

## 4. Shared annotation design

### 4.1 Declaration (`std/serial.cx`)

```crux
@meta::annotation("field", "variant") pub ref struct Rename { pub name: StringView; }
@meta::annotation("field") pub struct Skip {}
@meta::annotation("field") pub struct Default {}
@meta::annotation("struct") pub struct DenyUnknown {}

/// Shared annotations a format honors. No field defaults: a new shared annotation adds a field →
/// every format's literal stops compiling until that format decides → never silently ignored.
pub struct Support { pub rename: bool; pub skip: bool; pub default: bool; pub deny_unknown: bool; }

/// True when T carries a shared annotation the format does not honor.
pub const fn unsupported<T: meta::Record>(s: Support): bool { ... }      // fields + meta::of<T>()
pub const fn unsupported_enum<E: meta::Enum>(s: Support): bool { ... }   // variants + payload fields
```

Machinery used, all existing: declaration + target check (E0801 wrong target / unknown, E0803 repeat, E0807 bad
decl); lookup by resolved struct name (`src/const_eval.cpp:621-641`); `const for` over `meta::fields<T>()` /
variants with `Field.has` / `Field.annotation` / `Type.has` (`const_eval.cpp:642-760`); generic const fn call
(`const_eval.cpp:496-503`, needs `instance_call`); proven at module level by tests `vertex_layout<T: meta::Record>`
(`tests/test_compiler.py:52835`) and `count_tagged` (:64408).

Spelling: `@serial::Rename { name: "id" }`. User needs `import std::serial;`.

### 4.2 Lookup + precedence

`meta::Field` cannot escape `const for` (E0805) → no helper may take `f`. Precedence = inline idiom, written once per
format inside its derived bodies (and in weft `openapi.cx:1167-1168`):

```crux
var wire = f.name();
if let r = f.annotation<serial::Rename>() { wire = r.name; }
if let r = f.annotation<Rename>() { wire = r.name; }   // format-specific wins (csv: Column, json: Rename)
let skipped = f.has<serial::Skip>();                  // Skip / Default / DenyUnknown have no per-format twin
```

Result: `@serial::Rename{name:"a"} @json::Rename{name:"b"}` → json `b`, toml / xml / csv `a`.

### 4.3 Unsupported check

Each format module:

```crux
const SERIAL: serial::Support = serial::Support { rename: true, skip: true, default: true, deny_unknown: true };
```

Top of each derived default body (`json/typed.cx:210`, :401; `toml/typed.cx:154`, :294; `csv.cx:1469`, :1571,
:1683, :1702; new xml bodies), next to the existing `has_hidden` assert:

```crux
static_assert(!serial::unsupported<Self>(SERIAL), "toml honors @serial::{Rename, Skip, Default, DenyUnknown} only");
```

All four std formats support all four. The check exists for package formats (msgpack, protobuf, yaml) and future
shared annotations (e.g. `@serial::Flatten`) → adding `flatten` to `Support` forces each format to opt in or out.

Prerequisite gap (P1): today a deferred `static_assert` inside a generic body is only allowed for `meta::has_hidden`
on a type parameter (`src/checker.cpp:16693-16703` `asks_generic_query`, deferral 16723-16739, UA2 note
7492-7495). Anything else mentioning `Self` → E0835 at definition. Instance re-check
`check_deferred_assert` (`src/codegen/instances.cpp:1539-1565`, mark :1581) evaluates with a resolver returning
`nullptr` → a const fn call cannot run. The program pass (`checker.cpp:31030-31070`, `const_eval::expression_in`) already
resolves callees.

### 4.4 Prerequisite rows

| # | Gap | Where | Phase |
|---|---|---|---|
| P1 | Deferred `static_assert` accepts conditions where a type parameter reaches a generic const fn call or a `meta` Type/Field query; instance re-check gets callee resolver + generic hooks. Bare layout queries (`size_of<T>` etc.) stay E0835 (test_static_assert pin kept; manual `14-unsafe-raw-memory.md:598-600`, spec 1001-1005 updated to say "layout queries" only) | `checker.cpp:16696`, `instances.cpp:1539`; snapshot req `ProgramStaticAssertReq` (`src/crux.hpp:2851-2857`, serialized `std_snapshot.cpp:5839`) | a |
| P2 | `meta::implements<T, I>()` + `static_assert` inside `const for` → compile-time "xml Attribute/Text field must be scalar" | const_eval, checker | b |

Until P2: non-scalar `@xml::Attribute` field → interface bound fails (E0806) when the scalar interface is required;
otherwise runtime `type_mismatch`.

## 5. Limits + errors

### 5.1 `serial::Limits`

```crux
pub struct Limits impl ops::Eq {
    pub max_input_bytes: usize;   // whole document / stream consumed by one call
    pub max_depth: u32;           // nesting (json arrays/objects, toml tables/arrays, xml elements)
    pub max_string_bytes: usize;  // one string / key / text node / csv field / xml token
    pub max_number_bytes: usize;  // one numeric / date-time lexeme
    pub max_items: usize;         // values materialized by one call: DOM nodes, typed-decode collection
                                  // elements, toml keys, csv records collected; streaming Readers do not count
}
pub fn Limits.default(): Self;    // 64 MiB, 128, 4 MiB, 4096, 16M
```

Zero in any field → `invalid_config`. Format-specific bounds stay in `Options`: xml `max_attributes`,
`max_name_bytes`; csv `max_fields`, `max_record_bytes`.

Per-format `Options.default()` keeps today's values (no behaviour change):

| field | json | toml | xml | csv |
|---|---|---|---|---|
| input | 1 GiB | 16 MiB | 64 MiB | `usize` max (streaming) |
| depth | 128 | 128 | 128 | n/a (1) |
| string | 64 MiB | 4 MiB | 4 MiB (was `max_token_bytes`) | 1 MiB (was `max_field_bytes`) |
| number | 4096 | 4096 | 4096 (typed scalars) | 4096 (typed scalars) |
| items | 16M (new) | 65536 (was `max_keys`) | 16M (new, DOM + typed) | 16M (new, `Document` + `decode_all`) |

json 1 GiB stays → tightening = phase b row (§12).

### 5.2 Error shape

```crux
pub struct Error impl ops::Eq, fmt::Describe {
    pub kind: ErrorKind; pub line: u64; pub column: u64; pub offset: usize; pub io: io::Error?;
    // csv only: pub record: u64; pub field: usize;
}
pub fn ErrorKind.class(self: &Self): serial::ErrorClass;
pub enum ErrorClass { syntax, limit, mapping, io, memory, config, write }   // in std::serial
```

Kind unification (shared names where meaning matches):

| Meaning | json | toml | xml | csv |
|---|---|---|---|---|
| input over limit | `input_too_large` | same | same | new `input_too_large` |
| depth | `too_deep` | same | same | — |
| string | `string_too_long` | same | `token_too_large` → `string_too_long` | `field_too_large` → `string_too_long` |
| number | `number_too_long` | new (was `invalid_number`/`invalid_datetime` on length) | typed only | typed only |
| items | new `too_many_items` | `too_many_keys` → `too_many_items` | new | new |
| end | `unexpected_end` | same | `unexpected_eof` → `unexpected_end` | — |
| typed | `missing_field` `unknown_field` `wrong_type` → `type_mismatch` | same | new `missing_field` `unknown_field` `type_mismatch` `duplicate_element` `root_mismatch` | same |
| writer | `WriteError.non_finite` → `non_finite_float`; `.misuse` → `writer_state`; `.sink` → `io_error` | — | `writer_state_error` → `writer_state` | NaN encode `type_mismatch` → `non_finite_float` |
| config | new `invalid_config` | same | same | same |
| io | new `io_error` (+ `LoadError` folded) | same | same | same |

Fold safe: `io::Write.write` fails `io::Error` only (`stdlib/std/io/stream.cx:22-25`) → `WriteError<E>` generic
buys nothing; weft's 12× `WriteError<IoError>` → `json::Error`.

Security rule: every limit hit → class `limit` (table test, §9.4). No limit reported as syntax.

## 6. xml typed mapping

### 6.1 Annotations (`std/xml/typed.cx`)

| Annotation | Target | Meaning |
|---|---|---|
| `@xml::Root { name }` | struct | element name on encode; decode checks → `root_mismatch`. Default = type name |
| `@xml::Rename { name }` | field, variant | element / attribute name override (beats `@serial::Rename`) |
| `@xml::Attribute` | field | field ↔ attribute. Scalar or `Option<scalar>` |
| `@xml::Text` | field | field ↔ char data of element. ≤ 1 per struct (const fn + `static_assert`, via P1) |
| `@xml::Wrapper { name }` | field | repeated items nested under `<name>` |

Default mapping:

- field → child element `<wire>value</wire>`.
- `ArrayList<T>` → repeated unwrapped `<wire>` siblings (Go / JAXB style); with `Wrapper` → `<w><wire/>...</w>`.
- `Option<T>`: absent → null; null → omitted on encode.
- Scalars use XML Schema lexical forms: bool `true/false/1/0` (encode `true/false`); ints decimal; floats incl.
  `INF`/`-INF`/`NaN`; non-string scalars trim XML whitespace (S = #x20 #x9 #xD #xA); strings verbatim.
- Unit enum variant ↔ text content (wire name via Rename); payload variant ↔ single child element named by variant.
- Maps → unsupported (no `Decode` impl → E0806 through the bound).
- Wire names validated as XML `Name` at compile time (const fn + P1) → invalid = E0835.
- Child-element order free on decode; encode = declaration order. `@serial::DenyUnknown` → unknown child or
  attribute = `unknown_field`; `xmlns` / `xmlns:*` attributes always ignored. Repeat of non-list element → `duplicate_element`.
- QNames matched raw (`a:b` = literal name). Namespace resolution → phase b.
- `@xml::Text` + child-element fields allowed together (mixed content: text concatenated, comments / PIs skipped).

### 6.2 Interfaces

Mirror json `Decode` / `Encode` (`json/typed.cx:199-421`): `xml::Decode` with `decode_xml_element(r: &mut Reader)`,
`decode_xml_text(text: StringView)` (default → `type_mismatch`), `default_xml()`, list hooks for repeated
append; `xml::Encode` with `encode_xml_element(w, name)`, `encode_xml_text(w)`, `is_null_xml()`. Struct default
bodies use `const for` + FieldMask + `memory::Uninit` slots exactly like json. Internally, `Text` (the `@xml::Text` annotation) collides with
std string `Text` interface → files import it `as TextIface` (no public effect). Exact hook split = builder [O].

### 6.3 Reader additions

Public `Reader.skip_element()` (skip subtree, depth-bounded) and `Reader.read_element_text(): String` (concat text
+ CDATA until matching end; nested element → `type_mismatch`). Built on private `read_text` (`xml/reader.cx:1428`).
`max_string_bytes` bounds the concatenation.

### 6.4 `xml::Document`

Arena DOM: `Document` owns node arena + string bytes; `Element` / `Node` borrowed views (`name`, `attr(name)`,
`attrs()`, `children()`, `text()`, `elements(name)`); `xml::parse` / `parse_with` / `parse_bytes`; `write_document`;
`Document.to_string()`. Node count bounded by `max_items`. DTD stays forbidden (`dtd_forbidden`) → no entity expansion.

### 6.5 `csv::Document`

`Document { headers: Record?, records: ArrayList<Record> }`; `parse` honors `has_headers` (default true). Replaces
`parse_all` (forced `has_headers=false` → header row returned as data: behaviour row).

## 7. File map

| Action | Path (cairn unless noted) |
|---|---|
| git mv | `stdlib/std/encoding/toml.cx` + `toml/` → `stdlib/std/toml.cx` + `toml/` |
| git mv | `stdlib/std/encoding/xml.cx` + `xml/` → `stdlib/std/xml.cx` + `xml/` |
| git mv | `stdlib/std/encoding/csv.cx` → `stdlib/std/csv.cx` (split `csv/{reader,writer,typed,error,document}.cx` = builder [O], optional) |
| trim | `stdlib/std/encoding.cx` → byte codecs only |
| new | `stdlib/std/serial.cx`, `stdlib/std/xml/typed.cx`, `stdlib/std/xml/document.cx` |
| edit | `json/{error,writer,file,typed,document,reader}.cx`, `json.cx`; `toml/{error,parser,typed,writer}.cx`; `xml/{error,event,reader,writer}.cx` |
| edit | std users: `http/client.cx:21,165-166,216-218`, `http/message.cx:29-30,437-440`, `validate.cx:12-14`, `benchmarks/http/crux/server.cx` |
| edit | `src/checker.cpp:16696`, `src/codegen/instances.cpp:1539` (P1) |
| rename docs | `docs/architecture/std-encoding-{toml,xml,csv}.md` → `std-{toml,xml,csv}.md`; `std-encoding-g24.md` links updated |
| new docs | this doc; manual chapter `docs/manual/NN-data-formats.md` (NN = next free); `docs/std-index.md` regenerated |
| fix | json module headers → link this doc (was dead std-json.md) |
| new fuzz | `tests/fuzz/{toml_std,xml,xml_typed,csv}/main.cx` (mirror `tests/fuzz/json/main.cx`) |
| tests | `tests/test_compiler.py` (63 json + 16 toml/xml/csv refs, 43 annotation uses), `test_lsp.py` (5), `test_project.py` (3), `test_formatter.py` (2) |
| clynx-packages | `packages/weft/src/{advice,auth,binding,config,controller,negotiate,openapi,ops,testkit,ws}.cx`, 14 test files, `samples/todo_api` (2); weft m1/m2/m3 docs; `clynx-packages:docs/std-migration.md` §8; `clynx-packages:ROADMAP.md` |

Snapshot: std digest covers content → move invalidates automatically. `std_snapshot_version` (`src/std_snapshot.hpp:38`,
= 4) bumps → 5 only if P1 changes `ProgramStaticAssertReq` layout (default: no change).

## 8. Migration plan

- No aliases. Each step that renames / removes public std API sweeps both repos in same step and adds rows to
  `clynx-packages:docs/std-migration.md` new section:

```markdown
## 8. Data formats (G2.7, design cairn docs/architecture/data-formats.md)

| Old | New | Status |
|---|---|---|
| `std::encoding::toml` | `std::toml` | planned |
| `TomlOptions` / `TomlOptions.defaults()` | `toml::Options` / `.default()` | planned |
| `@json::Skip` | `@serial::Skip` (`import std::serial;`) | planned |
| `json::encode` (panics) | `json::encode` fails `json::Error` | planned |
| `csv::parse_all(src)` (header row as data) | `csv::parse(src).records` (headers split) — behaviour | planned |
```

  Status flips planned → branch → main per row as steps land.
- Measured blast radius: cairn std json users 3 files + 7 internal; toml/xml/csv 13 std files; tests ~110 refs.
  clynx-packages: 26 `.cx` import `std::json` (all weft); toml only `weft/src/config.cx:14-16`; no
  `@json::`/`@toml::`/`@csv::` annotation uses; `openapi.cx:68-69,1167-1168` reads `Member`/`Skip` via meta → idiom;
  `WriteError<IoError>` 12× (auth 6, openapi 4, advice 3, ops 2); panicking `encode` at `testkit.cx:941`,
  `samples/todo_api/src/domain.cx:65`.
- Grep gates at phase end = 0 hits in both repos (excluding this doc + migration table):
  `std::encoding::(toml|xml|csv)`, `@json::(Member|Skip|Default|DenyUnknown)`, `@(toml|csv)::(Skip|Default|DenyUnknown|SkipIfNull)`,
  `WriteError<`, `LoadError`, `TomlError|XmlError|CsvError|CsvConfig|TomlOptions|XmlOptions`, `DEFAULT_MAX_`.

## 9. Verification plan

### 9.1 Per format

Existing tests renamed (`test_std_encoding_{csv,toml,xml}_*` → `test_std_{csv,toml,xml}_*`) and kept green:
json 4669, 53190, 53246 (JSONTestSuite), 53419, 53564, 53831, 53984; csv 67513, 67839, 68047; toml 68073, 68346,
68490, 68650; xml 68685, 68961, 69238 (`tests/test_compiler.py`). New per format: Options ctor + zero-limit →
`invalid_config`; `ErrorKind.class()` total; Document parse → write → parse identity.

### 9.2 Cross-format round-trip

`test_serial_cross_format_round_trip`: one struct with nested struct, `ArrayList`, `Option` (null + set), unit +
payload enum, `@serial::{Rename, Skip, Default}`, plus `@json::Rename` override on one field. Encode → decode in
json, toml, xml (+ `@xml::Attribute` on one scalar) → equal. Flat projection struct through csv. Assert wire names:
json uses override, others use shared.

### 9.3 Compile-fail

| Fixture | Expect |
|---|---|
| package-format fixture `Support{rename:false,..}` + struct with `@serial::Rename` | E0835 with format message |
| same struct through a supporting format | compiles |
| `@json::Skip` / `@json::Member` (old names) | E0801 (no alias) |
| `@serial::DenyUnknown` on a field | E0801 |
| two `@xml::Text` fields | E0835 |
| `@xml::Rename{name:"1bad"}` | E0835 |
| `HashMap` field in xml struct | E0806 |
| bare `size_of<T>` in generic `static_assert` | E0835 (P1 does not widen layout) |
| P1: generic const fn over `meta::fields<T>()` in `static_assert` → fails only for offending instance | E0835 at instance site |

### 9.4 Limits + fuzz (security)

- Table-driven per format × per `Limits` field: value at limit ok; +1 → error with `class() == .limit` and
  correct kind. Plus xml `max_attributes` / `max_name_bytes`, csv `max_fields` / `max_record_bytes`.
- Regression guards shown failing on old code: toml over-long number → `number_too_long` (old: `invalid_number`);
  json 16M+1 items → `too_many_items` (old: accepted); csv `Document` header split.
- Fuzz: new `crux fuzz` targets for std toml, xml (events + Document), xml typed decode, csv (records + typed);
  each built by a `test_project.py` test mirroring `test_json_fuzz_target` (:4855). Seed corpus = existing test inputs.
  Phase-end run ≥ 10 min per target, zero crashes / OOM past limits.
- Conformance stays: JSONTestSuite; RFC 4180 / TOML 1.0 / XML 1.0 cases in existing suites. toml-test + W3C xmlconf → phase b.

## 10. Builder steps — phase G2.7a (10)

Gates: cairn `scripts/gates.ps1` G1 (build) G8 (check-cpp) G2 (fast-ctest) on every step; single tests via
`python tests/test_compiler.py <cruxc> <work> CompilerTests.<name>`; `python scripts/gen_std_index.py --check` when
std public API moves; weft `python tools/check.py --clynx C:/repos/cairn/build-release/clynx` when weft touched.
Steps 1 + 2 = parallel lanes (max 2).

1. `[S]` Module moves. git mv per §7; trim `encoding.cx`; sweep cairn tests/docs + weft `config.cx:14-16`; rename
   std-encoding docs; fix json doc links; migration rows (module paths). Gate: G1 G8 G2, std-index check, renamed
   toml/xml/csv tests, weft check.
2. `[O]` P1 compiler deferral (§4.4). Broaden `asks_generic_query`; resolver + generic hooks in
   `check_deferred_assert`; snapshot round-trip of new req kind; update manual/spec wording. Gate: G1 G8 G2; new
   tests (P1 rows of §9.3) shown failing before fix; `test_static_assert` pin unchanged; std snapshot test green.
3. `[O]` `std::serial`: annotations, `Support`, `unsupported` / `unsupported_enum`, `Limits`, `ErrorClass`. Gate:
   G1 G2; unit tests for const fns at module level + package-format compile-fail fixture (needs 2); std-index.
4. `[O]` Adopt shared annotations in json / toml / csv: precedence idiom, `SERIAL` + assert in every derived body,
   remove per-format twins, `Member` → `@json::Rename`, drop `@toml::SkipIfNull`; weft `openapi.cx` idiom; migration
   rows. Gate: G1 G8 G2; annotation tests (43 uses) migrated; §9.3 rows 1-4; weft check.
5. `[O]` json Options / Error unification: `Options.default()` + `limits`, `max_items`, `invalid_config`,
   u64 line/col + io, fold `WriteError` + `LoadError`, kind renames, `Kind` → `ValueKind`, `class()`. Sweep weft
   (12× `WriteError`). **Security review** (limits at trust boundary). Gate: G1 G8 G2; json tests + JSONTestSuite;
   json limit table; `too_many_items` guard fails on old; weft check.
6. `[O]` toml / xml / csv Options / Error unification: prefix drop, `limits`, kind renames, toml `number_too_long`,
   csv `input_too_large` / `too_many_items` / `non_finite_float`, `with_config` → `with_options`, remove
   `DEFAULT_MAX_*`, xml `Attribute` → `Attr`. **Security review**. Gate: G1 G8 G2; limit tables; toml guard fails on old.
7. `[O]` Entry points: parse / decode / encode forms per §3; json failing `encode` + `encode_with`, drop
   `try_encode`; cascade http `Response.json` / client `body_json` (default: propagate `fails json::Error`);
   csv `Document` replacing `parse_all`; drop duplicate free `from_*`; json Reader `from_*` statics; toml
   `write_document`. Sweep weft testkit + todo_api. Gate: G1 G8 G2; http tests; csv header guard; weft check.
8. `[O]` xml Reader `skip_element` / `read_element_text` + `xml::Document`. **Security review** (depth, items,
   string concat). Gate: G1 G8 G2; xml security tests 68961 green; Document round-trip; xml limit table.
9. `[O]` xml typed mapping (§6.1-6.2). **Security review** (typed decode bounds). Gate: G1 G8 G2; xml typed tests
   (attributes, text, wrapper, repeated, enums, DenyUnknown, root_mismatch, duplicate_element); §9.3 xml rows;
   cross-format round-trip (§9.2).
10. `[O]` Phase end: fuzz targets + build tests + ≥ 10 min runs; manual chapter; this doc's implementation-notes
    section; std-index; §8 grep gates = 0; migration statuses → main; weft 0.1.0 → 0.2.0. **Security review sign-off**
    over steps 5-9. Gate: push gate G1 G8 G2 G7 G12 G3; weft check; roadmap sign-off checklist ticked by user.

## 11. Bump + security

- Format bump: none. Wire formats unchanged (RFC 8259 / TOML 1.0 / XML 1.0 / RFC 4180 kept). Lock `format_version`
  (`src/project.cpp:63`, = 3) untouched. Std snapshot auto-invalidated by digest; `std_snapshot_version` 4 → 5 only if
  P1 changes serialized req layout.
- Package: weft 0.1.0 → 0.2.0 (breaking std API under it).
- Security review points: steps 5, 6, 8, 9 (each mitigation tested by limit table) + phase-end sign-off step 10.
  Scope: every untrusted-input path bounded by `Limits`; limit → class `limit`; no unbounded allocation in typed
  decode (collections count toward `max_items`); xml DTD stays forbidden.

## 12. Open calls (default taken)

- Error names drop format prefix (`toml::Error`) — overrides OC5 inside these four modules. Overrule → keep `TomlError` etc.
- toml pull Reader = n/a: table / dotted-key / redefinition rules need whole key tree → pull reader saves nothing
  over DOM. Streaming toml Writer → phase b.
- json `encode` panics → fails. http `Response.json` propagates `fails json::Error` (alt: map to 500 internally).
- Per-format default limits unchanged; json 1 GiB / 64 MiB string tightening → phase b row.
- `@csv::Column` kept as csv override name (not `@csv::Rename`): column is csv's domain word.
- `@xml::Text` name (alt `@xml::Content`) despite internal clash with string `Text` interface (aliased in-file).
- xml `Document` in phase a (decision 3 needs DOM per format).
- weft bump 0.2.0.
- csv split into `csv/` sub-files = builder choice in step 1/6.

## 13. Phase G2.7b (follow-ups)

P2 (`meta::implements`, `static_assert` in `const for`); toml streaming Writer; xml namespaces (prefix → URI
resolution, `@xml::Namespace`); vendor toml-test (MIT) + W3C xmlconf (license check first) as conformance ctests;
json typed decode from `Value`; std-wide ctor naming sweep (`.defaults()` ×9 / `.new()` ×13 → N2); tighten json
default limits; csv / xml scalar codecs over `string::Parse` + `fmt::Display` once std-vocabulary E6 lands
(`string.cx:1103`); `@serial::Flatten` (adds `Support.flatten` → every format opts in or out).
