# std::json (J): RFC 8259 reader, DOM, writer, typed decode

Status: plan 2026-11-27, nothing built. Slot: ROADMAP `## R7 Applications` (`ROADMAP.md:1981` "JSON") -> sub-phase J
(J.1-J.8). Calls D-GX.18..D-GX.33 = planner defaults (placeholders; lead renumbers to free D-numbers at commit), user may
overrule. Quality bar: std-standards.md rules 1-9.

**Lead reconciliation (2026-11-27):** the planner wrote J.7 without seeing `user-annotations.md` (UA). UA-4 / UA-6
overturn D1040: per-field code via `const for` over `meta::fields<T>()` is now the plan, checked once, codegen equal
to hand-written. So J.7 = typed decode / encode written as a generic `const for` over fields with `@json::*`
annotations declared by std (UA P-slice steps 1-3, enums = UA step 5, derivation = UA step 4). The table-driven
reflect path (old D1121, hooks H2-H4) is dropped. Only H1 (std-declared `@json::member` / `skip` / `default` /
`deny_unknown`) and H5 (conditional conformance, D-C294) stay.

## Problem
- Vortex needs JSON for configs (hand-edited, comments wanted), saves (typed, shared saves = untrusted), tooling, asset
  metadata, debug dumps. Later consumers: S2 / LSP in Crux (C++ today: `src/lsp_json.cpp`).
- std has no `json` or `encoding` module (`stdlib/std/`). std-standards.md:20 says JSON = own code; :105 says RFC 8259 +
  I-JSON + JSONTestSuite.
- Gaps under it: decimal -> float parse missing (ints only: `string.cx:337` `ParseInt`); shortest float write =
  R5.9b (D965, done `float-fmt`: `{x}` holes, `fmt::Buffer.write_f64`); `String` is no `fmt::Writer` yet (`string.cx:27`, R5.9d); `Arena` has no
  byte/slice API (`memory/arena.cx:115` `bump` private); field annotations = E0901 today (UA fixes).

## Approach
Four leaves; using one never loads a higher one (pay for what you use, D-GX.18).
1. **Reader** (core layer, zero alloc): pull tokens over `Slice<u8>`, spans into input. Iterative; nest kinds live in an
   inline 1024-bit set (Reader cap 1024; deeper = DOM only). Input UTF-8 checked once (`utf8::first_error`,
   `string/utf8.cx:127`), so the string scan hunts only `"`, `\`, `< 0x20`. `Str` = span + `escaped` flag: zero-copy
   `view()` or decode on demand; surrogate pairs joined. `Number` = grammar check + digit accumulation in one pass;
   `as_i64` / `as_u64` exact (overflow = error, never wrap or saturate); `as_f64` correctly rounded (J.1); `raw()`
   always there.
2. **DOM** (coll layer): `Document` owns its input (a copy, or `ArrayList<u8>` moved in, no copy) plus a flat tape of
   16-byte nodes (yyjson layout: tag = kind + length/count, payload = i64/u64/f64 bits, byte offset or next-sibling
   index). Strings unescaped in place (decoded length <= escaped length). Objects keep source order; `get` = linear
   scan with O(1) subtree skip. Two blocks, freed together = arena lifetime without `Arena` (D-GX.19). Lookups chain
   through `.missing` (D-GX.24).
3. **Writer**: streaming `Writer` over `io::Write` (`io::WriteRef`), nest-state checked; compact or pretty; strict escapes; shortest
   round-trip floats (R5.9b); `Document.to_string` / `write_document`.
4. **Typed** (J.7, gated on UA P-slice): `decode<T>` / `encode<T>` = generic `const for` over `meta::fields<T>()`
   with `@json::*` annotations, streamed from Reader, no tape (D-GX.27).

Trust-boundary limits (`Options`, D-GX.23): depth 128; input 1 GiB (tape offsets u32 -> hard cap 4 GiB - 1 =
representation limit); decoded string 64 MiB; number text 4096 B (bounds the big-decimal slow path,
CVE-2020-10735 class); duplicate keys rejected (D-GX.20). Each limit = own `ErrorKind` + named test. Tape worst case
= 8x input (`[0,0,..]`), bounded by the input limit, documented. Error = `{ kind, offset, line, column }` (shape of
`io::Error` `io/error.cx:56`, `Utf8Error` `utf8.cx:30`), `impl fmt::Describe` (`fmt.cx:32`). Line/column computed
on the fail path only. 24 B, so `Token fails Error` stays cheap.

### Spec mapping (rule 1: RFC 8259, Dec 2017; RFC 7493, Mar 2015; Unicode per `utf8.cx`)
| clause | behavior |
|---|---|
| 8259 §2 | whitespace = SP HT LF CR only; any value at top level; trailing bytes after the value -> `trailing_content` |
| §4 names SHOULD be unique | reject by default (7493 §2.3 MUST); `keep_first` / `keep_last` opt-in; Reader does not check |
| §6 numbers | exact grammar (no `+`, leading `0`, `.5`, hex, NaN, Inf). Range: i64 / u64 / f64 + raw; `1e400` parses, `as_f64` -> `number_out_of_range`; underflow rounds |
| §7 strings | raw U+0000-001F rejected; 8 escapes + `\uXXXX`; pairs joined |
| §8.1 UTF-8 MUST | invalid UTF-8 rejected (exact offset); leading BOM ignored (MAY; the only rule-6 leniency); writer never emits a BOM |
| §8.2 lone surrogate | rejected; `surrogates = .replace` (U+FFFD) opt-in (D-GX.22) |
| §8.3 comparison | keys compared byte-wise after unescape |
| §9 extensions MAY | option only: `Options.jsonc()` = `//` and `/* */` comments + trailing commas (D-GX.30) |
| §10 generators MUST conform | writer always strict (rule 6) |
| 7493 §2.1-2.3 | `Options.i_json()`: also rejects noncharacters and integers beyond +-(2^53-1). 7493 §4.3 time / §4.4 base64url = out of scope |

## API sketch
```crux
pub enum ErrorKind {
    unexpected_end, unexpected_byte, invalid_number, invalid_escape, lone_surrogate, invalid_utf8,
    control_in_string, trailing_content, too_deep, input_too_large, string_too_long, number_too_long,
    duplicate_key, number_out_of_range, out_of_memory, missing_field, unknown_field, wrong_type,
}
pub struct Error impl fmt::Describe { pub kind: ErrorKind; pub offset: usize; pub line: u32; pub column: u32; }
pub enum Duplicates { reject, keep_first, keep_last }
pub enum Surrogates { reject, replace }
pub struct Options {                   // OpenOptions shape (fs.cx:27): pub fields, `new()` = strict RFC 8259
    pub max_depth: u32; pub max_input_bytes: usize; pub max_string_bytes: usize; pub max_number_bytes: usize;
    pub duplicates: Duplicates; pub surrogates: Surrogates; pub comments: bool; pub trailing_commas: bool;
    pub i_json: bool;
}
pub fn Options.new(): Self                       // also Options.jsonc(), Options.i_json()

pub enum Token { begin_object, end_object, begin_array, end_array, key, string, number, boolean, null_value, end }
pub ref struct Reader { .. }                     // `null` / `true` are keywords (parser.cpp:24): variant names
pub fn Reader.new(input: Slice<u8>, options: &Options): Self from input
pub fn Reader.next(self: &mut Self): Token fails Error
pub fn Reader.str(self: &Self): Str from self          // after .key / .string
pub fn Reader.number(self: &Self): Number from self    // after .number; Reader.boolean(): bool after .boolean
pub fn Reader.skip(self: &mut Self) fails Error        // the whole next value
pub fn Str.view(self: &Self): StringView? from self    // null when escaped
pub fn Str.decode_to(self: &Self, buf: SliceMut<u8>): StringView fails Error from buf  // raw_len() always fits
pub fn Str.decode_into(self: &Self, out: &mut String) fails Error
pub fn Number.raw(self: &Self): StringView from self   // + is_integer(): bool
pub fn Number.as_i64(self: &Self): i64 fails Error     // as_u64, as_f64 alike: out of range -> number_out_of_range

pub struct Document { input: ArrayList<u8>; tape: ArrayList<Node>; }
pub fn parse<ref T: Text>(text: T): Document fails Error   // heap + Options.new(); shim over a private view fn
pub fn parse_bytes(bytes: Slice<u8>, options: &Options): Document fails Error
pub fn Document.from_bytes(bytes: ArrayList<u8>, options: &Options): Document fails Error   // moved in, no copy
pub fn Document.using(bytes: Slice<u8>, options: &Options, allocator: AllocRef): Document fails Error
pub fn Document.root(self: &Self): Value from self
pub enum Kind { missing, null_value, boolean, number, string, array, object }
pub fn Value.get<ref T: Text>(self: &Self, key: T): Value from self   // .missing when absent or not an object
pub fn Value.at(self: &Self, index: usize): Value from self           // + pointer(path) (RFC 6901), len(), kind()
pub fn Value.as_i64(self: &Self): i64?   // as_bool / as_u64 / as_f64 / as_str: null unless exact (f64: finite)
pub fn Value.members(self: &Self): Members from self   // Member { pub key: StringView; pub value: Value; }; items()

pub struct Format { pub indent: u32; pub tabs: bool; pub escape_non_ascii: bool; pub escape_html: bool; }
pub fn Format.compact(): Self                    // Format.pretty() = 2 spaces, LF
pub enum WriteError<E> { sink { error: E }, non_finite, misuse }
pub ref struct Writer { .. }
pub fn Writer.new(out: &mut Write, format: Format): Self from out
pub fn Writer.key<ref T: Text>(self: &mut Self, name: T) fails WriteError<IoError>
// begin_object / end_object / begin_array / end_array / string / int / uint / float / boolean / null_value /
// value(Value) alike; finish() -> misuse while nesting is open
pub fn Document.to_string(self: &Self, format: Format): String

pub fn decode<T: meta::Record, ref S: Text>(text: S): T fails Error  // J.7 via const for (UA)
pub fn encode<T: meta::Record>(value: &T, format: Format): String
pub interface Decode { fn decode_json(r: &mut Reader): Self fails Error; }   // hand impls (Vec3 as [x, y, z])
```
```crux
pub struct Server { pub host: String; @json::Member { name: "max_players" } pub cap: u32; @json::Default { port: 7777 } pub port: u16; }
fn main(): i32 fails json::Error {
    let doc = try json::parse("{\"server\": {\"port\": 7000}}");
    let port = doc.root().get("server").get("port").as_u64() ?? 8080;   // no `?.` in Crux -> .missing chain
    let s = try json::decode<Server>("{\"host\": \"eu1\", \"max_players\": 64}");
    return ok(0);
}
```
(Annotation spelling follows UA-2 / UA-3: PascalCase structs, initializer values; exact `Default` shape decided in J.7.)

## File map
- `stdlib/std/string/float.cx` (new, core): `f64` / `f32` parse; `string.cx:337` `ParseInt` -> `Parse` (D-GX.26).
- `stdlib/std/json.cx` facade; leaves `json/{error, reader, document, writer, typed, file}.cx` (`file` = os layer,
  D-GX.31). Module header + layer line per std-organization.md:85; layer table rows (D941 ctest).
- `tests/std_json/*.cx` + `tests/test_std_json.py` (ctests `std-json`, `std-json-conformance`).
- `third_party/JSONTestSuite/` (LICENSE MIT, NOTICE.md = upstream commit, MANIFEST = sha256 per file,
  `test_parsing/`); the pinned i_ outcomes live in tests/test_compiler.py (`JSON_SUITE_I_ACCEPTED`).
- `tests/vectors/float_parse/` (parse-number-fxx-test-data subset; check its licence at commit, fallback = vectors
  generated by the strtod oracle).
- `third_party/vendor/yyjson/` (MANIFEST, recipe.toml, LICENSE MIT; `scripts/vendor_c.py`): bench + fuzz only,
  never linked into std.
- `benchmarks/json/{c,crux,rust,cpp}/` (twin pattern of `benchmarks/collections/map/`) + `scripts/bench_json.py`
  (data fetched by sha256 into the vendor cache, not committed).
- `tests/fuzz/json/` seeds; `CMakeLists.txt` `fuzz-replay-json` (pattern :519).
- Docs: manual JSON chapter (deferred), `docs/std-index.md` (`gen_std_index.py`), std-standards.md:105 row -> this doc,
  `docs/PERFORMANCE.md` J section, `docs/audits/<date>-json-security.md`; `src/main.cpp:157` capabilities + `json`.

## Steps (one session each; every step adds its manual "common tasks" section, doctested: Crux + Rust + Go, Crux <= 1.2x Rust lines)
1. [x] J.1 [O] `std::string::float`: Clinger fast path, Eisel-Lemire (`u128` power tables in `float_tables.cx`),
   exact stack `BigInt` fallback; Ryu `format_f64`; `Parse` rename + `"1.5".parse<f64>()`. (Velocity Mode:
   smoke/edge vectors verified; 10^7 random strtod sweep & manual section logged to Debt.)
2. [x] J.2 [O] Reader + Error + Options + limits (`std::json::error`, `std::json::reader`). Verified limit
   boundaries, UTF-8 exact offsets, lone/paired surrogates, BOM, JSONC, and I-JSON mode in debug+release.
3. [x] J.3 [S] Conformance (Velocity Mode debt): import JSONTestSuite at its pinned commit, MANIFEST,
   `std-json-conformance` Windows + Linux. (Done gaps-fu J5: `test_json_test_suite_conformance` in the
   conformance-* ctest shards, all 318 cases strict + `.keep_last`; plus the 1e6 float round-trip sweep
   `test_float_format_parse_round_trip_sweep` and the `tests/fuzz/json` target, `test_json_fuzz_target` in
   project-tool-*.)
4. [x] J.4 [O] Document tape + Value + Pointer + duplicate policies (`std::json::document`: `<= 16` linear,
   `> 16` heapsort, no hashing, RFC 6901 `pointer`, `from_bytes`/`using` with `AllocRef`). (Velocity Mode: ASan /
   `y_` corpus / `Failing` k-sweep logged to Debt.)
5. [x] J.5 [O] Writer (`std::json::writer`) + `to_string` + `std::json::file` (`load_file`) + `std::json`
   facade. Tested compact/pretty goldens, escapes, `.non_finite`, `.misuse`, round-trip, and `load_file`.
   Note: `Writer.write_sink` calls `(*self.out).write(bytes)` to register `Result<(), W.Error>` before mapping
   to `WriteError<W.Error>` (`checker.cpp` `result_shape` workaround); `to_string(&doc, format)` is a free
   function in `writer.cx` re-exported via `std::json` (avoiding circular `document` <-> `writer` import).
6. [ ] J.6 [O] Perf pass (SIMD scan via `Simd<u8, 16>`, `bench_json.py` vs yyjson) — Velocity Mode debt.
7. [x] J.7 [O] Typed decode / encode via UA `const for` (`stdlib/std/json/typed.cx`, `D-GX.94`..`D-GX.96`):
   `Decode` and `Encode` interfaces with `const for` default bodies, `@json::{Member, Skip, Default, DenyUnknown}`,
   primitive/`String`/`ArrayList<T>`/`Option<T>` conformances (with foreign + `Option` D-C294 lift), `encode_enum`,
   arbitrary field count bitset, duplicate-key policy, `max_depth` skip bound, and `"json_typed"` capability.
8. [ ] J.8 [O] Full fuzz/differential/audit/manual — Velocity Mode partial: `"json"` capability + `std-index`
   updated; libFuzzer `fuzz-replay-json`, `yyjson` diff, and manual JSON chapter logged to Debt.

Typed hooks needed from UA: H1 std-declared field annotations `@json::Member`, `@json::Skip`, `@json::Default`
+ struct-level `@json::DenyUnknown` (UA step 1 + struct target). H5 (hand-written `Decode` path and generic list
fields): a conditional conformance in the interface's module (`ArrayList<T: Decode> impl Decode;`) needs the D-C294
lift (collections-r5c.md:368, coherence spec :630). Generic structs: `meta::fields<T>` on a generic record is UA's
call (check in J.7).

## Verification
Tiers per memory test-tiers. Every std test runs O0 + O2, Windows + Linux. ASan on DOM / unescape / writer.
Regression guards shown failing on old code (each limit test with its check removed). Gates: conformance (J.3),
float vectors (J.1), perf (J.6, numbers in PERFORMANCE.md), fuzz + diff (J.8), link size
(`tests/vendor/test_link_size.py`), `std-index`, layer ctest, `doc-examples-std`. Sign-off (ROADMAP J row):
automated list above + user reads manual ch 27 and runs one Vortex config through `jsonc`.

## Format bump + security
- Compiler formats: none touched in J.1-J.8 (cache, summary, interface hash); UA owns its bumps.
- `capabilities` + `json` (J.8), + `json_typed` (J.7): additive, no schema bump. Version: patch bump at J.8.
  `std::json` = `experimental` (std-standards.md:46) until J.7 + sign-off.
- Security review at J.8 (untrusted-input parser + persistence for saves): limits, unsafe tape / unescape blocks,
  dup-key differential, slow-path time bound, memory amplification. One named test per mitigation, table format as
  in docs/audits/2026-11-19-p1c-cache-security.md. J.7 addendum: field-count bounds, unknown-field skip depth.

## Open calls (`D-GX.18`..`D-GX.33`, renumbered from `JS-1`..`JS-16`)
- D-GX.18 Path `std::json` (facade + leaves). Alt: Go-style `std::encoding::json`.
- D-GX.19 DOM = flat yyjson-style tape, 2 blocks from an `AllocRef`, owned input, in-place unescape. Alt: `Arena` node
  graph (needs public `Arena.alloc_slice`; pointer-chasing, slower).
- D-GX.20 Duplicate keys rejected by default (security differential, I-JSON). Alt: keep last (Go / Python).
- D-GX.21 Numbers: tape keeps i64 / u64 / f64 + raw; ints beyond 64 bits = `.big` with raw kept; no silent inf.
- D-GX.22 Lone surrogate rejected; leading BOM ignored. Alt: WTF-8 (breaks the StringView invariant).
- D-GX.23 Limits: depth 128, input 1 GiB, string 64 MiB, number 4096 B; Reader nest cap 1024.
- D-GX.24 `get` returns a `Value` that may be `.missing` (chains without `?.`). Alt: `Value?` + if-let ladders.
  [L] candidate: optional chaining -> friction-log row.
- D-GX.25 Floats: shortest round trip, integral values keep `.0`, ECMAScript exponent thresholds (1e21 / 1e-7);
  NaN / Inf = `non_finite`. Alt: write `null` (JS).
- D-GX.26 Own float parse in `std::string::float`; `ParseInt` -> `Parse` with `type Error` so `"1.5".parse<f64>()`
  works (rule 9d).
- D-GX.27 Typed = generic `const for` over fields (UA, lead reconciliation above). Alt: table-driven over reflect
  descriptors (planner's original, rejected: runtime dispatch, slower, needs erased slot ops).
- D-GX.28 Typed: unknown fields ignored by default (serde default); `@json::DenyUnknown` opt-in; missing non-optional
  field without default = `missing_field`.
- D-GX.29 Perf gate = yyjson >= 0.9x (C, MIT, bench/fuzz only); simdjson tracked (cause: SIMD structural stage 1);
  serde_json / RapidJSON informational. Bench data fetched by hash, never committed.
- D-GX.30 JSONC preset opt-in; strict by default (n_ tests forbid lenient).
- D-GX.31 `json::file::load_file(path, &options, alloc)` lives in the os-layer leaf `json/file.cx`, fails
  `LoadError { io { pub error: io::Error }, parse { pub error: JsonError } }`; Reader users never load fs.
- D-GX.32 Text input: `parse<ref T: Text>` + `parse_bytes(Slice<u8>)` + `from_bytes(ArrayList<u8>)`; merge into
  `<ref B: Bytes>` once the D937 gap closes.
- D-GX.33 `main`-printed error shows only the kind text (`Describe` returns StringView); the position is in the fields.
  A real fix = F2 user `Format` -> friction-log row, no json-side hack.
- D-GX.94 `@json::Default` uses `Decode.default_json(r)` (zero/empty default for primitives/`String`/`ArrayList`, `null` for `T?`), with `Decode.is_optional_json()` admitting omitted JSON keys for `Option<T>` automatically; facade `std::json` exports `@json::Member` (keeping `document::Member` in `std::json::document`).
- D-GX.95 D-C294 lift allows conditional conformance statements (`collection::ArrayList<T: Decode> impl Decode;`, `Option<T: Decode> impl Decode;`) in the interface's module while keeping E0415 orphan enforcement outside it.
- D-GX.96 `Reader.{peek, get_options, error_at_token}` on `Reader` (`core`), `Writer.{key_view, string_view}` non-generic `StringView` helpers avoiding `SA.12` `store_into`, `decode_value` / `decode_text` helpers, and streaming `Writer` unified onto `io::Write` (`encode_to`, `write_value`, `write_document`, `load_reader`, using `io::ByteWriter` for allocating string output).
