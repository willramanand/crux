# Vortex net, crypto, compression: QUIC, std::crypto, LZ4 + zstd (NC)

Input: gap audit 2026-11-27 (G6, G7, G10). Scope approved by user 2026-11-27; runs after P2 + VG
(vortex-go-gaps). Needs from VG: `time::Instant` (VG step 1: ngtcp2 timestamps), `crux bench` (VG step 2:
perf gates), `random::os` (VG step 4: keys, CIDs, salts, retry secrets). Does not need PK.2: std libs use the
vendored pipeline (prebuilt, prefixed), PK.2 only adds one clash row (step 1). UA chunk hand impl
(user-annotations "Custom serialization") calls `compress::lz4`: no API overlap.

## Problem
- G6: QUIC = one line (ROADMAP.md:1977 "QUIC wrap in R9"). No sockets in std; R9 networking row open
  (ROADMAP.md:2060-2061). PV: msquic streams + RFC 9221 DATAGRAM, self-signed cert + hash pinning. Windows
  reactor = WaitForMultipleObjectsEx, 63 handles, "IOCP joins with sockets" (stdlib/std/task/reactor.cx:2-5,
  D1082 async.md:124-127). C engines register through the reactor hook (async.md:58).
- G7: no std crypto. `std::hash` = SipHash-1-3 only (stdlib/std/hash.cx:1-4). AWS-LC 5.12.0 libcrypto + libssl
  vendored + prefixed (third_party/vendor/aws-lc/MANIFEST:5, ROADMAP.md:1260-1263). No std module binds any
  vendored lib: `module_vendor_links` table empty (src/modules.cpp:1004-1008), "first std module binding vendored
  C" still open (vendored-c.md:88-89). PV uses Ed25519, HMAC-SHA256, SHA-256, RAND, CRYPTO_memcmp, plus self-signed
  X.509 (G6) and an admin KDF.
- Argon2 claim wrong (std-standards.md:33 "Argon2 via AWS-LC"). The recipe = upstream crypto_objects list
  (aws-lc/recipe.toml:2): scrypt.c at :122, PKCS#5 at :156, no argon2 file. PBKDF2 / HKDF sit in the FIPS module
  (bcm.c :125); Argon2 is not FIPS. -> AWS-LC has no Argon2.
- G10: no LZ4. std-standards.md:27 = zlib-ng + zstd; zstd has a vendored-c.md:47 row but no recipe
  (third_party/vendor = aws-lc, c-ares, curl, nghttp2, zlib-ng). lz4 README: LZ4 780 / 5060 MB/s vs zstd -1
  512 / 1570 -> LZ4 for net chunks, zstd for saves.
- `io::ErrorKind` has no `invalid_data` (stdlib/std/io/error.cx:22-52), so a decoding `io::Read` has no kind for
  corrupt input.

## Approach
### Shared seam: std binds vendored C
- Policy unchanged: std wraps, never writes TLS, crypto or protocol engines (std-standards.md:16-20, rule 7 :80).
  Every lib goes through the vendored pipeline: MANIFEST pin + sha256, recipe, prefix `crux_<lib>_<maj>_<min>_`,
  `--check-symbols`, notices.
- Raw bindings are generated, not hand-written. `crux bind-c` reads the installed prefixed header through a
  per-lib allow-list (`bind.toml`: only the fns + types std calls, to keep compile time low, F-005). New
  `--strip-prefix` emits `@link::name("crux_lz4_1_10_LZ4_decompress_safe") extern C fn LZ4_decompress_safe(..)`, so
  wrappers keep upstream names across pin bumps. The output is committed as `stdlib/std/sys/vendor/<lib>.cx`
  (platform layer); a drift ctest regenerates it and diffs.
- One `module_vendor_links` row per leaf (`std.compress.lz4 -> lz4`, ...). A program links only the archives of
  the leaves it reaches; hello world is unchanged.
- Layer: compress / crypto / net leaves = os (vendored C needs the C runtime; std-organization.md:52-60).
- Fuzz legs link ASan + fuzzer-instrumented archives (`vendor_c.py build --sanitize`, test only, never shipped).

### G10 compression
- lz4 1.10.x, `lib/` only (BSD-2-Clause; GPL-2 `programs/` not taken):
  - block API (fast + HC levels);
  - linked-block stream (history spans messages: one encoder per QUIC stream or save file);
  - frame format (lz4_Frame_format.md, content checksum on by default);
  - dictionaries.
- zstd 1.5.x, `lib/` (BSD-3-Clause chosen), RFC 8878:
  - single thread (ZSTD_MULTITHREAD off);
  - Linux amd64 decode asm renamed by objcopy (vendored-c.md:26); Windows uses the C path (upstream turns the asm
    off on the MSVC ABI);
  - dictionaries + ZDICT training (palette-heavy chunk saves).
- Shared shape for both:
  - one-shot into caller memory, plus an allocating `*_to(&mut ArrayList<u8>)` twin (rule 9e);
  - streaming `io::Write` / `io::Read` adapters (BufWriter shape, io/buffered.cx:33);
  - `compress::Limits` (max_output, window_log_max) checked before any allocation;
  - untrusted input -> `compress::Error`, never a panic; io adapters map it to the new `ErrorKind.invalid_data`.

### G7 std::crypto over AWS-LC (+ BLAKE3, Argon2 in C)
- AWS-LC calls:
  - hashes: SHA-2 (256 / 384 / 512 / 512-256), SHA-3 + SHAKE, BLAKE2b-256;
  - MAC + KDF: HMAC, HKDF (RFC 5869), PBKDF2 (RFC 8018), scrypt (RFC 7914, memory cap);
  - signatures + key agreement: Ed25519 (RFC 8032), X25519 (RFC 7748);
  - AEAD: AES-128 / 256-GCM, ChaCha20-Poly1305 (RFC 8439), XChaCha20-Poly1305, AES-256-GCM-SIV (RFC 8452).
- BLAKE3: official C impl at the same pin as third_party/blake3/MANIFEST. Intrinsics files get per-file ISA flags
  through a new recipe key `source_flags`, whose allow-list holds only `-msse2 -msse4.1 -mavx2 -mavx512f -mavx512vl`.
  Upstream runtime dispatch.
- Argon2: vendored libargon2 (RFC 9106 reference impl, CC0-1.0 OR Apache-2.0):
  - id / i / d, lanes, secret K, data X -> RFC 9106 sec 5 vectors run exactly;
  - `opt.c` SSE2 baseline; lanes run on p-1 C-only threads per call (`threads = false` opt-out);
  - PHC string encode / parse is Crux code, bounded, caps checked before any allocation.
- Entropy comes only from VG `random::os` (std-standards.md:34): keygen = `random::os` seed ->
  `ED25519_keypair_from_seed`. No second CSPRNG API.
- Constant-time rules (rule 3):
  - secrets are compared only through `crypto::constant_time_eq` (CRYPTO_memcmp); lengths are public;
  - secret types (`ed25519::SigningKey`, `x25519::Secret`, `aead::Key`, `Hmac`, `quic::Identity`): no `ops::Eq`;
    `fmt::Describe` prints `SigningKey(redacted)`; `drop fn` wipes (OPENSSL_cleanse); moves may leave copies
    (documented, same limit as Rust zeroize);
  - wrapper code never branches on or indexes by secret bytes: it passes pointers + lengths only;
  - one failure per class: AEAD open -> `.authentication_failed` with `out` zeroed; verify -> `.bad_signature`.

### G6 QUIC: ngtcp2 on AWS-LC, sans-IO core
- Engine = ngtcp2 (C, MIT). It is sans-IO (the app owns UDP + clock -> fits the reactor), has an RFC 9221 API, and
  `libngtcp2_crypto_boringssl` builds on aws-lc (audit). It runs no threads of its own, so no G14 foreign-thread
  callbacks. No nghttp3 (no HTTP/3 need); std HTTP/3 reuses ngtcp2 later (std-standards.md:26).
- `std::net` UDP slice (split out of R9):
  - `IpAddr` / `SocketAddr` (RFC 4291 forms, RFC 5952 text);
  - `UdpSocket`, sync calls + reactor leaves;
  - batch I/O: Linux GSO UDP_SEGMENT + GRO + sendmmsg / recvmmsg, Windows USO / URO (WSASendMsg / WSARecvMsg);
  - ECN cmsg, DF bit for DPLPMTUD (RFC 8899);
  - Windows wake source = a WSAEventSelect event (fits D1082); Winsock init through `sync::Once`.
- `quic::Engine` (sans-IO):
  - datagrams in, transmits out, `now: Instant` passed explicitly, `next_timeout`;
  - conns live in a slot table with stable addresses (ngtcp2 user_data points into it);
  - handles = `ConnId { slot, generation }` + `StreamId` (RFC 9000 sec 2.1); a stale id -> `.stale`;
  - an event queue; reads and writes go into caller memory;
  - Vortex can drive it from its tick and from deterministic lossy-link tests.
- `quic::Endpoint` = Engine + UdpSocket + timer. `async fn next` registers the socket + timer through
  `cx.register`; a sync `pump(budget)` serves tick loops.
- TLS:
  - TLS 1.3 only (RFC 9001); ALPN required (RFC 7301);
  - server `Identity.self_signed` = ECDSA P-256 + X.509 v3 built with AWS-LC (SAN names, 14-day default validity:
    the WebTransport serverCertificateHashes model);
  - client `Trust.pinned` checks SHA-256 of the leaf DER in `SSL_CTX_set_custom_verify`, constant time against
    each pin; no fallback, no skip-verify knob;
  - `Trust.system` (OS store) waits for the R9 cert-store design step (ROADMAP.md:2060).
- Streams: bidi + uni, partial write = flow control, FIN / RESET_STREAM / STOP_SENDING, urgency 0-7. Send order:
  datagrams, then streams by urgency, round robin within one urgency.
- Datagrams: `max_datagram_frame_size` transport param; a payload over `max_datagram_size` -> `.too_large`; ack
  and lost events.
- Limits (`quic::Limits`, defaults documented):
  - conns, streams per conn, stream + conn windows (they bound receive buffers), datagram queue;
  - handshake timeout, idle timeout, keep-alive;
  - Retry once handshakes in flight > `retry_above` (64); token + stateless-reset keys from `random::os`.
- Congestion control CUBIC (BBR option). 0-RTT and resumption off. QUIC v1 only.
- One Endpoint = one thread (Transfer, not Share). Vortex: the net thread owns it, the sim thread talks to it over
  `sync::channel`.

## API sketch
```c
// std::compress (facade: shared error + limits)
pub enum Error { corrupt, output_too_small, limit_exceeded, checksum_mismatch, unsupported, io { error: io::Error } }
pub struct Limits { pub max_output: u64; pub window_log_max: u8; }       // Limits.new(): 1 GiB, 27
// std::compress::lz4
pub enum Level { fast { acceleration: u32 }, high { level: u8 } }       // fast 1 = LZ4 default, high = HC 1..12
pub fn compress_bound(len: usize): usize;
pub fn compress(src: Slice<u8>, dst: SliceMut<u8>, level: Level): usize fails compress::Error;
pub fn compress_to(src: Slice<u8>, out: &mut ArrayList<u8>, level: Level) fails compress::Error;
pub fn decompress(src: Slice<u8>, dst: SliceMut<u8>): usize fails compress::Error;   // LZ4_decompress_safe
pub fn StreamEncoder.new(level: Level, dictionary: Slice<u8>): StreamEncoder fails compress::Error;
pub fn StreamEncoder.compress(self: &mut Self, src: Slice<u8>, dst: SliceMut<u8>): usize fails compress::Error;
pub fn StreamDecoder.decompress(self: &mut Self, src: Slice<u8>, dst: SliceMut<u8>): usize fails compress::Error;
pub struct FrameWriter<W: io::Write> impl io::Write { .. }
pub fn FrameWriter.new(inner: W, options: FrameOptions): Self fails compress::Error;
pub fn FrameWriter.finish(self: &mut Self) fails compress::Error;
pub struct FrameReader<R: io::Read> impl io::Read { .. }
pub fn FrameReader.new(inner: R, limits: compress::Limits): Self;
// std::compress::zstd: same shape; level: i32 (-7..22); Dictionary.train / from_bytes; Encoder / Decoder
pub fn decompress(src: Slice<u8>, dst: SliceMut<u8>, limits: compress::Limits): usize fails compress::Error;

// std::crypto
pub enum Error { invalid_length, bad_signature, authentication_failed, params_out_of_range, malformed,
                 unsupported, entropy { error: io::Error } }
pub fn constant_time_eq(a: Slice<u8>, b: Slice<u8>): bool;
pub fn Sha256.update(self: &mut Self, bytes: Slice<u8>);                // sha2::{Sha256, Sha384, Sha512, Sha512_256}
pub fn Sha256.finish(self: &mut Self): u8[32];                          // resets; sha3, blake2, blake3 same shape
pub fn sha256(bytes: Slice<u8>): u8[32];
pub fn Blake3.keyed(key: &u8[32]): Blake3;
pub fn Blake3.derive_key(context: StringView): Blake3;
pub fn Blake3.finish_xof(self: &Self, out: SliceMut<u8>);
pub fn Hmac.new(algorithm: hmac::Algorithm, key: Slice<u8>): Hmac;      // Algorithm { sha256, sha384, sha512 }
pub fn Hmac.finish(self: &mut Self, out: SliceMut<u8>): usize fails crypto::Error;
pub fn Hmac.verify(self: &mut Self, tag: Slice<u8>) fails crypto::Error;          // constant time
pub fn hkdf::expand(algorithm: hmac::Algorithm, prk: Slice<u8>, info: Slice<u8>, out: SliceMut<u8>) fails crypto::Error;
pub fn SigningKey.generate(): SigningKey fails crypto::Error;          // ed25519; seed from random::os
pub fn SigningKey.from_seed(seed: &u8[32]): SigningKey;
pub fn SigningKey.sign(self: &Self, message: Slice<u8>): Signature;
pub fn SigningKey.verifying_key(self: &Self): VerifyingKey;
pub fn VerifyingKey.verify(self: &Self, message: Slice<u8>, signature: &Signature) fails crypto::Error;
pub fn Key.new(algorithm: aead::Algorithm, bytes: Slice<u8>): Key fails crypto::Error;
pub fn Key.seal(self: &Self, nonce: Slice<u8>, aad: Slice<u8>, plain: Slice<u8>, out: SliceMut<u8>): usize fails crypto::Error;
pub fn Key.open(self: &Self, nonce: Slice<u8>, aad: Slice<u8>, sealed: Slice<u8>, out: SliceMut<u8>): usize fails crypto::Error;
pub fn Sealer.new(key: aead::Key, prefix: u32): Sealer;                 // 96-bit counter nonce, refuses wrap
pub fn password::hash(password: Slice<u8>, params: password::Params, out: &mut String) fails crypto::Error;  // PHC
pub fn password::verify(password: Slice<u8>, phc: StringView, caps: password::Params) fails crypto::Error;
pub fn kdf::argon2(variant: kdf::Argon2, password: Slice<u8>, salt: Slice<u8>, secret: Slice<u8>, data: Slice<u8>,
                   params: password::Params, out: SliceMut<u8>) fails crypto::Error;   // + kdf::pbkdf2, kdf::scrypt

// std::net
pub enum IpAddr { v4 { addr: Ipv4Addr }, v6 { addr: Ipv6Addr } }
pub struct SocketAddr impl ops::Eq, hash::Hash, fmt::Describe { pub ip: IpAddr; pub port: u16; }
pub fn UdpSocket.bind(addr: SocketAddr, options: UdpOptions): UdpSocket fails io::Error;
pub fn UdpSocket.send_batch(self: &Self, batch: &Batch) fails io::Error;     // GSO / USO when present
pub fn UdpSocket.readable(self: &Self): Readable from self;                 // task leaf
// std::net::quic
pub struct ConnId impl ops::Eq, hash::Hash { slot: u32; generation: u32; }
pub enum Event { connected { conn: ConnId }, incoming { conn: ConnId, remote: net::SocketAddr },
                 stream_opened { conn: ConnId, stream: StreamId }, readable { conn: ConnId, stream: StreamId },
                 writable { conn: ConnId, stream: StreamId }, stream_reset { conn: ConnId, stream: StreamId, code: u64 },
                 datagram { conn: ConnId }, datagram_lost { conn: ConnId, id: u64 },
                 closed { conn: ConnId, reason: CloseReason } }
pub fn Identity.self_signed(names: Slice<StringView>, validity: Duration): Identity fails quic::Error;
pub fn Identity.cert_hash(self: &Self): u8[32];
pub enum Trust { pinned { hashes: ArrayList<u8[32]> } }                     // `system` after the R9 store step
pub fn Engine.server(config: ServerConfig): Engine fails quic::Error;     // sans-IO
pub fn Engine.connect(self: &mut Self, now: Instant, remote: net::SocketAddr, name: StringView): ConnId fails quic::Error;
pub fn Engine.handle_datagram(self: &mut Self, now: Instant, from: net::SocketAddr, bytes: Slice<u8>, ecn: u8);
pub fn Engine.poll_transmit(self: &mut Self, now: Instant, out: &mut Transmit): bool;
pub fn Engine.next_timeout(self: &Self): Instant?;
pub fn Engine.poll_event(self: &mut Self): Event?;
pub fn Engine.write(self: &mut Self, conn: ConnId, stream: StreamId, bytes: Slice<u8>, fin: bool): usize fails quic::Error;
pub fn Engine.read(self: &mut Self, conn: ConnId, stream: StreamId, out: SliceMut<u8>): usize fails quic::Error;
pub fn Engine.send_datagram(self: &mut Self, conn: ConnId, bytes: Slice<u8>): u64 fails quic::Error;
pub fn Engine.recv_datagram(self: &mut Self, conn: ConnId, out: SliceMut<u8>): usize? fails quic::Error;
pub fn Endpoint.bind(addr: net::SocketAddr, engine: Engine): Endpoint fails quic::Error;
pub async fn Endpoint.next(self: &mut Self): Event fails quic::Error;     // leaf form per frame_loop.cx:169 if needed
pub fn Endpoint.pump(self: &mut Self, budget: Duration) fails quic::Error;
pub fn Endpoint.engine(self: &mut Self): &mut Engine from self;
```

## File map
- `third_party/vendor/{lz4,zstd,blake3,argon2,ngtcp2}/`: MANIFEST, recipe.toml, LICENSE*, bind.toml.
  `third_party/vectors/{wycheproof,cavp}/MANIFEST`: pinned fetch.
- Scripts: `scripts/vendor_c.py` (`source_flags`, `--sanitize`, ngtcp2 on aws-lc headers as curl did, D-C26);
  `scripts/gen_vendor_bindings.py` (new).
- Compiler: `src/bind_c/*` (`--strip-prefix`), `src/bind_c/manifest.hpp:22`; `src/modules.cpp:989`
  (`std.net` -> ws2_32 row) and `:1008` (vendor rows); `CMakeLists.txt` (`vendor-<lib>` + `vendor-bindings` ctests).
- std:
  - `stdlib/std/sys/vendor/{lz4,zstd,awslc,blake3,argon2,ngtcp2}.cx` (generated);
  - `stdlib/std/compress.cx` + `compress/{error,lz4,zstd}.cx`;
  - `stdlib/std/crypto.cx` + `crypto/{error,sha2,sha3,blake2,blake3,hmac,hkdf,ed25519,x25519,aead,kdf,password}.cx`;
  - `stdlib/std/net.cx` + `net/{addr,udp}.cx` + `net/quic.cx` + `net/quic/{engine,tls,endpoint}.cx`;
  - `stdlib/std/io/error.cx:22` (`invalid_data`); `sys/windows.cx` + `sys/posix.cx` (socket externs).
- Tests:
  - `tests/vectors/{lz4,hmac_rfc4231,hkdf_rfc5869,ed25519_rfc8032,x25519_rfc7748,argon2_rfc9106,scrypt_rfc7914,ipv6_rfc5952}.json`;
  - `tests/fuzz/{lz4,zstd,phc,ipaddr,quic_packet,quic_link}`; `tests/std_os` (net rows); `tests/interop/msquic`
    (test twin, never shipped).
- Benchmarks: `benchmarks/{compress,crypto,quic}/` + `benchmarks/data` (PV chunk corpus).
- Docs: std-standards.md:24-34 + map rows; vendored-c.md:37-48; manual chapters; docs/std-index.md; ROADMAP R7
  (:1981), R9 (:2060), :1977.

## Steps (lanes: A = 1, 2; B = 3, 4 after 1 merges; C = 5, then 6 after 3, then 7, 8)
1. [O] Seam + LZ4: bind-c `--strip-prefix`, gen script + allow-lists, first `module_vendor_links` row,
   `--sanitize` archives, lz4 recipe, `compress` facade + `lz4` leaf, `ErrorKind.invalid_data`.
   Check:
   - ctests `vendor-lz4` (cold build, `--check-symbols`) and `vendor-bindings` (regen == committed; fails after a
     hand edit);
   - compressed bytes == pinned lz4 CLI for 12 inputs x 3 levels (`tests/vectors/lz4.json`); round trip O0 + O2,
     Win + Linux;
   - 14 malformed rows (zero offset, offset before start, literal overrun, truncated, bad checksum, header claim >
     max_output) -> exact error, no panic;
   - `crux fuzz` block / frame / round trip, 10^6 runs each on ASan archives, 0 findings; upstream `frametest` +
     `fuzzer` short mode pass;
   - size gate: hello unchanged; an lz4 program pulls no aws-lc and its notices list lz4 only;
   - safe-vs-raw bench pair <= 1.02 on the PV chunk corpus (<= 4 MiB);
   - if PK.2 has landed: user c-source lz4 + std lz4 in one link, no clash.
2. [O] zstd leaf (one-shot, Encoder / Decoder, Dictionary + train, limits).
   Check:
   - upstream golden-decompression + golden-dictionaries decode exactly;
   - compressed bytes == zstd CLI at levels -5, 1, 3, 19;
   - windowLog 28 frame -> `.limit_exceeded` at the default, ok with cap 28; skippable + concatenated frames;
     dict train + round trip;
   - fuzz decode + round trip 10^6; upstream `fuzzer` / `zstreamtest` short mode;
   - Linux asm vs C A/B recorded (D-C25 pattern); safe-vs-raw <= 1.02; size gate.
3. [O] crypto I: facade, sha2, sha3, blake2, blake3 (`source_flags`), hmac, hkdf, ed25519, x25519, secret rules.
   Check:
   - vectors: CAVP SHAVS Short + Long + Monte, CAVP SHA3 / SHAKE, third_party/blake3/test_vectors.json (keyed,
     derive_key, XOF), RFC 4231 sec 4.2-4.8, RFC 5869 A.1-A.3, RFC 8032 sec 7.1, RFC 7748 sec 5.2 + 6.1;
   - Wycheproof hmac / hkdf sha{256,384,512}, ed25519, x25519 (valid accepted, invalid refused); all vectors O0 +
     O2, Win + Linux;
   - 10^4 random update splits == one shot;
   - rows: `==` on SigningKey -> E-code; fmt prints redacted; O2 IR keeps the cleanse call in drop;
   - llvm-readobj: a sha2-only exe has no `.CRT$XCU` / `.init_array` entry from AWS-LC and no libssl object;
   - `vendor-blake3` refuses a non-ISA `source_flags` entry;
   - safe-vs-raw <= 1.02 (SHA-256 64 B / 1 MiB, BLAKE3, Ed25519 sign + verify); Rust sha2 / blake3 / ring and Go
     numbers recorded (informational); dudect `constant_time_eq` |t| < 4.5 (Linux, informational).
4. [X] crypto II: aead + Sealer, kdf (pbkdf2, scrypt, argon2), password (PHC). **Security review: crypto, steps
   3-4.** (`docs/audits/2026-11-28-nc-crypto-security.md`)
   Check:
   - Wycheproof aes_gcm, chacha20_poly1305, xchacha20_poly1305, aes_gcm_siv, pbkdf2 (where the pin has them);
   - RFC 8439 sec 2.8.2, RFC 8452 App. C, RFC 7914 sec 11-12, RFC 9106 sec 5.1-5.3 (d, i, id exact);
   - flip each byte of ciphertext / tag / aad / nonce -> `.authentication_failed` with out all zero; wrong lengths
     -> `.invalid_length`; Sealer at counter max refuses (never wraps);
   - PHC fuzz 10^6, 0 findings; over-cap m / t / p -> `.params_out_of_range` with 0 bytes allocated (Counting);
   - argon2 t=3, m=64 MiB, p=4 vs the reference CLI at the same pin <= 1.05; libsodium p=1 recorded.
5. [X] std::net UDP slice (addresses, UdpSocket, reactor leaves, batch I/O, ECN, DF).
   Check:
   - RFC 5952 sec 4 + RFC 4291 sec 2.2 / 2.5.5 vectors; text round trip;
   - parse fuzz 10^6, differential vs a committed corpus produced by Rust `std::net`;
   - loopback v4 / v6 / dual-stack;
   - `OsReactor.block_on` wakes on a datagram; drop deregisters (`len() == 0`);
   - a 64 KiB GSO send arrives as N segments; GRO / URO coalesce (feature-detect, skip with reason); ECN round trip;
   - TSan with two threads (Linux); readobj: hello has no ws2_32 import, a net program has it; size gate.
6. [X] QUIC I: ngtcp2 vendoring, Engine, Identity, Trust.pinned, streams, Endpoint (async + pump).
   Check:
   - `vendor-ngtcp2` (prefixed, on prefixed AWS-LC headers); upstream unit tests;
   - two-Engine in-memory harness, fake clock: handshake, 1 MiB bidi echo, 1000 streams, uni, FIN / RESET /
     STOP_SENDING, idle close, partial writes;
   - wrong pin or no pin -> `.pin_mismatch` with 0 app bytes either way; ALPN mismatch refused; TLS 1.2 refused;
   - the Identity cert parses with AWS-LC X509 (SAN, validity);
   - loopback async + pump, Win + Linux;
   - size: quic links ngtcp2 + ssl + crypto; a crypto-only program links no ssl.
7. [X] QUIC II: datagrams, limits, Retry, stateless reset, migration, stale ids, fuzz, interop. **Security review:
   net.**
   Check:
   - datagram rows: too_large, lost events on a 30% loss link, disabled -> `.unsupported`;
   - limit rows: receive buffer never > window (Counting); Retry at 65 handshakes; stateless reset; NAT rebind
     mid-transfer completes; stale ids -> `.stale`;
   - fuzz: packet fuzz into a server Engine 10^6 (seeds = captured Initials); lossy-link fuzz 10^5 (loss / reorder
     / dup / corrupt / MTU drop x random API ops; invariants: stream bytes in order exactly once, memory <= limits,
     no panic); upstream ngtcp2 fuzzers 10 min each on ASan archives;
   - interop with msquic 2.5.11 (PV pin, Schannel, test twin), both directions: pin, 100 streams, 20 Hz datagrams
     for 60 s, close codes; quic-interop-runner subset informational when docker is present.
8. [X] Perf parity + phase end.
   Check:
   - `benchmarks/quic/run.py`, loopback: 32 clients, 20 Hz x 256 B datagrams both ways + a 16 MiB chunk stream
     each, plus one 1 GiB stream; Crux vs msquic twin, 5 paired rounds, CPU time;
   - gates: server CPU ns/byte <= 1.10x, p99 datagram latency <= msquic + 0.2 ms, bulk >= 0.90x, Win + Linux
     (Linux msquic: skip with reason if it cannot be built);
   - a miss -> named cause + follow-up row (IOCP / RIO, io_uring, sharding), never merged as a pass;
   - docs: manual common tasks in Crux / Rust / Go (rule 9a), std-index, std-standards map + fix :33,
     vendored-c table, ROADMAP rows;
   - phase_bench, gates.ps1 full, security sign-off; every module `experimental`.

## Verification
- Per step: targeted rows -> fast tier per commit -> full Debug on the tip. Every new guard is shown failing on old
  code.
- Every vector suite runs O0 + O2, Win + Linux (rule 2). No Linux leg is left as debt (unlike c-ares / curl,
  vendored-c.md:104).
- Fuzz: ASan + fuzzer archives on Linux; 0 findings to merge.
- Perf: paired rounds on one box, CPU time, quiet-wait (shared-bench-host rule); safe-vs-raw pairs gate wrapper
  overhead; cross-language numbers are informational except the QUIC gate.
- Size: hello unchanged at every step; each leaf pulls only its archive (readobj / map rows).
- User-visible: Vortex play-test of a client against a Crux server (kiln_net on `quic`) once V11 net starts.

## Format-bump plan
- Step 1: bind-c `generator_version` 8 -> 9 (src/bind_c/manifest.hpp:22), because emitted text gains
  `@link::name`. Manifest schema stays 1 (`--strip-prefix` is a CLI flag).
- Step 3: the recipe schema gains `source_flags` (additive; vendor_c.py refuses unknown keys). No toolchain cache
  tag changes.
- No bump:
  - `crux-link-3`: vendored install files are already hashed into the link identity (vendored-c.md:487-489);
  - `crux.lock`: std libs ship with the toolchain;
  - `crux-runtime-8`: runtime untouched;
  - `ErrorKind.invalid_data`: a std source change, content-hashed.
- Wire / file formats are external standards (QUIC v1, PHC, LZ4 frame, RFC 8878); none are Crux-owned.

## Security review
- Step 1 (medium): new toolchain inputs only. Recipes and `bind.toml` take typed fields; `--sanitize` archives are
  never installed.
- Step 4 (high), crypto:
  - constant-time compare; secret wipes; out zeroed on failure;
  - nonce reuse made hard (Sealer); PHC caps checked before allocation;
  - one error per class; entropy only from `random::os`.
- Step 7 (high), net:
  - anti-amplification (ngtcp2) + Retry; conn / stream / buffer / datagram caps; handshake + idle timeouts;
  - stale handles; strict pinning; TLS 1.3 only; no 0-RTT; callback bounds (sizes from ngtcp2 checked against
    caller buffers).
- Decompression (steps 1-2): output caps, header claims never sized for allocation, window cap.
- Supply chain:
  - 5 new pins (MANIFEST + sha256) with CVE-watch rows (vendored-c step 8 policy);
  - `source_flags` allow-list; `--check-symbols` as a hard gate;
  - the msquic twin is test-only.
- Each mitigation gets a fixture in its step. External review before any module turns `stable` (rule 7).

## Open calls (default taken; D-GX.57..D-GX.75)
- D-GX.57 QUIC = ngtcp2 bound in std. Not msquic (2nd TLS stack, foreign worker threads -> G14). Not own Crux QUIC now;
  that is a backlog row, differential vs ngtcp2 in the step-7 harness, swapped in only at parity.
- D-GX.58 Home = `std::net::quic`, experimental; kiln_net builds on it. Alt: a kiln_net package via PK.2 c-source.
- D-GX.59 API = public sans-IO `Engine` + `Endpoint`, id handles + event queue. Alt: quinn-style shared Connection /
  Stream objects.
- D-GX.60 Trust v1 = SHA-256 cert pinning + self-signed P-256, 14-day default validity, no skip-verify. CA trust after
  the R9 store step.
- D-GX.61 0-RTT off, resumption off, QUIC v1 only (RFC 9369 v2 later).
- D-GX.62 Windows datapath = WSAEventSelect + WFMO (D1082) + USO / URO. IOCP / RIO only if the step-8 gate misses;
  io_uring later (D1060).
- D-GX.63 One Endpoint per thread. Multi-core sharding (SO_REUSEPORT + CID routing) only on a measured Vortex need.
- D-GX.64 Gate numbers (1.10x CPU/byte, +0.2 ms p99, 0.90x bulk) vs msquic on loopback.
- D-GX.65 Argon2 = vendored libargon2 (RFC reference, exact sec 5 vectors). Not libsodium (fixed p=1, misses RFC 9106
  vectors, 2nd crypto lib); not Monocypher. Lane threads on by default. AVX2 dispatch only if more than 1.2x behind
  libsodium per lane.
- D-GX.66 PHC verify caps by default: m <= 1 GiB, t <= 10, p <= 16; caller may raise them.
- D-GX.67 Ed25519 = pure RFC 8032 (AWS-LC canonical-S verify); no ph / ctx / ZIP-215. X25519 added (same engine;
  not in G7's list).
- D-GX.68 Secrets: no Eq, redacted fmt, wiped on drop; leftover copies from moves documented.
- D-GX.69 Bind lz4 + zstd now. Own Crux LZ4 decoder = backlog row (memory-safe decode + bounds-check-elision
  benchmark), swapped in at <= 1.02. zlib-ng std binding = R7 follow-up on the same seam.
- D-GX.70 zstd single-thread (no hidden threads); Linux asm via objcopy, Windows C path.
- D-GX.71 Bindings: generated from allow-lists, committed, drift ctest, `@link::name` keeps upstream names. Alt:
  hand-written externs (rejected: ngtcp2 / AWS-LC structs).
- D-GX.72 Layer = os for compress / crypto / net; `sys::vendor` = platform.
- D-GX.73 Wycheproof / CAVP / zstd golden vectors fetched at a pin into the vendor cache (D-C3); small RFC vectors
  committed.
- D-GX.74 One shared `compress::Error`. Alt: one enum per codec.

- D-GX.75 `third_party/vendor/_bind_sys/` provides minimal portable C99 standard headers
  (`--system-include`) so `scripts/gen_vendor_bindings.py` invokes `crux bind-c --target linux-x64`
  identically on Windows and Linux without host SDK drift; `vendor_root()` in `src/codegen/link.cpp`
  falls back to `<exe_dir>/vendor-stage` (`CRUX_VENDOR_STAGE`) when `<prefix>/lib/crux/vendor` is
  absent, leaving `vendor_root_for()` unchanged.
- D-GX.76 `vendor_c.py` `recipe.toml` supports optional `extract_paths` (`["LICENSE", "lib"]` for
  zstd 1.5.7, whose `tests/cli-tests/bin/{unzstd,zstdcat}` ship symlinks) so unused non-library
  directories are skipped while path-traversal checks run on all members and symlinks/devices inside
  selected paths remain strictly refused.
- D-GX.77 `third_party/vendor/zstd/recipe.toml` allows `"clock"` (used by `dictBuilder/{cover,fastcover}.c`)
  and restores `crux_zstd_1_5_ZSTD_isError` after `zstd_common.c`'s `#undef ZSTD_isError` via `[[generate]]`
  when `CRUX_ZSTD_PREFIX_INTERNAL_H` is active in pass 2.
- D-GX.78 `third_party/vendor/aws-lc/recipe.toml` defines `BORINGSSL_NO_STATIC_INITIALIZER` so AWS-LC
  emits zero `.CRT$XCU` / `.init_array` global constructors (no pre-main runtime hooks); `std::crypto`
  entry points call `CRYPTO_library_init()` (thread-safe `CRYPTO_once`) lazily for CPUID acceleration.

## Implementation notes
- Landed `NC.0`–`NC.8` as `experimental` across `std::compress` (`lz4` 1.10.0, `zstd` 1.5.7), `std::crypto` (`AWS-LC` FIPS-off with `BORINGSSL_NO_STATIC_INITIALIZER`, `libargon2`, pure-Crux `BLAKE3`), `std::net` (`addr`, `udp`), and `std::net::quic` (`ngtcp2` 1.26.0 + `AWS-LC` TLS 1.3).
- Security reviews recorded in `docs/audits/2026-11-28-nc-crypto-security.md` (NC.4) and `docs/audits/2026-11-28-nc-net-security.md` (NC.7); manual reference in `docs/manual/28-net-crypto-compress.md`.
- Paired loopback QUIC benchmark (`benchmarks/quic/2026-11-28-windows.json`, 5 interleaved rounds on Windows 11, `std::net::quic` vs `.NET 10 System.Net.Quic` / `msquic` 2.5.12):
  - **32-client mixed (16 MiB streams + 20 Hz x 256 B datagrams):** Crux median server CPU `3.840 ns/B` vs `msquic` `3.783 ns/B` (`1.015x`, **passes** `<= 1.10x` gate). Standalone Crux datagram p99 under 32-stream congestion: `26.61 ms` (`System.Net.Quic` does not expose RFC 9221 datagrams).
  - **1 GiB single-stream bulk:** Crux median `154.2 MiB/s` (`5.268 ns/B` CPU; best round `226.8 MiB/s`, `3.682 ns/B`) vs `msquic` `367.7 MiB/s` (`4.336 ns/B` CPU) — `0.419x` throughput (`1.215x` CPU/byte, **misses** `>= 0.90x` bulk gate).
  - **Named cause & follow-up (`D-GX.62`, `ROADMAP.md` R9):** `Endpoint` (`NextEvent`) drives one thread via `WSAEventSelect`/`WFMO` and issues per-packet `sendto`/`recvfrom` syscalls without Win32 overlapped IOCP / Registered I/O (`RIO`) or active GSO (`UDP_SEND_MSG_SIZE`) / URO (`UDP_RECV_MAX_COALESCED_SIZE`) batching; high-throughput follow-up tracks overlapped IOCP + GSO/URO (and `io_uring` + `UDP_SEGMENT`/`UDP_GRO` on Linux), with `RIO` only if needed after IOCP+GSO/URO.
