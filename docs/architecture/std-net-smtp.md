# std::net::smtp Design (G3.4)

Scope: pure-Clynx SMTP client (`RFC 5321`, `RFC 3207` STARTTLS, `RFC 4954` AUTH, `RFC 6152` 8BITMIME, `RFC 6531` SMTPUTF8, `RFC 1870` SIZE) and RFC 5322 / 2045–2047 MIME message builder (`stdlib/std/net/smtp.cx` facade + `stdlib/std/net/smtp/*.cx`). Zero C++ compiler or runtime edits (`src/modules.cpp` untouched). Follows Clynx stdlib idioms (`fails`/`try`, `&Context` first non-self parameter per Rule R-ctx, `std::net::{tcp, tls}`, `std::time::{Duration, SystemTime}` (with pure-integer UTC civil-calendar formatting so MIME links zero timezone/`tzdb`/`std::fs` overhead), `std::memory::cleansing::secure_zero`, `std::encoding::base64`, `std::crypto::legacy::Md5`, `std::random::os::OsRng`, `fmt::Describe`, `ops::Eq`).

---

## 1. Module Structure, Re-Exports & Pay-For-What-You-Use

```
stdlib/std/net/smtp.cx              # facade: re-exports public types, SmtpConfig, SmtpClient, Message, send (Layer: os)
stdlib/std/net/smtp/error.cx        # SmtpError, SmtpErrorKind, trust-boundary & DoS limits (Layer: os)
stdlib/std/net/smtp/protocol.cx     # pure RFC 5321 reply/capability parser, CRLF injection checks, DotStuffer, QP/RFC2047 encoders (Layer: coll)
stdlib/std/net/smtp/mime.cx         # Address, Attachment, MessageBuilder, Message, RFC 5322 Date/Message-ID, MIME tree & Base64 wrapping (Layer: os)
stdlib/std/net/smtp/auth.cx         # Credentials (secure_zero on drop), PLAIN, LOGIN, CRAM-MD5 (RFC 2195 over Md5), XOAUTH2 (Layer: os)
stdlib/std/net/smtp/client.cx       # SmtpConfig, TlsMode, SmtpClient, smtp::send, TcpStream/TlsStream framing & STARTTLS upgrade (Layer: os)
```

### `std::net` Isolation & Linkage Contract
- **`stdlib/std/net.cx` stays unchanged**: callers import `std::net::smtp` explicitly (matching `std::net::dns` and `std::http::websocket`).
  - Programs using `std::net::{tcp, udp, tls}` or `std::http` link **zero** `std::net::smtp`, `std::crypto::legacy` (`Md5`), `std::encoding::base64`, or MIME symbols unless they import `std::net::smtp`.
- **Pure `protocol.cx` (`Layer: coll`)**: reply parser, `EHLO` capability parser, header/command CRLF injection checks, RFC 2047 Q/B-encoding, Quoted-Printable encoder, and stateful `DotStuffer` carry zero socket, TLS, RNG, or clock dependencies — enabling standalone unit fuzzing and Release `-O2` codec/dot-stuffing benchmarks without OS I/O.
- **No dynamic crypto guesswork**: `std::crypto::hmac::Algorithm` only provides SHA-256/384/512, whereas `std::crypto::legacy` provides `Md5` (`new`, `update`, `finish`, `reset`). `auth.cx` implements RFC 2104 HMAC-MD5 (64-byte block `ipad`/`opad` + `secure_zero` key wipe) cleanly over `std::crypto::legacy::Md5` so RFC 2195 `CRAM-MD5` is supported alongside `PLAIN`, `LOGIN`, and `XOAUTH2`.

---

## 2. Error Model, Trust-Boundary Limits & Configuration

### 2.1 `SmtpErrorKind` & `SmtpError`

```crux
pub enum SmtpErrorKind: u8 impl ops::Eq, fmt::Describe {
    io = 0,               // underlying TCP/TLS I/O or unexpected EOF error
    cancelled,            // std::context::Context cancelled (Reason.cancelled)
    timed_out,            // Context deadline or connect/command/data timeout expired
    tls,                  // TLS config, cert/hostname verify, or handshake failure (incl. STARTTLS downgrade/CVE-2011-0411)
    protocol,             // malformed greeting/reply, mismatched multi-line code, pipelined injection, bad UTF-8
    transient_reply,      // SMTP 4xx reply (421, 450, 451, 452, ...)
    permanent_reply,      // SMTP 5xx reply (500..=559)
    auth_failed,          // 535 / SASL challenge error, unsupported auth mech, or plaintext AUTH blocked
    invalid_message,      // missing From/recipients, empty host, bad Address, header/command CR/LF/NUL injection, SIZE exceeded
    limit_exceeded,       // reply line/count, header size, recipient count, or attachment size exceeded cap
    closed,               // operation attempted on closed or poisoned SmtpClient
}

pub struct SmtpError impl fmt::Describe {
    pub kind: SmtpErrorKind;
    pub reply_code: u16?;        // 3-digit SMTP reply code (e.g. 421, 535, 550) when server-originated
    pub enhanced_code: String?;  // optional RFC 3463 enhanced status code (e.g. "5.7.8")
    pub io_error: io::Error?;    // underlying OS/socket cause when I/O-originated (or mapped cancel/timeout)
    pub detail: String;
}

pub fn SmtpError.of(kind: SmtpErrorKind): Self
pub fn SmtpError.with_detail(kind: SmtpErrorKind, detail: StringView): Self
pub fn SmtpError.reply(kind: SmtpErrorKind, code: u16, enhanced: String?, detail: StringView): Self
pub fn SmtpError.from_io(e: io::Error): Self         // .cancelled -> .cancelled, .timed_out -> .timed_out, else .io (preserving io_error)
pub fn SmtpError.from_reason(r: context::Reason): Self // .cancelled -> .cancelled, .deadline_exceeded -> .timed_out
// client.cx maps tls::TlsError -> SmtpError (.cancelled/.timed_out/.tls) so error.cx/protocol.cx/mime.cx stay TLS-free
```

### 2.2 Trust-Boundary & DoS Limits

| Constant | Default Cap | Enforcement |
| --- | ---: | --- |
| `MAX_REPLY_LINE_BYTES` | `8 KiB` (`8192`) | Bounded per-line socket read; longer server reply line -> `.limit_exceeded` & close |
| `MAX_REPLY_LINES` | `128` | Max continuation (`XYZ-`) lines per SMTP reply -> `.limit_exceeded` & close |
| `MAX_COMMAND_LINE_BYTES` | `2048` | Client `EHLO`/`MAIL`/`RCPT`/`AUTH` command cap (RFC 5321 §4.5.3.1.4) |
| `MAX_ADDRESS_BYTES` | `320` | Local-part + `@` + domain envelope path check; rejects CR/LF/NUL/`<`/`>` |
| `MAX_RECIPIENTS` | `1024` | Combined `To` + `Cc` + `Bcc` envelope recipients cap per `Message` |
| `MAX_HEADER_BYTES` | `256 KiB` (`262144`) | Custom + generated RFC 5322 header block limit -> `.limit_exceeded` |
| `MAX_ATTACHMENT_BYTES` | `25 MiB` (`26214400`) | Per-attachment raw payload cap in `Attachment.new`/`new_inline` & `build()` -> `.limit_exceeded` |
| `MAX_MESSAGE_BYTES` | `50 MiB` (`52428800`) | Total encoded RFC 5322/MIME message byte cap -> `.limit_exceeded` |
| `MAX_AUTH_ROUNDS` | `8` | Bounded SASL challenge-response round-trips; overflow sends `*` abort -> `.auth_failed` |
| `DEFAULT_CONNECT_TIMEOUT` | `10s` | Bounded TCP + TLS dial phase |
| `DEFAULT_COMMAND_TIMEOUT` | `30s` | Greeting, `EHLO`, `STARTTLS`, `AUTH`, `MAIL`, `RCPT`, `NOOP`, `RSET`, `QUIT` |
| `DEFAULT_DATA_TIMEOUT` | `120s` | `DATA` body transmission + final `<CRLF>.<CRLF>` `250` reply |

### 2.3 Security Defaults, `TlsMode`, `Credentials` & `SmtpConfig`

```crux
pub enum TlsMode: u8 impl ops::Eq {
    implicit = 0,            // Direct TLS from byte 0 (SMTPS, standard on port 465)
    starttls_required,       // Plaintext greeting+EHLO, MUST upgrade via STARTTLS before MAIL/AUTH (port 587/25)
    starttls_opportunistic,  // Explicit opt-in: STARTTLS if advertised, else continue plaintext
    plaintext,               // Explicit opt-in: no TLS (local test relays / loopbacks only)
}

pub enum AuthMechanism: u8 impl ops::Eq {
    auto = 0,    // Pick strongest server-supported mechanism: CRAM-MD5 -> PLAIN -> LOGIN (never XOAUTH2 without OAuth token)
    plain,       // RFC 4616 SASL PLAIN
    login,       // AUTH LOGIN (two-step base64 challenge)
    cram_md5,    // RFC 2195 HMAC-MD5 challenge-response
    xoauth2,     // SASL XOAUTH2 bearer token (Google / M365)
}

pub struct Credentials { ... } // Move-only; drop fn calls cleansing::secure_zero on username/secret/token bytes

pub fn Credentials.password<ref U: Text, ref P: Text>(username: U, password: P): Self fails SmtpError
pub fn Credentials.xoauth2<ref U: Text, ref A: Text>(user: U, access_token: A): Self fails SmtpError
pub fn Credentials.with_mechanism(self: Self, mech: AuthMechanism): Self
pub fn Credentials.validate(self: &Self) fails SmtpError

pub struct SmtpConfig {
    pub host: String;                    // target host (used by smtp::send; overridden/passed in SmtpClient.connect)
    pub port: u16;                       // default: 587
    pub ehlo_domain: String?;            // validated EHLO/HELO client domain (default: "localhost" or "[127.0.0.1]")
    pub tls: tls::ClientConfig;          // default: tls::ClientConfig.system() (connected via tls::ClientContext.from_config_ref)
    pub tls_mode: TlsMode?;              // null -> port 465 => .implicit, otherwise => .starttls_required
    pub credentials: Credentials?;       // optional SASL authentication
    pub allow_insecure_auth: bool;       // default: false (MUST be explicitly enabled to AUTH over non-TLS socket)
    pub allow_helo_fallback: bool;       // default: true ONLY when TLS is not required and EHLO returns 500/502
    pub connect_timeout: Duration;       // default: 10s
    pub command_timeout: Duration;       // default: 30s
    pub data_timeout: Duration;          // default: 120s
}

pub fn SmtpConfig.default(): Self                                     // port 587, starttls_required, system trust, allow_insecure_auth=false
pub fn SmtpConfig.new<ref T: Text>(host: T, port: u16): Self          // smart tls_mode by port (465 -> implicit, else -> starttls_required)
pub fn SmtpConfig.with_tls(self: Self, tls: tls::ClientConfig, mode: TlsMode): Self
pub fn SmtpConfig.with_credentials(self: Self, creds: Credentials): Self
pub fn SmtpConfig.with_allow_insecure_auth(self: Self, allow: bool): Self
pub fn SmtpConfig.with_ehlo_domain<ref T: Text>(self: Self, domain: T): Self fails SmtpError
pub fn SmtpConfig.with_timeouts(self: Self, connect: Duration, command: Duration, data: Duration): Self fails SmtpError
```

- **Secure defaults**:
  1. Unspecified `tls_mode` (`null`) chooses `.implicit` on port `465` and `.starttls_required` on all other ports (`587`, `25`, custom). `.starttls_opportunistic` and `.plaintext` always require explicit opt-in.
  2. `allow_insecure_auth` defaults to `false`: attempting `AUTH` when the active transport is unencrypted fails immediately with `.auth_failed` before sending any credentials on the wire.
  3. `Credentials` rejects `NUL` (`0x00`) and all ASCII CTLs (`< 0x20`, `0x7F`) in `username`, `password`, and `access_token` (preventing `PLAIN`/`XOAUTH2` framing/command injection), re-validating at `AUTH` entrypoints in case public fields or state change. `Credentials` implements `drop fn` calling `std::memory::cleansing::secure_zero` on all stored credential bytes, AND `auth.cx`/`client.cx` encode SASL commands directly into `ArrayList<u8>` buffers wiped via `secure_zero` immediately after socket write (with zero un-wiped `String` copies).
  4. All `Duration` timeouts reject `<= Duration.from_nanos(0)` with `SmtpErrorKind.invalid_message`. All public structs (`SmtpConfig`, `Address`, `Attachment`, `Credentials`) re-validate their `pub` fields at `connect`/`send`/`build` entrypoints so post-construction field mutation cannot bypass validation.

---

## 3. MIME Message Builder (`mime.cx`) & Injection Safety

### 3.1 Data Types & Fluent Builder

```crux
pub struct Address impl ops::Eq {
    pub name: String?;     // optional display name (validated: no CR/LF/NUL; RFC 2047 encoded on serialize if non-ASCII/special)
    pub email: String;     // validated addr-spec "local@domain" (no CR/LF/NUL/spaces/< >)
}

pub fn Address.new<ref T: Text>(email: T): Self fails SmtpError
pub fn Address.with_name<ref N: Text, ref E: Text>(name: N, email: E): Self fails SmtpError
pub fn Address.parse<ref T: Text>(raw: T): Self fails SmtpError   // accepts "user@host" or "Display Name <user@host>"
pub fn Address.validate(self: &Self) fails SmtpError

pub struct Attachment {
    pub filename: String;          // sanitized filename (no CTL/NUL/quotes/`\`/`/`, <= 255 bytes)
    pub content_type: String;      // e.g. "application/pdf", strict RFC 2045 type/subtype token (no `;`/params/CTL)
    pub content_id: String?;       // optional Content-ID (`local@domain`, no `<`/`>`/CTL/whitespace) for inline multipart/related
    pub inline_disposition: bool;  // false -> "attachment", true -> "inline"
    pub data: ArrayList<u8>;       // raw bytes (<= MAX_ATTACHMENT_BYTES; 76-char Base64 wrapped on MIME encode)
}

pub fn Attachment.new<ref F: Text, ref C: Text>(filename: F, content_type: C, data: Slice<u8>): Self fails SmtpError
pub fn Attachment.new_inline<ref F: Text, ref C: Text, ref I: Text>(filename: F, content_type: C, content_id: I, data: Slice<u8>): Self fails SmtpError
pub fn Attachment.validate(self: &Self) fails SmtpError

pub struct MessageBuilder { ... } // Consuming builder (`self: Self -> Self`)
pub struct Message { ... }        // Validated envelope + MIME payload

pub fn Message.builder(): MessageBuilder
pub fn MessageBuilder.from(self: Self, addr: Address): Self
pub fn MessageBuilder.sender(self: Self, addr: Address): Self     // SMTP MAIL FROM override when different from From header
pub fn MessageBuilder.to(self: Self, addr: Address): Self
pub fn MessageBuilder.cc(self: Self, addr: Address): Self
pub fn MessageBuilder.bcc(self: Self, addr: Address): Self
pub fn MessageBuilder.reply_to(self: Self, addr: Address): Self
pub fn MessageBuilder.subject<ref T: Text>(self: Self, subject: T): Self
pub fn MessageBuilder.text<ref T: Text>(self: Self, body: T): Self
pub fn MessageBuilder.html<ref T: Text>(self: Self, body: T): Self
pub fn MessageBuilder.attach(self: Self, att: Attachment): Self
pub fn MessageBuilder.header<ref N: Text, ref V: Text>(self: Self, name: N, value: V): Self
pub fn MessageBuilder.date(self: Self, ts: SystemTime): Self
pub fn MessageBuilder.message_id<ref T: Text>(self: Self, id: T): Self
pub fn MessageBuilder.build(self: Self): Message fails SmtpError
```

Inspectors on `Message` (useful for testing & dry-run verification without sockets):
```crux
pub fn Message.envelope_from(self: &Self): StringView from self
pub fn Message.envelope_recipients(self: &Self): Slice<String> from self  // To + Cc + Bcc (deduplicated / preserved order)
pub fn Message.raw_bytes(self: &Self): Slice<u8> from self               // Full RFC 5322 + MIME payload (WITHOUT Bcc header)
```

### 3.2 Validation, Header Serialization & `Bcc` Privacy Invariant
1. **Injection & Trust-Boundary Defense (`build()` + `protocol.cx`)**:
   - Rejects `CR` (`0x0D`), `LF` (`0x0A`), `NUL` (`0x00`), and **all ASCII control characters** (`< 0x20` or `0x7F`; HTAB `0x09` permitted only in `Subject` / custom header values, never in addresses/filenames/content-ids/domains) across `Address.email`, `Address.name`, `Subject`, `Attachment`, custom headers, `message_id`, and `ehlo_domain`.
   - Enforces `MAX_ATTACHMENT_BYTES` per attachment and `MAX_MESSAGE_BYTES` for final encoded MIME output (`.limit_exceeded`), plus re-validating every `pub` struct field at `build()` / `connect()` / `send()`.
   - Validates `Attachment.content_type` strictly as RFC 2045 `type/subtype` tokens (rejects `;` parameters, whitespace, CTLs), `Attachment.filename` (rejects `\`, `/`, `"`, CTL/NUL, `> 255` bytes; uses RFC 2231 `filename*` when non-ASCII), and `Attachment.content_id` (`local@domain` without `<`/`>`/whitespace/CTL/`"`/`\`).
   - Custom headers blocklist reserved structural headers (`from`, `sender`, `to`, `cc`, `bcc`, **`reply-to`**, `subject`, `date`, `message-id`, `mime-version`, `content-type`, `content-transfer-encoding`, `content-disposition`, `content-id`) and require valid RFC 5322 field-name tokens (`33..=126` excluding `:`).
   - Serializes ASCII `Address.name` cleanly as RFC 5322 quoted-string escaping `\` (`\\`) and `"` (`\"`), or RFC 2047 UTF-8 Base64 encoded-words when non-ASCII.
   - Validates `from` present, total envelope recipients `1..=MAX_RECIPIENTS`, and body present (`text`, `html`, or `attachments` non-empty).
2. **`Bcc` strict omission**:
   - `Message.build()` adds all `To`, `Cc`, and `Bcc` addresses to `envelope_recipients` (used for SMTP `RCPT TO:<...>`), while **`Bcc` is NEVER serialized into RFC 5322 headers** (`raw_bytes()` contains zero `Bcc:` header line).
3. **Standard headers**:
   - `Date`: formatted per RFC 5322 (`"Thu, 10 Dec 2026 21:13:51 +0000"`) using `SystemTime.now().to_utc()` (or caller-supplied `SystemTime.to_utc()`/`DateTime`), avoiding locale-dependent day/month tables via fixed English 3-letter weekday/month tables.
   - `Message-ID`: `<128-bit-hex>.<unix-secs>@<domain>` generated with `std::random::os::try_fill` (`OsRng`) using sender domain (never leaking machine hostname).
   - `MIME-Version: 1.0`.
   - `Subject` & `Address.name`: pure ASCII uses direct quoted/clean forms; any non-ASCII UTF-8 or CTL byte triggers **RFC 2047 Base64 encoded-words** (`=?UTF-8?B?...?=`) split cleanly on UTF-8 codepoint boundaries at `<= 75` chars per line with `\r\n ` folding.
4. **Multipart tree & transfer encodings**:
   - Text-only (`text` != null, `html` == null, `attachments.is_empty()`): single `text/plain; charset=utf-8` part (`quoted-printable`).
   - HTML-only (`text` == null, `html` != null, `attachments.is_empty()`): single `text/html; charset=utf-8` part (`quoted-printable`).
   - Text + HTML, no attachments: `multipart/alternative` (`boundary="=_alt_<24-hex>"`).
   - HTML (+ optional text) + inline attachments (`inline_disposition == true`): wraps body (`text/html` or `multipart/alternative`) + inline parts (`Content-Disposition: inline`, `Content-ID: <id>`) in **`multipart/related`** (`boundary="=_rel_<24-hex>"`).
   - Regular attachments (or text-only + inline attachments): wraps content (or `multipart/related` / `multipart/alternative`) + attachment parts (`Content-Disposition: attachment` or `inline` + `Content-ID`, `Content-Transfer-Encoding: base64`) in **`multipart/mixed`** (`boundary="=_mix_<24-hex>"`), supporting full `multipart/mixed > multipart/related > multipart/alternative` nesting.
   - **Boundary collision safety**: boundaries are drawn from 12 `OsRng` bytes (`24` hex chars) prefixed by `=_rel_` / `=_alt_` / `=_mix_`, and `build()` verifies no boundary substring appears anywhere in encoded part bodies (re-drawing up to 4 times if an adversarial attachment happens to contain the boundary).
   - **Quoted-Printable (`RFC 2045 §6.7`)**: normalizes `\n`/`\r` to `\r\n`, escapes bytes `< 32`, `=`, `>= 127`, and trailing space/tab before CRLF as `=XX`, inserts `=\r\n` soft line breaks to stay `<= 76` chars per line, and optionally encodes leading `.` as `=2E` in QP parts for double safety.
   - **Base64 wrapping (`RFC 2045 §6.8`)**: wraps `std::encoding::base64::encode` output every `76` characters with `\r\n`.

---

## 4. Protocol State Machine, STARTTLS, AUTH, Dot-Stuffing & `Context`

### 4.1 `SmtpClient` & One-Shot `smtp::send` (Rule R-ctx)

```crux
pub struct SmtpClient { ... } // Move-only; owns Transport (Tcp | Tls) + read buffer + caps + poisoned/closed flags

pub fn SmtpClient.connect<ref T: Text>(ctx: &Context, host: T, port: u16, cfg: &SmtpConfig): Self fails SmtpError
pub fn SmtpClient.send(self: &mut Self, ctx: &Context, msg: &Message) fails SmtpError
pub fn SmtpClient.noop(self: &mut Self, ctx: &Context) fails SmtpError
pub fn SmtpClient.rset(self: &mut Self, ctx: &Context) fails SmtpError
pub fn SmtpClient.quit(self: &mut Self, ctx: &Context) fails SmtpError

pub fn SmtpClient.is_tls(self: &Self): bool
pub fn SmtpClient.is_authenticated(self: &Self): bool
pub fn SmtpClient.is_closed(self: &Self): bool
pub fn SmtpClient.server_max_size(self: &Self): u64?

// Convenience one-shot: dials cfg.host:cfg.port, sends msg, issues QUIT (closes cleanly even on send failure)
pub fn send(ctx: &Context, cfg: &SmtpConfig, msg: &Message) fails SmtpError
```

### 4.2 Connection Lifecycle & Protocol Rules
1. **Dial & Greeting**:
   - `ctx.check()` up-front -> fail immediately with `.cancelled` / `.timed_out` before dialing.
   - Connects TCP via `TcpStream.connect_host(&op_ctx, host, port)` (`op_ctx = ctx.with_timeout(cfg.connect_timeout)`).
   - If `effective_tls_mode == .implicit`: binds `tcp.set_context(&op_ctx)`, upgrades via `tls_ctx.connect(host, move tcp)`, clears context, then reads initial `220` greeting under `command_timeout`.
   - Otherwise: reads plaintext `220` greeting first.
2. **Multi-line reply parser (`protocol.cx`)**:
   - Reads CRLF-delimited lines capped at `MAX_REPLY_LINE_BYTES` and `MAX_REPLY_LINES`.
   - Validates 3 ASCII digits at `[0..3]`; accepts both `XYZ text` AND bare 3-digit `XYZ` final lines (RFC 5321 §4.2.1), while enforcing identical 3-digit reply code across every `XYZ-` continuation line and the terminating line (mismatched codes -> `.protocol` + close).
   - Rejects embedded `NUL` or bare `LF`/`CR` inside a line. Parses optional RFC 3463 enhanced status code (`X.Y.Z`) cleanly.
3. **`EHLO` / `HELO` & Capability Negotiation**:
   - Validates `ehlo_domain` has no whitespace/CTLs/NUL/`<`/`>`.
   - Sends `EHLO <domain>\r\n`, parses `250-` keywords case-insensitively: `STARTTLS`, `AUTH <mechs...>`, `SIZE [max]`, `8BITMIME`, `PIPELINING`, `SMTPUTF8`.
   - Only if `EHLO` fails with `500`/`502` AND `tls_mode != .starttls_required` AND `cfg.allow_helo_fallback`, falls back to `HELO <domain>\r\n` with empty capabilities.
4. **STARTTLS Upgrade & CVE-2011-0411 Defense (`client.cx`)**:
   - For `.starttls_required`: if server lacks `STARTTLS` capability -> `.tls` (`"server does not advertise STARTTLS"`), abort before auth/mail.
   - Sends `STARTTLS\r\n`, reads `220` reply.
   - **Pre-STARTTLS response injection guard (CVE-2011-0411)**: strictly verifies the client's plaintext `rx_buf` has **zero unread bytes** (`rx_pos == rx_len`) AND confirms no pipelined plaintext bytes are waiting in the kernel socket (`read_ready()` + `peek()`); any trailing buffered/queued bytes after `220 Ready to start TLS\r\n` immediately poison/close the connection and return `SmtpErrorKind.tls`.
   - Discards **all** pre-STARTTLS `ServerCapabilities`, binds `tcp.set_context(&op_ctx)` for `connect_timeout`, performs `tls_ctx.connect(host, move tcp)` (verifying SNI + trust store), clears context, marks `is_tls = true`, and **re-issues `EHLO <domain>\r\n`** over the encrypted stream to populate authenticated post-TLS capabilities.
5. **Authentication (`AUTH`)**:
   - Refuses `AUTH` unless `self.is_tls || cfg.allow_insecure_auth` -> `.auth_failed`.
   - Negotiates mechanism intersection with post-TLS `AUTH` capability (`CRAM-MD5` > `PLAIN` > `LOGIN`, or explicit `creds.mechanism`; `XOAUTH2` only when `Credentials.xoauth2` or explicit `.xoauth2`), validating `creds` and capping challenge-response exchanges at `MAX_AUTH_ROUNDS` (`8`).
   - Sends `*` (`\r\n`) abort on unexpected `334` challenges (or round-limit overflow); handles SASL `XOAUTH2` `334` JSON error challenges by sending empty `\r\n` to drain and surface the final `5xx` server error cleanly.
   - `AUTH PLAIN` builds `<NUL>authcid<NUL>passwd` base64 directly into an `ArrayList<u8>` buffer (operating strictly on `Slice<u8>`) and wipes it immediately via `secure_zero`; `AUTH CRAM-MD5` decodes base64 challenge, computes RFC 2104 HMAC-MD5 digest formatted lowercase hex + username, encodes directly into `ArrayList<u8>`, and wipes via `secure_zero`.
6. **Mail Transaction (`send`) & Streaming RFC 5321 §4.5.2 Dot-Stuffing**:
   - Computes exact **post-dot-stuffing** wire byte length `wire_len = dot_stuffed_wire_len(msg.raw_bytes())`; if server advertised non-zero `SIZE <max>` and `wire_len > <max>`, fails locally with `.invalid_message` before sending `MAIL FROM`.
   - Issues `MAIL FROM:<addr>` (appending ` SIZE=<wire_len>` if advertised, ` BODY=8BITMIME` if non-ASCII/8-bit and `8BITMIME` advertised, ` SMTPUTF8` if non-ASCII envelope/headers require `SMTPUTF8` and advertised, failing `.invalid_message` if required `SMTPUTF8` is not advertised).
   - Issues `RCPT TO:<addr>` for every recipient (`To` + `Cc` + `Bcc`). Partial `RCPT TO` rejection issues `RSET` (best-effort) so connection remains clean before returning `.permanent_reply`/`.transient_reply`.
   - Issues `DATA\r\n`, expects `354`.
   - Streams `msg.raw_bytes()` through `DotStuffer` in fixed `16 KiB` write chunks (`protocol.cx`):
     - Tracks `line_start: bool` (initialized `true` at byte 0) and `prev_cr: bool` across arbitrary chunk boundaries.
     - Normalizes bare `\n` and bare `\r` into `\r\n`, emits `..` whenever `.` occurs at `line_start == true` (including byte index `0` and immediately following `\r\n` split across chunks!).
     - Appends terminating `\r\n.\r\n` (or `.\r\n` if output already ended at `\r\n`) and flushes before reading final `250` reply.
7. **`Context` Cancellation (`< 50 ms`) & Connection Poisoning**:
   - Every command and `DATA` phase wraps the active `TcpStream` (`tcp` or `tls.get_mut()`) with `set_context(&op_ctx)` (`op_ctx = ctx.with_timeout(phase_timeout)`) and always restores `clear_context()` on exit.
   - `std::net::wait` / `TcpStream` aborts blocked socket/TLS reads & writes in `< 50 ms` scaled when `ctx` cancels.
   - **Half-sent `DATA` poisoning**: if `send` fails or cancels AFTER `354` (`DATA` body started) OR on any `io` / `cancelled` / `timed_out` / `protocol` desync error, `SmtpClient` immediately marks `self.poisoned = true; self.closed = true` and closes the underlying TCP socket (never sending a misleading `.\r\n` after partial/cancelled body!), guaranteeing subsequent `send`/`noop`/`rset`/`quit` calls return `.closed` cleanly.

---

## 5. Verification & Benchmark Plan

### 5.1 Unit & Integration Test Suite (`tests/test_compiler.py`)
1. **Pure Protocol & MIME Unit Tests (`test_std_net_smtp_protocol_mime_and_auth`)**:
   - Multi-line reply parser (`250-` continuations, bare 3-digit final reply lines, mismatched continuation code rejected, >`MAX_REPLY_LINES`, >`MAX_REPLY_LINE_BYTES`, RFC 3463 enhanced status code parsing).
   - `EHLO` capability parsing (`STARTTLS`, `AUTH PLAIN LOGIN CRAM-MD5 XOAUTH2`, `SIZE 52428800`, `8BITMIME`, `SMTPUTF8`, `PIPELINING`).
   - Command/header/address CRLF & NUL injection vectors (`To: a@b\r\nBcc: evil@x`, `Subject: hi\nX-Inject: 1`, `Address.new("x@y\r\nRCPT TO:<evil>")`), plus custom header token / `reply-to` blocklist validation.
   - `Bcc` privacy test: `Message.envelope_recipients()` contains `To`, `Cc`, and `Bcc`; `Message.raw_bytes()` contains zero `Bcc` header or `Bcc` email address.
   - RFC 2047 UTF-8 `Subject` + display name encoding, pure-integer UTC RFC 5322 `Date` formatting, `OsRng` `Message-ID` uniqueness & multipart boundary collision avoidance, nested `multipart/mixed > multipart/related > multipart/alternative` + 76-char Base64 attachments (`Attachment.new_inline`) + QP soft line wraps + `dot_stuffed_wire_len`.
   - RFC 5321 §4.5.2 `DotStuffer` edge cases: empty body, leading `.` at byte 0, `\n.` / `\r.` / `\r\n.\r\n` split across 1-byte and 3-byte chunks.
   - RFC 2195 `CRAM-MD5` HMAC-MD5 vector verification (`dGltIDg2MmMwNTI2NWUxNjVkYTFiNDlkMmY1MjdiYTU5NmRl`) + `AUTH PLAIN` `<NUL>user<NUL>pass` vector + `XOAUTH2` format + CTL/NUL rejection in `Credentials`.
2. **Loopback TCP / TLS / STARTTLS / Cancel Integration Tests (`test_std_net_smtp_client_tls_auth_and_cancel`)**:
   - Full `SmtpClient.connect` + `AUTH PLAIN` + `AUTH CRAM-MD5` + `AUTH LOGIN` + `HELO` fallback + `send` + `noop` + `rset` + `quit`, plus one-shot `smtp::send`, over loopback TCP mock server verifying exact `MAIL FROM`, `RCPT TO` (including `Bcc`), post-dot-stuffing `SIZE` limit enforcement, and un-dot-stuffed message body.
   - Implicit TLS (`465` style) and `STARTTLS` required (`587` style) over loopback `TlsStream` (`TlsServerConfig` cert), verifying pre-STARTTLS capabilities are discarded and re-queried via post-TLS `EHLO`.
   - **Security negative tests**:
     - CVE-2011-0411: mock injects `"220 Ready to start TLS\r\n250-PIPELINING\r\n"` in one packet -> client immediately aborts before TLS handshake with `.tls`.
     - Stripped `STARTTLS` advertisement under `.starttls_required` -> fails `.tls` cleanly.
     - Plaintext `AUTH` refused with `.auth_failed` when `allow_insecure_auth == false`.
     - `XOAUTH2` `334` JSON error challenge drained via empty `\r\n` -> `.auth_failed`; unexpected `334` challenge aborted via `*\r\n`.
   - **Context cancellation & poisoning (`< 50 ms` scaled)**:
     - Pre-cancelled `Context` fails `.cancelled` before socket dial.
     - Thread cancels `CancelSource` mid-`DATA` body -> returns `.cancelled` in `< 50 ms` (scaled via `CRUX_TEST_SCALE_PCT`); client marked poisoned/closed and subsequent `send`/`noop` return `.closed`.
3. **Compiler, Cross-Target & Pay-For-What-You-Use Gates (`test_std_net_smtp_pay_for_what_you_use_doc_and_targets`)**:
   - `python scripts/gen_std_index.py --check`
   - `cruxc check` across `windows-x64`, `linux-x64`, `macos-arm64` (`--doc-check` reports zero `smtp` diagnostics) + `--emit-obj` cross-compile + `cruxc doc` on `error.cx`, `protocol.cx`, `auth.cx`.
   - LLVM IR check verifying `std::net` UDP programs import zero `std_net_smtp` / `hmac_md5` / `DotStuffer` / `std_crypto_legacy` symbols (`stdlib/std/net.cx` untouched).

### 5.2 Release `-O2` Benchmarks (`cruxc build --release`, Windows x64)
Measured warm steady-state Release `-O2` numbers:

| Benchmark | Workload | Measured Result |
|---|---|---|
| `Message.builder()...build()` | 1 MiB binary attachment + text + HTML (`1,435,823` MIME bytes, 30 iters) | **269 MB/s** (`5,088 µs/msg`) |
| `DotStuffer` streaming | 1 MiB payload with dense line-leading dots (500 iters) | **950 MB/s** (`1,052 µs/MiB`) |
| Multi-line `EHLO` / `250` parser | 8-line `EHLO` response capability decode (200,000 iters) | **504 ns/reply** |
