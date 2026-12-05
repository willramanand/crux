# SQLite bench: Crux `std::sql` vs Rust vs Go

Paired benchmark of the Crux `std::sql` SQLite backend (vendored SQLite 3.54.1) against:

| impl | dir | driver | SQLite |
|---|---|---|---|
| Crux | `crux/main.cx` | `std::sql` (`Connection`, `Statement`, `Rows`, `Pool`, `decode_row`) | vendored 3.54.1, clang -O2 (`third_party/vendor/sqlite`) |
| Rust | `rust/` | `rusqlite` 0.43.0, feature `bundled` (libsqlite3-sys 0.40.0) | bundled 3.54.1, MSVC `/O2` via `cc` |
| Go | `go/` | `database/sql` + `modernc.org/sqlite` v1.64.0 (pure Go, `CGO_ENABLED=0`) | 3.54.1 transpiled C -> Go |

All three run the same SQLite version; `run.py` records each binary's `sqlite_version()` and full
`PRAGMA compile_options` in the JSON so differences are visible. Go uses modernc instead of
`mattn/go-sqlite3` because the bench host has no gcc (cgo); it is labelled "pure Go" everywhere.

## Usage

```
python benchmarks/sql/run.py                      # 5 interleaved repeats, writes results/<date>-<host>.json + .md
python benchmarks/sql/run.py --smoke              # tiny sizes, 1 repeat, no files written
python benchmarks/sql/run.py --impls crux,rust --workloads select_pk,scan_raw --repeats 9
python benchmarks/sql/run.py --scratch C:\repos\tmp\sqlb --quiet-wait-min 20   # fixed work dir, wait for a quiet host
```

cruxc: `--cruxc PATH`, else `$CRUXC`, else `build-release/` or `build/` of this checkout, else `PATH`.
Needs `cargo` and `go` on `PATH` (a missing toolchain or failed build is a recorded skip, not a crash).
Crates / Go modules are fetched before the timed clean build (`cargo fetch --locked`, `go mod download`).

## Workloads

Table `t(id INTEGER PRIMARY KEY, i INTEGER, s TEXT, r REAL, b BLOB)`; row k: `i = 7k`,
`s` = one of 16 24-byte strings, `r = k / 2`, `b` = one of 16 32-byte blobs. Every run is a fresh
process on a fresh DB file in the scratch dir, after `PRAGMA journal_mode=WAL` and
`PRAGMA synchronous=NORMAL` (also on every pooled connection). Setup rows are inserted untimed.

| workload | timed part (defaults) |
|---|---|
| `insert_bulk` | 1M INSERTs in one tx through one prepared statement (Crux: `Statement.exec_args(&k, &i, &s, &r, &b)`; Rust: `execute(params![..])`) |
| `insert_autocommit` | 10k INSERTs, each its own implicit tx |
| `select_pk` | 1M `SELECT i, s, r, b FROM t WHERE id = ?` (prepared once) on 100k rows, all 4 columns decoded (Crux: `Rows.next_ref` + `RowRef.get<T>`; Rust: `query` + `row.get`) |
| `select_pk_row` | `select_pk` through Crux's owned `Row` (`Rows.next` + `T.from_sql(row.get_at(i))`); Crux only |
| `scan_raw` | full scan of 1M rows into a list of structs via typed column getters (Crux: `Rows.next_ref` + `RowRef.get<T>`; Rust: `query_map` + `row.get`; Go: `rows.Scan`) |
| `scan_decode` | same scan via Crux reflection (`Rows.next_as<Rec>`, decoded straight from the statement); Crux only |
| `scan_row` | same scan through Crux's owned `Row` (`Rows.next` + `T.from_sql(row.get_at(i))`); Crux only |
| `scan_ref` | same scan through borrowed values, checksum only, no per-row allocation (Crux: `Rows.next_ref` + `RowRef.text` / `bytes`; Rust: `query` + `row.get_ref`; Go: `rows.Scan` into `sql.RawBytes`) |
| `aggregate` | 10 runs of a 100-group `GROUP BY` COUNT/SUM/AVG/MAX over 1M rows |
| `pool_read` | 1M point SELECTs split over 4 threads on 100k rows (Crux: `Pool` + `acquire` per lookup, conn statement cache; Rust: one connection per thread + `prepare_cached`; Go: shared `sql.DB` + pool-aware prepared `Stmt`) |
| `mem_insert_bulk`, `mem_select_pk` | `insert_bulk` / `select_pk` on `:memory:` |

Each run prints `ok workload=.. ops=.. ns=.. check=..`; `check` is a checksum of every value read,
and `run.py` fails (exit 1, `check_mismatches` in the JSON) when implementations disagree; it
also exits 1 when any workload run fails or times out (recorded as a skip with the reason).
The markdown table shows host CPU load at start / end and marks cells with spread above 25% `NOISY`.
Reported: median ns/op over repeats, ops/s, spread `(max - min) / median`, ratio vs Crux. Per impl:
clean build time, incremental rebuild time (main source touched), binary size.

## Fairness notes

- Same SQLite version (3.54.1), but not the same build: different C compilers (clang vs MSVC vs
  Go transpile), and compile options differ (rusqlite's bundle enables FTS3/FTS5/RTREE and load
  extension; modernc enables FTS5/RTREE and reports `MUTEX_NOOP`; Crux sets `SQLITE_DQS=0`,
  `OMIT_DEPRECATED`, `OMIT_LOAD_EXTENSION`). Compare the recorded `compile_options` before
  reading small differences as driver cost.
- Both open `SQLITE_OPEN_NOMUTEX` (rusqlite's default flags; `std::sql` since sql-perf S6). Results
  before S6 used `FULL_MUTEX` on both sides.
- `std::sql` turns on `PRAGMA foreign_keys = ON` and a 5 s busy timeout on every connection it
  opens (`SqliteConn` open path). rusqlite also sets a 5 s busy timeout and its bundle is built
  with `SQLITE_DEFAULT_FOREIGN_KEYS=1`; modernc uses SQLite defaults (foreign keys off, no busy
  timeout) unless set in the DSN. The bench schema has no foreign keys and no lock contention
  on writes, so neither should move the numbers, but they are different defaults.
- `pool_read`: Rust has no pool (per-thread connections) = the lower bound; Crux and Go pay a
  checkout per lookup. `std::sql.PoolConfig.sqlite_wal` re-applies WAL; synchronous is irrelevant
  for reads.
- Crux `std::sql` materializes a `Row` (column name + `SqlValue` per cell) per fetched row, and
  `SqlParam.of_text` / `of_bytes` copy their input; that cost is part of the API being measured.
- Build time: the Crux clean build links SQLite from the prebuilt vendored archive shipped with the
  compiler (built once with the toolchain), while the Rust and Go clean builds compile SQLite
  (C via `cc` / the transpiled Go package). Clean build columns are therefore not like-for-like
  for SQLite itself; the incremental column is.
- Shared host: `run.py` records Windows CPU load at start and end; use `--quiet-wait-min` and
  compare spreads. Windows Defender may scan the scratch DB files; keep scratch on a local disk.
