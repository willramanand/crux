# HTTP server benchmark: Crux std::http vs Rust vs Go

Paired benchmark of the same tiny HTTP application on three stacks, over three protocols.

| impl | HTTP/1.1 | HTTP/2 (TLS, ALPN `h2`) | HTTP/3 (QUIC, ALPN `h3`) |
|---|---|---|---|
| `crux/server.cx` | `std::http` `App.serve` | `App.serve_tls` (aws-lc TLS) | `std::http::h3::serve_endpoint` (ngtcp2 + aws-lc) |
| `rust/` | hyper 1.x `conn::http1` | hyper `conn::http2` + tokio-rustls (ring) | quinn 0.11 + h3 0.0.8 (rustls, ring) |
| `go/` | `net/http` | `net/http` (built-in h2) | quic-go `http3` |

Routes (identical on all three): `GET /plaintext` (13-byte `Hello, World!`), `GET /json`
(`{"message":"Hello, World!"}`, serialised per request from a struct), `POST /echo` (returns the
body; driven with 1 KiB and 64 KiB bodies). Every connection is keep-alive.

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
```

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
per repeat; the report gives the median plus min/max spread. Before each repeat it waits (bounded,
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
- **Shared host**: numbers from a busy machine are noisy; check `host_busy_pct_per_repeat` in the
  JSON and the spread column before reading small differences. Loopback only: no network effects.

## Known gaps (recorded, not fixed here)

See the latest `results/*.json` `skipped` field and the cell `error`s. No results are committed yet:
the first full run was taken on a saturated host and was dropped. Suspected, to be confirmed on a
quiet host: the Crux HTTP/3 server has a p99 around 47 ms regardless of load (a scheduling/timer
issue in `std::http::h3`).
