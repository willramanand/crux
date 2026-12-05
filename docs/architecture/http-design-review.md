# std::http design review (2026-12-04)

Scope: `stdlib/std/http.cx` + `stdlib/std/http/{types,message,parser,router,controller,h2,h3,qpack}.cx`,
vendored `std::sys::vendor::{llhttp,nghttp2}`, tests in `tests/test_compiler.py`. Read-only review; every
claim cites file:line (paths relative to repo root, `http/` = `stdlib/std/http/`).

## 1. Verdict

Broad, ambitious, mostly correct at the protocol edge → **not yet production-grade**.

- Good bones: strict llhttp for h1, nghttp2 1.66 for h2, own h3 + static QPACK, lazy body read, fail-fast
  route config, RFC 9457/7807 problem responses, controller binding via compile-time reflection.
- Blocking gaps: (a) h3 memory DoS (frames buffered unbounded before limits), (b) streaming-body API has no
  "not ready" state → h3 event loop spins forever / h2 silently truncates, (c) thread-per-connection +
  per-read timeouts → slowloris-class exhaustion, (d) h2 handlers run inline on the connection loop → one slow
  handler stalls every stream.
- Coverage gaps: no h1/h2 client, no streaming request bodies, no `Expect: 100-continue`, no `Date`, zero
  fuzz targets, no h2spec/h3spec/QPACK vectors.
- Perf: byte-at-a-time copies + per-request allocation everywhere + 25 ms polling loops → far from hyper/Go
  parity; needs event-driven core on `std::task` reactor + zero-copy buffers.

## 2. What a user writes today

Plain router (h1, h2 via ALPN on TLS):

```crux
import std::http;
import std::net::tcp::TcpListener;
import std::sync::AtomicShared;

fn main(): i32 {
    var app = http::App.new();
    app.get("/hello/{name}", fn(ctx: &mut http::RequestContext): http::Response {
        let name = ctx.req.path_param("name") ?? "world";
        return http::Response.text(200, name);
    });
    // Route errors are DEFERRED: forget this line -> bad routes silently missing (issue M5).
    match app.validate_routes() { ok(_) => {}, err(_) => { return 1; } } // fails ConfigError (router.cx:950)
    let shared = AtomicShared.new(move app);
    let listener = match TcpListener.bind(...) { ok(l) => move l, err(_) => { return 2; } };
    let tok = http::ShutdownToken.new();
    http::App.serve(&shared, &listener, &tok); // static fn taking &AtomicShared<App>
    return 0;
}
```

Controller (ASP.NET-style attributes; shape from `tests/test_compiler.py:51684`):

```crux
struct GetItemIn impl ctrl::Bindable {
    @ctrl::Path pub id: i64;
    @ctrl::Query pub tag: String;
}
fn GetItemIn.default_input(): Self { return GetItemIn { id: 0, tag: String.from("none") }; }

@ctrl::Controller { prefix: "/api/items" }
struct ItemCtrl { pub prefix_tag: String; }

@ctrl::Route { method: "GET", path: "/{id}" }          // method = string, parsed at register time
pub fn ItemCtrl.get_item(self: &Self, ctx: &mut http::RequestContext, inp: GetItemIn)
    : ctrl::Json<ItemOut> fails ctrl::HttpProblem { ... }

// main: try ctrl::register(&mut app, &AtomicShared.new(ItemCtrl { ... }));
```

Client: only HTTP/3 (`h3::H3Client.connect(addr, "host", trust)` → `.send(&req, timeout)`, `http/h3.cx:1601-2010`).
No h1/h2 client exists.

Comparison: axum `Router::new().route("/hello/:name", get(h))` + `axum::serve(listener, app).await`; Go
`http.HandleFunc` + `http.ListenAndServe`. Crux is close on line count; worse on (1) deferred route errors,
(2) `AtomicShared` + static `App.serve` ceremony, (3) no `try` in plain handlers (handler returns `Response`,
`http/router.cx:491`), (4) `Bindable.default_input` boilerplate per input struct (`http/controller.cx:91-94`).

## 3. Layering + module map

| Module | Role | Layer tag | Notes |
| --- | --- | --- | --- |
| `types.cx` | Method, Status, Headers, Uri, limits | coll | `Headers` = `ArrayList<Header>` of owned Strings (`http/types.cx:306-316`) |
| `message.cx` | Request/Response/body, h1 writer | os | imports json writer (`http/message.cx:24-28`) |
| `parser.cx` | h1 llhttp glue | os | lazy body (`http/parser.cx:533-659`) |
| `router.cx` | router + pipeline + h1/h2/TLS serve loops | os | imports h2, tls, threads (`http/router.cx:13,27-36`) |
| `h2.cx` | nghttp2 glue | os | synchronous dispatch |
| `h3.cx` | h3 server + client over `std::net::quic` | os | event loop + worker pool |
| `qpack.cx` | static-table QPACK + Huffman | – | 5946 lines, ~4.6k = tables |
| `controller.cx` | attribute routing, binding, validation | os | reflection-driven |

Boundary problems:
- `router.cx` = router + pipeline + transport + thread pool + TLS + h2 → god-module. `import std::http`
  (`http.cx:17-25`) pulls router → h2 (nghttp2) + tls + jobs, and message → json. Vendor libs linked per used
  module (`src/main.cpp:1962-1967`) → an h1-only hello server likely links nghttp2 + TLS + JSON writer.
  Violates pay-for-what-you-use unless unit pruning drops them; needs size-gate proof.
- Transport loops duplicated: `serve_conn_with_shutdown` vs `serve_tcp_conn_with_shutdown` near-identical
  (`http/router.cx:1352-1418` vs `1420-1493`); h1/h2/h3 each re-implement header filtering, status digits,
  lowercase (`http/message.cx:42`, `http/h2.cx:675-725`, `http/h3.cx:125-189`).
- No protocol-neutral codec seam: h1/h2/h3 each build `Request` themselves (`http/parser.cx:645-656`,
  `http/h2.cx:245-256`, `http/h3.cx:1032-1043`) → divergent validation (trailers, content-length, Host).

## 4. Strengths

- h1 smuggling defence: llhttp strict (no lenient flags set, `http/parser.cx:429-450`), CL+TE rejected,
  exactly-one Host for 1.1 (`http/parser.cx:635-643`), header name/value validated twice
  (`http/parser.cx:159-163`, `http/types.cx:341-350`). Tested (`tests/test_compiler.py`, conn 2 smuggling case
  ≈ line 50830).
- Lazy body + "close if body unread" (`http/router.cx:1393-1397`) → policies reject 403/415 before draining.
- Response header injection blocked at set + write (`http/types.cx:355-365`, `http/message.cx:494-497`);
  framing headers owned by server (`http/message.cx:494`).
- nghttp2 1.66 (`stdlib/std/sys/vendor/nghttp2.cx:447,577`) → library-level rapid-reset (≥1.57) and
  CONTINUATION-flood (≥1.61) mitigations present. `MAX_HEADER_LIST_SIZE` + `MAX_CONCURRENT_STREAMS` advertised
  (`http/h2.cx:1078-1103`).
- h2/h3 pseudo-header + connection-specific header checks (`http/h2.cx:359-413`, `http/h3.cx:374-465`).
- QPACK: static-only, capacity 0 advertised (`http/h3.cx:206-213`) → no dynamic-table state to attack;
  decoder enforces count + RFC 9114 §4.2.2 size (+32/line) (`http/qpack.cx:5887-5946`); Huffman DFA rejects bad
  EOS padding (`http/qpack.cx:5678-5724`); prefix-int overflow guarded (`http/qpack.cx:5764`).
- h3 SETTINGS validation (forbidden h2 ids, duplicates) (`http/h3.cx:284-313`), critical-stream rules
  (`http/h3.cx:1054-1161`), GREASE frames ignored (`http/h3.cx:517-519`).
- Config-time route validation: path-binding typos caught before listen (`http/controller.cx:351-411`), mount
  route checks (`http/router.cx:761-790`). Strong ASP.NET-like DX idea.
- Graceful shutdown token with drain wait (`http/router.cx:1224-1312`).
- Problem+JSON everywhere, 5xx redaction helper (`http/controller.cx:199-205`).

## 5. Issues (ranked)

Severity: **blocker** = exploitable or data-corrupting on a public endpoint; **major** = RFC MUST / big
DX or perf gap; **minor** = polish.

### Blockers

**B1. h3 unbounded buffering before limits → memory DoS.**
Evidence: `parse_next_frame` returns null until the whole payload is buffered (`http/h3.cx:233-255`);
`read_all_stream_bytes` drains every readable byte into the stream buffer (`http/h3.cx:630-654`, called
`http/h3.cx:1203-1208`, control stream `http/h3.cx:1061`); body limit checked only after a full DATA frame
arrives (`http/h3.cx:512`); QUIC credit re-extended on every app read (`stdlib/std/net/quic/engine.cx:2350-2358`).
→ one DATA/HEADERS/unknown frame declaring 2^40 bytes grows `st.buf` / `ctrl_in_buf` without bound; flow
control never pushes back.
Fix: incremental frame decoder: read type+len, then per type: HEADERS len ≤ advertised
`MAX_FIELD_SECTION_SIZE` else 431/close; DATA streamed into body with running limit (413 + `STOP_SENDING`
early); unknown/GREASE frames skipped without buffering; control-stream frames capped (e.g. 16 KiB).
Read from QUIC only while buffer budget allows → credit stalls = real backpressure. Test: 64 MiB DATA frame
header + trickle → RSS bounded, 413.

**B2. Streaming-body contract has no "pending" → h3 hang, h2 truncation.**
`ChunkProducer = own FnMut(&mut ArrayList<u8>): bool` (`http/message.cx:254`): empty chunk + `true` is the only
way to say "nothing yet".
- h3: `pump_outbound_streams` loops while queued < 64 KiB; empty chunk → no write → same condition → infinite
  spin on the single event-loop thread (`http/h3.cx:761-858`, branch `http/h3.cx:815-839`) → whole h3 server
  (all connections) hangs.
- h2: 64 empty chunks → `stream_eof = true` → response silently ended early (`http/h2.cx:597-612`). Data loss.
- h1: producer runs inline; blocking producer just blocks the thread (`http/message.cx:558-570`).
Also producers run on the connection/event-loop thread → a blocking producer stalls every h2 stream / every
h3 connection.
Fix: replace with a pull body trait mirroring `http_body::Body::poll_frame`: `Ready(Data)`, `Ready(Trailers)`,
`Ready(End)`, `Pending(waker)`; h2 returns `NGHTTP2_ERR_DEFERRED` + `nghttp2_session_resume_data` on wake;
h3 parks stream until wake. Same trait for request bodies (see M3).

**B3. Thread-per-connection + per-read timeouts → slowloris / idle exhaustion.**
Each accepted conn pins a worker thread for its life (`http/router.cx:1662-1736`), cap
`max_connections` = 256 (`http/types.cx:670,682`; `http/router.cx:1749,1808`). Only a per-`read()` timeout
exists (`http/router.cx:1805`; `http/types.cx:666`): 1 byte / 14 s keeps a header read alive ~16k×14 s;
TLS handshake bounded only by same per-read timeout (`http/router.cx:1702`). TLS h1 path skips the
shutdown-aware idle wait (`http/router.cx:1716-1720` vs `1429-1437`). Over-limit TLS conns dropped with no
503 (`http/router.cx:1825`). → 256 slow sockets = full outage.
Fix (short term): absolute deadlines: `header_read_timeout` (e.g. 10 s total for head), `idle_timeout`
(keep-alive), `handshake_timeout`, `body_min_rate`, `write_timeout` separate from read (today reuses
`read_timeout`, `http/router.cx:1806`). Long term: event-driven core (R1 below).

**B4. h2 handlers run inline on the connection loop → head-of-line blocking + memory multiplication.**
`dispatch_fn` runs inside the read loop (`http/h2.cx:1170-1173`); shared variant fans out a batch via
`jobs::scope` and joins all (`http/h2.cx:966-1000`) → slowest handler gates the batch, no frames read or
written meanwhile (PING, WINDOW_UPDATE, SETTINGS ACK stall). Bodies fully buffered per stream up to
`max_body_bytes` (`http/h2.cx:440-451`) × up to 100 streams (`http/h2.cx:1078`) × 256 conns ≈ 25 GiB worst case
at defaults.
Fix: decouple: loop owns nghttp2 session; handlers run on pool; responses posted back via channel + wake;
per-connection and global memory budgets; stream body streamed (B2/M3), not buffered.

### Major

**M1. Reset streams still dispatched (rapid-reset amplification at app layer).** `h2_on_stream_close` removes
only `streams` + outbound (`http/h2.cx:488-506`); entries already in `completed` still run handlers
(`http/h2.cx:915-929`, `947-1000`). HEADERS(END_STREAM)+RST pairs in one 8 KiB read → N handler runs, N
responses discarded. nghttp2's own rate limit (default) helps but app cost remains. Fix: drop `completed`
items whose stream closed (track closed set or `nghttp2_session_find_stream`), cap per-read batch, set
`nghttp2_option_set_stream_reset_rate_limit` explicitly + test with burst client.

**M2. No `Expect: 100-continue`.** No handling anywhere (grep: none in `stdlib/std/http/`). Lazy body design
(`http/parser.cx:3-6`) is exactly where it belongs. curl sends it for bodies > 1 KiB → waits 1 s per POST.
Fix: on first `read_body()` when request has `Expect: 100-continue` and nothing read yet, write
`HTTP/1.1 100 Continue\r\n\r\n`; never send if handler rejects first (RFC 9110 §10.1.1).

**M3. No streaming request bodies.** h1 buffers into `body_buf` (`http/parser.cx:283-302`, copy again
`716-721`), h2 (`http/h2.cx:421-457`), h3 (`http/h3.cx:504-516`); default cap 1 MiB (`http/types.cx:679`).
Uploads, proxies, gRPC streaming impossible. Fix: `RequestContext.body()` returning the B2 body trait;
`read_body()` stays as convenience with limit.

**M4. No `Date` header (RFC 9110 §6.6.1 MUST for origin with clock).** h1 writer (`http/message.cx:482-525`),
h2 (`http/h2.cx:767-807`), h3 (`http/h3.cx:690-751`). Fix: per-second cached IMF-fixdate shared by all
protocols (hyper/Go do same).

**M5. Route registration errors silently deferred.** `App.route` swallows `ConfigError` into
`deferred_errors` (`http/router.cx:883-900`); `serve*` never checks them (`http/router.cx:1767-1864`). Typo →
route missing → 404 in prod. Fix: `serve*` returns `fails ConfigError` and calls `validate_routes()` first,
or builder `App.build(): ValidApp fails ConfigError` that serve requires (type-state).

**M6. Decoded-path routing: `%2F` becomes a separator, `..` not normalized.** Path percent-decoded first
(`http/types.cx:566`), then split on `/` (`http/router.cx:175-197`, `1065`). `/files/a%2Fb` matches
`/files/{x}/{y}`; `/admin/../public` passes through un-normalized though doc says "normalized"
(`http/types.cx:489-490`); empty segments collapsed (`//admin` == `/admin`). Prefix-based policies / proxies
disagree with router → auth bypass class. Fix: split raw path, decode per segment (keep `%2F` inside
segment), reject or RFC 3986 §5.2.4-normalize dot segments, document behaviour; add tests.

**M7. h3 GOAWAY id wrong (RFC 9114 §5.2).** Sends `last_stream_id` = highest *processed* id
(`http/h3.cx:1181-1183`, `1320`, `221-230`); spec: id = first *unprocessed* (last + 4, or 0 if none). Client
retries the last processed request → duplicate non-idempotent POST. Fix: track `next_unprocessed`; test.

**M8. h2 graceful shutdown truncates in-flight responses.** After GOAWAY, first read timeout → flush once →
`break` even if `want_write` (`http/h2.cx:1181-1201`); flow-control-blocked DATA lost. Fix: two-phase GOAWAY
(2^31-1 then last id, like Go/hyper), loop until `want_write == 0 && no open streams` or drain deadline.

**M9. Trailers inconsistent / unsafe.** h3 appends trailer fields into request headers
(`http/h3.cx:438`, `489-490`) → handler can't tell trailer from header (RFC 9110 §6.5.1: don't merge unless
field allows). h1 trailers parsed then dropped (headers copied before body, `http/parser.cx:627-633`; callbacks
keep appending `198-231`). h2 trailers ignored (`http/h2.cx:301-320` only REQUEST category). Fix: separate
`Request.trailers` filled after body end, same on all protocols; response trailers in body trait.

**M10. Method model lossy.** `Method` lacks CONNECT/TRACE/QUERY; `.other` stringifies to `"OTHER"`
(`http/types.cx:45-94`) → `Allow` header lists `OTHER` (`http/router.cx:1150`), H3Client sends `:method OTHER`
(`http/h3.cx:1698-1705`). Controller `@Route.method` is a string parsed at register time
(`http/controller.cx:48-53`, `280-291`) → typo caught late, not by compiler. Fix: `Method` as validated token
(enum for known + interned token), `@Route { method: .get }` with enum field.

**M11. Pipeline is not composable.** Middleware = `Fn(&mut ctx): Response?` run only after route match
(`http/router.cx:1124-1178`) → no global 404/OPTIONS/CORS handling, cannot wrap handler (timing,
compression, panic→500, response rewrite); after-hooks get `&Response` read-only (`http/router.cx:493`).
`items` = string→string only (`http/router.cx:545,607-614`) → no typed principal/DB handle (axum
`Extension<T>`, ASP.NET `HttpContext.Features`). Fix: onion `Fn(&mut ctx, Next): Response` (tower/ASP.NET
style, static dispatch where possible), typed extension map keyed by type id, app state injection.

**M12. Controller binder silently ignores unsupported field types.** Type ladder covers i64/i32/u64/u32/bool/
String (+ some optionals) (`http/controller.cx:614-635`); `f64`, `u16`, `u8`, `u32?`, enums, UUID, custom
parse → field stays default, no error. Same for `@Header` non-String. Fix: `const for` else-branch emits a
compile-time error (reflection is compile-time, spec rule 11 OK); add `FromParam` interface for user types.

**M13. No h1/h2 client.** Only `H3Client` (`http/h3.cx:1601-2010`), blocking, single conn, no pooling. Go /
hyper-util / reqwest parity needs h1+h2+h3 client with pool, ALPN, timeouts, redirects policy, proxy,
decompression. curl is vendored (`third_party/vendor/curl`) but unused by std.

**M14. Errors swallowed, zero observability.** `nghttp2_submit_response2` rc discarded
(`http/h2.cx:820-826`, `856-862`); h3 `eng.write` results discarded (`http/h3.cx:891-902`); h1 write error →
silent return (`http/router.cx:1398-1403`); TLS accept errors dropped (`http/router.cx:1724`); parse errors
never reach after-hooks (`http/router.cx:1411-1415`). Fix: `ServerEvents` hook (conn open/close, protocol
error, handshake fail, timeout) + request span hook; counters.

**M15. Test + fuzz coverage far below std bar.** 5 integration tests embedded as strings in
`tests/test_compiler.py` (`50308`, `50946`, `51684`, `51888`, `52420`); `tests/fuzz/` has no HTTP/QPACK
target (`tests/fuzz/h1/` is symbolizer seeds, `tests/fuzz/fuzz_symbolize.cpp:12`). No h2spec, h3spec,
RFC 7541 Appendix C / RFC 9204 vectors, no split-read (1-byte) h1 tests, no slowloris/DoS tests.
Fix: R4 below.

**M16. Perf hotspots (measured nothing yet; code-evident).**
- Byte-at-a-time copy loops: `http/parser.cx:88-101` (every header/url/body byte), `507-526` (socket read
  → buffer), `452-471` (compaction), `115-174` (field/value copied twice), `592-598`, `627-633` (headers
  re-validated + re-allocated), `716-721` (body copied again); `http/h2.cx:122-140`, `446-451`, `537-543`,
  `576-581`; `http/message.cx:34-40`; `http/qpack.cx:5832-5838`. → memcpy / `extend_from_slice`.
- Allocation per request: 2 Strings per header (`http/types.cx:348`), String per path segment
  (`http/router.cx:183-190`), SipHash of path (`http/router.cx:395-408`), clones of route pattern + tags
  (`http/router.cx:1164-1165`), `PipelineOutcome` clones even with zero hooks (`http/router.cx:972-979`),
  404 builds JSON via writer (`http/router.cx:1135`).
- Linear header lookup (`http/types.cx:368-377`), linear h2 stream lookup (`http/h2.cx:170-179`).
- Syscalls: chunked = 3 `write_all` per chunk (`http/message.cx:562-567`); head + body separate writes
  (`http/message.cx:527-537`) → 2 TLS records per small response.
- Polling: 25 ms peek loop per idle h1 conn (`http/router.cx:1314-1349`), 25 ms read timeout per h2 conn
  (`http/router.cx:1706-1708`), 50 ms accept poll (`http/router.cx:1840`), h3 1 ms loop while any work in
  flight (`http/h3.cx:1335-1339`) — workers don't wake loop. 256 idle conns ≈ 10k wakeups/s.
- h3: one event-loop thread for all QUIC crypto + framing (`http/h3.cx:1312-1496`); worker queue unbounded
  (`http/h3.cx:1044-1051`).
- QPACK responses encoded without Huffman (`http/h3.cx:877`).

### Minor

- `Status.from_code` accepts any u16 → `HTTP/1.1 1000 Unknown` (`http/types.cx:113-115`); reason table
  partial (`http/types.cx:171-205`).
- `Uri.parse` tolerates `#` fragment in request-target (`http/types.cx:550-553`, RFC 9112 §3.2 forbids);
  absolute-form authority never compared with Host (`http/types.cx:517-541`).
- h1 header-byte accounting ignores `": "`/CRLF overhead (`http/parser.cx:211-227`) vs h3 +32
  (`http/qpack.cx:5938`) → limits mean different things per protocol.
- `max_requests_per_conn` reused as h2 `MAX_CONCURRENT_STREAMS` (`http/h2.cx:1078-1081`); h2 has no
  per-conn request cap.
- h2 forwards user `Content-Length` (`http/h2.cx:783-786`) while h1 strips it (`http/message.cx:494`) →
  mismatch can break h2 streams.
- `Response.body_bytes` fabricates zero-length slice via unsafe (`http/message.cx:451-453`).
- `Request.body_buf` / `body_loaded` public (`http/message.cx:104-106`) → callers bypass limits.
- Three serve families (`serve_listener`, `serve_one*`, `serve*`) + static `App.serve(&AtomicShared<App>)`
  (`http/router.cx:1599-1940`) → spec rule 11(f) "one obvious way" (`docs/Crux_Language_Spec.md:25`).
- Worker threads never retire; leaked if drain times out (`http/router.cx:1662-1736`, `1855-1862`).
- QPACK encoder/decoder stream bytes discarded unparsed (`http/h3.cx:1072-1091`): peer sending
  Set Dynamic Table Capacity > 0 should be `QPACK_ENCODER_STREAM_ERROR`.
- Duplicated helpers (decimal, lowercase, forbidden-header lists) across `message.cx`/`h2.cx`/`h3.cx`.
- No manual chapter: `docs/manual/28-net-crypto-compress.md` covers QUIC but not HTTP; only
  `docs/std-index.md:60-68` lists modules. Spec rule 9 (`docs/Crux_Language_Spec.md:23`): document limits
  explicitly (static QPACK, buffered bodies, no client).

## 6. Missing vs hyper / axum / Go net/http / ASP.NET Core

| Capability | hyper/axum | Go | ASP.NET | Crux |
| --- | --- | --- | --- | --- |
| h1/h2/h3 server | h1/h2 (+h3 via h3 crate) | h1/h2 (h3 x/net) | all | all three |
| Client (pool, ALPN, redirects) | hyper-util/reqwest | yes | HttpClient | h3 only, no pool |
| Async / event-driven IO | tokio | netpoller | Kestrel | threads + polling |
| Streaming bodies + backpressure | `Body` trait | io.Reader | PipeReader | buffered / spin |
| Trailers (gRPC) | yes | yes | yes | no |
| 100-continue | yes | yes | yes | no |
| Header / idle / handshake deadlines | yes | yes | yes | per-read only |
| h2c / Upgrade / WebSocket / Extended CONNECT | yes | yes | yes | no |
| SSE helper, static files + Range/ETag | tower-http | FileServer | yes | no |
| Compression middleware | tower-http | 3rd party | yes | no (std::compress exists) |
| Cookies, forms, multipart, CORS | yes | yes | yes | no |
| Onion middleware + typed state | tower | handler wrap | yes | no |
| Tracing / metrics hooks | tracing | httptrace | yes | no |
| mTLS peer cert in ctx, SNI multi-cert | rustls | yes | yes | not exposed |
| Fuzz + h2spec/h3spec | yes | yes | yes | none |

## 7. Roadmap (ordered by impact; time ignored)

**R1. Trust-boundary hardening phase (now).** B1 bounded h3 frame decoder + credit backpressure; B3
deadlines (header/idle/handshake/write/min-rate); M1 drop reset streams; M7 GOAWAY id; M8 two-phase GOAWAY
drain; per-conn + global memory budgets (body bytes in flight); `ServerLimits` split per protocol with docs.
Each mitigation = failing-first regression test (attack client in test). Security review per CLAUDE.md
(net protocol).

**R2. Body model redesign.** One pull-based `Body` interface (data / trailers / end / pending + waker) for
requests and responses on h1/h2/h3; remove `ChunkProducer` (B2); streaming request bodies (M3); 100-continue
(M2); trailers (M9); backpressure tied to TCP writability / h2 window / QUIC credit. Passes rule 11: explicit
allocation, no hidden runtime.

**R3. Event-driven core on `std::task`.** Per-connection state machines on `OsReactor`
(`stdlib/std/task/reactor.cx:1-30`) — needs reactor scale first (Windows 63-handle limit, IOCP pending) —
handler pool separate from IO threads; kill all polling (M16). Sync handler API kept (run on pool); async
handlers opt-in. Same core drives h3 with multi-thread sharding by connection id.

**R4. Conformance + fuzz program.** Fuzz targets: `Uri.parse`/`percent_decode`, `HttpReader` over random
split points, QPACK decode + Huffman, h3 frame parser, h2 glue (nghttp2 + callbacks). Vectors: RFC 7541
App. C + RFC 9204 examples, llhttp test corpus, h2spec in CI, h3spec / quic-interop-runner, differential
parse vs hyper (request-line, headers, chunked). Move HTTP tests out of `test_compiler.py` strings into
`tests/std_os/http/` files.

**R5. Zero-copy + perf parity.** Per-connection arena / refcounted `Bytes` buffers; headers as borrowed views
(`HeaderName` interned for common names, `HeaderMap` with hashed lookup); memcpy everywhere; vectored writes
(`write_vectored`) head+body; cached `Date`; route trie (matchit-style) with zero-alloc params; QPACK
Huffman for responses. Bench vs hyper + Go (wrk, h2load, h3load) recorded via phase_bench; target ≥ 0.9×
hyper RPS at p99 parity.

**R6. Module split for pay-for-what-you-use.** `std::http` = types + message + h1 codec (no json, no tls,
no nghttp2); `std::http::server` (h1), `std::http::h2` / `h3` opt-in; `Response.json` moves to
`controller` or a `std::http::json` adapter; TLS ALPN wiring in `std::http::tls`. Size gate: h1 hello server ≤
C twin (memory: pay-for-what-you-use).

**R7. Client.** `std::http::Client`: h1 + h2 (+ h3 via Alt-Svc), pool, ALPN, timeouts, redirect policy,
proxy, decompression, same `Request`/`Response`/`Body` types. Native on shared codecs (not curl) for
size + safety.

**R8. DX pass (spec rule 9 friendly DX).** `serve` validates routes (M5) or type-state builder; single
`Server.builder()` entry; plain handlers may be `fn(...): R fails E` (E: IntoHttpError) so `try` works; onion
middleware + typed extensions (M11); compile-time binder errors + `FromParam` (M12); `@Route { method: .get }`
(M10); `#[derive]`-like default for `Bindable`; manual chapter with Crux vs axum vs Go side-by-side.

**R9. Feature breadth.** WebSocket (RFC 6455 + RFC 8441/9220), SSE helper, static file server (Range, ETag,
If-None-Match, 206/304), compression middleware on `std::compress`, cookies, forms/multipart (bounded), CORS,
h2c + Upgrade, Extended CONNECT, mTLS peer info + SNI multi-cert, observability hooks (M14), QPACK dynamic
table (bounded, opt-in) once fuzzed.

## Implementation notes (fix/http-security, 2026-12-04)

Scope: B1, B2 and the correctness / security majors M1, M6, M7, M8, M9. Each fix has a regression program
under `tests/std_os/http/` (run by `tests/test_compiler.py`, exit code = bitmask of failed cases) that was
shown to fail on the pre-fix code.

- **B1 (h3 buffering).** Incremental request + control-stream frame decoders in `http/h3.cx`: limits are
  checked from the frame header before any payload is buffered. HEADERS > `max_headers_frame(max_header_bytes)`
  → 431; DATA past `max_body_bytes` → 413 at once + `STOP_SENDING`; unknown / GREASE frames skipped without
  buffering; control frames capped at 16 KiB (`H3_EXCESSIVE_LOAD`), SETTINGS ≤ 256 entries, id frames ≤ 8
  bytes; QPACK encoder / decoder streams discarded. Stream reads are bounded per pass, so QUIC credit
  (already returned per byte the app consumes in `Engine.read`) only reopens as the decoder consumes: no
  engine change needed. Client side caps response HEADERS and control frames the same way.
  Test: `h3_limits.cx` (`test_http3_frame_limits`).
- **B2 (streaming bodies).** `ChunkProducer` returns `ChunkPoll { ready, pending, done }` (smaller step than
  the full body trait; the trait + wakers stay in R-roadmap). h1 sleeps 1 ms on pending; h3 moves to the next
  stream instead of spinning; h2 returns `NGHTTP2_ERR_DEFERRED` and resumes deferred streams each loop pass
  (`nghttp2_session_resume_data`, binding hand-added in generator format + `bind.toml`); idle timeout skips
  connections with a deferred body. Pending h2 streams are re-polled per read-timeout tick (25 ms), not
  woken. Test: `stream_pending.cx` (`test_http_stream_pending_producer`).
- **M1 (reset streams dispatched).** `h2_on_stream_close` also drops queued `completed` requests of the
  closed stream. nghttp2's default reset rate limit left as is. Test: `h2_reset_drain.cx` case 1.
- **M8 (h2 shutdown truncation).** One drain rule: GOAWAY sent → `drain_deadline = now + read_timeout`;
  after it no idle cut, exits only on all streams done (nghttp2 wants neither read nor write), peer close, or
  deadline, checked every loop iteration (PING floods can't pin the thread). Each wait = transport read
  timeout set by caller (generic `S` can't be re-timed) → overshoot ≤ one poll slice. Pre-GOAWAY idle rule
  unchanged. Single-phase GOAWAY kept. Test: `h2_reset_drain.cx` cases 2-6 (`test_http2_reset_and_shutdown_drain`).
- **M7 (h3 GOAWAY id).** GOAWAY carries last + 4 (0 if none); after GOAWAY only streams ≥ that id are
  rejected; an idle drain waits until the GOAWAY left the send queue (the final close used to discard it).
  Client keeps the id: `H3Client.await_goaway`. Test: `h3_goaway.cx`.
- **M6 (decoded-path routing).** `Uri.path` = RFC 3986 §5.2.4-normalized path: split on raw `/`, decoded per
  segment except `%2F` / `%5C` / `%25` (kept escaped; `%5C` so no decoded `\` reaches Windows file mapping), empty + `.` segments dropped, `..` resolved without climbing
  above root (`%2E` counts). Router splits it and unescapes per segment, so params see `a/b` for `a%2Fb`.
  Test: `path_routing.cx`.
- **M9 (h3 trailers merged).** Request trailers validated, then dropped (as h1 / h2 do). A real
  `Request.trailers` API is left for the API redesign. Test: `h3_trailers.cx`.

Hot paths touched (no perf numbers taken; measure on `bench/http-compare`): h3 request read path (bounded
reads + incremental decoder), h2 DATA read callback (one poll per call), `Uri.parse` path normalization (one
segment list per request), router segment split (extra scan for `%`).

Deferred:
- B3 / B4, M16: architecture / perf, out of scope until benchmarks exist.
- M2, M3, M5, M10–M13: features / API redesign, not security fixes.
- M4 (`Date` header): wants the per-second cached date shared by all protocols, a hot-path change → do with
  the perf work.
- M14: observability hooks are a feature; the `submit_response2` rc is not reachable from a test without
  fault injection.
- M15: fuzz + conformance suites (R4).
- Minor list unchanged (e.g. h2 / h3 forwarding a user `Content-Length`).
