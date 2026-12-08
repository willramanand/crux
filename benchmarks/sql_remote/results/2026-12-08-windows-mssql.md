# SQL Server 2022 remote SQL bench 2026-12-08 (windows)

Server: SQL Server 2022 (docker, scripts/sql_servers.py). ODBC driver: ODBC Driver 18 for SQL Server. Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 7% at start, 79% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tiberius + bb8 | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 829.85 us (1.2 k/s) [44% NOISY] | 810.04 us (1.2 k/s) [34% NOISY, 0.98x] | 908.51 us (1.1 k/s) [49% NOISY, 1.09x] | 742.42 us (1.3 k/s) [38% NOISY, 0.89x] | 930.04 us (1.1 k/s) [49% NOISY, 1.12x] | 748.77 us (1.3 k/s) [41% NOISY, 0.90x] |
| insert_batch (NOISY) | 5000 | 157.51 us (6.3 k/s) [33% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 26.93 us (37.1 k/s) [188% NOISY, 0.17x] | 188.54 us (5.3 k/s) [109% NOISY, 1.20x] | 23.93 us (41.8 k/s) [80% NOISY, 0.15x] | 156.66 us (6.4 k/s) [48% NOISY, 0.99x] |
| select_pk (NOISY) | 5000 | 884.88 us (1.1 k/s) [56% NOISY] | 782.45 us (1.3 k/s) [62% NOISY, 0.88x] | 864.64 us (1.2 k/s) [21%, 0.98x] | 851.61 us (1.2 k/s) [32% NOISY, 0.96x] | 874.36 us (1.1 k/s) [36% NOISY, 0.99x] | 851.23 us (1.2 k/s) [86% NOISY, 0.96x] |
| scan (NOISY) | 50000 | 1.74 us (574.4 k/s) [136% NOISY] | 2.72 us (367.5 k/s) [79% NOISY, 1.56x] | 2.89 us (345.8 k/s) [79% NOISY, 1.66x] | 1.53 us (652.6 k/s) [102% NOISY, 0.88x] | 1.54 us (650.0 k/s) [126% NOISY, 0.88x] | 1.68 us (596.4 k/s) [118% NOISY, 0.96x] |
| scan_rich (NOISY) | 50000 | 1.19 us (839.8 k/s) [139% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 5.04 us (198.2 k/s) [64% NOISY, 4.24x] | 1.76 us (567.4 k/s) [183% NOISY, 1.48x] | 3.27 us (305.5 k/s) [52% NOISY, 2.75x] | 2.43 us (411.1 k/s) [64% NOISY, 2.04x] |
| pool_read (NOISY) | 20000 | 201.68 us (5.0 k/s) [177% NOISY] | 191.31 us (5.2 k/s) [177% NOISY, 0.95x] | 221.95 us (4.5 k/s) [132% NOISY, 1.10x] | 417.96 us (2.4 k/s) [107% NOISY, 2.07x] | 398.29 us (2.5 k/s) [85% NOISY, 1.97x] | 214.58 us (4.7 k/s) [96% NOISY, 1.06x] |
| batch (NOISY) | 5000 | 845.34 us (1.2 k/s) [61% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 884.97 us (1.1 k/s) [133% NOISY, 1.05x] | 903.36 us (1.1 k/s) [182% NOISY, 1.07x] | skip: no SqlBatch twin over ODBC | 827.58 us (1.2 k/s) [106% NOISY, 0.98x] |
| bulk (NOISY) | 100000 | 3.11 us (321.5 k/s) [152% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 12.27 us (81.5 k/s) [62% NOISY, 3.94x] | 2.23 us (448.4 k/s) [130% NOISY, 0.72x] | skip: no bulk_insert twin over ODBC | 2.58 us (387.4 k/s) [164% NOISY, 0.83x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 77.63 us (12.9 k/s) [95% NOISY] | skip: sync ODBC client (see crux_async) | 112.04 us (8.9 k/s) [65% NOISY, 1.44x] | skip: sync ODBC client | 54.83 us (18.2 k/s) [64% NOISY, 0.71x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tiberius + bb8 | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|---|
| insert_bulk | 1.058x [0.858-1.414] | 1.305x [1.090-1.479] | 1.094x [0.881-1.295] | 1.132x [1.060-2.155] | 0.957x [0.888-1.429] |
| insert_batch | n/a | 0.163x [0.158-0.422] | 1.382x [0.972-2.077] | 0.158x [0.113-0.277] | 1.099x [0.713-1.422] |
| select_pk | 0.881x [0.852-0.918] | 0.958x [0.715-1.023] | 0.902x [0.699-1.031] | 0.960x [0.796-1.054] | 0.934x [0.779-1.076] |
| scan | 1.349x [0.917-1.781] | 1.861x [0.941-2.095] | 1.213x [0.498-1.611] | 1.420x [0.597-1.729] | 1.351x [0.591-1.885] |
| scan_rich | n/a | 4.029x [2.966-6.771] | 1.523x [1.309-2.496] | 2.229x [1.768-4.589] | 2.102x [1.503-2.821] |
| pool_read | 1.037x [0.919-1.271] | 1.024x [0.875-1.213] | 2.030x [1.520-2.645] | 1.975x [1.232-2.470] | 1.042x [0.713-1.082] |
| batch | n/a | 1.106x [0.920-1.513] | 1.069x [0.678-1.745] | n/a | 1.012x [0.769-1.176] |
| bulk | n/a | 3.965x [2.478-5.167] | 0.689x [0.561-0.932] | n/a | 0.979x [0.482-1.371] |
| concurrent | n/a | n/a | 1.696x [1.032-2.086] | n/a | 0.866x [0.505-1.420] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.7 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.6 s | 0.0 s | 5.26 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 2.5 s | 0.1 s | 2.13 MiB |
| Rust tiberius + bb8 | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 60.1 s | 10.8 s | 3.75 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 45.8 s | 2.2 s | 0.35 MiB |
| Go go-mssqldb (TDS) | go version go1.26.5 windows/amd64 | 8.0 s | 0.5 s | 16.14 MiB |

Host CPU load per round: 68%, 91%, 76%, 3%, 80%
