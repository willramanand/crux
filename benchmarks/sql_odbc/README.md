# SQL Server bench: Crux `std::sql` (ODBC) vs Rust odbc-api vs Go go-mssqldb

Paired benchmark of the Crux `std::sql` ODBC backend against a real SQL Server 2022 (the docker
container from `scripts/sql_servers.py`, `tempdb`):

| impl | dir | client stack |
|---|---|---|
| Crux | `crux/main.cx` | `std::sql` (`Connection`, `Statement`, `Rows.next_ref`, `Tx.insert_many`, `Pool.odbc`) over ODBC Driver 17/18 |
| Rust | `rust/` | `odbc-api` 30.1.0 (pinned, `Cargo.lock`) over the same ODBC driver |
| Go | `go/` | `database/sql` + `github.com/microsoft/go-mssqldb` (native TDS, `CGO_ENABLED=0`) |

PostgreSQL (`pgx`) is not part of the bench: Crux has no native PostgreSQL driver, and the ODBC
PostgreSQL path needs psqlODBC, which the bench host lacks. Recorded as a skip in every result.

## Usage

```
python scripts/sql_servers.py up mssql              # docker SQL Server on 127.0.0.1:51433
python benchmarks/sql_odbc/run.py                   # 5 interleaved repeats -> results/<date>-<host>.json + .md
python benchmarks/sql_odbc/run.py --smoke           # tiny sizes, 1 repeat, no files written
python benchmarks/sql_odbc/run.py --workloads pool_read --threads 8 --repeats 9
python scripts/sql_servers.py down
```

No server or no SQL Server ODBC driver -> prints a skip and exits 0. Never part of the default test
suite. cruxc lookup as in `benchmarks/sql`. A missing `cargo` / `go` or failed build is a recorded
skip. Crates / modules are fetched before the timed clean build.

## Workloads

Table `crux_odbc_bench(id BIGINT PK, i BIGINT, s NVARCHAR(64), r FLOAT, b VARBINARY(32))`; row k:
`i = 7k`, `s` = one of 16 24-char strings, `r = k / 2`, `b` = 32 bytes. Each run is a fresh process;
it drops + recreates the table and generates setup rows on the server (untimed, same SQL in all
three twins).

| workload | timed part (defaults) |
|---|---|
| `insert_bulk` | 5k INSERTs in one tx through one prepared statement (one round trip each) |
| `insert_batch` | 5k rows via `Tx.insert_many` (chunked multi-row `INSERT ... VALUES`, 400 rows / 2000 params per chunk); Crux only |
| `select_pk` | 5k `SELECT i, s, r, b ... WHERE id = ?` (prepared once) on 10k rows, all 4 columns decoded |
| `scan` | `SELECT` all 50k rows into a list of structs |
| `pool_read` | 20k point lookups across 4 threads; Crux: `Pool.acquire` + `prepare` per lookup (the statement cache makes the second a lookup); Go: shared `sql.DB` + pool-aware `Stmt`; Rust: one connection per thread (odbc-api has no pool) |

Every workload prints `check=`; `run.py` flags checksum mismatches across implementations.

## Fairness notes

- Crux and Rust use the same ODBC driver and read values row-wise with `SQLGetData`
  (odbc-api `get_data` / `get_text` / `get_binary`), so they compare client-side overhead over an
  identical wire path. Go speaks TDS directly (no ODBC layer): a different stack, listed for
  scale, not as an apples-to-apples ratio.
- Neither twin uses column-wise bulk fetch (odbc-api `ColumnarBuffer`) or array parameter
  binding; Crux has neither yet. The scan numbers are row-wise on all sides.
- Round trips dominate `insert_bulk` / `select_pk` (~0.3-0.6 ms each to the docker VM). Client
  differences show mainly in `scan` and in `pool_read` scaling.
- The server runs on the same host (docker / WSL2 VM): host load moves all numbers. `run.py`
  waits for a quiet host, records Windows CPU load per round, rotates order every round, and
  reports per-round paired ratios; cells with spread > 25% are marked `NOISY`.

## Results

`results/<date>-<host>.md` (+ JSON with every sample). `2026-12-05-windows` ran on a shared host
(other builds pushed CPU to 100% in some rounds), so every cell is NOISY; read the paired per-round
ratios (Rust / Crux, Go / Crux medians, 9 rounds): `insert_bulk` 0.89 / 0.89, `select_pk`
1.00 / 0.99, `scan` 0.76 / 1.25, `pool_read` 0.86 / 1.10. Round-trip bound work is at parity;
Crux row-wise scan decode trails odbc-api by ~25% (next perf target: per-column `SQLGetData`
overhead / column-wise fetch). Rerun on a quiet host before quoting absolute numbers.

Findings:

- `pool_read` was ~2x slower than Rust / Go: `Connection.prepare` on ODBC bypassed the statement
  cache, so prepare-per-request paid an extra round trip. Fixed (explicit prepare now reuses cached
  handles); see `docs/architecture/odbc-proof.md`.
- `insert_batch` (multi-row VALUES) is ~20x faster than row-at-a-time `insert_bulk` at the same
  row count: the round trip, not the client, is the cost.
