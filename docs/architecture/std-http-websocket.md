# std::http::websocket Design (G3.2)

Scope: pure-Clynx RFC 6455 (HTTP/1.1 Upgrade) + RFC 8441 (HTTP/2 Extended CONNECT) WebSocket client & server (`stdlib/std/http/websocket.cx` facade + `stdlib/std/http/websocket/*.cx`), integrated with `std::http::{message, parser, server, h2, router}` and `std::net::{tcp, tls}` via an erased `&mut UpgradeStream` interface. Zero C++ runtime edits; minimal `nghttp2.cx` additions use symbols already compiled into vendored `nghttp2 1.66.0`. Handshake/masking primitives reuse `std::crypto::legacy::sha1`, `std::encoding::base64`, and `std::random::os`.

---

## 1. Module Structure, Re-Exports & Pay-For-What-You-Use

```
stdlib/std/http/websocket.cx               # facade: re-exports public types, config, client/server API, WebSocket (Layer: os)
stdlib/std/http/websocket/error.cx         # WsError, WsErrorKind, RFC 6455 close code validation, DoS limits (Layer: coll)
stdlib/std/http/websocket/frame.cx         # zero-copy frame header codec, u64 XOR mask fast path, UTF-8 validator (Layer: coll)
stdlib/std/http/websocket/handshake.cx     # Sec-WebSocket-Key/Accept (SHA1+Base64), RFC 6455 §4 & RFC 8441 validation (Layer: coll)
stdlib/std/http/websocket/transport.cx     # WsUpgradeAdapter over &mut message::UpgradeStream + H2 client stream driver (Layer: os)
stdlib/std/http/websocket/conn.cx          # WebSocket state machine (fragment reassembly, ping/pong, bounded close drain, drop) (Layer: os)
stdlib/std/http/websocket/client.cx        # connect / connect_with (ws://, wss:// via h1 ALPN or h2 RFC 8441) (Layer: os)
stdlib/std/http/websocket/server.cx        # is_upgrade_request, upgrade, upgrade_or_reject, Server & App helpers (Layer: os)
```

### `std::http` Isolation & Linkage Contract
- **`stdlib/std/http.cx` stays unchanged**: callers import `std::http::websocket` explicitly. Programs using only HTTP/1.1, HTTP/2, or HTTP/3 link **zero** `std::http::websocket`, `std::crypto::legacy` (SHA-1), `std::encoding::base64`, or `std::random::os` symbols.
- **Erased `UpgradeStream` interface in `std::http::message`**: `std::http::message` defines ONLY a trait/interface `pub interface UpgradeStream` plus `pub type UpgradeCallback = own FnMut(&mut UpgradeStream, &Context): void` and `ResponseBody.upgrade { pub on_upgrade: UpgradeCallback }` (`Layer: os`, referencing zero TLS, nghttp2, SHA-1, Base64, or WebSocket types).
  - Preserves generic `serve_conn<ref S: io::Read + io::Write>` in `std::http::server`.
  - Preserves strict pay-for-what-you-use linkage for non-WebSocket HTTP users.
- **`frame.cx` and `handshake.cx` are pure (`Layer: coll`)**: zero socket or thread dependencies, enabling pure unit fuzzing and Release `-O2` frame/mask benchmarks without OS I/O overhead.

---

## 2. Error Model, Close Codes & DoS Limits

### 2.1 `WsErrorKind`, `WsError` & Close Code Validation

```crux
pub enum WsErrorKind: u8 impl fmt::Describe, Eq {
    io = 0,              // underlying TCP/TLS/HTTP2 I/O or unexpected EOF error
    cancelled,           // std::context::Context cancelled (Reason.cancelled)
    timeout,             // Context deadline or connect/handshake/read/write timeout
    invalid_url,         // malformed ws:// / wss:// URL, unsupported scheme, userinfo, or fragment (#) present
    invalid_header,      // invalid subprotocol token, Origin, or blocklisted/CTL/CRLF handshake header
    handshake_failed,    // invalid request/response headers, status != 101/200, missing/wrong key/accept/version, or subprotocol mismatch
    protocol,            // RFC 6455 wire violation (RSV!=0, bad opcode, invalid masking, fragmented/oversized control, non-minimal len, bad close frame)
    message_too_large,   // frame, reassembled message, fragment count, or handshake headers exceeded configured cap (-> close 1009)
    invalid_utf8,        // invalid UTF-8 in text frame or CloseFrame.reason (RFC 6455 §5.6 / §7.4 -> close 1007)
    closed,              // operation attempted after Close was sent or transport closed
    tls,                 // TLS configuration or certificate verification error
    http2,               // HTTP/2 RFC 8441 rejected, GOAWAY, or RST_STREAM
}

pub struct WsError impl fmt::Describe {
    pub kind: WsErrorKind;
    pub status_code: u16;        // non-zero HTTP status when upgrade rejected (e.g. 400, 403, 426)
    pub io_kind: IoErrorKind?;   // underlying std::io::ErrorKind when caused by I/O
    pub detail: String;
}

pub fn WsError.of(kind: WsErrorKind): Self
pub fn WsError.with_detail(kind: WsErrorKind, detail: StringView): Self
pub fn WsError.http_status(status_code: u16, detail: StringView): Self
pub fn WsError.from_reason(reason: context::Reason): Self
pub fn WsError.from_io(e: io::Error): Self     // .cancelled -> .cancelled, .timed_out -> .timeout, else .io (preserving io_kind)
pub fn WsError.from_tls(e: tls::TlsError): Self
pub fn WsError.description(self: &Self): StringView
```

#### RFC 6455 §7.4.1 Wire Close Code Validation
- Empty close payload (`0` bytes) -> valid clean close (`CloseFrame.code == null`, never serialized as 2-byte `1005` on wire).
- `1`-byte close payload -> **invalid** (`.protocol`, abort with close `1002`).
- `2+` byte close payload: `code = u16::from_be_bytes(payload[0..2])`, `reason = UTF-8(payload[2..])`:
  - **Allowed wire codes**: `1000..=1003`, `1007..=1014` (RFC 6455 + IANA registered), `3000..=4999`.
  - **Forbidden wire codes** (`< 1000`, `1004`, `1005`, `1006`, `1015`, `1016..=2999`, `>= 5000`): `.protocol` (`1002`).
  - **Invalid UTF-8 in reason**: `.invalid_utf8` (`1007`).

### 2.2 Trust-Boundary & DoS Limits

| Field / Constant | Default / Cap | Rule / Failure Action |
| --- | ---: | --- |
| `DEFAULT_MAX_FRAME_BYTES` (`max_frame_bytes`) | `16 MiB` (`16_777_216`) | Single frame payload > cap -> `.message_too_large` (send `1009` if writable, close) |
| `DEFAULT_MAX_MESSAGE_BYTES` (`max_message_bytes`) | `64 MiB` (`67_108_864`) | Reassembled multi-fragment message > cap -> `.message_too_large` (`1009`) |
| `DEFAULT_MAX_FRAGMENTS` (`max_fragments`) | `1024` | Fragments for one message (including `0`-byte continuations) > cap -> `.message_too_large` (`1009`) |
| `MAX_CONTROL_PAYLOAD` | `125` | Control frame (`0x8..=0xA`) payload > `125` or `FIN == 0` -> `.protocol` (`1002`) |
| `max_header_bytes` / `max_header_count` | `64 KiB` / `128` | Client HTTP/1.1 or HTTP/2 upgrade response headers > cap -> `.message_too_large` |
| `H2_MAX_UPGRADE_RX_BYTES` / `H2_MAX_UPGRADE_TX_BYTES` | `16 MiB` / `4 MiB` | H2 upgraded stream bounded RX/TX buffers; stream close emits `WINDOW_UPDATE` on stream `0` for unread RX |
| `H2_MAX_WS_WORKERS` | `1024` | Global cap on active `h2-ws` stream worker threads (`NGHTTP2_REFUSED_STREAM` above cap) |
| `MAX_CLOSE_DRAIN_BYTES` / `MAX_CLOSE_DRAIN_FRAMES` | `256 KiB` / `64` | Bounded discarded non-close payload/frames (each frame capped by remaining drain budget) during `close`/`close_empty` |
| Masking enforcement | Strict role check | Server MUST reject unmasked frames (`MASK == 0` -> `1002`); Client MUST reject masked server frames (`MASK == 1` -> `1002`) |
| `RSV1` / `RSV2` / `RSV3` | `0` | Any non-zero RSV bit without negotiated extension -> `.protocol` (`1002`) |
| Minimal length encoding | RFC 6455 §5.2 | `len == 126` with extended len `< 126`, `len == 127` with len `< 65536`, or 64-bit MSB bit 63 set (`>= 2^63`) -> `.protocol` (`1002`) |
| Opcode range | `0x0, 0x1, 0x2, 0x8, 0x9, 0xA` | Unknown opcodes `0x3..=0x7`, `0xB..=0xF` -> `.protocol` (`1002`) |
| Fragment ordering | Strict state | Unexpected `Continuation (0x0)` without open fragmented frame, or new `Text/Binary` while fragmented message is open -> `.protocol` (`1002`) |

---

## 3. Public API (`std::http::websocket`)

### 3.1 Core Data Types

```crux
pub enum Opcode: u8 impl Eq {
    continuation = 0x0,
    text = 0x1,
    binary = 0x2,
    close = 0x8,
    ping = 0x9,
    pong = 0xA,
}

pub struct CloseFrame {
    pub code: u16?;      // null when peer sent 0-byte empty Close payload
    pub reason: String;
}

pub enum Message {
    text { pub data: String },
    binary { pub data: ArrayList<u8> },
}
```

### 3.2 Client & Server Configuration (+ Strict Validation)

```crux
pub enum WsAlpnMode: u8 impl Eq {
    auto = 0,       // wss:// advertises ["h2", "http/1.1"]; uses RFC 8441 if peer enables CONNECT_PROTOCOL, else falls back
    h2_or_http1,    // explicit alias for auto
    h2_only,        // wss:// requires HTTP/2 RFC 8441 Extended CONNECT
    http1_only,     // wss:// requires HTTP/1.1 Upgrade (ALPN ["http/1.1"])
}

pub struct WsClientConfig {
    pub subprotocols: ArrayList<String>;    // offered Sec-WebSocket-Protocol RFC 9110 tokens
    pub origin: String?;                    // optional Origin (non-empty, validated: no CR/LF/CTL/NUL)
    pub extra_headers: Headers;             // extra handshake headers (blocklist & CTL/CRLF validated)
    pub tls: tls::ClientConfig;             // default: OS trust store (tls::ClientConfig.system())
    pub alpn: WsAlpnMode;                   // default: .auto
    pub connect_timeout: Duration;          // default: 10s
    pub handshake_timeout: Duration;        // default: 10s
    pub max_frame_bytes: usize;             // default: 16 MiB
    pub max_message_bytes: usize;           // default: 64 MiB
    pub max_fragments: usize;               // default: 1024
    pub max_header_bytes: usize;            // default: 64 KiB
    pub max_header_count: usize;            // default: 128
}

pub fn WsClientConfig.new(): Self
pub fn WsClientConfig.with_subprotocol(self: Self, proto: StringView): Self fails WsError
pub fn WsClientConfig.with_subprotocols(self: Self, protos: Slice<StringView>): Self fails WsError
pub fn WsClientConfig.with_origin(self: Self, origin: StringView): Self fails WsError
pub fn WsClientConfig.with_header(self: Self, name: StringView, value: StringView): Self fails WsError
pub fn WsClientConfig.with_tls_config(self: Self, tls: tls::ClientConfig): Self
pub fn WsClientConfig.with_alpn(self: Self, mode: WsAlpnMode): Self
pub fn WsClientConfig.with_connect_timeout(self: Self, d: Duration): Self
pub fn WsClientConfig.with_handshake_timeout(self: Self, d: Duration): Self
pub fn WsClientConfig.with_max_frame_bytes(self: Self, n: usize): Self
pub fn WsClientConfig.with_max_message_bytes(self: Self, n: usize): Self
pub fn WsClientConfig.with_max_fragments(self: Self, n: usize): Self

pub struct WsServerConfig {
    pub subprotocols: ArrayList<String>;    // server preference order; validated RFC 9110 tokens
    pub allowed_origins: ArrayList<String>; // allowed Origin values (empty = accept any)
    pub extra_headers: Headers;             // extra 101/200 headers (blocklist & CTL/CRLF validated)
    pub max_frame_bytes: usize;             // default: 16 MiB
    pub max_message_bytes: usize;           // default: 64 MiB
    pub max_fragments: usize;               // default: 1024
}

pub fn WsServerConfig.new(): Self
pub fn WsServerConfig.with_subprotocol(self: Self, proto: StringView): Self fails WsError
pub fn WsServerConfig.with_subprotocols(self: Self, protos: Slice<StringView>): Self fails WsError
pub fn WsServerConfig.with_allowed_origin(self: Self, origin: StringView): Self fails WsError
pub fn WsServerConfig.with_header(self: Self, name: StringView, value: StringView): Self fails WsError
pub fn WsServerConfig.with_max_frame_bytes(self: Self, n: usize): Self
pub fn WsServerConfig.with_max_message_bytes(self: Self, n: usize): Self
pub fn WsServerConfig.with_max_fragments(self: Self, n: usize): Self
```

#### Config Header & Token Validation (Client + Server)
- **Subprotocol tokens**: every entry checked against RFC 9110/6455 `token` (`!#$%&'*+-.^_`|~0-9A-Za-z`, non-empty, no spaces/commas/CR/LF/CTL). Both builders and handshake entrypoints (`connect_with`, `upgrade`) re-validate public config fields.
- **`Origin`**: must be non-empty and contain zero CTL/CR/LF/NUL bytes (re-validated at entrypoints too).
- **`extra_headers` blocklist (case-insensitive)**: `host`, `connection`, `upgrade`, `content-length`, `transfer-encoding`, `keep-alive`, `proxy-connection`, `sec-websocket-key`, `sec-websocket-accept`, `sec-websocket-version`, `sec-websocket-protocol`, `sec-websocket-extensions`, plus any pseudo-header (`:`). Enforced on BOTH builders AND client `connect_with` / server `upgrade`; H2 Extended `CONNECT` lowercases custom header names to comply with RFC 9113.

### 3.3 Client, Server & `WebSocket` Entrypoints (Rule R-ctx)

```crux
// --- Client ---
pub fn connect(ctx: &Context, url: StringView): WebSocket fails WsError
pub fn connect_with(ctx: &Context, url: StringView, config: WsClientConfig): WebSocket fails WsError

// --- Server ---
// Strictly validates RFC 6455 §4.2.1 (HTTP/1.1 GET, empty body/no CL/no TE, Host, Connection: upgrade,
// Upgrade: websocket, 16-byte Base64 Sec-WebSocket-Key, Sec-WebSocket-Version: 13) OR RFC 8441 HTTP/2
// (:method=CONNECT, :protocol=websocket, empty body/no CL/no TE, :scheme/:authority/:path, Version: 13).
pub fn is_upgrade_request(req: &Request): bool

// Validates handshake + config headers, negotiates subprotocol, and constructs a Response
// (`101 Switching Protocols` on HTTP/1.1, `200 OK` on HTTP/2) carrying ResponseBody.upgrade.
// Handler receives `(&mut WebSocket, &Context)` where `&Context` is the server's graceful Drain shutdown context.
pub fn upgrade<F: FnMut(&mut WebSocket, &Context): void + Share + Transfer>(
    req: &Request,
    config: WsServerConfig,
    handler: F
): Response fails WsError

// Convenience wrapper: turns WsError with status_code (`426` + `Sec-WebSocket-Version: 13`, `403`, `400`) into Response.
pub fn upgrade_or_reject<F: FnMut(&mut WebSocket, &Context): void + Share + Transfer>(
    req: &Request,
    config: WsServerConfig,
    handler: F
): Response

// --- Live Connection (`WebSocket`) ---
pub struct WebSocket { ... } // Move-only

pub fn WebSocket.subprotocol(self: &Self): StringView? from self
pub fn WebSocket.received_close(self: &Self): (&CloseFrame)? from self
pub fn WebSocket.is_closed(self: &Self): bool

pub fn WebSocket.read_message(self: &mut Self, ctx: &Context): Message? fails WsError
pub fn WebSocket.write_message(self: &mut Self, ctx: &Context, msg: &Message) fails WsError
pub fn WebSocket.send_text(self: &mut Self, ctx: &Context, text: StringView) fails WsError
pub fn WebSocket.send_binary(self: &mut Self, ctx: &Context, data: Slice<u8>) fails WsError
pub fn WebSocket.ping(self: &mut Self, ctx: &Context, payload: Slice<u8>) fails WsError
pub fn WebSocket.pong(self: &mut Self, ctx: &Context, payload: Slice<u8>) fails WsError
pub fn WebSocket.close(self: &mut Self, ctx: &Context, code: u16, reason: StringView) fails WsError
pub fn WebSocket.close_empty(self: &mut Self, ctx: &Context) fails WsError
```

### 3.4 Ergonomics Across Both `http::Server` and `http::App`
- **`http::App`**: `app.ws("/chat", fn(rc: &mut http::RequestContext): http::Response { return websocket::upgrade_or_reject(&(*rc).req, move cfg, fn(ws, ctx) { ... }); })` registers routes matching HTTP/1.1 `GET` and HTTP/2 `CONNECT` on `/chat` transparently. (`app.get("/ws", ...)` also works for HTTP/1.1).
- **`http::Server`**: `http::Server.new(fn(ex: &mut http::Exchange): http::Response { return websocket::upgrade_or_reject(&(*ex).req, move cfg, fn(ws, ctx) { ... }); })`.

### 3.5 Framing State Machine & Bounded Close Drain (`conn.cx`)
- **Fragmented reassembly & incremental UTF-8**: `FIN=0` starts `Text`/`Binary` reassembly up to `max_message_bytes` and `max_fragments` (counting every continuation including `0`-byte frames); control frames (`Ping`, `Pong`, `Close`) arriving mid-fragment execute immediately without breaking fragment state; `Text` validates UTF-8 across fragment boundaries (carrying incomplete trailing UTF-8 prefix bytes to the next fragment -> `.invalid_utf8` + `1007` before clearing upgrade context).
- **Bounded `WebSocket.close` / `close_empty` peer drain**: sends `Close`, flushes, sets `close_sent = true`, then reads peer frames bounded by caller `&ctx` while discarding non-`Close` frames up to `min(max_frame_bytes, remaining_drain_budget)` within `MAX_CLOSE_DRAIN_BYTES = 256 KiB` / `MAX_CLOSE_DRAIN_FRAMES = 64` until peer `Close`, EOF, `.message_too_large`, or `ctx` cancellation/deadline.

---

## 4. Transport Integrations, Masking Fast Path & `Context` Cancellation

### 4.1 Wire Framing & XOR Masking Fast Path (`frame.cx`)
- **Single-write packing**: `encode_frame_header` + masked/unmasked payload packed into scratch buffer to issue one write syscall per frame.
- **64-bit word XOR masking (`xor_mask_in_place`)**: repeats 4-byte `mask_key` into `k64: u64`, rotates phase across leading `0..7` bytes to `u64` alignment, XORs 8 bytes per loop step (`u64` unaligned/aligned read+xor+write), then XORs trailing `0..7` bytes. Zero heap allocation on unmask.

### 4.2 HTTP/1.1 Server Hijack & Sharded `H1Conn` (`parser.cx`, `message.cx`, `server.cx`)
1. **Leftover pre-read bytes**: `HttpReader.take_pending(self: &mut Self): ArrayList<u8>` drains unread bytes after `\r\n\r\n` (e.g. a pipelined first WS frame) into the `UpgradeStream` adapter.
2. **`Response.write_to` (`message.cx`)**: when `status.code == 101` or `ResponseBody.upgrade`: emits `Connection` header from `resp.headers` (not stripped!), skips synthetic `Connection: keep-alive`/`close`, omits `Content-Length`/`Transfer-Encoding`, writes no body.
3. **`UpgradeStream` concrete adapters (`server.cx`)**:
   - `H1GenericUpgradeStream<S: io::Read + io::Write>` (used by generic `serve_conn`).
   - `H1TcpUpgradeStream { pending, pos, stream: &mut TcpStream }` (used by `serve_tcp_conn` & `H1Conn` shard).
   - `H1TlsUpgradeStream { pending, pos, stream: &mut TlsStream<TcpStream> }` (used by `serve_tls_h1_conn`).
   - `serve_conn`, `serve_tcp_conn`, `serve_tls_h1_conn`, and `H1Conn.finish` force `keep_alive = false` when `ResponseBody.upgrade` is returned, write/flush `101`, call `on_upgrade(&mut adapter, ctx)` while borrowing `&mut stream`, and return immediately without entering HTTP keep-alive again.
4. **Sharded `H1Conn` (`server.cx`)**:
   - `H1Conn.finish` checks `response_is_upgrade(&resp)`: switches `self.stream.set_nonblocking(false)` + write timeout, flushes `self.out` + `resp.write_to(&mut self.stream, false, false)`, creates `H1TcpUpgradeStream` borrowing `&mut self.stream`, invokes `on_upgrade(&mut ustream, ctx)` (while `ShardCore` is already parked -> `shard_monitor` hands `ShardCore` off to spare thread in `< 1 ms`!), and sets `self.closing = true`.
   - `c.slot: ConnSlotGuard` and `c.stream: TcpStream` remain alive for the ENTIRE duration of `on_upgrade`; ONLY AFTER `on_upgrade` returns does `ShardCore.put_back(..., keep=false)` call `self.poller.deregister(c.reg)` FIRST and then drop `c` (closing fd and decrementing `Drain`), preventing any fd-reuse race.

### 4.3 HTTP/1.1 Client Handshake (`client.cx` / `websocket/client.cx`)
- Dials `TcpStream.connect_host(&conn_ctx, host, port)` + `TlsStream` (`wss://` verified SNI/trust, ALPN per `WsAlpnMode`), binds `&ctx`, sends 16-byte CSPRNG `Sec-WebSocket-Key`, validates `101`, `Connection: upgrade` CSV token, `Upgrade: websocket` token, SHA-1+Base64 `Sec-WebSocket-Accept`, optional `Sec-WebSocket-Protocol`, transfers `HttpReader.take_pending()` + socket into `WebSocket` (never HTTP pool).

### 4.4 HTTP/2 RFC 8441 Extended CONNECT (`nghttp2.cx`, `h2.cx`, `transport.cx`)
1. **Vendor bindings (`third_party/vendor/nghttp2/bind.toml` + `stdlib/std/sys/vendor/nghttp2.cx`)**:
   - Bind existing vendored `nghttp2 1.66.0` functions: `nghttp2_option_set_no_auto_window_update`, `nghttp2_session_consume`, `nghttp2_session_get_remote_settings`, `nghttp2_session_client_new2`, `nghttp2_submit_window_update`.
2. **Thread-safe server `H2DuplexChannel` (`h2.cx`)**:
   - Server `SETTINGS` advertises `{ NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, 1 }`.
   - Uses `nghttp2_option_set_no_auto_window_update(opt, 1)` + `nghttp2_session_server_new2`: regular HTTP requests call `nghttp2_session_consume` immediately in `h2_on_data_chunk_recv` (on H2 thread); upgraded RFC 8441 streams enforce `MAX_PENDING_H2_RX_BYTES` and record `rx_to_consume` delta drained on H2 thread!
   - `h2_on_header` allows `:protocol` pseudo-header (`Request.protocol: String?`); `Method.parse("CONNECT")` maps to `Method.connect`. `:method=CONNECT` + `:protocol=websocket` dispatches immediately on `HEADERS` (without waiting for `END_STREAM`), rejecting `Connection`/`Upgrade`/`Sec-WebSocket-Key`.
   - `submit_h2_response` for `ResponseBody.upgrade`: **suppresses `content-length`, `sec-websocket-accept`, `connection`, `upgrade`**, attaches a `ResponseBody`-backed `H2DuplexChannel` (`AtomicShared<H2DuplexInner>` with `Mutex + Condvar` + cloned `poll::PollWaker?`), and submits `:status: 200` + `nghttp2_data_provider2` returning `NGHTTP2_DATA_FLAG_NO_END_STREAM`.
   - **Strict thread boundary**: Worker thread `H2ServerUpgradeStream` NEVER touches `nghttp2_session`! `write_upgraded` appends to `tx_buf`, sets `needs_resume`, notifies & calls `h2_waker.wake()`. The H2 event-loop thread drains `rx_to_consume` (`nghttp2_session_consume`), `needs_resume` (`nghttp2_session_resume_data`), and `want_rst` (`nghttp2_submit_rst_stream`) safely on its own thread.
   - **Idle-timeout exemption & Drain shutdown**: `state.upgraded_count > 0` counts as active `inflight` in `h2.cx` (exempting open WebSocket streams from HTTP/2 `idle_timeout`!), and `h2.cx` passes a `CancelSource`-backed shutdown `&Context` (cancelled immediately when `GOAWAY` / shutdown triggers) into each upgraded handler for graceful `Drain` closing.
3. **Client `wss://` RFC 8441 driver (`transport.cx`)**:
   - Single-owner `WsClientH2Stream` drives `nghttp2_session_client_new2` (`no_auto_window_update=1`) inline in `read_upgraded` / `write_upgraded` / `flush_upgraded`. Checks `nghttp2_session_get_remote_settings(session, .NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL)` on server `SETTINGS`: submits RFC 8441 `CONNECT` (`:protocol=websocket`) when `1`, or falls back to `["http/1.1"]` TLS dial when `0` and `WsAlpnMode.h2_or_http1`.

### 4.5 `< 50 ms` `Context` Cancellation & TLS Buffering Plumbing
- All `WebSocket` operations check `ctx.reason()` up-front.
- TCP & TLS streams bind `&ctx` (`set_upgrade_context` -> `tcp.set_context(ctx)`, cleared in `clear_upgrade_context` on every exit) and check `pending` + `TlsStream.has_buffered_input()` before waiting on socket readability.
- Server `H2ServerUpgradeStream` waits on `rx_cv` / `tx_cv` with a `ctx.on_done` `Condvar.notify_all()` hook + `ctx.remaining()` timeout, waking in `< 1 ms` on `CancelSource.cancel()` or deadline expiry.

---

## 5. Verification & Benchmark Results

### 5.1 Test Suite (`tests/std_os/http/ws_*.cx` + `tests/test_compiler.py`)
- Pure codec & handshake unit tests: `xor_mask_in_place` across `0..=65543` and all offsets `0..=7`, framing boundaries `125/126/65535/65536`, non-minimal len, `bit63==1`, `RSV!=0`, bad opcodes, unmasked/masked role mismatches, incremental UTF-8 split across fragments, invalid UTF-8 (`1007`), close code validation (`999/1004/1005/1006/1015/1016/5000`, 1-byte close), RFC 6455 §1.3 accept hash, header blocklist, 16-byte key decode, `426` + `Sec-WebSocket-Version: 13`.
- Loopback integration tests: `ws://` (`Server` + sharded `App.ws`), `wss://` TLS, pipelined pre-read bytes (`HttpReader.take_pending()`), fragmented message + interleaved `Ping`/`Pong`, bounded `close` drain against frame flood, `wss://` HTTP/2 RFC 8441 Extended CONNECT + fallback + H2 idle-timeout exemption + concurrent multiplexed streams, `&Context` cancellation `< 50 ms` scaled (`connect`, `read_message`, H2 stream, server shutdown `Drain`).
- Compiler gates: `scripts/gen_std_index.py --check`, `cruxc check --doc-check`, 3-target check (`windows-x64`, `linux-x64`, `macos-arm64`), pay-for-what-you-use LLVM IR check.

### 5.2 Release `-O2` Benchmark Results (`cruxc build --release`, Windows x64)
Measured `2026-12-11` (`bench_ws.cx` built with `cruxc build --release`, then removed):

| Benchmark | Workload | Measured Result |
|---|---|---|
| `xor_mask_in_place` (64 KiB, L1/L2 hot) | 20,000 × 65,536 B (1.31 GB) | `22,842 µs` (**57.38 GB/s**) |
| `xor_mask_in_place` (1 MiB) | 2,000 × 1,048,576 B (2.10 GB) | `37,711 µs` (**55.61 GB/s**) |
| Frame header codec (`encode` + `decode`) | 1,000,000 × 4096 B masked binary header pairs | `12,207 µs` (**12.2 ns/pair**, **81.9M pairs/s**) |
| Loopback `ws://` (`App.ws`) echo RTT | 2,000 × 64 B sequential round-trips (after 100 warmup) | `64,421 µs` (**32.2 µs/RTT**, **31,046 msg/s**) |
