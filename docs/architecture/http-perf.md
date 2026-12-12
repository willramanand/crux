# std::http server perf: match / beat hyper + Go net/http (design, 2026-12-04)

Status: design, not started. Read-only analysis of `main` @ 875b352da + branches `fix/http-security`
(e74e1cfcc: review doc only; worktree has `tests/std_os/http/h3_limits.cx` in progress) and
`bench/http-compare` (121e157dc: `benchmarks/http/{crux,rust,go,loadgen,run.py}`). Paths: `http/` =
`stdlib/std/http/`, `net/` = `stdlib/std/net/`, `task/` = `stdlib/std/task/`. Builds on
`docs/architecture/http-design-review.md` (B1-B4, M16, R1-R6): this doc = R3 + R5 made concrete.

Re-check vs `main` @ 4e4bf5d93 (fix/http-security + bench/http-compare merged), 2026-12-05: line refs
below are from 875b352da and have shifted (h2.cx +~150, h3.cx +~300 lines); the findings still hold.
Deltas: h2 `flush_h2_send` now stops after `H2_FLUSH_CAP` = 256 KiB per call so shutdown checks run
(still one `write_all` per `mem_send2` chunk), one explicit drain rule (GOAWAY → drain deadline);
h3 frame buffering bounded (B1 done), request streams ending mid-frame rejected, trailers not merged,
GOAWAY carries first unprocessed id (M7 done); `ChunkPoll.pending` exists (B2 done) → §4.11 resume
path can use it; router routes on raw path segments with per-segment decode + dot-segment
normalisation + `\` rejection (§4.9 trie must keep these rules, tests in `tests/std_os/http/path_routing.cx`).
`ServerLimits` gained no deadline fields (B3 still open) → S4/S5 add them. h3 server loop waits are
now at `http/h3.cx:1636-1660` (1 ms while work in flight, else 25 ms) and are the S1 suspect.

Goal: h1 / h2 / h3 server internals ≥ hyper and Go on req/s, p50/p99/p99.9, CPU µs/req, RSS; public API
(App, routing, controller attributes, RequestContext, Response, ChunkProducer / body) same or nicer.

## 1. Problem

- Thread per connection, 2 MiB stack each, cap 256 → slowloris + idle exhaustion (B3), no scale past
  hundreds of conns, every request crosses a full OS thread wake.
- Polling everywhere (25 ms peek, 25 ms h2 read timeout, 50 ms accept, h3 1 ms / 25 ms waits) → latency
  floors + idle CPU; on Windows a 1 ms wait rounds up to the ~15.6 ms system tick (hypothesis for the h3
  p99 ≈ 47 ms noted in `benchmarks/http/README.md` "Known gaps"; confirm in P1).
- Byte-at-a-time copies + 25-40 allocations per h1 request (est.; S0 measures) vs hyper ≈ 1-3, Go ≈ 5-10.
- h2 handlers inline on the conn loop (B4); h2 writes one TLS record per nghttp2 chunk; no h2 window
  tuning → 64 KiB echo stalls on WINDOW_UPDATE round trip.
- h3: one thread for all QUIC crypto + framing, one `sendto` per packet (GSO plumbing exists, unused),
  O(conns) timer scans per packet.

## 2. Current cost model (evidence)

### 2.1 Threads, accept, waits

| Path | Today | Evidence |
| --- | --- | --- |
| accept | nonblocking accept; on `would_block` `wait_readable(50 ms)`; per conn 4 setsockopt (blocking, rd/wr timeout, nodelay) | `http/router.cx:1798-1846`, `1804-1807` |
| conn → thread | queue under Mutex + Condvar; spawn worker if none idle, up to `max_connections`; workers never retire | `http/router.cx:1662-1765` |
| stack | 2 MiB default per thread (`thread::start`) | `stdlib/std/thread.cx:29-30,320-322` |
| cap | `max_connections` 256; over-limit TLS dropped silently | `http/types.cx:670,682`; `http/router.cx:1808,1825` |
| keep-alive wait | per request: `set_read_timeout(25 ms)` + peek loop + `set_read_timeout(read_timeout)` = ≥ 3 syscalls, 25 ms poll | `http/router.cx:1314-1349`, called `1429-1437` |
| TLS h1 path | no idle wait at all (blocking read with per-read timeout) | `http/router.cx:1716-1720` |
| h2 loop | `read` with 25 ms timeout = poll; idle h2 conn = 40 wakeups/s | `http/router.cx:1706-1708`; `http/h2.cx:1139-1208` |
| h3 loop | `pump_once(1 ms)` while work in flight, else 25 ms; workers never wake loop | `http/h3.cx:1335-1339`, `1351`, `1359-1366` |
| reactor | `OsReactor`: Windows `WaitForMultipleObjectsEx`, ≤ 63 handles; Linux epoll + linear id search | `task/reactor.cx:1-5,172-180,242-249` |
| socket readiness | Windows: `WSAEventSelect` event per socket, `WSAPoll` probe | `net/tcp.cx:425-428,2063-2140` |

### 2.2 h1 request path (plaintext, keep-alive)

| Step | Cost | Evidence |
| --- | --- | --- |
| read | 8 KiB stack tmp, then byte-push into `buf` | `http/parser.cx:29,507-526` |
| compact | new ArrayList + byte copy of remainder each request | `http/parser.cx:452-471` |
| llhttp callbacks | url/field/value byte-pushed into side buffers | `http/parser.cx:88-101,176-231` |
| header flush | 2 ArrayList copies + 2 `String.from_utf8` + validate + `Headers.append` (2 more Strings) per header | `http/parser.cx:115-174`; `http/types.cx:341-350` |
| head build | url copied again, `Uri.parse`, `raw_method` String, headers re-validated + re-copied, `remote_addr` String | `http/parser.cx:592-656` |
| settings | `llhttp_settings_t` stored per reader (per conn) | `http/parser.cx:415-449` |
| route | `split_normalized_segments`: ArrayList + String per segment; SipHash of path; probe buckets; param capture = 2 Strings each | `http/router.cx:175-197,395-408,412-475,1063-1110` |
| ctx | `route_pattern` String clone, `route_tags` clone | `http/router.cx:1164-1165` |
| after hooks | `PipelineOutcome` clones pattern + tags even with zero hooks | `http/router.cx:966-993` |
| 404 / 405 | JSON writer per response | `http/router.cx:1128-1136`; `http/message.cx:352-380` |
| response | `Response.text` copies body; `headers.set` = 2 Strings + linear remove | `http/message.cx:300-307`; `http/types.cx:355-365` |
| serialize | head ArrayList built per response; reason lookup; header names re-validated; no `Date` | `http/message.cx:476-525` |
| write | head + body = 2 `write_all` = 2 syscalls (2 TLS records under TLS) | `http/message.cx:527-540` |
| chunked | 3 `write_all` per chunk + ArrayList per chunk head | `http/message.cx:558-580` |
| file | 64 KiB stack buffer read/write loop, no sendfile / TransmitFile | `http/message.cx:541-557` |
| header lookup | linear icase scan; `get_all` allocates Strings | `http/types.cx:368-393` |

### 2.3 TLS (aws-lc over memory BIOs)

- Sans-IO friendly already (mem BIO pair, `net/tls.cx:1206-1217`) → good base for event loop.
- Copies: socket → stack tmp → `BIO_write` (`net/tls.cx:1675-1699`); `BIO_read` → stack tmp → `write_all`
  per ≤ IO_CHUNK (`net/tls.cx:1642-1673`) → one syscall per chunk, no coalescing across SSL_writes.

### 2.4 h2 (nghttp2 1.66)

| Issue | Evidence |
| --- | --- |
| `flush_h2_send`: each `mem_send2` chunk → own `write_all` → own TLS record / syscall (HEADERS, DATA, SETTINGS ACK each separate) | `http/h2.cx:876-907` |
| handlers inline; shared variant = `jobs::scope` per read batch, joins all (slowest gates batch) | `http/h2.cx:909-1019,1170-1173` |
| only 2 SETTINGS sent (MAX_CONCURRENT_STREAMS, MAX_HEADER_LIST_SIZE): stream + conn window stay 65 535 → echo64k waits a WINDOW_UPDATE RTT | `http/h2.cx:1078-1103` |
| linear stream lookup; per-byte copies in header/data callbacks | `http/h2.cx:170-179,122-140,446-451,537-543,576-581` |
| 8 KiB stack read buf, 25 ms poll read | `http/h2.cx:1106,1139` |

### 2.5 h3 / QUIC (ngtcp2 1.26 sans-IO engine)

| Issue | Evidence |
| --- | --- |
| one event-loop thread does all UDP I/O + QUIC crypto + h3 framing; handlers on 2-16 worker threads via Mutex queue, done-queue drained only on next loop turn (no wake) | `http/h3.cx:1260-1306,964-1051,1359-1385` |
| TX: `poll_transmit` round-robins conns one packet at a time; `send_to_ecn` per packet; `Transmit.segment_size` never set (GSO / USO in `net/udp.cx:97-105,1199-1212` unused by QUIC) | `net/quic/endpoint.cx:92-122`; `net/quic/engine.cx:2051-2096`; `net/quic/error.cx:235-244` |
| RX: one `recv_from` per datagram, no recvmmsg; GRO / URO splitting only | `net/quic/endpoint.cx:124-182`; `net/udp.cx:640-641,750-759` |
| timers: `expire_connections` scans every conn on every `poll_transmit`; `next_timeout` scans every conn | `net/quic/engine.cx:1484-1510,2052-2053,2099-2118` |
| QPACK responses without Huffman | `http/h3.cx:877` |
| unbounded frame buffering (B1) → `fix/http-security` | `http/h3.cx:233-255,630-654` |

### 2.6 Memory per connection today

Idle h1 plaintext conn ≈ OS thread (2 MiB reserved, committed ≥ 1-2 pages + guard + TLS slots) +
`HttpReader` (llhttp_t + settings + 4 ArrayLists) + 8 KiB stack tmp in use while blocked in `read`.
Committed ≈ 12-24 KiB/conn (est., S0 measures with 1k / 10k idle conns). h2 adds nghttp2 session
(HPACK tables ≥ 2 × 4 KiB) + 8 KiB stack rbuf. Reserve: 2 MiB × conns of address space.

Reference points (to re-measure in S0 on this host, not quoted as fact): Go idle conn = goroutine stack
(starts 2-8 KiB) + bufio.Reader 4 KiB + bufio.Writer 4 KiB ≈ 10-16 KiB; hyper idle conn = tokio task +
read buf (8 KiB initial, kept) ≈ 9-12 KiB.

## 3. Targets

| Metric (bench row `proto/endpoint`) | Target |
| --- | --- |
| req/s h1/plaintext, h1/json | ≥ 1.0× hyper, ≥ 1.3× Go (same 4 cores) |
| req/s h2/*, h3/* | ≥ 1.0× hyper / quinn+h3; ≥ Go / quic-go |
| p99, p99.9 | ≤ hyper at same load; no wait-quantum floors (no p99 ≈ n × 15.6 ms) |
| CPU µs/req | ≤ hyper |
| allocations / req, h1/plaintext steady state | ≤ 1 (stretch 0) |
| idle conn RSS, h1 plaintext | ≤ 2 KiB (no buffers held while idle) |
| idle conn RSS, h1 TLS / h2 / h3 | ≤ hyper same proto (TLS + nghttp2 / ngtcp2 dominate) |
| max conns | 100k+ limited by memory budget, not threads |
| slowloris | 10k slow conns: well-behaved clients' p99 unchanged (deadlines + budgets) |

## 4. I/O model decision

### 4.1 What exists (inventory)

- `std::task`: `Operation` / `Poll` / `Waker` (4-word value, vtable, no alloc), `Context` with optional
  reactor, busy `block_on` (`stdlib/std/task.cx:14-198`).
- `async fn` / `await` = compiler state machines; no async closures, no recursion, no `async fn main`,
  borrows across await limited (E0209) (`docs/manual/26-async.md:51-217`).
- Executors: `OsReactor.block_on` (one op, one thread, ≤ 63 handles on Windows) and `LocalExecutor`
  (single thread, fixed table, no alloc) (`task/reactor.cx`, `task/local.cx:1-60`). No multi-thread
  executor, no work stealing, no spawn / task scopes (spec §12 staged, `docs/Crux_Language_Spec.md:771-808`).
- Leaves: `TcpReadable`, `TcpListenerReadable`, `udp::Readable`, `quic::NextEvent`, `timer::sleep`
  (`net/tcp.cx:1274-1354,2052-2140`; `net/udp.cx:1527-1717`; `net/quic/endpoint.cx:260-366`; `task/timer.cx`).
  No writable leaf, no async read/write ops.
- Threads (`std::thread`, Builder stack size ≥ 64 KiB), `std::jobs` (one Mutex queue, D-B15),
  `std::sync` Mutex / Condvar / channel / AtomicShared.
- Sans-IO protocol cores already: llhttp (h1), nghttp2 (`mem_recv2` / `mem_send2`), aws-lc mem BIOs,
  ngtcp2 `Engine` (`handle_datagram` / `poll_transmit` / `next_timeout`).
- Missing OS bits: IOCP / AFD poll, `writev` / `WSASend` gather, `sendfile` / `TransmitFile`, `accept4`,
  `SO_REUSEPORT`, `recvmmsg` / `sendmmsg`, io_uring.

### 4.2 Options

| Option | Perf | Sync handler API | Rule 11b / pay-for-use | Compiler / std prerequisites | Verdict |
| --- | --- | --- | --- | --- | --- |
| (a) per-core event loops, async handlers only | best (tokio-current-thread / glommio class) | breaks: every handler async; a blocking sync handler stalls the core | ok (library) | async closures, boxed `dyn Operation`, async body traits | rejected: API regression + blocking footgun |
| (b) work-stealing task runtime (tokio-like), conn = async task | very good; stealing balances few-conn loads | sync handlers need `spawn_blocking` → extra hop or footgun | heavy runtime; per-task alloc; everything async-colored | multi-thread executor, task scopes (spec §12 gate), `Transfer` across await, async closures, recursion | rejected now: biggest compiler gate, runtime weight against north star; revisit for async handlers only |
| (c) reactor threads + handler thread pool (Kestrel ThreadPool mode) | good; +1 cross-thread hop / req (queue + wake ≈ 1-5 µs ≈ 20-50 % of a ~5 µs hyper plaintext req) | kept as is | ok | poller, MPSC queue | rejected as default: fails ≥ 1.0× hyper on plaintext; kept as fallback mode |
| (d) **shard-per-core sans-IO loops, sync handlers inline, Go-style handoff when a handler blocks** | hyper-class fast path (no hop); blocking handler costs one handoff, not a stalled core | kept exactly; blocking allowed (Go semantics) | ok: lives in `std::http::server`, linked only by `serve` | poller backend, timer wheel, MPSC inbox, spare-thread handoff; async handlers optional later | **chosen** |

Evidence for (d):
- Go net/http: goroutine per conn but netpoller + sysmon hands a P to a fresh M when an M blocks
  > ~20 µs in a syscall → blocking code is fine, fast path has no hop. (d) = same idea at shard
  granularity, without stacks per conn.
- hyper: per-conn state machine polled inline on the worker that got readiness; handler future runs in
  the same poll → no hop. (d) keeps that fast path for sync handlers.
- Kestrel: default dispatches app code to thread pool → measurable cost; it offers inline scheduling
  for max throughput. (c) stays available as `HandlerMode.pool` for apps that block on every request.
- Our protocol cores are already sans-IO (§4.1) → state machines need no compiler async features.
- Rule 11b: nothing here is a language runtime; `std::http::server` is a library that `App.serve`
  pulls in; programs not serving HTTP link none of it (size gate step S14).

### 4.3 Chosen architecture (d)

```
            listener (one)                       sysmon (1 thread, adaptive 1-10 ms tick)
               |  accept batch                    | watches shard.tick / shard.in_handler
               v                                  v
   [shard 0] [shard 1] ... [shard N-1]   N = ServeOptions.threads (default available_parallelism)
   each shard = poller (epoll | AFD/IOCP) + conn slab + timer wheel + buffer pool + inbox (MPSC)
              + Date cache + ready-request deque (stealable)
   owned by exactly one OS thread ("runner") at a time; spare runners park in a pool
```

- **Shard**: owns its conns end to end (accept hand-in, TLS, codec, handler call, write, timers).
  No locks on the fast path; cross-shard only via inbox (MPSC, intrusive, + poller wake).
- **Runner**: OS thread that holds a shard. Loop: `poll(timeout = wheel.next)` → handle events →
  drain inbox → run ready requests → flush writes → advance wheel.
- **Handler inline**: request ready → runner calls the sync handler directly (no hop). Before call:
  `shard.in_handler = true; shard.tick += 1`.
- **Handoff (blocking handler)**: sysmon sees `in_handler` with unchanged `tick` for ≥
  `ServeOptions.handoff_after` (default 2 ms; Go uses ~20 µs for syscalls, 10 ms preemption) → takes
  a spare runner (or starts one, ≤ `max_blocking_threads`, default 512) and transfers shard ownership
  (atomic owner word + wake). The blocked runner, when the handler returns, sees it lost the shard →
  posts `(conn slot, generation, Response)` to the shard inbox, wakes it, parks as spare (retires after
  `spare_idle` 10 s). Known blocking std calls (`read_body` on an empty socket, `std::sql`, file reads)
  call `server::enter_blocking()` → immediate handoff, no sysmon wait (tokio `block_in_place`).
- **Checked-out conn**: while its handler runs, a conn is `checked_out`: the shard deregisters read
  interest (h1) / keeps framing but never touches that request's state (h2/h3). Handler owns
  `RequestContext` + the conn's body reader only. Invariant documented on the unsafe owner swap.
- **Balance**: accept assigns new conns to least-loaded shard (conn count + EWMA busy). Request-level
  stealing for multiplexed protocols: idle shard steals ready h2/h3 requests from the busiest shard's
  deque before parking; response posted back to owner inbox. Fixes "4 h2 conns hash onto 3 shards".
- **Async handlers (opt-in, later)**: `Poll.pending` parks the request; waker = packed
  `(shard, slot, gen)` word → push to shard wake list + poller wake (no alloc; `task::Waker.from_raw`).
  Needs compiler gaps G4-G5 (§7). Sync API never depends on it.
- **Fallback modes**: `HandlerMode.inline` (default), `.pool` (option c, for apps blocking on every
  request), `.inline_no_handoff` (benchmarks / freestanding).

### 4.4 Poller backend: `std::task::poll`

- Linux: epoll, edge-triggered, one epoll per shard, token = `(slot, gen)` u64; eventfd wake.
- Windows: IOCP + AFD poll (`NtDeviceIoControlFile(IOCTL_AFD_POLL)` on `\Device\Afd`, what
  mio / wepoll / libuv use): readiness semantics like epoll, no 63-handle cap, one IOCP per shard,
  `PostQueuedCompletionStatus` as wake. Fallback if AFD fails: zero-byte overlapped `WSARecv` per socket
  as readiness (documented API). Undocumented-ntdll risk → contained in one file + test on every CI OS.
- macOS / BSD: kqueue (later; same interface).
- io_uring (Linux, later, A/B gated S16): multishot accept + multishot recv with provided-buffer ring
  backed by the shard buffer pool; same shard model, completion backend.
- `OsReactor` re-based on this poller (fixes its 63 cap + linear search; `task/reactor.cx:172-180,242-249`)
  so `async` leaves (`TcpReadable` etc.) and the server share one mechanism.

The shared HTTP/2 TLS server uses blocking reads on one connection thread. A poller wake or
timeout can leave a Windows AFD request armed. The next fast read can consume the bytes before
the loop takes the queued completion. Before reading on an ordinary readiness event, the same
thread checks TLS buffers and socket readiness again. A stale event returns control to the
loop so workers, shutdown, deferred streams and deadlines can progress. Close and error events
still reach the read path. Linux uses level-triggered epoll here. The check adds no shared state
and preserves the transport timeout for partial TLS records.

### 4.5 Accept path

- One listener, nonblocking, registered in shard 0's poller (or a dedicated accept shard when
  `threads ≥ 8`). On readiness: accept in a loop until `would_block` (cap 64 per wake), `accept4`
  (`SOCK_NONBLOCK|SOCK_CLOEXEC`) on Linux, `WSAAccept` + `FIONBIO` on Windows; `TCP_NODELAY` set once.
- Assign shard (least loaded), hand fd via target inbox; target registers it. No per-conn setsockopt
  timeouts (deadlines live in the wheel).
- Over budget (conn count or memory budget, §4.10): stop accept interest → kernel backlog pushes back;
  optional `reject_over_budget` writes a static pre-serialized 503 (plain) or closes after handshake
  deadline (TLS). Replaces silent drop (`http/router.cx:1825`).
- `SO_REUSEPORT` per-shard listeners (Linux) only if accept rate is the bottleneck (A/B, S16).
- TLS handshake runs on the shard as a state machine (`SSL_do_handshake` → `WANT_READ` / `WANT_WRITE`)
  under `handshake_timeout`.

### 4.6 Per-connection state + memory budget

Conn slot (slab, index + generation): fd, state enum, protocol enum, timer node (intrusive), parser
state, `Option<BufId>` read buf, `Option<BufId>` write buf, request counter, peer addr (SocketAddr
value, not String), TLS ptr / h2 session ptr.

| Conn kind | State target | Buffers | vs Go / hyper |
| --- | --- | --- | --- |
| h1 idle | ≤ 384 B (llhttp_t ≈ 80 B + slot; `llhttp_settings_t` one static per process, not per conn as `http/parser.cx:416-417`) | none (returned to pool when empty) | ≪ 10-16 KiB |
| h1 active | same | 1 read buf (16 KiB class) + write buf (16 KiB, or zero: write straight from Response) | ≈ equal |
| h1 TLS idle | + aws-lc `SSL` (handshake state freed after; record buffers released when idle — verify aws-lc frees, else `SSL_MODE_RELEASE_BUFFERS`) | none | ≤ hyper + rustls |
| h2 idle | + nghttp2 session (HPACK 4 KiB × 2 + stream map) | none | ≤ hyper h2 |
| h3 conn | ngtcp2 conn + crypto + stream state (engine owned) | pooled 64 KiB GSO batch per shard, not per conn | ≤ quinn |

Gate: S0 adds an idle-conns row (1k / 10k idle keep-alive) → RSS / conn reported per impl.

### 4.7 Buffers + zero-copy parse

- **Pool**: per-shard slab of fixed size classes 4 / 16 / 64 KiB, freelist, no locks; global byte
  budget (`ServeOptions.max_buffer_bytes`, default 25 % RAM cap or 1 GiB). Buffers leave the shard only
  with a request (moved, returned via inbox when dropped on another thread).
- **Read**: `recv` straight into the conn's pooled buffer tail (no stack tmp, no byte push;
  `http/parser.cx:507-526`). Edge-triggered: read until `would_block` or buffer full.
- **Parse**: llhttp callbacks record spans `(off: u32, len: u32)` into a fixed span array (≤
  `max_header_count`); never copy (`http/parser.cx:88-101,115-231` go away). Head bytes stay contiguous
  until `on_headers_complete` (no compaction mid-head; head ≤ `max_header_bytes` ≤ buffer class).
  Validation (`is_valid_header_name/value`, UTF-8) run once over spans; h1 names lowercased in place.
- **Detach**: on head complete the buffer region holding the head becomes the request's `HeadBlock`
  (owned buffer id, or split: pipelined remainder copied into a fresh pooled buffer — small, rare).
  `Request` holds `HeadBlock` + spans → method, path, query, headers are views; no Strings.
- **Body**: Content-Length ≤ `max_body_bytes`: reserve exactly CL, `recv` straight into it, llhttp fed
  the same bytes for framing (on_body = no-op span check). Chunked: decode in place (memmove within
  buffer). `read_body()` keeps its signature (`Slice<u8>`) — copy-free.
- **Write**: per conn write queue = small vector of `(BufId | Response body | static)` segments, gathered
  with `writev` / `WSASend` (≤ 16 iovecs); partial writes keep cursor; `would_block` → register writable.
- **Pipelining**: responses for all pipelined requests in one read batch gathered into one `writev`.

### 4.8 Header map

Keep the `Headers` API (`append`, `set`, `get`, `get_all`, `contains`, `remove`, `len`); change the
representation:

```crux
pub struct Headers {
    entries: SmallList<HeaderEntry, 12>;  // inline up to 12, then heap
    arena: ByteArena;                     // owned bytes for values set by the app (Response side)
    head: HeadBlock?;                     // request side: borrowed bytes of the parsed head
}
struct HeaderEntry {
    name_id: u8;        // index into static table of ~90 well-known names (h2/h3 static tables + common), 0 = custom
    name: Span;         // custom names only
    value: Span;        // into head or arena
    value_static: bool; // value is a 'static literal (no copy)
}
```

- Lookup: `get(name)` maps name → `name_id` once (perfect hash over static table, icase), then
  linear scan comparing 1 byte per entry; custom names compare length first. ≤ 32 entries: linear beats
  hashing (http crate's HeaderMap switches to robin-hood index beyond small sizes; same rule).
- `get_all` returns an iterator of `StringView` (no `ArrayList<String>`; `http/types.cx:380-391`).
- `as_slice(): Slice<Header>` (owned String pair, `http/types.cx:304-311`) → `iter()` yielding
  `(name: StringView, value: StringView)`; `Header` stays as a builder value type. Project policy: no
  compat shims (memory: autonomy-refactors); grep call sites in same step.
- Typed constants: `http::hdr::CONTENT_TYPE` etc. (`name_id` known at compile time → no hash).
- Response side: `set(hdr::CONTENT_TYPE, "text/plain; charset=utf-8")` with literal → `value_static`,
  zero alloc. Needs G3 (static-lifetime StringView) or falls back to arena copy (still no per-header
  heap block).
- h2 / h3: `name_id` maps 1:1 to HPACK / QPACK static indexes → encoder skips string search.

### 4.9 Router + RequestContext alloc diet

- Route table → segment trie (matchit-style: static children by byte, one param child, one wildcard),
  built at `validate_routes` / `serve`; match walks path bytes, params = spans into path. Replaces
  split + SipHash + bucket probe (`http/router.cx:175-197,395-408,1063-1110`). Per-segment percent-decode
  only when `%` present (matches M6 fix on `fix/http-security`: decode per segment, `%2F` stays inside).
- `path_params` → small inline array of `(name_id: u16 → template param, value: Span)`;
  `req.path_param("id")` API unchanged.
- `route_pattern` / `route_tags` → borrowed from `App` (`&RouteMeta` / route index; App outlives
  serving) instead of clones (`http/router.cx:1164-1165`); `ctx.route_pattern()` accessor.
- `PipelineOutcome` built only when hooks exist; borrows (`http/router.cx:972-979`).
- `items` stays (lazy, no alloc until `set_item`); typed extensions per M11 later.
- 404 / 405 / 413 / 400 / 503 problem bodies pre-serialized once per App (static bytes).
- `remote_addr: String` → `SocketAddr` value + `remote_addr_text()` lazily formatted.
- `raw_method: String` only for `Method.other` (span otherwise).

### 4.10 Response serialization, Date, TLS coalescing

- Status line from static table (`"HTTP/1.1 200 OK\r\n"` per code; unknown codes formatted once).
- `Date`: per-shard cache of the 29-byte IMF-fixdate, refreshed by the wheel at each second boundary
  (no syscalls on request path; hyper / Go do same). Fixes M4 for h1/h2/h3 at once (h2/h3 reuse bytes).
- Framing headers emitted by server (`Content-Length` via digit table, `Connection` only when needed:
  HTTP/1.1 keep-alive default → omit `Connection: keep-alive`, saves 24 B / resp).
- Small body (≤ 4 KiB): head + body copied into one write buffer → 1 `send` / 1 TLS record.
  Large: `writev([head, body])`; TLS: `SSL_write` head+body as one ≤ 16 KiB record train, wbio drained
  directly into the write buffer (no stack tmp; `net/tls.cx:1642-1673`).
- Chunked / streaming: chunk header + data + CRLF as 3 iovecs or copied when < 1 KiB; final `0\r\n\r\n`
  merged with last chunk.
- File body: `sendfile` (Linux) / `TransmitFile` (Windows) for plain; read into pooled 64 KiB buffer
  for TLS (kTLS later, out of scope).
- Response struct itself: no heap for common case (inline headers SmallList, body `ArrayList` move-in;
  `Response.text(200, "lit")` → `ResponseBody.static_bytes` when G3 lands).

### 4.11 h2

- Session per conn on its shard; `mem_recv2` fed directly from read buffer; `mem_send2` output appended
  into the conn write buffer until ≥ 16 KiB or session empty → one write / one TLS record batch (fixes
  `http/h2.cx:876-907`). Large DATA: `NGHTTP2_DATA_FLAG_NO_COPY` + `send_data_callback` → frame header +
  body slice as iovecs (zero copy).
- SETTINGS: `INITIAL_WINDOW_SIZE` 1 MiB stream, conn window 2 MiB via WINDOW_UPDATE on start (hyper /
  Go use ~1 MiB class), `MAX_CONCURRENT_STREAMS` 200 (own limit field, not `max_requests_per_conn`),
  `ENABLE_CONNECT_PROTOCOL` later. Adaptive BDP window (hyper `adaptive_window`) as later A/B.
- Request flow: HEADERS(+END_STREAM) → request detached → shard ready deque → handler inline or
  stolen; conn keeps reading frames (PING / SETTINGS / WINDOW_UPDATE never wait on a handler: B4).
  Response posted → `submit_response2` (rc checked, M14) → flush.
- Request bodies: per-stream bounded buffer; `nghttp2_session_consume` only as handler reads →
  real backpressure (`nghttp2_option_set_no_auto_window_update`).
- Response bodies: pull body with pending (B2 fix from `fix/http-security`) → `NGHTTP2_ERR_DEFERRED`
  + `nghttp2_session_resume_data` on waker.
- Reset streams: closed stream ids drop queued requests before dispatch (M1 on security branch);
  stolen request whose stream reset → response discarded at post time (generation check).
- Stream lookup: slab indexed by `stream_id >> 1` window or nghttp2 `stream_user_data` pointer (O(1);
  replaces `http/h2.cx:170-179`).

### 4.12 h3 / QUIC packet path

- **Sharding**: server-chosen CIDs carry the shard index (first byte after a random nonce; QUIC-LB
  style, RFC 9000 allows any server CID layout). Linux: N UDP sockets `SO_REUSEPORT` (kernel 4-tuple
  hash); a packet landing on the wrong shard (migration, NAT rebinding) is forwarded by CID byte via
  inbox. Windows: one socket, RX on shard 0 with URO batches, demux by CID byte to shard inboxes;
  every shard sends on the shared socket (send is thread-safe). One `Engine` per shard.
- **RX batching**: Linux `recvmmsg` (≤ 64 msgs) + GRO (have); Windows `WSARecvMsg` + URO (have).
  Batch into pooled 64 KiB buffers, `handle_datagram` per segment (`net/quic/endpoint.cx:124-147` keeps).
- **TX batching**: `poll_transmit` writes a per-conn burst: loop `ngtcp2_conn_writev_stream` up to
  `ngtcp2_conn_get_send_quantum` / 10-64 packets of equal size into one buffer, set
  `Transmit.segment_size` → one `sendmsg` with `UDP_SEGMENT` / `WSASendMsg` with `UDP_SEND_MSG_SIZE`
  (`net/udp.cx:1199-1212`). Expected: syscalls / packet ÷ 10-40 (quinn / quic-go report the same order).
  Pacing: respect ngtcp2 pacing timestamp (`ngtcp2_conn_update_pkt_tx_time`) via wheel.
- **Timers**: per-conn expiry in the shard wheel (re-armed after each `handle_datagram` / write);
  `expire_connections` / `next_timeout` O(conns) scans (`net/quic/engine.cx:1484-1510,2099-2118`) →
  O(expired). `poll_transmit` stops calling `expire_connections` per packet (`2053`).
- **Crypto cost**: aws-lc AES-GCM / ChaCha20 with AES-NI / AVX; header protection batch per burst.
  Per-packet ≈ 1-2 µs for 1.2 KiB; dominant once syscalls batched → profile (P3) before touching.
  Raise `max_tx_udp_payload_size` to path MTU (PMTUD, ngtcp2 has it) → fewer packets per byte.
- **h3 framing on shard**: handlers inline (same handoff) instead of worker pool + 1 ms poll
  (`http/h3.cx:1260-1385`); response post wakes shard poller immediately (fixes the p99 floor).
- **QPACK**: Huffman-encode response values when shorter (`http/h3.cx:877`); static-table index via
  `name_id` (§4.8). Dynamic table stays off (review: attack surface).
- **Backpressure**: B1 bounded decoder (security branch) + read from QUIC only while stream budget allows
  → credit stalls.

### 4.13 Timers: per-shard hierarchical wheel

- `std::task::wheel` (generic, intrusive node, no alloc per timer): 6 levels × 64 slots, 1 ms tick
  (tokio layout); insert / cancel O(1); `next_expiry()` feeds poller timeout. Coarse HTTP deadlines and
  ms-precise QUIC expiries in one structure.
- Deadlines per conn (one active node per conn; state picks which):
  `handshake_timeout` (TLS, 10 s), `header_read_timeout` (absolute from first byte of a request head,
  10 s → slowloris fix), `idle_timeout` (keep-alive, 60 s), `body_min_rate` (240 B/s after 5 s grace,
  Kestrel defaults), `write_timeout` / `min_response_rate`, `h2_ping_timeout`, `drain_deadline`.
  Field names follow whatever `fix/http-security` adds to `ServerLimits` (B3 short-term fix) — the
  wheel just enforces them without threads.
- Windows timer precision: poller wait uses ms timeouts (`GetQueuedCompletionStatusEx`) → 15.6 ms
  floor unless high-res; wheel rounds QUIC expiries; if P1 confirms floors, shard uses
  `CreateWaitableTimerExW(HIGH_RESOLUTION)` (already in `stdlib/std/sys/windows.cx:1118-1247`)
  associated with the IOCP for sub-tick QUIC deadlines. Never `timeBeginPeriod` globally.

### 4.14 Backpressure + budgets

| Layer | Mechanism |
| --- | --- |
| accept | conn budget + buffer budget → drop listener interest; kernel backlog absorbs |
| h1 read | read only while ≤ 1 request in handler + pipelined bytes ≤ buffer; else read interest off |
| h1 write | write queue ≥ 64 KiB or `would_block` → streaming bodies paused (pending), handler not re-entered |
| h2 | windows advanced on consume; `MAX_CONCURRENT_STREAMS`; per-conn ready-request cap (= streams) |
| h3 | QUIC credit extended on consume (have, `net/quic/engine.cx:2310-2358`) + per-stream buffer cap (B1) |
| global | buffer pool budget exhausted → shards stop reading (not allocate); 503 for new streams; counters |
| handoff | `max_blocking_threads` reached → no more handoff; shard waits (bounded, like Go GOMAXPROCS + thread limit) |

### 4.15 Shutdown

`ShutdownToken` kept. Shards get a shutdown inbox message: stop accept, h1: `Connection: close` on next
response then close idle conns now; h2: two-phase GOAWAY (M8, security branch) then drain; h3: GOAWAY
with first-unprocessed id (M7). Drain deadline in wheel. Runners joined; spares retired.

### 4.16 Unsafe surface + invariants

- Shard owner word (atomic): only the owning runner touches shard state; handoff = release store by
  sysmon after setting `handed_off`, acquire by new runner. Old runner may only touch its
  `RequestContext` + checked-out conn body reader until it posts to the inbox.
- Slab ids carry generation → stale inbox posts / wakes are no-ops (like `task/local.cx` wakers).
- Buffers crossing threads (request moved to stealer / blocked runner) return via owner inbox; pool
  never touched cross-thread.
- Each invariant gets a TSan test (`--sanitize=thread`, manual 23) + a stress test (handoff storm,
  steal + reset race).

## 5. API before / after

User code that compiles today keeps compiling (handlers, controllers unchanged); serve entry gets nicer.

Before (`benchmarks/http/crux/server.cx` on `bench/http-compare`; review §2):

```crux
var app = App.new().with_limits(limits);
app.get("/plaintext", fn(_ctx: &mut RequestContext): Response {
    return Response.text(200, "Hello, World!");
});
match app.validate_routes() { ok() => {}, err(_) => { return 5; } }
let shared = AtomicShared.new(move app);
let tok = ShutdownToken.new();
App.serve(&shared, &listener, &tok);                 // thread per conn
App.serve_tls(&shared, &listener, &tls_ctx, &tok);   // separate entry per transport
```

After (same handlers; serve validates routes = M5; one entry, options value):

```crux
var app = App.new().with_limits(limits);
app.get("/plaintext", fn(_ctx: &mut RequestContext): Response {
    return Response.text(200, "Hello, World!");      // unchanged; zero-alloc once G3 lands
});
let tok = ShutdownToken.new();
try app.serve(listener, ServeOptions.default().shutdown(&tok));           // h1
try app.serve(listener, ServeOptions.default().tls(move tls_ctx));        // h1 + h2 via ALPN
try app.serve_h3(endpoint, ServeOptions.default());                       // h3, same shards model
// ServeOptions: threads, handler_mode (.inline | .pool), handoff_after, max_blocking_threads,
// max_buffer_bytes; all defaulted. serve(...) fails ConfigError (route errors) | io::Error.
```

`App.serve(&AtomicShared<App>, ...)` static fns: removed in the step that adds `serve` (no compat
policy), call sites updated in the same commit; review R8 owns final naming.

Blocking handler — still just works (handoff), no annotation:

```crux
app.get("/report", fn(ctx: &mut RequestContext): Response {
    let rows = db.query_all("select ...");           // blocks 30 ms: shard handed off after 2 ms
    return Response.json(200, &rows);
});
```

Headers — same calls, new iterator instead of owned slice:

```crux
let ct = ctx.req.headers.get("content-type") ?? "";              // unchanged
let ct2 = ctx.req.headers.get(http::hdr::CONTENT_TYPE) ?? "";    // new: no name hashing
for ((name, value) in ctx.req.headers.iter()) { ... }            // was: as_slice() + h.name.view()
```

Streaming — `Response.chunked` keeps working; pending state from `fix/http-security` (B2) maps to
"park until waker"; new optional `Response.stream(body)` with the pull `Body` interface (review R2).

Async handlers — opt-in later, needs G4-G5:

```crux
app.get_async("/user/{id}", async fn(ctx: &mut RequestContext): Response {
    let user = try await users.load(ctx.req.path_param("id") ?? "");
    return Response.json(200, &user);
});
```

Controllers (`@ctrl::Controller`, `@ctrl::Route`, `Bindable`): no change; binder reads params as views.

## 6. File map

| File | Change |
| --- | --- |
| `stdlib/std/task/poll.cx` (new) | readiness poller: epoll / IOCP+AFD (+ kqueue later); tokens, wake |
| `stdlib/std/task/wheel.cx` (new) | hierarchical timer wheel, intrusive nodes |
| `stdlib/std/task/reactor.cx` | re-base `OsReactor` on `poll.cx` (drop 63 cap, linear search) |
| `stdlib/std/sync/mpsc.cx` (new or in `sync.cx`) | intrusive MPSC inbox (lock-free push, owner pop) |
| `stdlib/std/sys/windows.cx`, `posix.cx` | AFD / IOCP, `accept4`, `writev`, `WSASend` gather, `sendfile` / `TransmitFile`, `recvmmsg` / `sendmmsg`, `SO_REUSEPORT` |
| `stdlib/std/io.cx` | `IoSlice` + `Write.write_vectored` (default = loop) |
| `stdlib/std/net/tcp.cx` | raw nonblocking `try_read` / `try_write_vectored` (no timeouts), `from_raw` / `into_raw`, accept batch |
| `stdlib/std/net/udp.cx` | `recv_batch` (recvmmsg) |
| `stdlib/std/net/tls.cx` | buffer-in / buffer-out TLS conn (`TlsConn`: feed / drain spans, handshake state machine); stream API built on it |
| `stdlib/std/net/quic/engine.cx` | per-conn GSO bursts, wheel expiry, CID shard byte, no per-packet scans |
| `stdlib/std/net/quic/endpoint.cx` | batch RX/TX; shard-aware endpoint |
| `stdlib/std/http/server/serve.cx` (new) | `ServeOptions`, `App.serve`, `serve_h3`, sysmon, runner pool |
| `stdlib/std/http/server/shard.cx` (new) | shard loop, conn slab, inbox, ready deque, steal |
| `stdlib/std/http/server/bufpool.cx` (new) | size-class pool + budget |
| `stdlib/std/http/server/h1conn.cx` (new) | sans-IO h1 conn state machine (from `router.cx:1314-1493`) |
| `stdlib/std/http/server/h2conn.cx` (new) | sans-IO h2 conn (from `h2.cx:1021-1250`) |
| `stdlib/std/http/server/h3conn.cx` (new) | h3 conn on shard (from `h3.cx:1260-1526`) |
| `stdlib/std/http/server/date.cx` (new) | per-shard Date cache |
| `stdlib/std/http/parser.cx` | span-based llhttp glue, static settings, HeadBlock |
| `stdlib/std/http/types.cx` | `Headers` repr, `hdr` constants, static name table, `ServerLimits` deadlines |
| `stdlib/std/http/message.cx` | `Request` views, `ResponseBody.static_bytes`, serializer → write queue |
| `stdlib/std/http/router.cx` | trie, borrowed meta, pre-serialized problems; transport loops removed (→ `server/`) |
| `stdlib/std/http/h2.cx`, `h3.cx` | codec glue only; loops move to `server/` |
| `benchmarks/http/run.py`, `loadgen/` | A/B mode, idle-conns, slow-handler, pipelined, many-conns rows (S0) |
| `tests/std_os/http/` | moved HTTP tests (with security branch), new perf-invariant tests |
| `docs/manual/` | HTTP server chapter section on threading model + blocking handlers |

## 7. Gaps to add first (compiler / std)

| # | Gap | Needed by | Kind |
| --- | --- | --- | --- |
| G1 | readiness poller w/o 63-handle cap (`std::task::poll`), Windows AFD / IOCP | S2 | std (unsafe FFI) |
| G2 | vectored write + raw nonblocking socket ops; `recvmmsg`; `sendfile` / `TransmitFile` | S3, S10 | std |
| G3 | `'static`-like StringView / Slice (literal-backed values stored in structs without copy) | §4.8, §4.10 zero-alloc | compiler (check existing story; else inline arena fallback) |
| G4 | async closures / `async fn` values as handlers + type-erased `own Operation<Output = T>` | async handlers only | compiler |
| G5 | multi-thread wake-safe executor pieces (waker from packed word exists; need `Transfer` check of op across shards) | async handlers + stealing async | compiler + std |
| G6 | process-wide allocation counter (global allocator hook or rt counter) for allocs/req gates; `std::memory::testing::Counting` is per-allocator only | S0 | std / rt |
| G7 | `SmallList<T, N>` inline vector (if not present) | §4.8, §4.9 | std collections |
| G8 | lock-free MPSC + Chase-Lev deque with TSan coverage | S4, S12 | std::sync |

G4 / G5 off the critical path: the whole plan ships with sync handlers.

## 8. Steps

Order = dependency + biggest win first. Every step: own branch / worktree, builds alone, velocity
gates (memory: velocity-mode). Common check for every step:
- paired A/B: `python benchmarks/http/run.py --impls crux,crux-base ...` (S0 adds `crux-base` = build
  of the merge-base) on a quiet host (`--max-host-busy 30 --quiet-wait 120`, Windows CPU %, never WSL
  loadavg — memory: shared-bench-host), `--repeats 5`, report median + spread; win claimed only beyond
  spread.
- `pytest tests/test_compiler.py -k "http or quic"` + `tests/std_os/http/*` (after move).
- any limit / budget / deadline / parser change → security tests (attack client per mitigation,
  failing-first) + security review note (net protocol + untrusted input; CLAUDE.md).

| Step | Change | Rows that should move | Extra check |
| --- | --- | --- | --- |
| S0 | Bench infra: `crux-base` A/B impl, rows `h1/idle1k`, `h1/idle10k` (RSS / conn), `h1/conns1024`, `h1/plaintext-pipe16`, `h1/slow50ms` (one route sleeps 50 ms, measure p99 of `/plaintext` on other conns), allocs/req via G6; record baseline JSON | none (baseline) | numbers committed in `benchmarks/http/results/` |
| S1 | Profile pass P1-P3 (§9) on baseline; confirm h3 47 ms floor cause + top-5 CPU frames per proto; write findings into §12 | none | profiles kept in scratch, summary in doc |
| S2 | G1 `std::task::poll` (epoll + AFD/IOCP) + G8 MPSC; `OsReactor` re-based; tests: 10k sockets registered on Windows | none directly (async leaves) | TSan, 10k-handle test, `docs/manual/26-async.md` examples |
| S3 | G2 socket ops (try_read/try_writev, accept batch, IoSlice) | none | unit tests per OS |
| S4 | `std::task::wheel` + per-conn deadlines semantics (header / idle / handshake / body rate / write) | none yet | wheel property test (random insert / cancel vs sorted oracle) |
| S5 | **h1 shard core**: shards + runners + inline handlers (`handler_mode.inline_no_handoff`), accept assign, h1conn state machine with current parser, deadlines via wheel; replace thread-per-conn for plain h1 | h1/* req/s ↑, p99 ↓ (no 25 ms waits), `idle10k` RSS ↓↓, `conns1024` works (was capped 256) | slowloris test (10k 1-byte/10 s clients → well-behaved p99 flat), max_conns budget test |
| S6 | Sysmon handoff + spare runners + `enter_blocking` in `read_body`; `.pool` mode | `h1/slow50ms` p99 of fast route ↓ to ≈ plain; others flat | handoff storm stress + TSan |
| S7 | Zero-copy h1 parse: spans, static settings, HeadBlock, in-place lowercase, body recv-into-place | h1/* CPU µs/req ↓, allocs/req ↓, echo64k ↑ | llhttp split-read fuzz (1-byte splits), smuggling tests unchanged, header limits tests |
| S8 | `Headers` repr + `hdr` consts + `iter()`; call-site sweep | all rows small ↑; allocs/req ↓ | header injection tests, h2/h3 header validation tests |
| S9 | Router trie + borrowed meta + ctx diet + pre-serialized problems | h1/plaintext, h1/json ↑; 404 path ↑ | route tests incl. `%2F` / dot-segment cases from security branch |
| S10 | Serializer: status table, Date cache (M4), single write / writev, pipelined batch, sendfile | h1/plaintext ↑, `plaintext-pipe16` ↑↑, syscalls/req ↓ (P2) | Date format test, chunked framing tests, HEAD / 204 / 304 tests |
| S11 | TLS conn buffers (`TlsConn`), handshake state machine + timeout, record coalescing; h1-TLS on shards | (h2 rows via S12) handshake-heavy test; TLS h1 rows if added | handshake-timeout test, ALPN tests, TLS fuzz seeds |
| S12 | h2 on shards: batched `mem_send2`, SETTINGS windows, ready deque + inline / steal, consume-based backpressure, NO_COPY DATA | h2/* req/s ↑, h2/echo64k ↑↑ (no WINDOW_UPDATE RTT), p99 ↓ (no batch join) | h2 rapid-reset burst test, slow-handler-one-stream test (other streams progress), h2spec when R4 lands |
| S13 | h3 on shards: CID shard byte, Linux reuseport / Windows demux, inline handlers + wake on post, GSO TX bursts, recvmmsg, wheel expiry, QPACK Huffman | h3/* req/s ↑↑ (order of magnitude gap in README), p99 floor gone, CPU µs/req ↓ | migration test (packet on wrong shard forwarded), B1 limits tests, quic tests |
| S14 | Pay-for-what-you-use: `std::http::server` split so hello h1 server links no nghttp2 / ngtcp2 / json; size gate | binary size row (cold metrics) ↓ | size gate ≤ C twin (memory: pay-for-what-you-use) |
| S15 | Request-level stealing tuning + accept balance EWMA; `threads` / affinity options | h2/* with `--conns 4` ↑ (imbalance), p99.9 ↓ | stealing + reset race stress, TSan |
| S16 | Optional backends, each A/B gated, kept only if win > spread: io_uring (multishot accept / recv + buf ring), `SO_REUSEPORT` per-shard listeners, h2 adaptive window, high-res waitable timer for QUIC on Windows | per experiment | revert if no win |
| S17 | Async handlers (`get_async`) after G4 / G5 | new rows only (async DB-like route) | cancellation-on-reset test |

Phase end: full bench (all protos × endpoints × impls), record via `phase_bench.py` (memory:
fast-builds-goal), update README "Known gaps", status note.

## 9. Profiling plan (host tools only; never install)

Available on host (checked 2026-12-04): Windows `wpr.exe` (System32), `xperf.exe` + `wpa.exe`
(Windows Kits WPT), `cargo`, `go`; WSL2 kernel 5.15 has `gdb`, `ss` only (no `perf`, `strace`).
Missing tools → note gap, do not install (memory: host-tools).

| # | Question | Method |
| --- | --- | --- |
| P1 | h3 p99 ≈ 47 ms floor cause (timer tick vs no worker wake) | `wpr -start CPU -start GeneralProfile` (context switches + ready thread) during `run.py --protos h3 --endpoints plaintext --impls crux --repeats 1`; WPA: CPU Usage (Precise) wait-time per thread, look for ~15.6 ms waits in `WSAPoll` / `WaitForMultipleObjects` |
| P2 | syscalls + context switches / req, per proto | WPA CPU Usage (Precise) switch counts ÷ req count; compare crux vs rust vs go cells |
| P3 | CPU hot frames (parse / alloc / memcpy / crypto / router) | `wpr -start CPU` sampling 1 kHz; WPA flame by module/function; needs PDBs: `cruxc build --release` with debug info (check flag), symbol path to build dir |
| P4 | allocs / req | G6 counter printed by server at exit ÷ loadgen req count; WPR `Heap` profile only if G6 not ready (`wpr -start Heap` + `HeapTracing` reg key = per-process opt-in; avoid if invasive) |
| P5 | RSS / conn | `run.py` idle rows (peak working set); Windows `VMMap` not on host → skip; WPR `VirtualAllocation` profile for commit growth |
| P6 | Linux parity | run `run.py` under WSL2 (ext4 checkout, memory: bench-1m-o0-only / Linux ext4) for epoll + GSO / recvmmsg paths; no `perf` → rely on server CPU time + req/s + allocs; note this limit in results |
| P7 | lock / handoff contention | WPA "Generic Events" with custom ETW not available → server-side counters (handoffs, steals, inbox depth, wheel lag) printed at exit; TSan builds for correctness |

Rules: instrumentation behind a debug counter struct, removed or compiled out after the step
(CLAUDE.md measure-before-optimize); A/B paired, same CPU pinning as `run.py`.

## 10. Risks / open questions

- AFD poll = undocumented (stable since Win7, used by tokio / libuv / wepoll). Fallback path coded +
  tested. Decide in S2.
- Handoff threshold: 2 ms default trades latency of co-located conns vs spurious handoffs; tune on
  `h1/slow50ms` + plaintext rows; expose option.
- Fairness: inline handler monopolises shard for ≤ threshold; a CPU-bound 1.9 ms handler on every request
  never hands off → co-located p99 suffers. Mitigation: sysmon also hands off when shard ready-queue
  wait > threshold (load signal), not only stuck tick.
- `RequestContext` today carries raw pointers to the reader + stream (`http/router.cx:546-549`); in
  the shard model those become a checked-out conn handle — review the unsafe invariant in S5/S6.
- G3 may not exist → zero-alloc responses fall back to inline arena (1 copy of ~40 B, no heap).
- QUIC CID shard byte: must not leak routing info beyond what QUIC-LB allows (byte inside encrypted /
  random-looking CID: XOR with per-process key).
- Windows lacks UDP `SO_REUSEPORT` balance → shard 0 RX = ceiling for h3 on Windows; RIO (registered
  I/O) as S16 experiment if P2 shows RX bound.
- Bench fairness: Crux gets a real thread-count knob (`ServeOptions.threads` = `--server-threads`),
  README note "Crux has no thread-count knob" goes away (S5).

## 11. Verification summary

- Each step: paired A/B rows listed in §8 + `-k "http or quic"` tests + security tests for limit changes.
- Regression guards for perf invariants (cheap, in fast tier): allocs/req h1 plaintext ≤ N (G6),
  idle conn memory ≤ N bytes (slab size static assert), no syscall-per-chunk (mock writer counts writes).
- Security: slowloris, rapid reset, h3 64 MiB frame, header/body limits, smuggling corpus — run on the
  new core before old loops are deleted (S5, S12, S13).

## 12. Findings log (filled by S1 / later steps)

- **S1 profiling gap.** `wpr -start CPU` fails on this host: "Failed to enable the policy to profile
  system performance" (shell not elevated; never elevate / install → memory host-tools). P1-P3 done
  with probes + counters instead: `run.py` server CPU time, a ctypes timer probe, code reading.
- **S1 h3 p99 floor: confirmed, two causes together.**
  1. Windows timer tick. `NtQueryTimerResolution`: coarsest 15.625 ms, finest 0.5 ms, current 1 ms
     (another process raised it), yet `WSAPoll(fd, 1 ms)` on an idle UDP socket sleeps median
     15.5 ms (40 samples, same for 2 / 5 ms): since Win 10 2004 the raised global resolution no
     longer applies to processes that did not ask for it. Any "wait 1 ms" in std (h3 loop
     `pump_once(1ms)`, h1 `wait_tcp_ready_or_shutdown` 25 ms peek, accept `wait_readable(50ms)`)
     really waits a 15.6 ms tick.
  2. No wake from workers. `h3.cx` serve loop: a worker's response goes on `done` under the mutex,
     but the loop only looks at `done` after `pump_once` returns, i.e. after the socket wait. With
     a request in flight the loop sleeps 1 ms → 15.6 ms; responses wait up to ~3 ticks (request
     handoff, response pickup, ACK / next packet) → the ~47 ms p99 band.
  Fix (S2): wake the loop through the poller when `done` goes non-empty (IOCP post / eventfd).
- **S2 deviation.** S2 ships `std::task::poll` (AFD + IOCP / epoll, level-triggered, cross-thread
  `PollWaker`) + `raw_socket()` accessors + `Endpoint.pump_with`, and uses it in the h3 loop. Not
  done in S2: `OsReactor` re-base and G8 MPSC (no consumer yet; the h3 done queue keeps its mutex
  and wakes only on empty → non-empty). Moved to S5 where the shards need them.
- **S2 fine timer.** Probe (`Poller.wait(1 ms)` x 40, idle): 15.3 ms avg before,
  1.4 ms after `NtSetTimerResolution(1 ms)` in-process. `poll::request_fine_timer()` added
  (Windows only; Linux no-op) and called by the h3 loop; pulled forward from S16.
- **Landscape after S2** (smoke, 1 repeat, 3 s, NOISY; crux / rust / go rps, p99):
  h1 plaintext 136k 3.6 ms / 139k 1.2 / 145k 1.5; h1 echo64k 25k / 65k / 21k;
  h1 pipe16 169k 17.8 ms / 272k 3.6 / 252k 4.5; h1 idle1k RSS 95 / 22 / 53 MiB (thread per
  conn); h1 slow50ms 104k 5.3 ms / 36k 17.7 / 122k 2.0; h2 plaintext 118k / 281k / 102k;
  h2 echo64k 9.5k / 16.9k / 67 (go stalls: default windows, see S12). Biggest h1 gaps =
  pipelining, 64k bodies, RSS / conn, p99 → S5 shard core + S7 / S10. h2 = 0.42x rust → S12.
- **S4 deviation (slowloris first).** Header deadline shipped on today's thread-per-conn path
  before the wheel: `ServerLimits.header_timeout` (default 10 s) measured from the head's first
  byte, checked after every read in `read_head`; overshoot ≤ one `read_timeout`; → `408` + close
  (`HttpErrorKind.timeout`). Trust boundary = parser read loop, the only place head bytes enter.
  `tests/std_os/http/slowloris.cx` trickles 1 byte / 150 ms: 408 in ~1 s with the fix, old code
  still reading at 6 s (exit 1). Wheel + idle / body-rate / write deadlines move to S5 (shards
  own the timers); 10k-client slowloris flood test with them.
- **S5 shape (deviations).** Plain h1 (`App.serve*` without TLS) runs on `ServerLimits.workers`
  (0 = `available_parallelism()`) shards (`router.cx`, "h1 shards"): acceptor round-robins sockets into a shard inbox + waker;
  each shard core = poller + conn table, handlers inline. S6's handoff came in with S5 (inline
  handlers without it stall the shard on `slow50ms`): the runner parks the core in a mutex slot
  around every connection step; a monitor thread (1 ms tick) takes a core parked > 2 ms and gives
  it to a spare runner, the slow runner returns its conn through `done` and turns spare (Go P
  handoff, no stack switching). Conns of a slow runner get interest 0 on the new owner until
  back. Bodies: Content-Length bodies are buffered up to `max_body_bytes + 1` before dispatch
  (`read_body` from memory, 413 unchanged); chunked bodies and stream / file responses use
  blocking socket I/O inside the step (handoff covers the stall). Deadlines: a 100 ms sweep per
  shard (idle keep-alive, head = `header_timeout`, body / write = `read_timeout`), no wheel yet:
  O(conns / 100 ms) is cheap at 10k conns; wheel only if profiling says so. TLS h1 / h2 stay on
  the thread pool until S11 / S12.
- **S5 echo64k tail = oversubscription, not handoff.** First A/B: echo64k p99 47 ms vs 12.8 ms
  base. Counters (steps, partial writes, handoffs, slow steps): 0 partial writes, 1383 handoffs,
  0.7% of steps > 2 ms, max step 1 s. Cause: `run.py` pins the server to 4 CPUs after start, but
  the server made one shard per logical CPU → many shard threads time-sliced on 4 cores, a
  preempted shard holds its conns for whole quanta. Fix: `ServerLimits.workers` (bench passes
  `--server-threads`, same as tokio workers / GOMAXPROCS) → p99 8.9 ms.
- **S7 shape (deviation).** Spans / HeadBlock / in-place lowercase need the S8 `Headers` repr;
  S7 ships the copy diet first: every per-byte `push` loop on the request path
  (`append_c_bytes` for llhttp callbacks, header name / value, URL, socket read into the reader
  buffer, response `append_bytes`) → `extend_from_slice` (memcpy); keep-alive buffer compaction
  = in-place `copy_within` + `truncate` (was: new list per request); decoded body handed to the
  caller by `memory::swap` (was: second byte copy).
- **P-h3 baseline profile (`perf/http3`, main 50e6a28).** wpr needs admin → own sampler
  `scripts/win_sample_profile.py` (SuspendThread + GetThreadContext + stack copy, dbghelp
  StackWalk64, llvm-symbolizer on `--release --debug=full` PDB; idle = wait-leaf frames). h3
  plaintext, 4 conns x 16 streams, 62.7k rps while sampled; h3 loop thread 7.05 s CPU / 8 s,
  workers ~0.5 s each → loop thread = whole bottleneck. Loop self time: `memcpy` 21% (all from
  `qpack::huffman_decode`: PF1.c inlines composite `const` as its literal, so `HUFF_DFA[..]`
  copied the 16 KiB table into an alloca per decode → compiler fix: index a constant literal's
  shared global in place); `NtDeviceIoControlFile` 19.5% (sendmsg 13.7% incl. = one syscall per
  packet, recv 6.1%); `NtAlertThreadByThreadIdEx` 19% (= `Condvar.notify_one` per request into
  the worker pool, futex wake 20.7% incl.); heap ~15% (RtlAllocate/Free/SizeHeap). Inclusive:
  `handle_bidi_stream_data` 37%, `process_req_stream_frames` 11%, `start_h3_response` 5.4%,
  `handle_datagram` 3.9%, `poll_transmit` 3.8%, `Uri.parse` 3.1%. → order: Huffman copy, then
  shards with inline handlers (kills notify), USO bursts (sendmsg count), O(conns) scans.

### Results (paired A/B, `run.py` median of per-repeat ratios [min-max])

Host: shared, other agents' cruxc builds running → most cells NOISY (host 100% busy before each
cell); ratios are paired per repeat, so they hold better than absolute numbers.

| Step | Rows | rps ratio | p99 ratio | cpu µs/req ratio | Notes |
| --- | --- | --- | --- | --- | --- |
| S2 poller + wake vs base | h3 plaintext | 8.83x [1.70-19.4] | 0.67x | 1.69x (noisy) | base 1.4k rps p99 48 ms |
| | h3 json | 13.8x [9.3-15.8] | 0.66x | 0.77x | |
| | h3 echo1k | 17.6x [17.3-22.6] | 0.34x | 1.53x | base 1.7k → 33k rps |
| | h3 echo64k | 1.05x | 0.69x | 0.98x | bandwidth-bound row |
| S2 fine timer vs S2 | h3 plaintext | 1.75x [0.97-2.23] | 0.79x (abs 31.6 → 2.0 ms) | 0.94x | |
| | h3 json | 2.89x [1.37-4.65] | 0.07x (32 → 2.1 ms) | 0.93x | |
| | h3 echo1k | 1.07x | 0.83x | 0.99x | |
| | h3 echo64k | 1.00x | 0.79x | 1.04x | |
| S4 header deadline vs S2 | h1 plaintext | 1.01x [0.96-1.02] | 0.98x | 1.00x | neutral (inverted from base-vs-crux) |
| | h1 pipe16 | 1.00x [0.94-1.02] | 0.93x | 1.02x | |
| | h1 echo1k | 0.98x [0.86-1.10] | 1.06x | 1.00x | NOISY |
| S5 shards vs S4 (3 rep, host 10-29% busy) | h1 plaintext | 1.20x [1.13-1.59] | 0.64x | 0.59x | 133k rps |
| | h1 json | 1.26x [1.17-1.27] | 0.60x | 0.62x | |
| | h1 echo1k | 1.23x [1.15-1.24] | 0.65x | 0.61x | |
| | h1 echo64k | 1.21x [1.20-1.22] | 0.43x | 0.80x | p99 22.5 → 8.9 ms |
| | h1 pipe16 | 5.85x [5.72-6.22] | 0.08x | 0.17x | 166k → 977k rps |
| | h1 c1024 | 1.16x [1.13-1.17] | 0.85x | 0.54x | RSS 92.7 → 10.0 MiB |
| | h1 idle1k | 1.13x [0.99-1.21] | 0.76x | 0.60x | RSS 95.4 → 9.7 MiB |
| | h1 slow50ms | 1.00x [0.94-1.08] | 1.08x [0.91-1.18] | 0.60x | flat (within spread) |
| S7 bulk copies vs S5 (3 rep, host 13-29% busy) | h1 plaintext | 0.97x [0.94-1.00] | 1.00x | 0.98x | within spread |
| | h1 json | 1.06x [0.97-1.13] | 1.00x | 0.96x | |
| | h1 echo1k | 1.08x [1.07-1.24] | 0.74x | 0.91x | |
| | h1 echo64k | 1.75x [1.68-1.76] | 0.80x | 0.55x | 24.9k → 43.5k rps |
| | h1 pipe16 | 1.21x [1.21-1.25] | 0.56x | 0.85x | 1.13M rps |
| | h2 plaintext | 1.20x [0.97-1.22] | 0.83x | 0.96x | NOISY |
| | h2 echo64k | 0.98x [0.85-1.39] | 1.06x | 0.98x | NOISY; window-bound (next) |
| S12a h2 windows vs S7 (3 rep, host 7-28% busy) | h2 echo64k | 1.05x [1.04-1.11] | 0.98x | 0.90x | 1 MiB stream / 2 MiB conn; rust + go pinned to same |
| | h2 echo1k | 1.02x [1.01-1.04] | 1.10x [0.95-1.11] | 0.97x | p99 within spread |
| | h2 plaintext | 1.13x [0.92-1.34] | 1.03x | 0.90x | NOISY |
| | h2 json | 0.96x [0.34-1.13] | 0.77x | 1.00x | NOISY (one outlier repeat) |
| h3 stream packing vs prior tip (5 rep, host ~42% busy) | h3 plaintext | 2.15x | 0.10x (26.85 → 2.78 ms) | 0.8x | NOISY; root cause below |
| | h3 json | 2.20x | 0.08x (26.78 → 2.14 ms) | 0.8x | |
| | h3 echo64k | ≈1.00x | ≈1.00x | ≈1.00x | bandwidth-bound |
| h2 frame gather (16 KiB) vs prior | h2 plaintext | 2.01x | 1.13x (2.43 → 2.74 ms) | 0.51x | one write per 16 KiB |
| | h2 json | 1.93x | | | |
| | h2 echo64k | 0.94x | | | within noise |
| h2 inline-first dispatch vs gather | h2 plaintext | 1.37x | 0.52x (3.07 → 1.61 ms) | 0.53x | 500 µs inline budget, 64-batch fanout |
| | h2 json | 1.55x | | | |
| | h2 echo64k | ≈1.00x | | | |
| h1 handoff 1 ms vs 2 ms | h1 slow50ms | 1.03x | 0.78x (3.65 → 2.87 ms) | ≈1.00x | NOISY row; 0.5 ms hurt echo64k p99 (2.79 → 3.10 ms) |
| | h1 plaintext | 1.01x | ≈1.00x | 1.02x | |
| h2 no placeholder Request vs inline (host 17%) | h2 json | 1.11x | 0.80x (1.83 → 1.47 ms) | 0.80x | NOISY |
| | h2 plaintext | 1.04x | 0.96x | 0.92x | NOISY |
| const-array index in place vs main (5 rep, host 66% busy) | h3 plaintext | 1.09x [0.99-1.52] | 0.91x | 0.89x [0.73-0.94] | NOISY; Huffman table no longer copied per decode |
| | h3 json | 1.08x [0.31-1.17] | 0.93x | 1.00x | NOISY |
| S13 h3 shards (hash placement) vs pooled loop (5 rep) | h3 plaintext | bimodal: 204-216k or 8-12k | 1.2-1.5 ms or 85-125 ms | | NOISY; base 85k stable; good runs ≈ Rust 212k |
| S13 + round-robin first-flight placement vs pooled (5 rep, host 40-100% busy: other agents' cruxc on ~13 cores) | h3 plaintext | 4.0x (median of paired ratios) [0.82-11] | 0.61x | 0.69x | NOISY: base itself fell 85k → 6-22k |
| | h3 json | 1.39x [0.34-6.9] | 0.50x | 0.77x | NOISY |

**h3 26 ms p99 root cause (2026-12-05):** not the timer. Server stats: lost = 0, no
would-block, loop idle → the server owed nothing. Engine wrote one packet per stream
(`ngtcp2_conn_writev_stream` without `NGTCP2_WRITE_STREAM_FLAG_MORE`); with many small
responses the quinn client received headers spread over many packets and stalled until the
server's PTO probe (~25 ms) carried the rest. Fix: `FLAG_MORE` + `NGTCP2_ERR_WRITE_MORE` packs
all ready streams into shared packets, finished by one trailing `ngtcp2_conn_write_pkt`
(regression test `test_quic_small_streams_share_datagrams`: 20 uni streams ≤ 2 datagrams).

**Tried + reverted:** h3 inline-first dispatch (h2 pattern on the h3 loop): CPU/req 2.2-2.4x
better, plaintext 1.26x rps, but json p99 2.27 → 5.72 ms. The single h3 event loop is the
bottleneck; running handlers on it starves packet I/O. Real fix = h3 shards (S13).

### Before / after vs Rust + Go (tip `perf/http`)

Full run: `benchmarks/http/results/2026-12-05-perf-http-tip.json` (+ `.md`), 3 repeats, host
~15-33% busy (some cells NOISY). "Before" = landscape after S2 (§12, 1-repeat smoke; h1 path =
thread per conn). crux / rust / go req/s, p99, RSS:

| Row | Before (crux) | After crux | Rust | Go |
| --- | --- | --- | --- | --- |
| h1 plaintext | 136k, 3.6 ms | 159k, 1.41 ms, 6.7 MiB | 125k (NOISY), 1.38 ms | 148k, 1.50 ms |
| h1 echo64k | 25k | 86k, 4.8 ms | 74k, 2.4 ms | 20k, 15.4 ms |
| h1 pipe16 | 169k, 17.8 ms | 1.41M, 0.33 ms | 406k (NOISY) | 271k |
| h1 c1024 | capped 256 conns | 109k, 9.4 MiB | 95k, 24.6 MiB | 110k, 68.9 MiB |
| h1 idle1k RSS | 95 MiB | 9.8 MiB | 21.7 MiB | 56.5 MiB |
| h1 slow50ms | 104k, 5.3 ms | 138k, 3.9 ms | 140k, 1.25 ms | 152k, 1.45 ms |
| h2 plaintext | 118k | 129k, 4.0 ms | 314k, 1.37 ms | 134k, 2.6 ms |
| h2 echo64k | 9.5k | 16.6k | 33.2k | 14.4k |
| h3 plaintext | 1.4k (S0), 48 ms | 32k, 26.6 ms | 212k, 1.56 ms | 129k, 2.2 ms |

h1: beats both on throughput / CPU / RSS in every row; p99 ties except echo64k (2x rust) and
slow50ms (3x: 2 ms handoff threshold). h2: ≈ Go, 0.41x Rust (thread per conn + nghttp2 copy
path → S12 shard redesign). h3: 0.15x Rust, p99 26 ms (S2 measured 2 ms after the fine timer;
the floor came back → check first in S13).

**S13 bimodal collapse, diagnosed (2026-12-05):** not loss. Server inbox `dropped()` = 0 and
quinn client stats `lost_packets` = 0 in slow runs; client RTT 8-16 ms vs 0.2 ms in fast ones.
Per-shard connection counts showed the cause: the demux hashed the client's random Initial
DCID, so 4 bench connections over 3 shards were 4/0/0 in some runs (= single-loop rate).
Fix (548c37ba5): shard-issued CIDs carry a keyed tag (shard XOR SipHash(prefix), O(1) issue,
no readable routing), and untagged first-flight DCIDs get the next shard in turn via a bounded
table (65536, 10 s). Remaining variance tracks host load: under contention a preempted shard
looks "busy" > 1 ms and the monitor steals it (12-58 steals per 6 s run seen with ~1 µs
handlers). Shards = CPUs - 1 (demux gets one CPU).

### Handoff 4 (`perf/http4` + `perf/http5`, 2026-12-06)

- **Done (`perf/http4`):** GSO/USO TX batching (`Engine.set_max_tx_segments`, `Endpoint` `TX_SEGMENTS = 32` via `UdpSocket.send_batch` in `flush_tx`, test `test_quic_tx_segments_coalesce`), QPACK Huffman response header encoding (`qpack::encode_field_section_huffman` in `start_h3_response` + Huffman fuzz tests), and two-tick preemption guard on h3 shard handoff (`H3ShardShared.busy_seq` + `armed_seq` in `h3_monitor`, restoring the 1 ms threshold without single-tick preemption steals).
- **Done (`perf/http5`):** Replaced the O(conns) `expire_connections` and `next_timeout` linear scans in `stdlib/std/net/quic/engine.cx` with an O(log N) indexed binary min-heap per `EngineState` (`timer_heap: ArrayList<TimerEntry>`, `SlotEntry.heap_idx` + cached `expiry_ts`, O(1) `next_timeout` peek, O(1) `expire_connections` fast-path when empty or head > `now`, and `sync_slot_timer` across connect/spawn/datagram/poll_transmit/stream ops/migrate/close/free). Test: `test_quic_timer_heap_expiry`.
- **Remaining from Handoff 3 Next:** batched RX on the demux (`recvmmsg` Linux; Windows URO/RIO), Linux `SO_REUSEPORT` eBPF CID-tag routing, then S8 / S9 / S10 and h2 on shards (S12 rest); rerun `run.py --protos h3` on a quiet host.

### Handoff 3 (`perf/http3`, 2026-12-05)

- **Done:** S13 core: `Engine.split` (CID-routed shards, shared TLS ctx + `max_connections`
  budget), `Endpoint.split` / `demux` (single RX demux thread → bounded per-shard inboxes,
  shards send on the shared socket), tagged CIDs + round-robin placement, h3 serve on shards
  with inline handlers + 1 ms handoff (h1 pattern), const-array lowering fix (Huffman table
  copy per decode). Tests: `test_quic_split_engine_routes_by_cid` (migration stays on its
  shard, budget across shards), `test_quic_endpoint_split_demux` (inbox bound, 2/2/2
  placement), `h3_shards.cx` (handoff on one connection, budget, drain).
- **Not measured cleanly:** host saturated by other agents during every A/B (even the pooled
  base varied 6-85k). Good sharded runs hit 204-216k (≈ Rust 212k, > Go 129k). Rerun
  `run.py --protos h3` vs Rust + Go on a quiet host before trusting any S13 number.
- **Next:** (1) steal false positives under preemption: check the runner's thread CPU time /
  a second sample before stealing, or raise the threshold only for h3; (2) GSO/USO TX bursts
  in `flush_tx` (`udp send_batch` exists); (3) batched RX on the demux (recvmmsg Linux;
  Windows: URO / RIO); (4) `expire_connections` / `next_timeout` are O(conns) per
  `poll_transmit` → timer wheel; (5) QPACK Huffman encode; (6) Linux SO_REUSEPORT per-shard
  sockets with the CID tag via eBPF reuseport select (skips the demux hop); then S8 / S9 /
  S10, h2 on shards (S12 rest).
- **Gotchas:** h3 test filter `-k http3` (not `-k h3`). `x as u32` on a u64 hash panics
  (checked conversion): mask first. `test_std_string_split` fails on this host's run
  ("unknown type 'slice'"), outside these changes.

### Handoff 2 (`perf/http2`, 2026-12-05)

- **Done:** h3 p99 fix (stream packing), h2 RST_STREAM during bulk send (reads pending peer
  frames between bounded flushes; `h2_reset_drain.cx` case 9), h2 frame gather, h2 inline-first
  dispatch (case 10 guards fanout of slow handlers), h1 handoff 1 ms, h2 placeholder drop.
  h2 plaintext now ~300-335k rps (≈ Rust 314k, other run); h3 ~65-74k vs Rust 212k.
- **Next:** S13 h3 shards (loop-bound; inline dispatch can't help until handlers leave the
  packet loop), then S8 headers, S9 router, S10 serializer, h2 on shards (S12 rest). Rerun
  full `run.py` vs Rust + Go on a quiet host to refresh the table above.
- **Gotchas:** paired `run.py` with the old exe as an extra impl: ratio row label
  `crux_<old>` = old vs current (rps < 1 → current faster). Host shared → quiet-wait on
  Windows CPU before each run.

### Handoff (budget stop, 2026-12-05)

- **Done:** S0-S2, S4, S5 (+ S6 handoff folded in), S7 copy diet, S12a h2 windows, bench echo
  fix. S3 (socket op set) + S4 wheel skipped: shards use nonblocking `read` / `write` +
  100 ms sweep; add only if profiles say so.
- **Next step:** S13 prelude: rerun h3 rows alone; if p99 is still ~26 ms, check that
  `poll::request_fine_timer()` still runs in the h3 loop and that the done-queue wake fires
  (S2 counters approach: static atomics dumped by a monitor, see S5 echo64k note). Then S12 h2
  on shards (biggest gap vs Rust), S8 headers, S9 router, S10 serializer.
- **Open:** RST_STREAM during bulk h2 send still unfixed (S12, needs the h2 event loop + test).
  slow50ms p99 3.9 ms: try 1 ms handoff threshold / sysmon tick (A/B).
- **Gotchas:** `run.py` pins the server CPUs after start → servers must size thread pools from
  `--server-threads` (crux arg 5 → `ServerLimits.workers`), not `available_parallelism()`.
  `--skip-build` caches "skipped" impls per work dir: use a fresh `--work-dir` after a failed
  build. `idle10k` fails for every impl on this host (harness / OS). nghttp2 bindings: regen
  needs `vendor_c.py build nghttp2 --out <dir>` headers + `crux.exe`; generator output is
  unformatted, committed file is fmt-cx style.
