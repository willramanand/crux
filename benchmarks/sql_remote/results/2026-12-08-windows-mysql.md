# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 73% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 73% at start, 17% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 424.47 us (2.4 k/s) [55% NOISY] | 417.09 us (2.4 k/s) [24%, 0.98x] | 461.60 us (2.2 k/s) [35% NOISY, 1.09x] | 413.76 us (2.4 k/s) [26% NOISY, 0.97x] | 482.25 us (2.1 k/s) [28% NOISY, 1.14x] | 455.70 us (2.2 k/s) [21%, 1.07x] | 394.44 us (2.5 k/s) [32% NOISY, 0.93x] |
| insert_batch (NOISY) | 5000 | 33.85 us (29.5 k/s) [6%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 41.75 us (24.0 k/s) [27% NOISY, 1.23x] | 38.53 us (26.0 k/s) [15%, 1.14x] | 37.55 us (26.6 k/s) [17%, 1.11x] | 41.18 us (24.3 k/s) [19%, 1.22x] | 37.20 us (26.9 k/s) [20%, 1.10x] |
| select_pk (NOISY) | 5000 | 406.53 us (2.5 k/s) [37% NOISY] | 382.35 us (2.6 k/s) [24%, 0.94x] | 425.43 us (2.4 k/s) [25% NOISY, 1.05x] | 387.25 us (2.6 k/s) [56% NOISY, 0.95x] | 434.03 us (2.3 k/s) [24%, 1.07x] | 406.92 us (2.5 k/s) [35% NOISY, 1.00x] | 402.25 us (2.5 k/s) [34% NOISY, 0.99x] |
| scan (NOISY) | 50000 | 580 ns (1.73 M/s) [37% NOISY] | 874 ns (1.14 M/s) [55% NOISY, 1.51x] | 1.78 us (561.3 k/s) [29% NOISY, 3.07x] | 855 ns (1.17 M/s) [77% NOISY, 1.48x] | 593 ns (1.69 M/s) [41% NOISY, 1.02x] | 1.39 us (717.4 k/s) [24%, 2.41x] | 655 ns (1.53 M/s) [41% NOISY, 1.13x] |
| scan_rich (NOISY) | 50000 | 939 ns (1.07 M/s) [41% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 3.87 us (258.3 k/s) [8%, 4.12x] | 1.70 us (587.0 k/s) [20%, 1.81x] | 897 ns (1.12 M/s) [49% NOISY, 0.96x] | 2.73 us (366.8 k/s) [54% NOISY, 2.90x] | 1.41 us (710.6 k/s) [49% NOISY, 1.50x] |
| pool_read (NOISY) | 20000 | 114.91 us (8.7 k/s) [20%] | 130.88 us (7.6 k/s) [33% NOISY, 1.14x] | 116.52 us (8.6 k/s) [18%, 1.01x] | 194.21 us (5.1 k/s) [37% NOISY, 1.69x] | 244.79 us (4.1 k/s) [17%, 2.13x] | 228.18 us (4.4 k/s) [17%, 1.99x] | 103.80 us (9.6 k/s) [15%, 0.90x] |
| batch (NOISY) | 5000 | 124.10 us (8.1 k/s) [11%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 582.31 us (1.7 k/s) [44% NOISY, 4.69x] | 506.94 us (2.0 k/s) [14%, 4.09x] | 518.34 us (1.9 k/s) [23%, 4.18x] | skip: no SqlBatch twin over ODBC | 454.27 us (2.2 k/s) [27% NOISY, 3.66x] |
| bulk (NOISY) | 100000 | 6.73 us (148.6 k/s) [30% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 9.32 us (107.3 k/s) [22%, 1.38x] | 6.46 us (154.8 k/s) [39% NOISY, 0.96x] | 6.04 us (165.5 k/s) [65% NOISY, 0.90x] | skip: no bulk_insert twin over ODBC | 5.92 us (168.9 k/s) [31% NOISY, 0.88x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 27.02 us (37.0 k/s) [43% NOISY] | skip: sync ODBC client (see crux_async) | 50.67 us (19.7 k/s) [14%, 1.88x] | skip: sync mysql crate (see rust_sqlx) | skip: sync ODBC client | 28.39 us (35.2 k/s) [20%, 1.05x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|---|
| insert_bulk | 0.983x [0.746-1.122] | 1.194x [0.688-1.384] | 0.974x [0.774-1.207] | 1.193x [1.005-1.288] | 1.074x [0.898-1.232] | 1.051x [0.864-1.087] |
| insert_batch | n/a | 1.233x [1.124-1.432] | 1.160x [1.010-1.186] | 1.145x [1.005-1.203] | 1.203x [1.059-1.294] | 1.087x [0.958-1.212] |
| select_pk | 0.967x [0.762-1.036] | 1.063x [0.864-1.188] | 0.991x [0.805-1.293] | 1.056x [0.693-1.223] | 1.041x [0.873-1.280] | 0.977x [0.631-1.125] |
| scan | 1.322x [1.129-2.451] | 3.089x [2.633-3.871] | 1.284x [0.975-2.456] | 1.035x [0.751-1.178] | 2.325x [1.687-3.044] | 1.116x [0.853-1.518] |
| scan_rich | n/a | 4.274x [3.205-4.753] | 1.980x [1.410-2.058] | 0.890x [0.566-1.094] | 3.196x [2.082-4.599] | 1.428x [1.051-1.979] |
| pool_read | 1.139x [1.082-1.274] | 1.062x [0.954-1.100] | 1.915x [1.629-2.119] | 2.146x [1.943-2.363] | 2.201x [1.772-2.398] | 0.980x [0.850-0.997] |
| batch | n/a | 4.974x [3.560-5.914] | 4.105x [3.565-4.244] | 4.238x [3.770-5.001] | n/a | 3.816x [3.235-4.462] |
| bulk | n/a | 1.380x [1.116-1.684] | 0.981x [0.841-1.154] | 0.902x [0.884-1.143] | n/a | 0.910x [0.870-0.945] |
| concurrent | n/a | n/a | 1.875x [1.489-2.072] | n/a | n/a | 1.051x [0.742-1.100] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 3.0 s | 0.1 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 3.0 s | 0.1 s | 5.26 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 3.0 s | 0.1 s | 2.13 MiB |
| Rust sqlx (MySQL) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 54.4 s | 6.3 s | 1.68 MiB |
| Rust mysql (sync) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 48.6 s | 1.8 s | 2.29 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 49.3 s | 1.5 s | 0.35 MiB |
| Go go-sql-driver/mysql | go version go1.26.5 windows/amd64 | 6.8 s | 0.4 s | 16.14 MiB |

Host CPU load per round: 79%, 9%, 87%, 5%, 30%
