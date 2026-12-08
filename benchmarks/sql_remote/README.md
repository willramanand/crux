# Remote SQL bench: Crux `std::sql` (native + async + ODBC) vs Rust vs Go

Paired benchmark of Crux `std::sql` against real database servers (the docker containers from
`scripts/sql_servers.py`): PostgreSQL 17 (default), MySQL 8.4 (`--server mysql`), and SQL Server
2022 (`--server mssql`).

## Implementations

| impl | dir | client stack | servers |
|---|---|---|---|
| `crux_native` | `crux/native.cx` | `std::sql::Connection` (`postgres://` / `mysql://`), `SqlBatch`, `Tx.bulk_insert<T>`, `Pool.connect` | PostgreSQL, MySQL |
| `crux_async` | `crux/async.cx` | `std::sql::AsyncConnection` + `Pool.acquire_async` + `OsReactor` + `LocalExecutor` | PostgreSQL, MySQL |
| `crux_odbc` | `crux/odbc.cx` | `std::sql::Connection.connect_odbc` + `Pool.odbc` | PostgreSQL, MySQL, SQL Server |
| `rust_pg` | `rust/src/bin/rust_pg.rs` | `tokio-postgres` + `deadpool-postgres` (`BinaryCopyInWriter`, `try_join_all` pipeline) | PostgreSQL |
| `rust_sqlx` | `rust/src/bin/rust_sqlx.rs` | `sqlx` (`MySqlPool`, `runtime-tokio`) | MySQL |
| `rust_mysql` | `rust/src/bin/rust_mysql.rs` | `mysql` sync crate (`Conn`, `Pool`) | MySQL |
| `rust_odbc` | `rust/src/bin/rust_odbc.rs` | `odbc-api` 30.1.0 (`Cargo.lock`) | PostgreSQL, MySQL, SQL Server |
| `go` | `go/main.go` | `pgx/v5` + `pgxpool` (PG) / `go-sql-driver/mysql` (MySQL) / `go-mssqldb` (MSSQL) | PostgreSQL, MySQL, SQL Server |

## Usage

```sh
python scripts/sql_servers.py up                        # start PG 55432, MySQL 53306, MSSQL 51433
python benchmarks/sql_remote/run.py --server postgres   # -> results/<date>-<host>-postgres.json + .md
python benchmarks/sql_remote/run.py --server mysql      # -> results/<date>-<host>-mysql.json + .md
python benchmarks/sql_remote/run.py --server mssql      # -> results/<date>-<host>-mssql.json + .md
python benchmarks/sql_remote/run.py --smoke             # tiny sizes, 1 repeat, no results file
python benchmarks/sql_remote/run.py --workloads concurrent --repeats 5
python scripts/sql_servers.py down
```

Unreachable server -> prints a skip and exits 0. Missing ODBC driver skips only `*_odbc` twins.
Never part of the default test suite.

## Workloads

1. `insert_bulk` (5k): prepared single-row `INSERT`s in 1 transaction (`check = COUNT(*)`).
2. `insert_batch` (5k): chunked multi-row `INSERT ... VALUES` (`Tx.insert_many` / 400-row chunks) in 1 tx.
3. `select_pk` (5k on 10k rows): prepared point lookups by primary key (`SELECT i, s, r, b ... WHERE id = ?`).
4. `scan` (50k rows): full table scan decoded into structs.
5. `scan_rich` (50k rows): full scan across `bool`, `i32`, `i64`, `f64`, `Decimal`/`NUMERIC(18,4)`, `Date`, `Timestamp(6)`, `Uuid`, `Bytea`/`VARBINARY(32)`, and `NULL`s (`Rows.next_as<RichRec>` in Crux).
6. `pool_read` (20k ops across 4 threads): concurrent point lookups over a warmed pool.
7. `batch` (5k ops): 50-op heterogeneous batches (25 `INSERT` + 25 `SELECT` per batch via `SqlBatch` / `pgx.Batch` / `tokio-postgres` pipeline / tx loop on MySQL/ODBC).
8. `bulk` (100k rows): PG binary `COPY` (`bulk_insert<T>` / `CopyFrom` / `BinaryCopyInWriter`) and MySQL chunked multi-row `INSERT`.
9. `concurrent` (20,480 ops, 256 concurrent tasks on 1 OS thread over a 32-conn pool): `crux_async` (`OsReactor` + `LocalExecutor`) vs `tokio-postgres` / `sqlx` (`current_thread`) vs Go (`GOMAXPROCS=1`).

Every workload prints `check=`; `run.py` flags any checksum mismatch across twins.

## Fairness notes

- Plaintext TCP on localhost (`sslmode=disable` / `ssl-mode=DISABLED` / `tls=false`) so all native twins measure identical wire framing without TLS noise or local cert dependencies.
- `run.py` rotates implementation order every round, waits for a quiet host, logs CPU load per round, flags cells with spread > 25% as `NOISY`, and computes per-round paired ratios (`> 1.00 = Crux faster`).
