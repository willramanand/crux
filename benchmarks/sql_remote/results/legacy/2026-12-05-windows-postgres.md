# PostgreSQL 17 (ODBC) bench 2026-12-05 (windows)

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Threads (pool_read): 4. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 30% at start, 7% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (ODBC) | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 908.66 us (1.1 k/s) [37% NOISY] | 904.92 us (1.1 k/s) [61% NOISY, 1.00x] | skip: impl not built |
| insert_batch (NOISY) | 5000 | 12.02 us (83.2 k/s) [38% NOISY] | skip: no Tx.insert_many twin | skip: impl not built |
| select_pk (NOISY) | 5000 | 553.86 us (1.8 k/s) [33% NOISY] | 503.57 us (2.0 k/s) [49% NOISY, 0.91x] | skip: impl not built |
| scan (NOISY) | 50000 | 2.49 us (401.4 k/s) [54% NOISY] | 2.11 us (474.8 k/s) [10%, 0.85x] | skip: impl not built |
| pool_read (NOISY) | 20000 | 141.33 us (7.1 k/s) [44% NOISY] | 144.29 us (6.9 k/s) [130% NOISY, 1.02x] | skip: impl not built |

Paired per-round ratio impl/Crux (median [min-max]; > 1.00 = Crux faster):

| workload | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|
| insert_bulk | 1.045x [0.849-1.187] | n/a |
| insert_batch | n/a | n/a |
| select_pk | 0.884x [0.794-1.128] | n/a |
| scan | 0.856x [0.569-0.913] | n/a |
| pool_read | 1.149x [0.960-1.805] | n/a |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 29.0 s | 24.5 s | 1.53 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 8.1 s | 0.9 s | 0.26 MiB |
| Go go-mssqldb (TDS) | skip: the Go twin is go-mssqldb (SQL Server only) | | | |

Native-driver twins (pgx, go-sql-driver/mysql): skip: Crux std::sql reaches these servers through ODBC only, so the like-for-like twin is odbc-api over the same driver.

Host CPU load per round: 70%, 46%, 8%, 62%, 99%
