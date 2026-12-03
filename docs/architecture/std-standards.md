# Std library quality bar

User 2026-11-17: std must be performant, standards-compliant and safe from the developer's view. Where a
related RFC (or other normative standard) exists, follow it closely. Applies to every `std` module (R2, R5-R8, G).

## Scope: batteries included (user 2026-11-17)

Language = C-simple; std = Go-style batteries included. Std covers what most libraries, tools, servers, games and
native apps need without third-party packages: collections, text/unicode, formatting, encoding (base64, hex,
JSON, CSV), compression, hashing + crypto + TLS (wrapped C), time/tz, files/paths/processes/env, networking + HTTP client and
server (wrapped C engines), URI, threads/sync/tasks, testing + benchmarking, logging, flags. Ecosystem packages (spec §16): GUI,
rendering (Rhift), games, assets, databases, specialized frameworks.
Breadth never costs small programs: spec §16 layers hold (allocation-free / allocating / OS-dependent); using one
facility pulls in nothing else; embeddable-library rules (R6) apply to all of std.

## Wrap, don't write: security-critical protocols (user 2026-11-17)

Std never implements its own TLS, crypto primitives or HTTP protocol engines. It wraps battle-tested C libraries
behind safe Crux APIs (Go-style surface, C engine underneath). Own code only where the standard is small and
perf matters: UTF-8/unicode, JSON, base64/hex, CSV, URI, non-crypto hashes (SipHash, CRC), formatting.

| Area | Proposed library (license) | Notes |
|---|---|---|
| TLS 1.2/1.3 + crypto primitives | AWS-LC (Apache-2.0 / ISC) | BoringSSL lineage, FIPS-off prefixed static build; landed (experimental) in `std::crypto` + `std::net::quic` |
| HTTP client | libcurl (curl, MIT-style) | AWS-LC as TLS backend; HTTP/1.1, 2, 3 (planned) |
| HTTP server | llhttp (MIT) + nghttp2 (MIT); HTTP/3 ngtcp2 + nghttp3 (MIT) | parsers/framing from C; `ngtcp2` landed (experimental) in `std::net::quic`, HTTP/2/3 planned |
| Compression | zstd (BSD-3-Clause), lz4 (BSD-2-Clause); zlib-ng (zlib) planned | `lz4` + `zstd` landed (experimental) in `std::compress`; `zlib-ng` follow-up |
| Cert trust | OS store (Windows CryptoAPI, Linux CA bundle paths) | SHA-256 pinning landed in `std::net::quic::Trust`; OS store follow-up |
| Regex | PCRE2 (BSD, pure C) w/ match/depth limits, or own linear-time engine | RE2 = C++ -> avoided (C++ runtime) |
| DNS (async) | c-ares (MIT) | system resolver fallback |
| XML (if in std) | expat (MIT) | libxml2 avoided (CVE history); entity expansion off |
| Locale collation/formatting, bidi | ICU4C (Unicode license), optional add-on, never a core std dep (C++ inside) | own: normalization, segmentation, case |
| Password hashing | Argon2 via vendored libargon2 (CC0-1.0 / Apache-2.0); AWS-LC has no Argon2 | landed (experimental) in `std::crypto::kdf` + `std::crypto::password` |
| Randomness | OS CSPRNG (BCryptGenRandom, getrandom) thin wrapper | no own CSPRNG |

Wrapper rules:
- **API designed Crux-first, not C-shaped:** design doc starts from user code (examples for common + advanced use),
  compares with Go / Rust / Python equivalents, then maps onto the C library. No C concepts leak (no init calls,
  handles, errno, out-params, callbacks with void*). Secure defaults (TLS: verify certs, TLS 1.2+, modern
  ciphers). Full feature reach: every capability of the C library reachable through the Crux API; rare knobs via
  typed config, last resort `unsafe` access to the raw handle. Streaming + future async compatible.
- **C over C++:** wrapped engines are C libraries; C++ ones (runtime, exceptions, ABI) only as optional add-ons.
- **Honest safety docs:** each module states which parts run C code; Crux API independent of the engine so an
  engine can later be replaced by pure Crux without user-visible change.
- **Async first:** no network-facing wrapper API before the R8 async I/O design (C engines' event loops integrate).
- **Stability levels:** modules marked `experimental` or `stable`; deprecation promise only for stable.
- **Prebuilt + renamed:** C libs ship prebuilt per target with prefixed/renamed symbols (R6 pipeline).
- **API review gate:** user reviews example programs + API sketch before implementation; reviewer checks
  ergonomics vs Go/Rust; changes after stable need deprecation path.
- **Embeddable** (R6 rules): vendored, static, symbols prefixed/hidden so a host linking its own OpenSSL/curl never
  clashes; no global init side effects the host can't see (explicit, idempotent, thread-safe init inside std).
- **Safe boundary:** every C call behind a Crux safe API; lengths/ownership/lifetimes checked at the boundary;
  boundary fuzzed; C errors -> specific Crux error enums; no C pointer escapes to user code.
- **Supply chain:** exact version + source hash pinned; CVE watch + update policy (security fix release within
  days); upstream test suites run in our CI; license notices shipped with binaries.
- **Build speed (P1):** C libs built once per toolchain + cached; never rebuilt on user edits; only linked when used.
- **Choice per library confirmed in its design doc** (A/B: size, build time, API stability, prefix support).

## Rules per module (gate before a module's checkbox ticks)

1. **Spec mapping:** module doc names the governing standard(s) + exact version + errata state (Unicode version
   pinned; upgrades = deliberate step with re-run conformance, never silent), lists each MUST/SHOULD it implements,
   and any deliberate deviation with reason. No deviation without a written reason.
2. **Compliance tests:** official/known conformance vectors where they exist (table below), run O0 + O2,
   Windows + Linux. Edge cases from the standard's text become named tests.
3. **Safe by default:** safe API; `unsafe` only inside the module, each block with a documented invariant
   (spec unsafe rules). Untrusted input -> `fails` error, never panic, never unbounded memory/time; size/count
   limits explicit and configurable. Constant-time where the standard or threat model requires (crypto compares).
4. **Fuzzing:** every parser/decoder fuzzed (round-trip + differential vs a reference implementation); crashes and
   limit breaches are bugs.
5. **Performance:** benchmark vs mainstream C/C++/Rust/Go implementations of the same standard (matching inputs,
   validation level); gate = parity or better; gap to best-in-class (simdjson, simdutf, ...) tracked with a
   named cause (SIMD arrives in G track); regression gate in the perf suite (P1). No allocation the caller
   didn't ask for; allocator explicit.
6. **Compatibility leniency (user 2026-11-17):** emit strictly per standard always. On input, accept common
   real-world deviations by default where strictness would break interop (e.g. unpadded base64 decode, WHATWG-style
   URLs, lenient date forms); offer a `strict` option. Never lenient where ambiguity is a security hole (HTTP
   request smuggling: conflicting Content-Length/Transfer-Encoding, header folding, bare CR; TLS; crypto; path
   traversal). Each leniency listed in the spec mapping with the compatibility reason.
7. **Crypto/TLS/HTTP:** wrapped C library (above), never own implementation; wrapper still runs Wycheproof +
   tlsfuzzer / h2spec against the Crux API; external security review of the wrapper before marked stable.
8. **Developer ergonomics:** misuse hard: types encode validated states (e.g. `StringView` = valid UTF-8), errors
   are specific enums, no silent lossy conversion (lossy = explicit function).
9. **Friendly + fast by default (user 2026-11-23):** std aims for a clean, smooth developer experience unless that
   needs a major language change (then: friction-log entry + DF / backlog row, never a std-side hack). Gate per
   module: (a) a doctested "common tasks" section in its manual chapter; each task written in Crux + Rust + Go,
   Crux within ~1.2x Rust's line count and no extra ceremony; (b) no ceremony a user must repeat: no caller-side
   storage arrays for everyday text, no `.bytes()` to pass text, `try` works where `match` was needed, `main` may
   `fails`; (c) the friendly path IS the fast path (no slower convenience layer; perf gate rule 5 runs on it);
   (d) names follow Rust / Go when the meaning is the same (`push`, `len`, `read_line`, `println`), Crux-only names
   need a reason; (e) explicit allocators stay (pay for what you use), but each allocating API has the obvious
   default reachable in one call; (f) errors print readably (`io::Error` -> "not found: <path>"). Reviewer checks
   (a)-(g) on every std step. (g) conformance methods use the short form `fn T.m`; the qualified `fn T.I.m` only
   where two conformances of `T` clash (E0416 otherwise, D701); callers then write plain `x.m(..)`.
10. **Interoperability and minimal shared contracts:**
   > When multiple APIs need the same capability with the same semantics, they use the same public contract. An API accepts the smallest contract that fully expresses what it needs.

   - **Shared foundational contracts:** Sequential byte producers and consumers standardize on `std::io::Read` and `std::io::Write` (with `std::io::WriteRef` / `std::io::ReadRef` where type-erased handles are stored). Flushing is separated into `std::io::Flush`, and owning stream wrappers expose `into_inner` and `get_mut` so ownership, finalization, and flushing stay explicit.
   - **Small capability bounds:** Accept `<ref T: Text>` for text arguments and `<ref P: PathLike>` (`StringView`, `PathView`, `Path`, `String`, `OsString`, `OsStr`) for path arguments instead of tying APIs to concrete string or buffer types.
   - **Partial-write and interrupt correctness:** Any whole-document encoder or buffered writer sitting on top of `io::Write` must handle short writes and `ErrorKind.interrupted` via `std::io::write_all` rather than assuming one `write` consumes the entire slice. Convenience string/file helpers delegate to the shared streaming path.
   - **Preserve real semantic boundaries:** Do not collapse contracts whose guarantees differ: message-boundary UDP/QUIC datagrams stay distinct from sequential byte streams, `Duration` / `Instant` / `SystemTime` remain distinct types, and bounded-input or domain-separated cryptographic APIs preserve their bounds while optionally implementing `io::Write`.
   - **Verified codebase example:** `std::json::Writer`, `std::json::write_value`, `std::json::write_document`, and `std::json::encode_to` all emit to any `std::io::Write` (`fs::File`, `io::BufWriter`, `io::ByteWriter`, `fmt::Buffer`, or `compress::zstd::FrameWriter`), `std::json::file::load_reader` reads from any `std::io::Read`, and `std::io::copy` streams bytes directly into `std::crypto::sha2::Sha256`.
   - **Mandatory API-review question:** *"Can a caller pass an existing standard-library value directly to this API, and if not, what semantic requirement prevents it?"*

## Standards map (extend as modules arrive)

| Module | Standard | Conformance source |
|---|---|---|
| `std::string::utf8` (R2) | RFC 3629, Unicode 16 ch. 3 (D92, U+FFFD best practice) | Unicode test data, Markus Kuhn stress test |
| `std::memory` allocators (R5.2) | C11 `aligned_alloc` contract (power-of-two align), object size <= `isize::MAX` | Layout overflow vectors, `testing::Failing` k-sweep + `Counting` leak check, ASan round trip |
| text/unicode (R5) | UAX #15 normalization, UAX #29 segmentation | Unicode `NormalizationTest.txt`, `GraphemeBreakTest.txt` |
| formatting / float text (R5) | IEEE 754-2019, shortest round-trip | Ryu/Grisu vectors, round-trip fuzz |
| base64/hex (R7) | RFC 4648 | RFC 4648 §10 vectors |
| JSON (R7) | RFC 8259 (+ I-JSON RFC 7493 option) | JSONTestSuite |
| compression (R7 / NC, experimental) | RFC 8878 zstd, LZ4 block & frame; RFC 1950/1951/1952 planned | RFC / zstd golden corpus, lz4 frame vectors, differential + fuzz |
| hashing (R7 / NC, experimental) | FIPS 180-4 SHA-2, FIPS 202 SHA-3, RFC 7693 BLAKE2, BLAKE3; SipHash for maps | NIST CAVP vectors, Wycheproof, official BLAKE3 vectors |
| AEAD / KDF / password / signatures (NC, experimental) | FIPS 197 + SP 800-38D AES-GCM, RFC 8439 ChaCha20-Poly1305, RFC 5869 HKDF, RFC 9106 Argon2, RFC 8032 Ed25519, RFC 7748 X25519 | Wycheproof AEAD/HKDF/EdDSA/X25519, RFC 9106 vectors, PHC parser fuzz |
| checksums (R7) | CRC-32 (ISO-HDLC / RFC 1952) | reference vectors |
| UUID (R7) | RFC 9562 | RFC appendix vectors |
| time (R6) | RFC 3339, ISO 8601 profile; TZif RFC 9636 | RFC examples, IANA tzdb |
| paths/files (R6) | POSIX.1-2024, Win32 path rules | platform conformance tests |
| URI (R7/R8) | RFC 3986, RFC 3987 IRI | RFC examples, WHATWG differential (informational) |
| networking (R8 / NC, experimental) | RFC 768 UDP, RFC 4291/5952 IPv6 text, RFC 3168 ECN; RFC 9293 TCP planned | address/ECN unit + UDP loopback GSO/GRO tests |
| QUIC (NC, experimental) | RFC 9000 QUIC v1, RFC 9001 QUIC-TLS (TLS 1.3), RFC 9221 unreliable datagrams | packet/lossy fuzz (`10^6`/`10^5`), Retry/Reset/rebind tests, `msquic` 2.5.12 bidirectional interop |
| HTTP (later) | RFC 9110, 9112, 9113, 9114 | h2spec, differential |
| TLS (later, likely bind) | RFC 8446 | tlsfuzzer, Wycheproof |
