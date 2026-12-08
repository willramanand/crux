# MySQL 8.4 (ODBC) bench 2026-12-05 (windows)

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Threads (pool_read): 4. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 0% at start, 45% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (ODBC) | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 573.58 us (1.7 k/s) [17%] | 551.15 us (1.8 k/s) [32% NOISY, 0.96x] | skip: impl not built |
| insert_batch (NOISY) | 5000 | 42.22 us (23.7 k/s) [68% NOISY] | skip: no Tx.insert_many twin | skip: impl not built |
| select_pk | 5000 | 498.09 us (2.0 k/s) [15%] | 516.15 us (1.9 k/s) [20%, 1.04x] | skip: impl not built |
| scan (NOISY) | 50000 | 2.01 us (497.8 k/s) [34% NOISY] | 1.57 us (636.3 k/s) [38% NOISY, 0.78x] | skip: impl not built |
| pool_read | 20000 | 147.57 us (6.8 k/s) [13%] | 148.70 us (6.7 k/s) [17%, 1.01x] | skip: impl not built |

Paired per-round ratio impl/Crux (median [min-max]; > 1.00 = Crux faster):

| workload | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|
| insert_bulk | 1.035x [0.780-1.205] | n/a |
| insert_batch | n/a | n/a |
| select_pk | 1.012x [0.931-1.179] | n/a |
| scan | 0.820x [0.778-0.905] | n/a |
| pool_read | 0.930x [0.857-1.093] | n/a |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 28.7 s | 23.6 s | 1.53 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 7.4 s | 1.0 s | 0.26 MiB |
| Go go-mssqldb (TDS) | skip: the Go twin is go-mssqldb (SQL Server only) | | | |

Native-driver twins (pgx, go-sql-driver/mysql): skip: Crux std::sql reaches these servers through ODBC only, so the like-for-like twin is odbc-api over the same driver.

Host CPU load per round: 70%, 65%, 77%, 40%, 68%
