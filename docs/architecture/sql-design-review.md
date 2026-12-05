# std::sql design review (2026-12-04)

Scope: `stdlib/std/sql.cx` + `stdlib/std/sql/{error,value,sqlite,odbc,conn,table,pool}.cx`, vendored
`stdlib/std/sys/vendor/sqlite.cx`, `third_party/vendor/sqlite/recipe.toml`, tests in `tests/test_compiler.py`
(`test_std_sql_*`, ~49112-49800). Read-only review; no code changed. Paths below relative to `stdlib/std/sql/`
unless given.

## Verdict

Solid safe core, wrong performance shape. Safety story good (params everywhere, identifier quoting, compile-time
field checks, RAII tx, unfiltered-write guards, System32-only ODBC load). But every query path materializes
`ArrayList<Row>` of owned `NamedCell { name: String, val: SqlValue }` -> 3+ allocs per column per row, name lookup
by linear string compare per field per row -> far from rusqlite / Go perf parity. Two correctness bugs on tx
failure paths (commit failure leaves tx open; ODBC rollback failure can commit). Non-SQLite dialects under-tested
and partly wrong (`LIMIT -1` on Postgres/MySQL, ANSI ODBC text). Ergonomics: verbose params, 4x duplicated
query API, no typed row getter, `transaction()` unusable with closures. No async, no pool health/lifetime.

Grade: SQLite embedded use = usable today; server DBs via ODBC = prototype; perf = not parity.

## Current API at a glance

```crux
var db = try sql::Connection.open_sqlite("app.db");
let p: sql::SqlParam[2] = [sql::SqlParam.of_i64(7), sql::SqlParam.of_text("Aria")];
discard try db.exec("INSERT INTO players (world_id, name) VALUES (?, ?)", &p);
let rows = try db.query<Player>("SELECT * FROM players WHERE world_id = ?", &w7);   // reflection decode
let n = try db.scalar<i64>("SELECT COUNT(*) FROM players", &empty);               // empty: SqlParam[0]
{ var tx = try db.begin(); /* ... */ try tx.commit(); }                             // drop = rollback
var q = try table::select<Player>(); try q.where_eq("level", sql::SqlParam.of_i32(5)); q.limit(10);
let pool = try sql::Pool.sqlite("app.db", sql::PoolConfig.default()); var c = try pool.acquire();
```

Reflection: yes - `decode_row<T>` (value.cx:597-671), `insert_sql` (table.cx:786-824), `SelectQuery.to_sql`
column list (table.cx:306-317), all via `const for` over `meta::fields<T>()`; field-type bound failures are compile
errors (spec E0806, Crux_Language_Spec.md:1018), so no silent skip. Async: none (no `async` in `sql/`).

## Strengths

- Params bound everywhere, never spliced. SQLite `bind_params` checks count vs `sqlite3_bind_parameter_count`
  (sqlite.cx:246-251); text/blob bound `SQLITE_TRANSIENT` (sqlite.cx:276-285) -> no lifetime hazard.
- Identifier quoting per dialect with quote-doubling (value.cx:31-65); identifiers only from compile-time
  annotations / field names; user field strings validated against `T` (`resolve_col`, table.cx:106-123) ->
  query-builder injection surface ~nil. LIMIT/OFFSET bound as params (table.cx:370-381); MSSQL `TOP n` formatted
  from `u64` only (table.cx:294-301).
- Savepoint names whitelisted `[A-Za-z_][A-Za-z0-9_]{0,127}` (conn.cx:720-740) before splicing.
- Unfiltered UPDATE/DELETE refused unless `exec_all` (table.cx:480-482, 574-576). Good DX + safety default.
- RAII `Tx` rollback on drop (conn.cx:366-371); `Savepoint` rollback-to on drop (conn.cx:791-796); MSSQL
  `SAVE TRANSACTION` handled (conn.cx:742-781).
- `decode_row` drops partially-initialized prefix on failure (value.cx:656-666); typed errors for missing /
  extra / null / overflow (value.cx:278-336); `Option<T>` = nullable (value.cx:566-588).
- Sane SQLite defaults: `SQLITE_DQS=0`, FK on, ext loading off (recipe.toml:9-14); busy timeout 5 s
  (sqlite.cx:121); pool WAL default (pool.cx:110-113).
- Implicit statement cache (32 entries, LRU, DDL/PRAGMA invalidation, `SQLITE_SCHEMA` retry) (sqlite.cx:469-601).
- ODBC dynamic load, no link-time dep; `std::dylib` loads System32 / system dirs only (dylib.cx:15) -> no DLL
  planting. ODBC-only binary verified not to link SQLite (test_compiler.py ~49425-49428).
- `Connection`/`SqliteConn`/`OdbcConn` are `Transfer` not `Share` (conn.cx:52, sqlite.cx:49, odbc.cx:310) -> right
  model (like rusqlite `Send + !Sync`). Pool `Mutex+Condvar`, opens new conns outside lock (pool.cx:227-249).

## Issues ranked

### Blockers

B1. **Failed COMMIT leaves tx open, guard disarmed.** `Tx.commit` sets `active = false` before `backend_commit`
(conn.cx:400-405). SQLite `COMMIT` can fail `SQLITE_BUSY` and the tx stays open; drop then skips rollback ->
connection stuck in tx; pooled -> next borrower inherits open tx + held write lock.
Fix: set `active = false` only after commit ok; on error keep active so drop rolls back. Also on pool return check
`sqlite3_get_autocommit(db) == 0` (bind it; not in vendor bindings, sqlite.cx vendor has 29 fns) -> rollback or
discard conn. Same for ODBC: track `in_tx` flag on `OdbcConn`.

B2. **ODBC rollback failure can COMMIT.** `rollback_tx` re-enables autocommit unconditionally after
`SQLEndTran(ROLLBACK)` (odbc.cx:1003-1017). ODBC spec: switching to autocommit commits any open tx. Commit path
same pattern (odbc.cx:984-998). Fix: re-enable autocommit only after `SQLEndTran` success; on failure mark
connection broken (pool discards it).

B3. **Row materialization perf shape.** Every query -> `ArrayList<Row>`; per cell: column name copied byte-by-byte
into `ArrayList` + `from_utf8_lossy` (sqlite.cx:351-352, 78-96) then copied again into `NamedCell.name`
(value.cx:226-228); TEXT copied byte-by-byte `push` loop (sqlite.cx:368-375), BLOB same (sqlite.cx:395-404);
`String.from_sql` copies again (value.cx:510). Decode: `find_col` linear strcmp per field per row
(value.cx:255-264, 633) -> O(fields x cols) per row. `query_one` / `scalar` materialize full result to detect >1
row (conn.cx:256-287). ODBC same (`fetch_next_row` pushes name per cell, odbc.cx:744-815).
Fix (core redesign, see R1): decode straight from statement - resolve column->field index map once per result
set (cache per prepared stmt), then per row call `sqlite3_column_*` into fields; names never copied per row; bulk
`extend_from_slice` from column pointer; `query_one` steps at most twice; zero-copy borrowed views
(`StringView from rows`, `Slice<u8> from rows`) valid until next `step`, like rusqlite `ValueRef` / Go `RawBytes`.

### Major

M1. **`LIMIT -1` emitted for Postgres + MySQL.** Offset without limit -> `LIMIT -1 OFFSET ?` for every non-MSSQL
dialect (table.cx:377-379). Postgres rejects negative LIMIT; MySQL syntax error. Fix: SQLite `LIMIT -1`, Postgres
omit LIMIT, MySQL `LIMIT 18446744073709551615`. Add per-dialect golden tests of `to_sql` output.

M2. **ODBC text is ANSI, not UTF-8/UTF-16.** Uses `SQLDriverConnectA` / `SQLPrepareA` / `SQLDescribeColA`
(odbc.cx:243-249), binds text `SQL_C_CHAR`/`SQL_VARCHAR` (odbc.cx:517-528), reads `SQL_C_CHAR` then strict
`from_utf8` (odbc.cx:799-813). On Windows code page != UTF-8 -> non-ASCII corrupts or errors; MSSQL `NVARCHAR`
compared with `VARCHAR` param -> implicit conversion, index scan. Fix: W APIs + `SQL_C_WCHAR` / `SQL_WVARCHAR`,
UTF-16 transcode at boundary (std has `WString`).

M3. **No ODBC statement reuse.** `OdbcConn.exec` / `query_rows` alloc + `SQLPrepare` + free per call
(odbc.cx:597-601, 844-858); bind slots + text copy per exec (odbc.cx:466-479, 517-520). Each call = extra server
round trip on MSSQL/Postgres. Fix: LRU stmt-handle cache like SQLite path; reuse slot buffers.

M4. **Error model too coarse for real apps.** Only primary SQLite code (no `SQLITE_OPEN_EXRESCODE` /
`sqlite3_extended_errcode`, which is bound but unused: vendor/sqlite.cx:65-66); ODBC SQLSTATE only inside `detail`
string (odbc.cx:277-286). No portable kinds `unique_violation`, `fk_violation`, `busy`/`locked`,
`serialization_failure`/`deadlock` (retry), `connection_lost`. Fix: add `sqlstate: u8[5]?`, `extended_code`,
kinds above, `is_retryable()`; keep column name in its own field instead of overwriting `detail`
(value.cx:644-648 replaces e.g. "invalid enum discriminant" with column name).

M5. **Pool lacks lifecycle.** No health check / test-on-acquire, no `max_lifetime`, no `idle_timeout`, no
`min_idle`, no broken-conn detection (pool.cx:182-251); drop returns conn unconditionally (pool.cx:87-101) incl.
after failed tx (B1/B2) or raw `BEGIN`. Dead ODBC conns stay forever. Fix: `PoolConfig { max_lifetime,
idle_timeout, test_on_acquire, on_acquire hook }`, `Connection.is_broken()` set on comm-link SQLSTATE `08xxx`,
reset check on return (autocommit state), metrics (wait time, timeouts). `PooledConn` exposes only
`exec_sv`/`query_rows_sv` (pool.cx:299-309) -> typed `query<T>`/`scalar` need `.conn()`.

M6. **Parameter ergonomics.** Fixed-size `SqlParam[N]` arrays with `SqlParam.of_xxx` per value, plus
`let empty: SqlParam[0] = []` for every DDL (test_compiler.py ~49160-49195). rusqlite `params![a, b]`, sqlx
`.bind(a)`, Dapper anonymous objects all shorter. Fix: accept `Slice<&SqlEncode>` (dyn ref, no alloc) so
`db.exec(sql, &[&world_id, &name])`; `exec0`/default-empty overload; bind from struct via reflection
(`db.exec_with(sql, &args_struct)` named `:field` params).

M7. **Raw-string injection door.** `exec`/`query` take any `Text` (conn.cx:149, 171) -> `$"... {user}"`
interpolation compiles. Fix: lint (G-level) warning when interpolated string / runtime-built `String` reaches a
`sql` text param; offer `SqlText` type constructible only from literals or builder (`sqlx::query!` /
Go `vet` analog).

M8. **u64 encode silently wraps.** `u64.to_sql_param` = `*self as i64` (value.cx:470-473); doc claims "clamp".
Values > i64::MAX stored negative; decode then fails `narrowing_overflow` -> silent round-trip break. Fix: make
`SqlEncode` fallible (`fails SqlError`) or encode big u64 as text / reject.

M9. **No temporal / decimal types.** `SqlValue` = null/bool/i64/f64/text/bytes (value.cx:105-118). ODBC DECIMAL,
DATE, TIMESTAMP fall to text (odbc.cx:796-816); `f64.from_sql` rejects text (value.cx:478-487) -> DECIMAL column
cannot decode to number. Fix: `SqlDecode`/`SqlEncode` for `std::time` types (ISO-8601 text / unix on SQLite,
`SQL_C_TYPE_TIMESTAMP` on ODBC), a `Decimal` (or text-preserving `SqlDecimal`), UUID, JSON.

M10. **`transaction()` unusable.** Takes `fn(&mut Tx): Result<R, SqlError>` (conn.cx:391) = plain fn pointer ->
non-capturing closures only (spec Crux_Language_Spec.md:751); untested. Fix: `<F: FnOnce(&mut Tx): R fails
SqlError>`; add retry-on-busy variant.

M11. **FULLMUTEX cost with exclusive ownership.** All opens pass `SQLITE_OPEN_FULLMUTEX` (sqlite.cx:132, 172, 180)
though `&mut self` already serializes -> mutex enter/leave per API call (each bind/column/step). Fix:
`SQLITE_OPEN_NOMUTEX` (multi-thread mode; recipe keeps `THREADSAFE=1`, recipe.toml:9), as rusqlite does.

M12. **Test coverage thin outside SQLite happy path.** 3 tests (test_compiler.py:49112, 49396, 49430). ODBC =
connect-fails smoke only; no live Postgres/MSSQL/MySQL; no dialect golden tests for postgres/mysql SQL text (M1
would have been caught); no B1/B2 failure injection; no fuzz of `decode_row`/`is_cache_invalidating_sql`; no perf
bench vs rusqlite/Go; pay-for-what-you-use only checked for raw `OdbcConn`, not `Connection.connect_odbc` (the
`Backend` enum holds both, conn.cx:32-35, so its drop likely pulls SQLite - unverified).

### Minor

m1. Query API duplicated 4x: `query`/`query_one`/`scalar`/`scalar_opt` on `Connection` (conn.cx:171-313), `Tx`
(455-544), `Statement` (621-680), `Savepoint` (882-957); `find` twice (conn.cx:187-252 vs table.cx:587-607);
`SelectQuery.all/one/*_tx` vs `fetch_all/fetch_one` (table.cx:633-747). Fix: interface default methods on
`SqlExecutor` (spec allows, Crux_Language_Spec.md:1020); drop `_tx` twins.
m2. Inconsistent text params: `exec<S: Text>` vs `query(sql: StringView)` (conn.cx:149 vs 171).
m3. `scalar` returns `multiple_rows` for column count != 1 (conn.cx:283) - wrong kind; add `column_count`.
m4. `decode_row` returns `missing_column` for hidden fields (value.cx:598-600); table helpers use
`missing_table_metadata` (table.cx:71-72). Pick one.
m5. Stmt cache: `remove(i)` + `push` + `String.from(sql)` alloc on every hit (sqlite.cx:520-547); evict `remove(0)`
shifts. Fix: keep entry in place, move-to-front index, hash key; no realloc on hit.
m6. Cache cleared on any DDL/PRAGMA (sqlite.cx:552-556) - `prepare_v2` already re-prepares on schema change; clear
is cost without benefit (keep SCHEMA retry).
m7. `SqlError.eq` via `starts_with` + len (error.cx:160-164); String has `Eq` now (commit 4b5a858) -> use it.
`SqlError.of` allocates summary String per error (error.cx:142-144) -> make detail `String?`.
m8. Savepoints only from `Tx`; no `Savepoint.savepoint` nesting, no auto-generated names (conn.cx:801-814).
m9. No isolation level / read-only tx API (`begin` = `BEGIN IMMEDIATE` / ODBC autocommit off, conn.cx:315-335).
m10. `Connection.last_insert_rowid` null on ODBC (conn.cx:110-119); `insert_auto` returns row count, not id
(table.cx:835-838). Fix: `insert_returning_id` via `RETURNING` (SQLite >= 3.35, Postgres), `OUTPUT INSERTED`
(MSSQL), `LAST_INSERT_ID()` (MySQL).
m11. ODBC dialect user-declared, not detected (odbc.cx:338) -> mismatch = broken SQL. Detect via
`SQLGetInfo(SQL_DBMS_NAME)`, keep override.
m12. `is_odbc_available` dlopens every call (odbc.cx:192-201); each `OdbcConn` dlopens + resolves 17 symbols
(odbc.cx:351-352). Cache `OdbcApi` in a `Once`.
m13. `quote_ident` UTF-8 failure -> empty string (value.cx:57-64): unreachable but silent; assert instead.
m14. `PooledConn.conn()` after release = `assert` + `while(true){}` (pool.cx:278-284). Use `unreachable`.
m15. `decode_enum` call site verbose: `sql::decode_enum<Role, u8, fn(u8): Role?>(val, fn ...)`
(test_compiler.py ~49458). Derive `SqlDecode`/`SqlEncode` for `enum: uN` via reflection default bodies.
m16. Busy timeout hardcoded 5000 at open (sqlite.cx:121); no open-options struct (URI, NOFOLLOW, EXRESCODE,
`synchronous`, cache size, `mmap_size`).
m18. Multi-statement SQL silently truncated: `sqlite3_prepare_v2(..., pzTail = null)` (sqlite.cx:223) compiles
only first statement; `exec("CREATE A; CREATE B")` runs A, ignores B, returns ok. Fix: pass tail, error if
non-whitespace remains; add explicit `exec_batch`.
m17. Strict UTF-8 on SQLite TEXT fails whole query (sqlite.cx:376-389). Fine default; offer lossy / bytes access.

## Missing vs best-in-class

| Feature | rusqlite | sqlx | Go database/sql (+sqlx) | ADO.NET/Dapper/EF | std::sql |
|---|---|---|---|---|---|
| Typed row getter `row.get::<T>(idx/name)` | yes | yes | Scan | GetFieldValue | no (`get_at` -> `&SqlValue`) |
| Zero-copy column view | ValueRef | borrowed decode | RawBytes | GetBytes/stream | no |
| Struct mapping | serde_rusqlite | FromRow derive | sqlx StructScan | Dapper | yes (reflection) |
| Compile-time SQL check | - | query! macros | vet | EF LINQ | no |
| Short params | params![] | .bind() | variadic any | anon object | no |
| Named params | yes | db-specific | sql.Named | @name | no |
| Prepared stmt cache | prepare_cached | per-conn | Stmt per conn | pooled | SQLite only |
| Async | - | yes | ctx cancel | Async APIs | no |
| Cancellation / timeouts | interrupt | yes | context | CommandTimeout | no (`sqlite3_interrupt`, `SQLCancel` unbound) |
| Pool health / lifetime | r2d2 | yes | SetConnMaxLifetime/Idle | yes | no |
| Isolation levels | TransactionBehavior | yes | TxOptions | IsolationLevel | no |
| Batch / bulk insert | execute_batch, Appender-like | QueryBuilder push_values | - | SqlBulkCopy | no |
| Multi-statement script | execute_batch | raw_sql | - | yes | no (prepare_v2 runs first stmt only) |
| Migrations | rusqlite_migration | migrate! | goose ext | EF migrations | no |
| Date/time, decimal, UUID, JSON | features | yes | driver | yes | no |
| Backup / blob I/O / hooks / UDFs | yes | - | - | - | no |
| Native Postgres/MySQL wire drivers | - | yes | pgx | Npgsql | no (ODBC only) |
| Rows affected + returning id | yes | yes | LastInsertId | Scalar | SQLite only |
| Constraint-violation detection | ErrorCode | is_unique_violation | driver err | SqlException.Number | no |

## Recommended roadmap (ordered by impact)

1. **R1 Fix tx failure semantics (B1, B2) + pool return reset.** Guards stay armed on commit failure; ODBC
   autocommit only after successful EndTran; bind `sqlite3_get_autocommit`; pool discards conns left in tx or
   marked broken. Failure-injection tests (busy COMMIT, forced rollback error).
2. **R2 Streaming decode redesign (B3).** Single core: `Rows` cursor with per-result `ColumnMap<T>` (column->field
   index computed once, cached on stmt); `next_as<T>` decodes directly from `sqlite3_column_*` / ODBC bound
   buffers; `query`/`query_one`/`scalar` built on cursor (`query_one` = 2 steps max); borrowed views `from rows`;
   `Row` kept only as dynamic fallback with names stored once per result (shared `ArrayList<String>` header).
   Bench vs rusqlite + Go `database/sql`+modernc/mattn on 1M-row scan, point lookup, insert loop; target parity.
3. **R3 Dialect correctness + golden tests (M1, m11).** Per-dialect SQL snapshots for every builder; dialect
   auto-detect; CI job with real Postgres/MySQL/MSSQL (containers) via ODBC.
4. **R4 Error model v2 (M4).** sqlstate + extended code + portable kinds + `is_retryable`; column field.
5. **R5 Param/API ergonomics (M6, M10, m1, m2, m15, typed getters).** `&[&SqlEncode]` params, empty-param
   overloads, closure `transaction` with retry, `SqlExecutor` default methods (dedupe 4x), `row.get<T>(name)`,
   enum derive, named params from struct.
6. **R6 ODBC Unicode + stmt cache (M2, M3, m12).** W APIs, UTF-16 binding, handle cache, `OdbcApi` once.
7. **R7 Pool lifecycle (M5).** max_lifetime, idle_timeout, test_on_acquire, min_idle, metrics, `Pool.transaction`.
8. **R8 Types (M8, M9).** Fallible encode, time/date/timestamp, decimal, UUID, JSON codecs.
9. **R9 Injection lint + `SqlText` (M7).** Lint interpolated/runtime strings into SQL text; literal-only type for
   opt-in strict mode.
10. **R10 SQLite perf knobs (M11, m5, m6, m16).** NOMUTEX, cache without realloc, open options struct, pragmas
    (`synchronous=NORMAL` under WAL), `execute_batch`, `sqlite3_interrupt` + statement timeout.
11. **R11 Async story.** Sync core stays (rule 11b: no required runtime). Add `std::sql::task` adapter: blocking
    work on dedicated worker threads per conn (SQLite) awaited from `std::task` futures; `Pool.acquire_async`
    with waker queue instead of `Condvar` (pool.cx:206 blocks executor). Later: native async Postgres wire
    driver (`std::sql::pg`, pure Crux, TLS via std) - removes ODBC dependency for the most common server DB.
12. **R12 Extras.** Migrations runner (embedded, versioned, checksummed), SQLite backup / incremental blob I/O /
    UDF / update hooks, bulk insert builder (`INSERT ... VALUES (...),(...)` chunked by param limit; MSSQL bulk
    copy), compile-time query checking against a schema file (sqlx-offline analog via reflection + build step).
13. **R13 Pay-for-what-you-use proof (M12).** Test `Connection.connect_odbc`-only binary has no SQLite notices; if
    it links, split `Backend` via generic `Connection<B: Driver>` or link-on-use stubs; size gate vs C twin.

## Implementation notes (2026-12-04, branch fix/sql-correctness)

Done: R1, R3, R4, R6, R8 (M8 + numeric-text part of M9). Not in scope: R2, R10 (perf; separate bench branch first).

- **R1 (B1, B2, pool reset).** `Tx.commit` disarms guard only after backend commit ok -> failed `COMMIT` (busy) keeps tx;
  retry or drop-rollback. ODBC: autocommit re-enabled only after `SQLEndTran` ok; failure -> conn `broken`, every
  op refuses, pool discards. SQLite pool return checks `sqlite3_get_autocommit` (now bound) -> rollback or discard.
  Tests: `test_std_sql_tx_failure_semantics` (busy COMMIT), `test_std_sql_odbc_localdb_tx` (killed session mid-tx).
- **R3 (M1, m11).** Offset w/o limit: SQLite `LIMIT -1`, MySQL `LIMIT 18446744073709551615`, Postgres no LIMIT.
  MSSQL `OFFSET` w/o `ORDER BY` stays `unsupported_dialect_feature` (decision: no silent `ORDER BY (SELECT NULL)`,
  nondeterministic paging). `connect_odbc_auto` / `Pool.odbc_auto` read `SQL_DBMS_NAME`; unknown DBMS ->
  `unsupported_dialect_feature`. Golden: `tests/fixtures/sql_dialect`.
- **R6 (M2, M3, m12).** All ODBC text through W APIs as UTF-16 (`encode_wide` / `decode_wide`, strict, NUL refused,
  bounded lengths). Text params `SQL_C_WCHAR`/`SQL_WVARCHAR`; > 4000 units -> `SQL_WLONGVARCHAR`, binary > 8000 ->
  `SQL_LONGVARBINARY` (fixes pre-existing HY104 on large params). Stmt cache: 32-entry LRU of prepared handles for
  SELECT/INSERT/UPDATE/DELETE/WITH; cleared on other SQL, on broken conn, at tx end when driver reports
  `SQL_CB_DELETE`. Driver manager loaded once (`Once<OdbcRuntime>`).
- **R4 (M4).** `SqlError` + `extended_code`, `sqlstate: u8[5]?`, `cause: SqlCause`, `column`. Classifiers
  `error::sqlite_cause` / `error::odbc_cause` (pure, unit-tested). SQL Server 547 (FK or CHECK) ->
  `constraint_violation` (no localized-text parsing). `is_retryable` = busy / locked / deadlock / serialization /
  timeout; `connection_lost` not retryable on same conn.
- **R8 (M8, M9 part).** `SqlEncode.to_sql_param` now `fails SqlError`; `u64 > i64::MAX` -> `narrowing_overflow`
  (was stored negative). `f64.from_sql` accepts numeric text (ODBC DECIMAL / NUMERIC).

Deferred:
- ODBC pool reset cannot see a raw `BEGIN TRAN` issued through `exec` (no portable "in tx" query; MSSQL
  `@@TRANCOUNT` is dialect-specific) -> R7 pool lifecycle (`on_release` hook / test-on-return).
- ODBC conn not auto-marked broken on `connection_lost` errors outside tx end -> R7.
- Temporal (DATE / TIMESTAMP), `Decimal`, UUID, JSON codecs (rest of M9): std has no calendar / decimal type yet ->
  needs `std::time` civil-date + decimal design first; R8 follow-up.
