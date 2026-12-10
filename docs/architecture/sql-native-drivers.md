# Native wire drivers for std::sql: PostgreSQL -> MySQL -> SQL Server (TDS)

Status: plan 2026-12-05. Precondition: `feat/odbc-proof` merged (all `file:line` below = that branch).
Background: `sql-design-review.md` (R11 native PG, R13 link cost), `odbc-proof.md`, `sql-perf.md`.
Rules assumed (no project CLAUDE.md): <= 8 steps / phase, velocity step gates (build + touched tests +
1 test / feature), security review at each listed point, `[S]` = fully specified (cheap builder), `[O]` = judgement.

## Problem

- Server DBs reachable only via ODBC -> driver manager + vendor driver needed on host; driver quirks leak
  (psqlODBC NUMERIC as text, Connector/ODBC HY000 errors + surrogate-split bug: odbc-proof.md impl notes).
- Perf ceiling: ODBC per-cell `SQLGetData` -> row-wise scan 15-20% behind Rust odbc-api on PG / MySQL
  (`benchmarks/sql_remote/README.md`). Goal: match / beat tokio-postgres, sqlx, tiberius, pgx,
  go-sql-driver/mysql, go-mssqldb; API ergonomics unchanged.
- Missing vs best-in-class: pipelining, COPY / bulk copy, LISTEN/NOTIFY, async, driver-owned cancel semantics.

## Approach

**A1 Own Crux protocol code, AWS-LC for crypto / TLS.** Wire protocols = parsing + state machines -> Crux.
Crypto / TLS stay wrapped AWS-LC (std rule: never own crypto / TLS). Clean-room from public specs only: PG
docs ch. "Frontend/Backend Protocol", MySQL client/server protocol docs, [MS-TDS] (Open Specifications
Promise). No GPL / LGPL source read (libmysqlclient, FreeTDS).
Open call (default own code): wrap libpq / libmariadb / FreeTDS -> rejected: blocking-only, own buffers kill
zero-copy ColReader, GPL / LGPL, 3 more vendored C libs.

**A2 Sans-IO cores.** `pg/proto.cx`, `mysql/proto.cx`, `tds/proto.cx`: pure state machines,
`feed(bytes) -> events` (row, done, error, auth step, notify), writers append to an out buffer. No sockets
inside -> sync shell, async shell, fuzzers, scripted-server tests drive one core.

**A3 Shared layer `std::sql::wire`.** Bounded framed buffers; `Transport` (tcp | tls); `Wait` (socket ready +
deadline + cross-thread interrupt); `?` placeholder lexer; LRU statement cache; URL / keyword parser; `Secret`
(cleansed on drop); `WireRows` (ColReader over receive buffer); cancel plumbing.

**A4 Zero copy.** Cells read in place from receive buffer through ColReader (like SQLite `StmtCells`);
`next_as<T>` -> `decode_reader_row` (`value.cx:1544`). Params encoded straight into the request through
ParamSink (`value.cx:728`), no `SqlParam` copy (ODBC copies: `args_to_params`, `conn.cx:267`).

**A5 Uniform cancel / timeout.** Owner thread blocks in `Wait`; `SqlCancel` or the deadline wakes it, the
owner runs the protocol action (PG CancelRequest on a new conn, MySQL `KILL QUERY` on a side conn, TDS
ATTENTION on the same socket). No cross-thread socket / TLS writes (an SSL object is single-threaded).

**A6 Pay for what you use.** Native code is reached only from native constructors. The TLS arm of
`Transport` = opaque stream + fn table set by the TLS constructor -> SQLite / ODBC-only binaries link no
libssl. Size test per driver. (SQLite linked into every std::sql binary = R13, separate.)

### Seams (feat/odbc-proof)

- `conn.cx:41` `enum Backend {sqlite, odbc}` -> + `wire { conn: WireConn }`; `WireConn` (`wire/conn.cx`) =
  type-erased owner (heap block + `WireDriver` vtable + release thunk, `wire/boxed.cx`), not `enum {pg, mysql,
  tds}`: an enum would name every driver -> each Connection method's wire arm would link all three (A6
  breach). `WireConn.driver(): &mut WireDriver` (pub(std) interface); every Connection method dispatches
  through it (`WireStmt` / `WireRows` / `WireRowRef` in `wire/conn.cx`).
- `conn.cx:1068` / `:1073` / `:1093` StmtBackend / RowsBackend / RowRefBackend -> + `wire` arm each.
- `conn.cx:105` `connect_odbc` -> + `Connection.connect(url)` (`postgres[ql]://`, `mysql://`, `sqlserver://`)
  + typed `connect_pg(&PgConfig)` / `connect_mysql` / `connect_tds`; driver extras via
  `Connection.as_pg(): &mut PgConn?` (as_mysql / as_tds).
- `conn.cx:214` `reset_for_reuse` -> driver tx state (PG ReadyForQuery I/T/E, MySQL SERVER_STATUS_IN_TRANS,
  TDS tx descriptor); rollback if open, keep statement cache (TDS: dropped, see pool session reset note).
- `value.cx:605` COL_* + `:615` ColReader -> + COL_BOOL / DATE / TIME / TIMESTAMP / DECIMAL / UUID + typed
  getters (default impls; SQLite never yields them). `SqlCol.to_value` renders typed cells as canonical text =
  same `SqlValue` ODBC yields -> conformance identical; `from_col` overrides (bool, Date, Time, Timestamp,
  Decimal, Uuid) read binary directly.
- `value.cx:728` ParamSink -> native impl; + typed methods (date / time / ts / decimal / uuid, default ->
  `param_copied`).
- `pool.cx:50` PoolBackend -> `wire { connector: WireConnector }` for sync `Pool.connect(url, cfg)`,
  plus `async_boxed { connector: OpaqueAsyncConnector, sync_connector: WireConnector? }` used by
  `Pool.connect_async(url, cfg)` and typed `Pool.connect_{pg,mysql,tds}_async` + `Pool.acquire_async()`
  so typed async pools enforce strict A6 driver isolation; `pool.cx` reset clears controls on dirty leases.
- `control.cx:31` ControlTarget -> + `wire_wait` (wait context address) + `wire_wake` (`WireWakeFn`);
  `begin_wire_call` / `end_wire_call` bracket a blocking call; cancel = `cancel_sent` flag + wake; the owner
  runs the protocol cancel (A5). `timeout_limit_ns()` reads the limit.
- `wire/transport.cx` `Transport { tcp { TcpStream }, stream { StreamBox } }`: stream arm = erased
  `WireStream` owner (vtable = the fn table) set by its constructor (TLS in N0.4 / P1.3) -> no TLS symbol unless built.
- Test double: `std::sql::testing.FakeServer` (public, like `std::memory::testing`; not re-exported from
  `sql.cx`): scripted in-memory `WireDriver` (exec / query / error / block scripts, request log) whose requests
  cross `Transport.stream` over an in-memory pipe. Real `Connection` / `Pool` on the wire backend.
  `Connection.connect(url)` until the drivers land: known schemes -> `driver_unavailable` ("not built yet; use
  connect_odbc"), other -> `invalid_argument`.
- `error.cx:13` SqlErrorKind + `server_error` (sqlstate / code / detail), `protocol_error` (malformed,
  oversized, out-of-state server data; conn broken), `io_error` (socket / TLS / DNS). `error.cx:79` SqlCause +
  `auth_failed` (PG 28P01 / 28000, MySQL 1045, TDS 18456). `error.cx:192` `odbc_cause` -> split into
  `sqlstate_cause` + `native_cause(dialect, code)`, shared by ODBC + native.
- `tls.cx:1495` `ClientContext.connect<S>`, `tls.cx:2046` `peer_cert_sha256` -> prereqs N0.3 / N0.4.

### Sync + async

Sync first: blocking shell = `Transport` + `Wait`, today's API, no runtime. Async = milestone A right after
PG: `AsyncConnection` / `AsyncTx` / `AsyncRows` (same method names, `async fn`), `Pool.acquire_async`
(waker queue, not Condvar), driving the same sans-IO core through `task::Operation`s. MySQL / TDS ship both
shells. SQLite / ODBC async = worker-thread adapter (design-review R11), not here.
Open call (default separate type): async methods on `Connection` -> rejected, SQLite / ODBC arms block the executor.

### PostgreSQL (protocol 3.0; 3.2 negotiated on PG 18+)

- Startup: SSLRequest, or direct TLS (PG 17+, `sslnegotiation=direct`, ALPN `postgresql`). StartupMessage:
  user, database, application_name, client_encoding=UTF8, DateStyle=ISO, TimeZone=UTC, extra_float_digits=3,
  standard_conforming_strings=on (the `?` lexer assumes plain '..' keeps backslashes literal; the driver watches
  ParameterStatus and marks the connection broken if the value ever flips to off).
  Check server_encoding UTF8 + integer_datetimes. NegotiateProtocolVersion; BackendKeyData (3.2 key <= 256 B).
- sslmode disable | prefer | require | verify-ca | verify-full; client cert via `tls::Identity`.
  Open call (default): loopback / unix -> prefer, else verify-full (libpq's prefer default is MITM-able).
- Auth: trust; cleartext (TLS only); md5 (legacy); SCRAM-SHA-256 (RFC 5802 / 7677) + -PLUS
  (tls-server-end-point, RFC 5929). `require_auth` + `channel_binding` (prefer) like libpq. Checks: server
  nonce extends client nonce, 4096 <= iterations <= 10M (CPU-DoS cap), server signature verified in constant
  time, AuthenticationOk before SASLFinal refused. GSS / SSPI -> ODBC.
- SCRAM password prep: `saslprep::prepare_using(pw, .postgres, ...)`. Like libpq, on `prohibited` /
  `unassigned` / `bidi`, or a password that is not UTF-8, send the raw password bytes. Only `out_of_memory`
  is an error.
- Query: simple Query for parameterless uncached SQL (DDL, scripts); extended (Parse / Describe / Bind /
  Execute / Sync / Close) otherwise. `?` -> `$n`; lexer skips '..', E'..', "..", $tag$..$tag$, --, nested /* */;
  `??` -> literal `?` (jsonb ops); SQL with `$n` and no `?` passes untouched.
- Params: types from ParameterDescription; per param binary when a codec exists for the described OID, else
  text; range checks (i64 -> int2 / int4). Results: per-column format codes from cached RowDescription.
- Binary codecs: bool, int2/4/8, oid, float4/8, numeric (base 10000; NaN / +-Inf -> type_mismatch for Decimal),
  text / varchar / bpchar / name / json / jsonb v1 / xml, bytea, date, time, timestamp, timestamptz (UTC us),
  uuid. +-infinity -> type_mismatch. interval / timetz / enums / domains / arrays / ranges: text for now.
- Stmt cache: per-conn LRU of named `cx<n>`, default 128 (0 = always unnamed). First use: Parse + Describe +
  Sync (1 RTT); afterwards Bind + Execute + Sync as one write. Evicted names closed piggyback. 0A000 "cached
  plan must not change result type" / 26000 -> evict, retry once outside tx.
- Pipelining: core `Connection.batch(): SqlBatch` (pgx Batch analog): one write, ordered results, pipeline
  error semantics (skip to Sync); SQLite / ODBC run it sequentially.
- COPY: `PgConn.copy_in / copy_out` (text / binary, streaming) + core `Connection.bulk_insert<T>` (binary COPY;
  other backends -> `insert_many`).
- LISTEN / NOTIFY: `listen / unlisten / notify / wait_notification(timeout)`; bounded queue (1024 / 1 MiB) +
  dropped counter.
- Cancel / timeout: CancelRequest on a new conn (same TLS policy), drain to ReadyForQuery; 57014 -> cancelled
  or timeout by who fired; cancel only while the tagged request is in flight (protocol race documented).
- Errors: fields S V C M D H P n t c -> SqlError (sqlstate = C, detail = M + D + H, column = c); FATAL,
  class 08, 57P01 -> broken. NoticeResponse -> optional handler, else dropped.
- Out: replication, GSSENC, FunctionCall, logical decoding.

### MySQL (8.0 / 8.4 / 9.x; MariaDB best effort)

- Packets: 3-byte length + seq id, 16 MiB-1 split both ways, seq checked, reassembly capped (`max_packet` 64 MiB).
- Handshake v10 caps: PROTOCOL_41, SECURE_CONNECTION, PLUGIN_AUTH(+LENENC), CONNECT_WITH_DB, CONNECT_ATTRS,
  DEPRECATE_EOF, TRANSACTIONS, MULTI_RESULTS, PS_MULTI_RESULTS, SSL. LOCAL_FILES + MULTI_STATEMENTS never by default.
  Open call (default on): FOUND_ROWS -> matched-row counts like the other backends (Go default off).
- TLS: SSLRequest then TLS; ssl-mode DISABLED | PREFERRED | REQUIRED | VERIFY_CA | VERIFY_IDENTITY; default per PG rule.
- Auth: caching_sha2_password (fast SHA-256 scramble; full = cleartext over TLS, else RSA-OAEP with a configured
  server key; `allow_public_key_retrieval` off by default = MITM guard), mysql_native_password (SHA-1),
  sha256_password, mysql_clear_password (TLS only). AuthSwitch <= 3. MariaDB ed25519 / parsec later;
  Kerberos / LDAP-SASL / Windows plugins -> ODBC.
- SQL text: `sqltext::rewrite` takes a `backslash_escapes` flag, fed from the server status bit
  SERVER_STATUS_NO_BACKSLASH_ESCAPES (handshake / OK / EOF packets; re-read after every packet, so a
  `SET sql_mode` mid-session changes the next statement's lexing). `/*! .. */` executable comments are code
  (a `?` inside is a placeholder); `??` is refused (no `?` operator).
- Commands: COM_QUERY (text rows, parameterless), COM_STMT_PREPARE / EXECUTE / CLOSE / RESET (binary rows),
  PING, QUIT, INIT_DB. Pool return: ROLLBACK if in tx (no COM_RESET_CONNECTION: it drops the stmt cache).
- Binary codecs: TINY..LONGLONG + UNSIGNED (u64 > i64 max -> narrowing_overflow, Decimal ok), INT24, YEAR,
  FLOAT / DOUBLE, NEWDECIMAL (text), DATE / DATETIME / TIMESTAMP (0/4/7/11 B), TIME (negative or >= 24 h ->
  type_mismatch for Time), VARCHAR / TEXT / JSON (charset != 63 -> UTF-8 checked text), BLOB / BINARY (63 ->
  bytes), BIT (BIT(1) -> bool), ENUM / SET -> text. Session: collation 255 (utf8mb4_0900_ai_ci), `time_zone='+00:00'`.
- Stmt cache LRU 64 (server-global `max_prepared_stmt_count`). `insert_returning_id` from OK packet.
- Multi-results loop bounded by MAX_SKIPPED_RESULTS 4096 (as ODBC `odbc.cx:104`).
- LOCAL INFILE request -> empty-packet refusal + `invalid_argument` (malicious-server file read).
- Cancel / timeout: `KILL QUERY <id>` on a side conn (config + `Secret`); 1317 -> cancelled, 3024 -> timeout.
- Errors: ERR code + `#`sqlstate + msg -> `native_cause`; 2006 / 2013 / 4031 -> broken.

### SQL Server (TDS 7.4 + 8.0)

- Packets: 8-byte header, EOM, size negotiated (4096 -> ENVCHANGE <= 32767), reassembly bounded.
- PRELOGIN: VERSION, ENCRYPTION, INSTOPT, THREADID, MARS=0; option offsets / lengths checked.
- TLS: 7.x = TLS records inside PRELOGIN packets during the handshake (sans-IO TlsSession, N0.4 -> just a
  framing loop); 8.0 strict = TLS first, ALPN `tds/8.0`. encrypt strict | mandatory (default) | optional.
  Open call (default refuse): ENCRYPT_OFF login-only TLS (mid-stream TLS drop, weak).
  Open call (default no accept-any trust in std): `trust_server_certificate` = SHA-256 pin; the verify error
  prints the cert hash to pin.
- LOGIN7: UTF-16 fields, password obfuscation (TLS only), fODBC flag -> ANSI session = ODBC parity,
  FeatureExt UTF8_SUPPORT. SQL auth now; Entra token / NTLM / Kerberos -> T3 follow-up or ODBC.
- Requests: SQLBatch (no params); RPC `sp_executesql` with `?` -> `@Pn` + generated decl (bigint, float, bit,
  nvarchar(4000|max), varbinary(8000|max), date, time(7), datetime2(7), decimal(p,s), uniqueidentifier);
  prepared: `sp_prepexec` / `sp_execute` LRU 64 + `sp_unprepare` piggyback. ALL_HEADERS tx descriptor.
- Tokens: COLMETADATA (<= 4096 cols), ROW, NBCROW, DONE / DONEPROC / DONEINPROC, ERROR, INFO, ENVCHANGE (db,
  packet size, collation, tx begin / commit / rollback, routing <= 1 hop), LOGINACK, FEATUREEXTACK,
  RETURNVALUE, RETURNSTATUS, ORDER; unknown token -> protocol_error.
- Codecs: INTN, BITN, FLTN, MONEYN, DECIMALN / NUMERICN, DATEN, TIMEN, DATETIME2N, DATETIMEOFFSETN (-> UTC),
  DATETIME, SMALLDATETIME, GUID (mixed endian), NVARCHAR / NCHAR / NTEXT / XML (UTF-16 -> UTF-8 per-row arena),
  VARCHAR / CHAR / TEXT (UTF-8 collations + single-byte code page tables), VARBINARY / BINARY / IMAGE, PLP max
  types (chunked, total capped); SQL_VARIANT / UDT / TVP -> type_mismatch.
  Open call (default): DBCS code pages 932 / 936 / 949 / 950 -> type_mismatch with hint `CAST(.. AS NVARCHAR)`.
- Tx: TM requests (BEGIN with isolation incl. snapshot, COMMIT, ROLLBACK); savepoints via `SAVE TRANSACTION`.
- Cancel / timeout: ATTENTION -> read to DONE with DONE_ATTN (bounded). Bulk: INSERT BULK + BulkLoadBCP -> `bulk_insert<T>`.
- Errors: number / class / state / msg; class >= 20 -> broken; `native_cause` (2627, 2601, 547, 515, 1205,
  1222, 3960, 18456); sqlstate null.

## Prerequisites (milestone N0)

| need | for | where |
|---|---|---|
| MD5, SHA-1 (legacy-named) | PG md5, mysql_native | `std::crypto::legacy`; AWS-LC (`EVP_sha1` bound, MD5 via `bind.toml`) |
| RSA-OAEP public-key encrypt (PEM SPKI) | caching_sha2 / sha256 full auth without TLS | `std::crypto::rsa` (encrypt only) |
| Unicode NFKC + SASLprep (RFC 3454 / 4013) | SCRAM password prep | `std::string::unicode` + `std::crypto::saslprep` |
| peer cert DER + signature hash | SCRAM-PLUS tls-server-end-point | `tls.cx` |
| sans-IO `TlsSession` (feed / take ciphertext; TlsStream rebuilt on it, memory BIOs already there) | TDS 7.x TLS, async shells | `tls.cx` |
| interruptible `Wait` (ready + deadline + cross-thread wake) | timeout / cancel | `std::net::wait` (poll / WSAPoll + eventfd / socket pair) |
| connect timeout over all resolved addrs | `connect_timeout` | `tcp.cx:863` `resolve_host` + `tcp.cx:1578` |
| Unix domain sockets | PG / MySQL local socket | `std::net::unix` (P3) |
| async sockets on reactor | milestone A | `reactor.cx` (63-handle cap) + `poll.cx` Poller (AFD / epoll) |

Have: SHA-256/384/512, HMAC, PBKDF2 (= SCRAM Hi), OS random, `constant_time_eq`, `cleanse`, ALPN, pinning, PEM CA.

## Format bumps

None. Std-only, no compiler change -> `crux-cache-5` stays; module interface hashes move by content;
`capabilities` JSON / `crux.lock` untouched. AWS-LC `bind.toml` + regenerated `sys/vendor/awslc.cx` = vendored
binding, not a stored format. Wire versions negotiated (PG 3.0 / 3.2, TDS 7.4 / 8.0). SqlErrorKind / SqlCause /
ColReader changes land without compat shims (nothing frozen).

## Security (server bytes = untrusted)

- Every length / count checked against its cap and the remaining bytes before use; reservation <= 16 MiB hint,
  growth only by bytes received (ODBC `MAX_RESERVE_HINT` pattern, `odbc.cx:110`). Malformed / out-of-state ->
  `protocol_error`, conn broken, never panic.
- Caps (config, defaults): value 1 GiB (PG field max), MySQL packet 64 MiB, columns 1664 PG / 4096 MySQL + TDS,
  ParameterStatus 256, SCRAM iterations 10M, notify 1024 / 1 MiB, auth switches 3, routing hops 1, skipped results 4096.
- Auth downgrade refusals (PG require_auth, early AuthOk, cleartext without TLS, MySQL key retrieval), TLS verify
  by default, `Secret` cleansed, LOCAL INFILE refused, no MULTI_STATEMENTS, lexer never splices values into SQL.
- Each mitigation = scripted-server test (bytes fed into the sans-IO core) or fuzz seed.
- Review points: end of N0 (crypto, TlsSession, Wait), P1, P3, A, M1, M2, T1 (PRELOGIN TLS framing), T2.

## File map

| path | role |
|---|---|
| `stdlib/std/sql/wire/{boxed,buf,transport,sqltext,cache,url,secret,driver,conn}.cx` | shared layer, `WireDriver`, `WireConn`, `WireRows`, URL registry |
| `stdlib/std/sql/testing.cx` | `FakeServer` test double (in-memory `WireDriver`) |
| `stdlib/std/sql/pg/{proto,auth,codec,conn}.cx` | PostgreSQL sync driver, 1D arrays & ranges, binary COPY, `LISTEN`/`NOTIFY`, pipelined `SqlBatch`, Unix sockets |
| `stdlib/std/sql/mysql/{packet,compress,proto,auth,codec,conn}.cx` | MySQL sync driver, opt-in `zlib`/`zstd` codec box, pipelined `SqlBatch`, chunked `bulk_insert`, Unix sockets |
| `stdlib/std/sql/tds/{packet,prelogin,login,token,codec,rpc,bulk,ntlm,browser,conn}.cx` | SQL Server TDS 7.4/8.0 sync driver, `BulkLoadBCP`, `[MS-NLMP]` NTLMv2, `FEDAUTH`, SQL Browser |
| `stdlib/std/sql/{conn,value,types,pool,control,error}.cx`, `sql.cx` | seams above, `Cursor`/`Decimal` fast paths, `SqlBatch`, `bulk_insert<T>`, `Pool.acquire_async`, exports |
| `stdlib/std/sql/async_sql.cx`, `async_sql/{driver,pg,mysql,tds}.cx` | `AsyncConnection` / `AsyncTx` / `AsyncRows` / `AsyncStatement` + `AsyncPgConn` / `AsyncMySqlConn` / `AsyncTdsConn` |
| `stdlib/std/crypto/{legacy,rsa,saslprep}.cx`, `stdlib/std/string/unicode.cx` | prereq crypto / Unicode |
| `stdlib/std/net/{tls,wait,unix,tcp,async_tcp,async_tls}.cx`, `stdlib/std/task/{poll,reactor}.cx` | TlsSession, Wait, unix, connect timeout, async TCP/TLS sockets |
| `third_party/vendor/aws-lc/bind.toml` | MD5, RSA, X509 sig symbols |
| `tests/fixtures/sql_wire/*` | per-driver scripted-server tests, codec vectors |
| `tests/fixtures/sql_conformance/{conformance,diff}.cx` | shared suite (+ native backends), ODBC-vs-native diff |
| `tests/fuzz/sql_{pg,mysql,tds,sqltext}/main.cx` | `crux fuzz main::parse` targets |
| `tests/sql_servers/*`, `scripts/sql_servers.py`, `tests/sql_backends.py`, `scripts/sql_wire_tap.py` | TLS certs, auth users, native URLs, corpus recorder |
| `benchmarks/sql_remote/` (git mv of `sql_odbc`) | ODBC + native + Rust + Go twins |

## Steps

Gate shorthand: `G` = `python tests/test_compiler.py build/cruxc.exe <tmp> -k <k>`; live = after
`python scripts/sql_servers.py up`. Bench = `python benchmarks/sql_remote/run.py --server <s>`, paired, quiet host.

**N0 Prereqs** (review at end)
- [x] N0.1 [S] `bind.toml` MD5 / RSA; `crypto::legacy::{md5,sha1}`, `crypto::rsa` OAEP (SHA-1, SHA-256); X509 sig binding moves to N0.4. Check: RFC 1321 / 3174 vectors; OAEP encrypt -> AWS-LC decrypt round trip for both hashes (no Wycheproof: OAEP is randomized).
- [x] N0.2 [O] `string::unicode` NFC / NFKC (tables generated from UCD 16.0 by committed script). Check: NormalizationTest.txt full pass.
- [x] N0.3 [S] `crypto::saslprep` (RFC 3454 tables B.1, C.*, RFC 4013) + ASCII fast path. Check: RFC 4013 section 3 examples.
- [x] N0.3b [S] `memory::Cleansing<A>` allocator wrapper that zeroes every block on free / realloc, for
  password buffers through `saslprep::prepare_using` (and the unicode working buffers it reaches). Check: freed
  block reads zero through a recording inner allocator; SCRAM path allocates only through it.
- [x] N0.4 [O] `tls::TlsSession` sans-IO; TlsStream on top; `peer_cert_der`, `tls_server_end_point()`; `bind.toml` X509 signature-algorithm / hash accessors for the cert signature hash. Check: existing tls tests green + session echo + binding vectors (ECDSA-SHA256 / RSA-SHA384 certs). Done: `ServerContext.new_session` / `ClientContext.new_session(name)` -> feed / take_output / handshake / read / write / shutdown; in + out ciphertext capped 1 MiB each (`MAX_SESSION_*_BYTES`), plaintext refused before handshake; `TlsStream.from_session(stream, session)` (TDS 7.x: PRELOGIN handshake, then stream). Binding: client session or `tls::tls_server_end_point(der)`; Ed25519 / RSA-PSS -> `protocol` error (no single hash). Vectors: `scripts/gen_tls_binding_vectors.py` -> `tests/vectors/tls_server_end_point.json`.
- [x] N0.5 [O] `net::wait` (ready + deadline + interrupt) + `TcpStream.connect_host_timeout`. Check: cross-thread interrupt wakes < 50 ms; deadline -> timeout; unreachable addr falls through to the next.
- [x] N0.6 [O] sql seam: `WireDriver`, `wire` arms, ColReader kinds + `from_col` overrides, error kinds / cause, `Connection.connect(url)` skeleton, Transport fn table. Check: `G -k test_std_sql` green + fake in-memory WireDriver through Connection / Statement / Rows / Pool.
- [x] N0.7 [S] `wire::{buf,sqltext,cache,url,secret}`. Check: lexer table vectors (all quote / comment forms, `??`, `$n`), LRU unit, URL vectors; `tests/fuzz/sql_sqltext` builds + 60 s clean.
- [x] N0.8 [S] infra: compose TLS certs (made by `sql_servers.py`), PG hba users (scram / md5 / trust / password), MySQL users (caching_sha2 / native / TLS-required), native backends in `sql_backends.py` + conformance `connect()` via URL, `sql_wire_tap.py`. Check: `sql_servers.py status` shows TLS; native backends print SKIP cleanly.

### End-of-N0 Security Review (N0.1–N0.8)

- **N0.1 (`crypto::legacy`, `crypto::rsa`)**: MD5 and SHA-1 are isolated in `std::crypto::legacy` and documented as protocol-compatibility only. `std::crypto::rsa` exposes OAEP encryption (`sha1` / `sha256`) with no private-key, decrypt, sign, or keygen surface, bounds inputs at `MAX_PEM_BYTES = 16384` and `MAX_MODULUS_BITS = 16384` (`MAX_MODULUS_BYTES = 2048`), and rejects encrypted PEMs via `reject_pem_password`.
- **N0.2 / N0.3 (`string::unicode`, `crypto::saslprep`)**: NFC/NFKC (UCD 16.0) and RFC 3454 / 4013 SASLprep (`query`, `stored`, `postgres` profiles); `saslprep::Error` omits the offending code point so secret characters do not leak into diagnostics.
- **N0.3b (`memory::Cleansing<A>`)**: `Layer: core` allocator wrapper (zero AWS-LC / `std::crypto` dependency) scrubbing freed blocks with bytewise `write_volatile(0 as u8)` + `atomic::compiler_fence(.seq_cst)`. `realloc` never delegates to `A.realloc`; it allocates a fresh block first, copies `min(old.size(), new_size)` bytes, wipes the old block, and frees it (leaving the original block live and untouched on failure).
- **N0.4 (`net::tls::TlsSession`, `tls_server_end_point`)**: Sans-IO ciphertext queues are bounded by `MAX_SESSION_INPUT_BYTES` and `MAX_SESSION_OUTPUT_BYTES` (1 MiB each); plaintext `read` / `write` is refused (`invalid_input`) before handshake completion or after failure. `tls_server_end_point` bounds DER length (`MAX_IDENTITY_BYTES`), rejects trailing DER bytes, upgrades MD5/SHA-1 to SHA-256 per RFC 5929, and rejects Ed25519 / RSA-PSS (no single hash) with `.protocol`.
- **N0.5 (`net::wait`)**: Windows loopback UDP wake sockets connect both endpoints mutually (`wsa_connect`) and drain pre-connect datagrams (`DRAIN_CAP = 4096`) to block local interrupt spoofing; sockets use `WSA_FLAG_NO_HANDLE_INHERIT`, and POSIX uses `eventfd` + `poll`.
- **N0.6 / N0.7 (`sql::wire::{buf,sqltext,cache,url,secret}`)**: `Reader` / `RecvBuf` / `WriteBuf` validate remaining bytes before every read and clamp untrusted reserve hints to `MAX_RESERVE_HINT` (16 MiB). `sqltext::rewrite` never splices values into SQL, rejects embedded NULs, unterminated quotes/comments, mixed `?`/`$n`, and MySQL `??`, and enforces `MAX_PARAMS_16BIT` (65535) / `MAX_PARAMS_TDS` (2100). `url::parse` enforces `MAX_URL_LEN` (65536) and `MAX_URL_PARAMS` (128), rejects raw `#`/space/control bytes and decoded NULs, and stores passwords in `Secret`. `Secret` scrubs via `crypto::cleanse` (`OPENSSL_cleanse`) on drop/wipe, compares with `constant_time_eq`, and prints `"Secret(redacted)"`.
- **N0.8 (test/dev infra)**: Test-only TLS certs (`tests/sql_servers/certs/`, gitignored) and test-only auth users run only inside `127.0.0.1`-bound disposable containers; `scripts/sql_wire_tap.py` is strictly a local dev/fuzz corpus recorder.

**P1 PG connect** (review at end)
- [x] P1.1 [O] `pg/proto` framing + all backend messages + startup machine. Check: protocol-doc vectors; `tests/fuzz/sql_pg` 60 s clean.
- [x] P1.2 [O] `pg/auth` trust / password / md5 / SCRAM(+PLUS) + policy. Check: RFC 7677 vector; scripted downgrade tests (early AuthOk, cleartext without TLS, bad server signature, iteration cap); live each hba user.
- [x] P1.3 [O] sync shell: Transport, sslmode + direct TLS, connect timeout, simple Query, ErrorResponse mapping, broken detection. Check: live `G -k conformance_pg_native` connect / constraint_errors / bad_sql pass.

**P2 PG statements**
- [x] P2.1 [O] extended protocol, `?` -> `$n`, ParamSink encode, WireRows ColReader, Statement / Rows / next_ref / next_as. Check: live types / cursor_and_typed / large_values.
- [x] P2.2 [S] binary codecs listed above. Check: `tests/fixtures/sql_wire/pg_codec` byte vectors (numeric edge cases, +-infinity); live rich_types.
- [x] P2.3 [S] stmt cache + invalidation retry. Check: unit + live ALTER TABLE between runs + statement-cache case.
- [x] P2.4 [O] tx / begin_with / reset_for_reuse / timeout / SqlCancel / Pool. Check: full conformance PASS on pg_native.
- [x] P2.5 [S] `diff.cx` ODBC-vs-native type matrix. Check: `test_std_sql_diff_postgres` / `test_std_sql_diff_mysql` zero row/error diffs live against PostgreSQL & MySQL ODBC drivers (committed fuzz seeds in `tests/fuzz/sql_{pg,mysql}/seeds/`).

**P3 PG perf + extras** (review at end)
- [x] P3.1 [O] `git mv` bench -> `sql_remote`; Crux native + tokio-postgres (+ deadpool) + pgx twins; `scan_rich` workload. Check: `run.py --smoke` all impls; baseline recorded.
- [x] P3.2 [O] perf pass (64 KiB `io_scratch` + `copy_within` compact, `LazyCall`, allocation-free `Cursor`/`Decimal.parse`/`decode_numeric_bin_into` + `CellSlot.scratch_slot`, single-op `QueryOneOp`). Check: A/B `postgres-ab` `scan` `1.750x`, `scan_rich` `1.781x` faster; `--repeats 5` `scan` `811 ns` (`1.620x` vs `rust_pg`, `1.608x` vs `pgx`), `scan_rich` `1.38 us` (`1.441x` vs `rust_pg`, `1.046x` vs `pgx`), `pool_read` `0.987x` / `1.012x`.
- [x] P3.3 [O] `SqlBatch` core API + PG pipeline. Check: atomic batch (`SqlErrorKind.batch_aborted`, internal savepoints when in tx, interleaved send/recv >4 MiB deadlock guard, unified preprepare + text/binary parity) + live PG/MySQL/SQLite tests.
- [x] P3.4 [S] COPY + `bulk_insert<T>`. Check: `PgConn.copy_in`/`copy_out` + binary COPY `bulk_insert<T>` routed via `WireDriver` hooks (preserving A6); live 100k rows + COPY state fuzz + `bulk` bench.
- [x] P3.5 [S] LISTEN / NOTIFY. Check: live two-conn test + 1024 / 1 MiB overflow dropped-counter test.
- [x] P3.6 [S] `net::unix` + `host=/path` URLs (POSIX & Win10+ `AF_UNIX`, backlog retry, async fail-closed). Check: `test_std_net_unix` + `test_std_sql_unix_url` + `--target linux-x64` check.

**A Async** (review at end)
- [x] A1 [O] reactor sockets over Poller (lift 63 cap) + async TcpStream connect / read / write (`ReactorPin` `!Share + !Transfer` + cross-thread `Registration` cancel queue). Check: 1000 echo conns + >63 concurrent sockets on one thread.
- [x] A2 [O] async TLS over TlsSession (`AsyncTlsStream<S>` full-duplex read/write + `connect_sql`). Check: async client vs ServerContext echo + frag pipe cap tests.
- [x] A3 [O] `AsyncConnection` / `AsyncTx` / `AsyncRows` / `AsyncStatement` / `AsyncSavepoint` (`std::sql::async_sql`) + PG/MySQL async shells + `Pool.acquire_async`. Check: live async suite on PG & MySQL incl. 1000 in-flight queries on one thread + >63 TLS sockets + A6 isolation.
- [x] A4 [S] bench `concurrent` (256 in flight on 1 OS thread) vs tokio-postgres / sqlx / tiberius / go. Check: PG `40.06 us` (`0.969x` vs `rust_pg`, `1.134x` vs `pgx`), MySQL `36.77 us` (`1.872x` vs `rust_sqlx`, `0.912x` vs `go`), MSSQL `38.76 us` (`1.711x` vs `rust_mssql`, `1.110x` vs `go`).

**M1 MySQL connect** (review at end)
- [x] M1.1 [O] packets, handshake, caps, OK / ERR / EOF, auth switch. Check: vectors; `tests/fuzz/sql_mysql` clean.
- [x] M1.2 [O] auth plugins + RSA path + key-retrieval guard. Check: scramble vectors; scripted downgrade tests; live each user.
- [x] M1.3 [O] sync shell, ssl-mode, COM_QUERY text rows, multi-results bound, LOCAL INFILE refusal. Check: live connect / errors; scripted INFILE refusal.

**M2 MySQL full** (review at end)
- [x] M2.1 [O] binary protocol + ParamSink + codecs + stmt cache. Check: live types / rich_types / large_values / cursor.
- [x] M2.2 [O] tx / reset / KILL QUERY timeout + cancel / Pool. Check: full conformance + `diff.cx` PASS on mysql_native.
- [x] M2.3 [S] async shell (`AsyncMySqlConn` in `std::sql::async_sql`). Check: live async suite + 1000 concurrent queries on one thread + mid-fetch timeout.
- [x] M2.4 [O] sqlx (+ `mysql` crate) + go-sql-driver/mysql twins; perf pass. Check: `mysql-ab` `scan` `2.402x` / `scan_rich` `1.995x`; `--repeats 5` `scan` `549 ns` (`1.037x` vs `rust_mysql`, `1.118x` vs `go`, `1.539x` vs `rust_sqlx`), `scan_rich` `910 ns` (`1.007x` vs `rust_mysql`).
- [x] M2.5 [S] compression caps (`compress::enable_zlib` / `enable_zstd(level)` via erased `CompressCodecBox`, `bulk_insert` chunked 100k rows). Check: live compression + A6 `mysql_plain` negative control + `--mysql-compress-ab` (`bulk` `0.697x` zlib / `0.814x` zstd; `scan` stays fastest uncompressed).
- [x] M2.6 [S] MariaDB 11 smoke container (`127.0.0.1:53307`). Check: full conformance PASS (`0` skips).

### Wave 1 & Wave 2 Security & Implementation Notes (Audited & Verified)

- **Async Reactor & TLS (`A1`/`A2`, `std::task::reactor`, `std::net::async_{tcp,tls}`)**: `OsReactor` is statically `!Share + !Transfer` via raw-pointer marker (`owner_thread` fixed for creation thread) over heap-pinned `AtomicShared<ReactorPin>`, while cross-thread `Registration` / stream drops queue safely through `Mutex<CrossCancels>`. Async ops cancel armed watches on drop, `EPOLLRDHUP` only arms with `READABLE`, full-duplex TLS clears transient watches on `.ready`, and zero blocking socket fallbacks run on executor threads.
- **Native PostgreSQL (`P1`–`P3.5`)**: Enforces `server_encoding=UTF8`, `integer_datetimes=on`, runtime `standard_conforming_strings=on`, `NegotiateProtocolVersion` + `BackendKeyData` versioned secret sizes (`4` on 3.0, `4..256` on 3.2), `IpAddr` loopback check, GS2 `n,,` when `-PLUS` offered & disabled/skipped, `0A000` `"cached plan..."` + `26000` invalidation retry outside tx, `pending_closes` count-prefix consumption after outbound writes succeed, interleaved send/recv pipeline I/O, atomic batch savepoints/error rollback (`SqlErrorKind.batch_aborted`), binary `COPY` identifier quoting (`MAX_PG_IDENT_LEN = 63` on `LISTEN`/`NOTIFY`, `1024 / 1 MiB` bounded queue + drop counter), and TLS-preserving `CancelRequest`.
- **Native MySQL (`M1`–`M2.5`)**: Enforces 5-phase `RESP_*` interrupt/timeout recovery (`1317` cancel vs `3024` timeout), `stmt_id_pinned` + `cached_stmt_ids` preventing premature `COM_STMT_CLOSE`, `LOCAL INFILE` broken+drain refusal, exact pre-reserved erasable auth password buffers + RSA 20B nonce slicing, server `ERR_Packet` propagation across `more_results`, chunked multi-row `bulk_insert<T>` sized to `max_packet` headroom, and `max_packet`/mTLS config validation.
- **Async SQL & `Pool.acquire_async` (`A3`, `M2.3`, `std::sql::async_sql`)**: Exported from `std::sql` while preserving A6 `/OPT:REF` dead-code elimination for sync SQLite/ODBC/`Connection`/`Pool` binaries (`test_std_sql_async_link_size`, `test_std_sql_link_size` positive & negative `.map` checks). Uses `cursor_gen`/`row_gen` + `busy` guards across `AsyncRows`/`AsyncRowRef`, owning `AsyncTx` guard in `transaction()`, RAII `PoolReleaseOp` lease cleanup on cancel/drop, earliest-deadline timer leader handoff in `Pool.acquire_async`, and pre-resolved peer addrs/TLS assets for non-blocking PG cancel.

**T1 TDS connect** (review at end)
- [x] T1.1 [O] packets, PRELOGIN, LOGIN7, token framework. Check: `tds_proto_unit` + `tests/fuzz/sql_tds` ASan fuzz (>90k runs + chunked-vs-whole `RowStreamState`).
- [x] T1.2 [O] TLS 7.x in-PRELOGIN (`TlsSession`) + 8.0 strict (`ALPN tds/8.0`), encrypt modes, `?trust-cert-sha256` pin + blind `TrustServerCertificate=true` refusal. Check: live + `tds_auth_tls_unit`.
- [x] T1.3 [O] sync shell, SQL auth, URL + ADO keyword parse, SQLBatch, core codecs, routing (`<= 1`), class >= 20. Check: live connect / errors + `tds_live`.

**T2 TDS full** (review at end)
- [x] T2.1 [O] RPC `sp_executesql` / `sp_prepare` / `sp_prepexec` (`@Pn`, `i64 -> BIGINT`, `sp_describe_undeclared_parameters` col 3 + NULL cache, `8179`/`586` re-prepare without double-DML) + LRU 64 + ALL_HEADERS. Check: live types / cursor / statement cache.
- [x] T2.2 [S] remaining codecs + single-byte CP tables (`CP1250`–`CP1258`/`CP874`) + DBCS `CAST` hint + O(N) incremental PLP. Check: `tds_codec_unit`; live rich_types / large_values.
- [x] T2.3 [O] TM tx (incl. `SNAPSHOT` + deadlock auto-abort) / `ATTENTION` (preserving `cursor_cols` across mid-row drain) / Pool. Check: full conformance `tds_native` + `test_std_sql_diff_mssql` PASS.
- [x] T2.4 [S] async shell (`AsyncTdsConn` in `std::sql::async_sql/tds.cx` + `Pool.connect_tds_async`). Check: `async_tds_unit` + `async_tds_live` (1,000 concurrent queries on 1 OS thread + mid-fetch timeout) + A6 pool isolation.
- [x] T2.5 [O] tiberius (`rust_mssql` + `bb8`) twin, `go-mssqldb` exists; perf pass. Check: `mssql-ab` `scan` `1.752x` / `scan_rich` `2.775x`; `--repeats 5` `scan` `942 ns` (`1.642x` vs `rust_mssql`), `scan_rich` `872 ns` (`1.704x` vs `rust_mssql`), `pool_read` `184.24 us` (`1.841x` vs `rust_mssql`).
- [x] T2.6 [S] BulkLoadBCP `bulk_insert` (CP encoding, 4B `SMALLDATETIME` `:29.998` rounding, legacy LOB framing, `STATUS_IGNORE|STATUS_EOM` abort). Check: live 100k rows; bench `bulk` `2.10 us/row` (`1.023x` vs `rust_mssql`).

**T3 Follow-ups (Completed)**
- [x] T3.1 Clean-room RFC 1320 `std::crypto::legacy::Md4`, `[MS-NLMP]` NTLMv2 (`tds/ntlm.cx`, §4.2.4 vectors & downgrade rejection), `[MS-TDS]` §2.2.6.4 `FEDAUTH` (`SECURITYTOKEN` + `NONCEOPT` over TLS only), UDP 1434 SQL Browser (`tds/browser.cx`, 1.5s bounded timeout).
- [x] T3.2 PostgreSQL 1D arrays & 6 built-in ranges (`bool[]`..`numeric[]`, `int4range`..`tstzrange`, `dims > 1` stream-safe rejection) live PG 17.
- [x] T3.3 MySQL pipelined `SqlBatch` (`MySqlConn.execute_batch`: `has_buffered_input()`, `stmt_cache` segment pinning, solo barriers + `SERVER_STATUS_IN_TRANS` / `committed_upto_idx`, >4.6 MiB bidirectional TLS/zstd/zlib live tests).

### Wave 3–5 Security, Optimization, & Benchmark Notes (Audited & Verified)

- **Wave 3 (`P3.6`, `M2.5`, `M2.6`, `T1.1`–`T1.3`, `T2.1`–`T2.3`, `T2.6`)**: Added POSIX/`Win10+` `AF_UNIX` Unix sockets (`std::net::unix` with `EAGAIN` backlog retry, `SOCK_CLOEXEC`/`WSA_FLAG_NO_HANDLE_INHERIT`, and `AuthPolicy.secure_transport`), opt-in A6-erased `CompressCodecBox` (`std::sql::mysql::compress::{enable_zlib,enable_zstd}`, keeping `mysql::conn` free of `compress` imports so debug builds exclude `zstd`/`zlib-ng` notices too; rejected by `async_sql`), MariaDB 11 conformance, and full native sync TDS 7.4/8.0 (7.x in-PRELOGIN `TlsSession`, 8.0 ALPN `tds/8.0`, `?trust-cert-sha256`, `sp_prepare`/`sp_execute` cursor safety, `8179`/`586` re-prepare, `ATTENTION` mid-row safety, O(N) incremental `RowStreamState`, `BulkLoadBCP`).
- **Wave 4 (`T2.4`, `T3`)**: Added `AsyncTdsConn` (`std::sql::async_sql/tds.cx`) supporting non-blocking 7.x in-PRELOGIN TLS and 8.0 strict ALPN, `Pool.connect_async` & typed `Pool.connect_{pg,mysql,tds}_async` keeping typed async pools mutually A6-isolated (`test_std_sql_async_link_size`), PG 1D arrays/ranges, RFC 1320 `legacy::Md4` + `[MS-NLMP]` NTLMv2 + `FEDAUTH` `SECURITYTOKEN` (strict TLS gating & URL param cleansing) + UDP 1434 SQL Browser, and MySQL pipelined `SqlBatch` (`t3_*`).
- **Wave 5 (`P3.2`, `M2.4`, `T2.5`, `A4`, `sql_remote`)**: Implemented `RecvBuf.compact()` (`slice::copy_within`), 64 KiB `io_scratch` read-ahead, lazy call controls + `begin_fetch_controls(cx)` (preserving pre-cancels and arming timeout `Sleep` timers before `poll_read`), `Cursor`/`Decimal.parse` fast path, shared numeric scratch, `QueryOneOp<T>`, `AsyncPooledConn.release` fast path guarded by `busy` + `controls_dirty` reset, and TDS packet/RPC scratch reuse. Refreshed `--repeats 5` and A/B benchmarks in `benchmarks/sql_remote/results/2026-12-08-windows-*.{json,md}` (run with `--quiet-wait-min 0` on a shared busy host as flagged by `host_noisy`; zero checksum mismatches).
- **Pool session reset (TDS, fix/tds-reset)**: pool return (`Connection.reset_for_reuse`, async release / drop / `reset_conn_box_async`, `TdsConn.reset_for_reuse`) calls `WireDriver` / `AsyncDriver.mark_session_reset` (default no-op) -> TDS sets `needs_reset`; the next `SQLBatch` / `RPC` / `TransactionManager` request sets `STATUS_RESETCONNECTION` on its first packet only (`packet::write_request_bytes`; never PRELOGIN / LOGIN7 / ATTENTION / BULK_LOAD, never inside a tx), no extra round trip (SqlClient model). Flag cleared once the first packet is written (sync) / flushed (async; restored when the request is dropped unsent, both at the pre-send cancel / timeout and whenever `queue_tds_payload` replaces an unflushed request). On send: mirrored `current_db` / `collation` return to login values, reply `ENVCHANGE` applies on top. The reset frees every prepared handle server-side (verified live: `sp_execute 1` -> 8179) -> statement cache dropped on mark, no `sp_unprepare`; the described NULL-parameter type cache drops too (types came from the old session's #temp tables / database). Cost: every borrow re-prepares its statements (`sp_prepexec` instead of `sp_execute`, plus one `sp_describe_undeclared_parameters` per NULL-typed statement) -> pooled point-lookup workloads (`sql_remote` `pool_read` / `concurrent` on MSSQL) pay the prepare on the first statement of each lease; unavoidable with RESETCONNECTION (SqlClient same), not yet measured (A/B vs the 2026-12-08 MSSQL baseline open). Isolation is not reset by the server -> `restore_isolation` path kept. Checks: `tds_conn_unit` / `async_tds_unit` per-packet status asserts, `tds_live` / `async_tds_live` borrower A/B (LOCK_TIMEOUT, #temp, CONTEXT_INFO, SESSION_CONTEXT, USE, isolation after SNAPSHOT). No opt-out knob (D-TR-1). Follow-ups: PG `DISCARD ALL` / MySQL `COM_RESET_CONNECTION` equivalents; per-pool `session_init` SQL; `TxOptions.lock_timeout`.

## Verification

- Conformance: same `conformance.cx` with backends `pg_native` / `mysql_native` / `tds_native`
  (`CRUX_SQL_CONN` = URL); every native case PASS or SKIP with reason, same as ODBC on that server.
- Differential: `diff.cx` runs one type / edge matrix through ODBC and native on the same server -> rows must match.
- Scripted-server tests: byte scripts fed into sans-IO cores (downgrade, malformed, oversized, out-of-state,
  INFILE, routing loops); one per mitigation.
- Fuzz: `crux fuzz main::parse` per core + lexer; seeds = `sql_wire_tap.py` recordings + spec examples;
  60 s per step, 30 min per target nightly; crashers -> `tests/fuzz/regressions/`.
- Server matrix nightly: PG 16 / 17 / 18, MySQL 8.0 / 8.4 / 9.x, SQL Server 2019 / 2022 (compose profiles).
- Bench: `benchmarks/sql_remote` impls Crux ODBC, Crux native, Rust odbc-api, Rust native (tokio-postgres /
  sqlx / tiberius), Go (pgx / go-sql-driver/mysql / go-mssqldb); workloads insert_bulk, insert_batch,
  select_pk, scan, scan_rich, pool_read, batch, bulk, concurrent (A). Paired, interleaved, NOISY flags, results committed.
- Link-size test: SQLite-only and ODBC-only binaries link no libssl / native driver symbols.
- N0.6 size finding (SQLite-only hello, same compiler, `_LINK_=/MAP`): main 1415168 / 1408000 B (debug /
  release) -> N0.6 tip 1418752 / 1424896. Live `.text` +1 KiB (wire dispatch arms); the rest is `.rdata` of
  dead code: COFF objects carry ~11 shared `.rdata` sections per CGU (no per-constant sections), so strings /
  jump tables of unreferenced functions survive /OPT:REF (e.g. `connector_for_url` messages are in hello,
  the function is not). Fix = compiler data sections for private constants (as `function_sections` does for
  code, `src/codegen/emit.cpp`); until then every std module a program imports pays its constants.

## Risks / why ODBC stays

- Breadth vs mature drivers -> conformance + diff + fuzz + server matrix; ODBC stays as the fallback per server.
- Cancel races (PG cancel may hit the next query) -> request tagging + drain; documented.
- MySQL KILL needs a second authenticated conn (latency, credentials in memory -> `Secret`).
- TDS varchar legacy code pages, PRELOGIN TLS framing, server version drift (PG 3.2, MySQL 9 drops native password).
- Licensing: specs only; MS-TDS under OSP; no GPL / LGPL code read.
- ODBC keeps: Oracle, DB2, Informix, Snowflake, Teradata, Access, any ODBC-only DB; SQL Server Windows
  integrated auth / Kerberos / interactive Entra, LocalDB + named pipes (the always-on test tier), Always
  Encrypted; PG GSSAPI; MySQL Kerberos / LDAP-SASL / Windows plugins.
