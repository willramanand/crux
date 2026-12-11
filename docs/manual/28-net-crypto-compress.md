# Networking, cryptography, and compression (experimental)

> **Stability: `experimental`.** `std::compress`, `std::crypto`, `std::net`, and `std::net::quic` are newly shipped for initial Vortex and CLI workloads. APIs, error variants, and performance tuning may still evolve before `stable`.

Crux wraps vetted C implementations (`lz4`, `zstd`, `AWS-LC`, `libargon2`, and `ngtcp2`) together with pure-Crux `BLAKE3` behind safe, length-checked Crux modules:

- **`std::compress`** (`lz4`, `zstd`): bounded frame/block encoders and decoders that require explicit decompression `Limits` so untrusted headers cannot trigger unbounded allocations.
- **`std::crypto`** (`sha2`, `sha3`, `blake2`, `blake3`, `hmac`, `hkdf`, `aead`, `ed25519`, `x25519`, `kdf`, `password`): FIPS-off AWS-LC primitives and Argon2id password hashing with redacted debug descriptions, zeroization on drop/failure, OS CSPRNG entropy via `std::random::os`, and constant-time equality checks.
- **`std::net`** (`addr`, `udp`): IPv4/IPv6 socket addresses and non-blocking UDP sockets integrated with `OsReactor` (`std::task::reactor`) plus ECN, DF/PMTU, and segmentation/coalescing hooks (`std::net::udp::Batch`).
- **`std::net::quic`**: QUIC v1 (RFC 9000 / 9001 / 9221) via `ngtcp2` + `AWS-LC` TLS 1.3 (`Identity`, SHA-256 certificate pinning `Trust`), exposed both as a sans-IO state machine (`quic::Engine`) and an async UDP driver (`quic::Endpoint`). 0-RTT and unverified TLS connections are intentionally disabled in v1.

## Bounded compression (`std::compress`)

Pass `compress::Limits` whenever decoding untrusted compressed data. Both `zstd` and `lz4` enforce `max_output` and `window_log_max` before growing output buffers.

```crux run vendor=lz4,zstd
module compress_demo;

import std::collection::ArrayList;
import std::compress::lz4;
import std::compress::zstd;
import std::compress::Limits;

fn main(): i32 {
    let payload = "vortex frame state snapshot -- repeated data repeated data repeated data".bytes();

    var z_out = ArrayList<u8>.new();
    let z_ok = match zstd::compress_to(payload, &mut z_out, 3) {
        ok() => true,
        err(_) => false,
    };
    if (!z_ok) { return 1; }

    var z_plain = ArrayList<u8>.new();
    let z_dec_ok = match zstd::decompress_to(z_out.as_slice(), &mut z_plain, Limits.new()) {
        ok() => true,
        err(_) => false,
    };
    if (!z_dec_ok || z_plain.len() != payload.len()) { return 2; }

    var l_out = ArrayList<u8>.new();
    let l_ok = match lz4::compress_to(payload, &mut l_out, lz4::Level.fast_default()) {
        ok() => true,
        err(_) => false,
    };
    if (!l_ok) { return 3; }

    var l_plain: u8[256] = [0; 256];
    let n = match lz4::decompress(l_out.as_slice(), &mut l_plain[..]) {
        ok(v) => v,
        err(_) => { return 4; },
    };
    if (n != payload.len()) { return 5; }
    return 0;
}
```

## Cryptography (`std::crypto`)

Symmetric authenticated encryption (`std::crypto::aead`), digests (`sha2`, `blake3`), KDFs (`hkdf`), and signatures (`ed25519`) live in focused submodules so binaries link only what they import. On any decryption authentication failure, `Key.open` wipes the destination buffer via `crypto::cleanse`.

```crux run vendor=aws-lc
module crypto_demo;

import std::crypto::aead;
import std::crypto::ed25519;
import std::crypto::hkdf;
import std::crypto::sha2;
import std::random::os;

fn main(): i32 {
    let ikm = "shared-ikm-material".bytes();
    var okm: u8[32] = [0; 32];
    match hkdf::derive(.sha256, "salt".bytes(), ikm, "aead-key".bytes(), &mut okm[..]) {
        ok() => {},
        err(_) => { return 1; },
    }

    let key = match aead::Key.new(.aes_256_gcm, &okm[..]) {
        ok(k) => move k,
        err(_) => { return 2; },
    };
    var nonce: u8[12] = [0; 12];
    os::fill(&mut nonce[..]);

    let msg = "authenticated telemetry packet".bytes();
    let aad = "hdr-v1".bytes();
    var sealed: u8[64] = [0; 64];
    let sealed_len = match key.seal(&nonce[..], aad, msg, &mut sealed[..]) {
        ok(n) => n,
        err(_) => { return 4; },
    };

    var opened: u8[64] = [0; 64];
    let open_len = match key.open(&nonce[..], aad, &sealed[0..sealed_len], &mut opened[..]) {
        ok(n) => n,
        err(_) => { return 5; },
    };
    if (open_len != msg.len()) { return 6; }

    sealed[0] = sealed[0] ^ 0xFF;
    match key.open(&nonce[..], aad, &sealed[0..sealed_len], &mut opened[..]) {
        ok(_) => { return 7; },
        err(_) => {},
    }

    let sk = match ed25519::SigningKey.generate() {
        ok(k) => move k,
        err(_) => { return 8; },
    };
    let digest = sha2::sha256(msg);
    let sig = sk.sign(&digest[..]);
    let vk = sk.verifying_key();
    match vk.verify(&digest[..], &sig) {
        ok() => {},
        err(_) => { return 9; },
    }
    return 0;
}
```

### Holding secrets: `std::memory::secret`

Passwords, API tokens and key bytes that a program keeps around belong in `SecretBytes` or
`SecretString` (`import std::memory::secret::{SecretBytes, SecretString};`). Build one by move
(`SecretBytes.from_list(list)`, `SecretString.from_string(text)`: no copy) or by copy
(`from_slice` / `from_view`: wipe the source yourself). The value is move-only, prints
`SecretBytes(redacted)` / `SecretString(redacted)` in `$"{s}"` holes, compares with `==` in time
independent of the contents (lengths are public), and on drop or `wipe()` zeroes its whole heap
block with `memory::secure_zero` (volatile stores). Reach the bytes only through `expose()`, for
the one call that needs them; copies made from it are yours to wipe.

## Non-blocking UDP (`std::net`)

`UdpSocket.bind` binds a non-blocking socket with `UdpOptions.default()` (DF enabled for path MTU, ECN enabled where supported, dual-stack configurable).

```crux run
module udp_demo;

import std::net::addr as net;
import std::net::udp;
import std::time::Duration;
import std::thread;

fn main(): i32 {
    let srv = match udp::UdpSocket.bind(net::SocketAddr.v4(127, 0, 0, 1, 0), udp::UdpOptions.default()) {
        ok(s) => move s,
        err(_) => { return 1; },
    };
    let srv_addr = match srv.local_addr() {
        ok(a) => a,
        err(_) => { return 2; },
    };
    let cli = match udp::UdpSocket.bind(net::SocketAddr.v4(127, 0, 0, 1, 0), udp::UdpOptions.default()) {
        ok(s) => move s,
        err(_) => { return 3; },
    };
    match cli.send_to("ping".bytes(), srv_addr) {
        ok(_) => {},
        err(_) => { return 4; },
    }

    var buf: u8[64] = [0; 64];
    var tries: usize = 0;
    while (tries < 50) {
        match srv.recv_from(&mut buf[..]) {
            ok(pkt) => {
                if (pkt.len == 4) { return 0; }
                return 5;
            },
            err(e) => {
                match e.kind {
                    .would_block => {},
                    .interrupted => {},
                    _ => { return 6; },
                }
            },
        }
        thread::sleep(Duration.from_millis(1));
        tries += 1;
    }
    return 7;
}
```

## QUIC streams and datagrams (`std::net::quic`)

`quic::Engine` runs the QUIC state machine purely in memory (useful for deterministic simulation, fuzzing, and custom transports), while `quic::Endpoint` attaches it to a non-blocking `UdpSocket` and exposes `endpoint.next()` for `OsReactor`.

```crux run vendor=ngtcp2,aws-lc
module quic_demo;

import std::net::addr as net;
import std::net::quic;
import std::string::StringView;
import std::time::Duration;
import std::time::Instant;

fn pump(
    cli: &mut quic::Engine,
    srv: &mut quic::Engine,
    cli_addr: net::SocketAddr,
    srv_addr: net::SocketAddr,
    now: Instant
) {
    var tx = quic::Transmit.new();
    var round: usize = 0;
    while (round < 64) {
        var moved = false;
        while (cli.poll_transmit(now, &mut tx)) {
            moved = true;
            srv.handle_datagram(now, cli_addr, tx.payload.as_slice(), tx.ecn.as_u8());
        }
        while (srv.poll_transmit(now, &mut tx)) {
            moved = true;
            cli.handle_datagram(now, srv_addr, tx.payload.as_slice(), tx.ecn.as_u8());
        }
        if (!moved) { break; }
        round += 1;
    }
}

fn main(): i32 {
    let names: StringView[1] = ["localhost"];
    let id = match quic::Identity.self_signed(&names[..], Duration.from_secs(3600)) {
        ok(v) => move v,
        err(_) => { return 1; },
    };
    let pin = id.cert_hash();
    let alpns: StringView[1] = ["demo"];

    let scfg = match quic::ServerConfig.new(move id, &alpns[..]) {
        ok(c) => move c,
        err(_) => { return 2; },
    };
    let ccfg = match quic::ClientConfig.new(quic::Trust.pinned_one(pin), &alpns[..]) {
        ok(c) => move c,
        err(_) => { return 3; },
    };

    var srv = match quic::Engine.server(move scfg) {
        ok(e) => move e,
        err(_) => { return 4; },
    };
    var cli = match quic::Engine.client(move ccfg) {
        ok(e) => move e,
        err(_) => { return 5; },
    };

    let cli_addr = net::SocketAddr.v4(127, 0, 0, 1, 41001);
    let srv_addr = net::SocketAddr.v4(127, 0, 0, 1, 41002);
    cli.set_local_addr(cli_addr);
    srv.set_local_addr(srv_addr);

    let t0 = Instant.now();
    let cid = match cli.connect(t0, srv_addr, "localhost") {
        ok(c) => c,
        err(_) => { return 6; },
    };
    pump(&mut cli, &mut srv, cli_addr, srv_addr, t0);

    var scid: quic::ConnId? = null;
    while (true) {
        if let ev = srv.poll_event() {
            if let .incoming { conn, remote: _ } = ev { scid = conn; }
        } else { break; }
    }
    if let srv_conn = scid {
        let sid = match cli.open_bidi_stream(cid) {
            ok(s) => s,
            err(_) => { return 8; },
        };
        match cli.write(cid, sid, "hello quic".bytes(), true) {
            ok(_) => {},
            err(_) => { return 9; },
        }
        pump(&mut cli, &mut srv, cli_addr, srv_addr, t0);

        var rbuf: u8[32] = [0; 32];
        let n = match srv.read(srv_conn, sid, &mut rbuf[..]) {
            ok(v) => v,
            err(_) => { return 10; },
        };
        if (n != 10) { return 11; }
        return 0;
    }
    return 7;
}
```

## Common tasks: Crux vs Rust vs Go

The comparisons below track ergonomic parity for everyday compression, AEAD encryption, and QUIC tasks.

### Zstd compress and bounded decompress

```crux ignore
import std::collection::ArrayList;
import std::compress::zstd;
import std::compress::Limits;

var compressed = ArrayList<u8>.new();
try zstd::compress_to(input, &mut compressed, 3);
var plain = ArrayList<u8>.new();
var limits = Limits.new();
limits.max_output = 16 * 1024 * 1024;
try zstd::decompress_to(compressed.as_slice(), &mut plain, limits);
```

- **Rust (`zstd` crate):**
  ```text
  let compressed = zstd::bulk::compress(input, 3)?;
  let plain = zstd::bulk::decompress(&compressed, 16 * 1024 * 1024)?;
  ```
- **Go (`github.com/klauspost/compress/zstd`):**
  ```text
  enc, _ := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.SpeedDefault))
  compressed := enc.EncodeAll(input, nil)
  dec, _ := zstd.NewReader(nil, zstd.WithDecoderMaxMemory(16<<20))
  plain, err := dec.DecodeAll(compressed, nil)
  ```

### AEAD seal and open (AES-256-GCM)

```crux ignore
import std::crypto::aead;

let key = try aead::Key.new(.aes_256_gcm, key_bytes);
let sealed_len = try key.seal(nonce, aad, plain, &mut out[..]);
let plain_len = try key.open(nonce, aad, &out[0..sealed_len], &mut opened[..]);
```

- **Rust (`ring` / `aws-lc-rs`):**
  ```text
  let key = LessSafeKey::new(UnboundKey::new(&AES_256_GCM, key_bytes)?);
  let mut buf = plain.to_vec();
  key.seal_in_place_append_tag(nonce, Aad::from(aad), &mut buf)?;
  let out = key.open_in_place(nonce, Aad::from(aad), &mut buf)?;
  ```
- **Go (`crypto/cipher` + `crypto/aes`):**
  ```text
  block, _ := aes.NewCipher(keyBytes)
  gcm, _ := cipher.NewGCM(block)
  sealed := gcm.Seal(nil, nonce, plain, aad)
  opened, err := gcm.Open(nil, nonce, sealed, aad)
  ```

### QUIC client stream and datagram (`Endpoint` + `OsReactor`)

```crux ignore
import std::net::addr as net;
import std::net::quic;
import std::task::reactor::OsReactor;
import std::time::{Duration, Instant};

let cfg = try quic::ClientConfig.new(quic::Trust.pinned_one(cert_sha256), &["app"][..]);
var ep = try quic::Endpoint.client(net::SocketAddr.v4(127, 0, 0, 1, 0), move cfg);
let conn = try ep.engine().connect(Instant.now(), server_addr, "localhost");
var rx = try OsReactor.new();
let ev = match try rx.block_on(ep.next()) {
    .event { event } => move event,
    .error { error } => { return err(error); },
};
```

- **Rust (`quinn` + `tokio`):**
  ```text
  let endpoint = Endpoint::client(addr)?;
  let conn = endpoint.connect(server_addr, "localhost")?.await?;
  let (mut send, mut recv) = conn.open_bi().await?;
  send.write_all(b"ping").await?;
  ```
- **Go (`quic-go`):**
  ```text
  conn, err := quic.DialAddr(ctx, serverAddr, tlsCfg, quicCfg)
  stream, err := conn.OpenStreamSync(ctx)
  _, err = stream.Write([]byte("ping"))
  ```
