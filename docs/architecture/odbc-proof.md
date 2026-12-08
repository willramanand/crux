# ODBC backend: prototype -> proven

## Problem

`std::sql` shipped an ODBC backend (`stdlib/std/sql/odbc.cx`) tested only against LocalDB through
a handful of `test_compiler.py` cases. No run against real server DBs (SQL Server, PostgreSQL,
MySQL), no shared conformance suite with SQLite, and gaps vs Rust / Go clients: temporal /
decimal / uuid types, insert-returning-id, query timeout + cancel, transaction isolation /
read-only, batch insert, and no perf comparison. Background: `sql-design-review.md`,
`sql-perf.md`.

## Approach

1. **Test infra.** `tests/sql_servers/docker-compose.yml` (SQL Server 2022, PostgreSQL 17,
   MySQL 8.4 on ports 51433 / 55432 / 53306) driven by `scripts/sql_servers.py up|down|status`.
   `tests/sql_backends.py` picks an installed ODBC driver per server and builds connection
   strings; each backend skips with a reason when its server or driver is missing. Docker is
   never needed for the default suite: LocalDB + SQLite cover the always-on tier.
2. **Conformance.** `tests/fixtures/sql_conformance/conformance.cx`: one Crux program, one case
   per behavior (types round trip, NULLs, unicode, large values, errors -> `SqlCause`,
   transactions / savepoints, statement cache, pool, broken connection, timeout / cancel, tx
   options, batch insert), run per backend from `test_std_sql_conformance_*`. Per-dialect SQL
   lives in small helpers (`slow_sql`, `level_now`, DDL types). Fixes it drove: argument-count
   checks, NULL bound as the marker's type, DDL / SET via `SQLExecDirect`, lost connection ->
   `broken`, PG / MySQL SQLSTATE mapping, chunk reads bounded by server-claimed lengths.
3. **Features.**
   - `Date` / `Time` / `Timestamp` / `Decimal` / `Uuid` (`types.cx`): params bind as ODBC
     structs / text, decode from native C types; SQLite stores ISO text.
   - `insert_returning_id`: `OUTPUT INSERTED.<id>` (SQL Server), `RETURNING` (PostgreSQL,
     SQLite), `LAST_INSERT_ID()` (MySQL); ODBC skips row-count-only results to reach the row.
   - `Connection.set_query_timeout(Duration?)` + `cancel_handle(): SqlCancel` (`control.cx`).
     SQLite: progress handler deadline + `sqlite3_interrupt`; ODBC: `SQL_ATTR_QUERY_TIMEOUT`
     (seconds, rounded up) + `SQLCancel` on the in-flight statement. Both map to
     `SqlCause.cancelled`.
   - `Connection.begin_with(&TxOptions { isolation, read_only })`: SQL Server via connection
     attributes (snapshot = `SQL_COPT_SS_TXN_ISOLATION`), restored after commit / rollback;
     PostgreSQL / MySQL via `SET TRANSACTION`; SQLite: `PRAGMA query_only` for read-only.
     `SqlCause.read_only` from SQLSTATE 25006 / `SQLITE_READONLY`.
   - `Connection.insert_many` / `insert_many_auto` / `Tx.*`: chunked multi-row
     `INSERT ... VALUES` sized per dialect (SQL Server 2000 params and <= 1000 rows, SQLite 32766,
     PostgreSQL / MySQL 65535 params).
4. **Bench.** `benchmarks/sql_remote/` twins (Crux, Rust odbc-api, Go go-mssqldb) + `run.py`
   (paired, interleaved, NOISY flags). It found that explicit `prepare` bypassed the ODBC
   statement cache (fixed, below). After the fix (paired medians vs Crux, noisy shared host):
   insert / select_pk / pool_read at parity with odbc-api and go-mssqldb; row-wise `scan` ~25%
   behind odbc-api (next target: per-column `SQLGetData` cost, column-wise fetch).

## File map

| file | role |
|---|---|
| `stdlib/std/sql/odbc.cx` | ODBC backend: binding, decode, chunked reads, stmt cache, timeout / cancel, tx options |
| `stdlib/std/sql/sqlite.cx` | SQLite: deadline / interrupt, read-only tx |
| `stdlib/std/sql/control.cx` | `SqlCancel`, shared cancel target (mutex-guarded) |
| `stdlib/std/sql/types.cx` | `Date`, `Time`, `Timestamp`, `Decimal`, `Uuid` |
| `stdlib/std/sql/value.cx` | `SqlParam` / `SqlValue` variants, `IsolationLevel`, `TxOptions` |
| `stdlib/std/sql/conn.cx` | `Connection` / `Tx` API: `begin_with`, `insert_returning_id`, `insert_many*`, timeout / cancel |
| `stdlib/std/sql/error.cx` | `SqlCause.cancelled` / `read_only`, PG / MySQL SQLSTATE mapping |
| `tests/sql_servers/`, `scripts/sql_servers.py`, `tests/sql_backends.py` | docker servers + backend discovery |
| `tests/fixtures/sql_conformance/` | shared conformance suite + type unit tests |
| `benchmarks/sql_remote/` | Remote SQL bench twins (ODBC + native + async + Rust + Go) + `run.py`, results |

## Verification

- Gate: `CRUX_TEST_TIMEOUT_SCALE=2 python tests/test_compiler.py build/cruxc.exe <tmp> -k test_std_sql`
  (SQLite + LocalDB always; docker servers when up).
- Full conformance with servers: `python scripts/sql_servers.py up` then the gate. Passing on this
  host (2026-12-05): SQLite, LocalDB, SQL Server 2022 (ODBC Driver 18), PostgreSQL 17
  (psqlODBC "PostgreSQL Unicode(x64)"), MySQL 8.4 (Connector/ODBC 9.5 Unicode).
- Bench: `python benchmarks/sql_remote/run.py [--server mssql|postgres|mysql]` ->
  `benchmarks/sql_remote/results/`.

## Security note (untrusted server input)

The server (and the driver) is untrusted for sizes and counts:

- Variable-length column reads: `SQLGetData` loops in chunks; a server-claimed total length only
  hints the reservation, capped at `MAX_RESERVE_HINT` (16 MiB); real growth follows bytes actually
  returned. A chunk that returns no data and no progress fails (`no_progress_error`) instead of
  spinning. Long text columns ask for the length first; only a claimed length <= 16 MiB sizes a
  one-call buffer (bigger / unknown lengths stream in chunks), and a value longer than claimed
  keeps streaming rather than trusting the claim.
- Result-set skipping (row-count-only results before the `OUTPUT` / `RETURNING` row) stops after
  `MAX_SKIPPED_RESULTS` (4096).
- `Decimal.parse` rejects anything outside its grammar and exponents beyond 131072
  (`MAX_DECIMAL_EXPONENT`), so `1e999999999` cannot expand to a huge digit string.
- `insert_returning_id`'s `id_column` must be a plain identifier (else `invalid_argument`);
  table / column names are quoted per dialect.
- Query timeout: `Duration` -> whole seconds, rounded up, clamped to `u32` max before
  `SQL_ATTR_QUERY_TIMEOUT`.
- Cancel: `SqlCancel` holds no raw handle; it goes through the connection's mutex-guarded target,
  set only while a call is in flight and cleared before the statement / connection is freed, so a
  cancel never touches a freed handle.
- `insert_many`: chunk size bounded by the dialect's parameter / row limits; parameter count per
  chunk = rows x columns <= limit, no unbounded SQL string growth per chunk.
- Tests: `test_std_sql_odbc_localdb_unicode_cache` section 8 (100 row-count results skipped,
  5000 refused; a 20 MB value read whole past the 16 MiB reservation cap; a timeout beyond `u32`
  seconds clamps and statements still run); decimal grammar / exponent in `types_unit.cx`;
  identifier check, cancel / timeout and batch chunking in the conformance suite. The
  no-progress chunk guard needs a misbehaving driver to trigger: covered by review only.

## Implementation notes

- **Statement cache + explicit prepare** (bench finding). `OdbcConn.prepare` allocated a fresh
  handle per call and freed it on drop; only `exec` / `query_rows` used the per-connection cache.
  Prepare-per-request (pooled handler) paid an extra round trip: `pool_read` ~2x slower than Rust
  / Go. Now DML / query statements come from the cache and go back on drop (`SQL_CLOSE` +
  `SQL_RESET_PARAMS`) unless an execution failed or the connection broke; DDL stays uncached.
  Regression guard in `test_std_sql_odbc_localdb_unicode_cache` (section 7).
- **insert_many as methods.** A generic free function `fn<ref E>(e: &mut E, values: Slice<T>)` hits
  E0204 at user call sites when `E` is a ref struct (`Tx`); methods taking `Slice<T>` do not, and
  methods cannot be added to `Tx` from `table.cx`. So the batch code lives in `conn.cx`.
  Compiler limitation worth a follow-up.
- **SQL Server read-only** is only the `SQL_ATTR_ACCESS_MODE` hint; SQL Server does not enforce it
  (writes succeed). Documented on `TxOptions.read_only`; the conformance case skips the
  enforcement check for SQL Server only.
- **Snapshot isolation** needs `ALLOW_SNAPSHOT_ISOLATION ON` on the database (the test toggles it on
  tempdb via `QUOTENAME(DB_NAME())`); PostgreSQL maps snapshot to REPEATABLE READ; MySQL returns
  `unsupported_dialect_feature`.
- **PostgreSQL / MySQL run findings** (first run with real drivers, all fixed + covered by the
  conformance suite):
  - psqlODBC returns `NUMERIC` results (`SUM(bigint)`) as text: integer getters now accept
    integral text (sign, digits, all-zero fraction) with range checks.
  - psqlODBC reports a killed backend as HY000 native 1: errors now also query
    `SQL_ATTR_CONNECTION_DEAD`, so the connection is marked broken / dropped by the pool.
  - Connector/ODBC 9.5 reports server errors as HY000; native numbers map the cause (1062 unique,
    1451/1452 FK, 1048 NOT NULL, 3819 CHECK, 1213 deadlock, 3024 timeout, 1317 cancel, 1792
    read-only).
  - Connector/ODBC re-sends a non-BMP character whose surrogate pair straddles two `SQLGetData`
    chunks (corrupt long text, indicator still consistent). Long text columns (declared size 0 or
    > 4095) now probe the length (`BufferLength` 0) and read up to 16 MiB in one call.
  - MySQL UPDATE counts changed rows unless `FOUND_ROWS=1` (set in `tests/sql_backends.py`; a
    connection-string option the user picks); `SET TRANSACTION` applies to the next
    transaction only, as `TxOptions` uses it.
- **SQLite timeout in release builds**: the clientdata key was a pointer into a `const` array
  temporary, dangling in release builds (timeout surfaced as `cancelled`). Now a `static`; the
  SQLite conformance test also runs `timeout_cancel` from a `--release` build.
- `third_party/vendor` gen `--check` drift predates this work.
- **Bench limits**: Go uses native TDS (different stack); no column-wise / array fetch on either
  ODBC side. See `benchmarks/sql_remote/README.md`.
