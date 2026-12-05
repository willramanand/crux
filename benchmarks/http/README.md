# HTTP server benchmark: Crux std::http vs Rust vs Go

Paired benchmark of the same tiny HTTP application on three stacks, over three protocols.

| impl | HTTP/1.1 | HTTP/2 (TLS, ALPN `h2`) | HTTP/3 (QUIC, ALPN `h3`) |
|---|---|---|---|
| `crux/server.cx` | `std::http` `App.serve` | `App.serve_tls` (aws-lc TLS) | `std::http::h3::serve_endpoint` (ngtcp2 + aws-lc) |
| `rust/` | hyper 1.x `conn::http1` | hyper `conn::http2` + tokio-rustls (ring) | quinn 0.11 + h3 0.0.8 (rustls, ring) |
| `go/` | `net/http` | `net/http` (built-in h2) | quic-go `http3` |

Routes (identical on all three): `GET /plaintext` (13-byte `Hello, World!`), `GET /json`
(`{"message":"Hello, World!"}`, serialised per request from a struct), `POST /echo` (returns the
body; driven with 1 KiB and 64 KiB bodies), `GET /slow` (`Hello, World!` after a 50 ms wait:
`thread::sleep` in Crux, `time.Sleep` in Go, `tokio::time::sleep` in Rust — each stack's idiomatic
way to wait in a handler). Every connection is keep-alive.

`loadgen/` is the one client used against all servers (Rust, tokio; hyper for h1/h2, quinn + h3
for h3), so client cost is the same for every server. It is closed-loop: N connections, each with
M request loops in flight; every response is checked (status 200 + exact body length), a wrong one
counts as an error. It also writes the shared self-signed P-256 certificate (`gencert`).

## Usage

```
python benchmarks/http/run.py                       # default: 10 s x 5 repeats, all cells
python benchmarks/http/run.py --duration 3 --repeats 1          # smoke
python benchmarks/http/run.py --protos h2 --endpoints json --impls crux,rust
python benchmarks/http/run.py --skip-build --work-dir <dir>     # reuse binaries of a previous run
# A/B two Crux builds (paired per-repeat ratios vs `crux` in the report + JSON `paired`):
python benchmarks/http/run.py --impls crux --crux-exe crux_base=<old server exe> --protos h1
python benchmarks/http/run.py --impls crux --crux-variant crux_b=<other cruxc>   # built with that cruxc's stdlib
# extra h1 rows (opt-in): pipe16 (16 pipelined requests / write, 16 conns), c1024 (1024 conns),
# idle1k / idle10k (plaintext load + N idle keep-alive conns held open: peak RSS = idle cost),
# slow50ms (plaintext measured while 16 other conns hit GET /slow, a handler that sleeps 50 ms)
python benchmarks/http/run.py --protos h1 --endpoints plaintext,pipe16,c1024,idle1k,slow50ms
```

`cruxc` compiles against its own source tree's `stdlib/`, so to keep a step's server for later A/B
save the exe (`--crux-exe`), not the compiler. `--start-quiet-wait S` waits up to S seconds for the
host to go quiet before the first cell (per-cell `--quiet-wait` still applies).

Needs `cargo` (mandatory: loadgen), `cruxc` (found in `build-release/` or `build/`, also the main
tree's when run from a `.claude/worktrees/*` worktree; or `--cruxc` / `$CRUXC`) and `go`. A missing
toolchain skips that impl with the reason; a protocol path that fails (server never READY, zero
successful requests) is recorded as skipped for that impl and not retried.

Output: per-cell progress lines, a markdown table, and JSON at `results/<date>-<host>.json`
(settings, build metrics, per-cell medians, every raw run). Server logs: `<work-dir>/logs/`.

Per cell (protocol x endpoint x impl) `run.py` starts a fresh server, waits for its `READY <port>`
line (bounded), pins it, runs loadgen (`warmup` then `duration`), samples server CPU time at the
loadgen's `MEASURE_START` / `MEASURE_END` lines and peak RSS (Windows peak working set, Linux
`VmHWM`) afterwards, then kills the server. Repeats are interleaved and the impl order rotates
per repeat; the report gives the median plus min/max spread. Before each cell it waits (bounded,
`--quiet-wait`) for whole-host CPU busy to drop under `--max-host-busy` and records the value.

Metrics: req/s, p50/p99/p99.9 latency (loadgen, per request, ns resolution), errors, server CPU
µs per request and cores used, peak server RSS; cold metrics per impl: clean build time, rebuild
time (source touched), binary size.

## Fairness notes

- **Same CPUs.** All servers are pinned to the same CPU set (default: `--server-threads` distinct
  physical cores, even logical ids `0,2,4,6`); loadgen gets the next logical CPUs (default `8-15`,
  8 tokio workers). Rust gets `worker_threads = --server-threads`, Go `GOMAXPROCS`. Crux has no
  thread-count knob: `App.serve*` runs a thread per connection and `h3` an event loop plus a
  worker pool sized from `available_parallelism`, so the affinity mask is what bounds it.
- **Same concurrency.** h2/h3 use `--conns` connections x `--streams` concurrent requests; h1 has
  no multiplexing, so it opens `conns x streams` connections with one request in flight each
  (same total in-flight requests on every protocol).
- **Same certificate**: one P-256 ECDSA key + self-signed cert (written by loadgen) for every
  server; the client does TLS 1.3 only and skips verification (loopback). Crypto libraries differ
  by design (aws-lc / ring / Go crypto); handshakes happen once per connection, so with keep-alive
  they are outside the measured window.
- **Optimisation**: `cruxc build --release` (O2); cargo `--release` with `opt-level = 2`,
  `codegen-units = 1` (matching O2, like `../collections/map/rust`); plain `go build`.
- **Limits**: the Crux server raises `ServerLimits.max_requests_per_conn` (default 100) to
  unbounded and `max_connections` to 4096, since hyper / net/http have no per-connection request
  cap; loadgen reconnects on close anyway and reports `reconnects`.
- **Response headers** differ slightly (Go and hyper add `Date`; Crux its own set); bodies and
  content types match.
- **Build times**: Rust clean = fresh target dir with crates already in the cargo registry; Go
  clean = fresh `GOCACHE` with modules in the module cache; Crux = `cruxc build` of the one file
  (std compiled from source, vendored C libraries prebuilt). Rebuild = same command after touching
  the source.
- **Shared host**: numbers from a busy machine are noisy; check `host_busy_pct_per_cell` and
  `quiet_wait_timeouts` in the JSON and the `NOISY` marks (spread above 25%) before reading small
  differences; the markdown report opens with a warning when the host was busy. `run.py` exits 1 if
  any cell errored or had failed repeats. Loopback only: no network effects.
- **HTTP/2 flow-control windows.** The loadgen client advertises 1 MiB per stream / 4 MiB per
  connection (`loadgen/src/main.rs`), the same for every server; it governs response (download)
  bandwidth. The server receive windows (matter for the `/echo` uploads) are all pinned to 1 MiB
  per stream / 2 MiB per connection: hyper is set explicitly, Go via `http.HTTP2Config`
  (`MaxReceiveBufferPerStream` / `PerConnection`), and `std::http::h2` advertises these values
  itself (SETTINGS_INITIAL_WINDOW_SIZE + a connection WINDOW_UPDATE). Max concurrent streams are left at each
  library's default (Crux 100, others larger); the loadgen uses `--streams` (16) per connection, so
  it is never reached. h3 flow control / stream limits use each QUIC library's defaults.
- **Closed-loop loadgen.** Each request loop waits for its response before sending the next, so a
  stalled server pauses the offered load and recorded latencies understate tail latency under
  overload (coordinated omission). Compare impls at the same fixed concurrency; do not read p99 as
  an open-loop service-time figure.

## Known gaps (recorded, not fixed here)

See the latest `results/*.json` `skipped` field and the cell `error`s. No results are committed yet:
the first full run was taken on a saturated host and was dropped. Suspected, to be confirmed on a
quiet host: the Crux HTTP/3 server has a p99 around 47 ms regardless of load (a scheduling/timer
issue in `std::http::h3`).
