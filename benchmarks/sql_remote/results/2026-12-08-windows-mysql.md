# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 79% at start, 16% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 542.01 us (1.8 k/s) [34% NOISY] | 509.36 us (2.0 k/s) [53% NOISY, 0.94x] | 578.29 us (1.7 k/s) [90% NOISY, 1.07x] | 547.24 us (1.8 k/s) [47% NOISY, 1.01x] | 663.42 us (1.5 k/s) [54% NOISY, 1.22x] | 571.58 us (1.7 k/s) [49% NOISY, 1.05x] | 516.13 us (1.9 k/s) [47% NOISY, 0.95x] |
| insert_batch (NOISY) | 5000 | 42.11 us (23.7 k/s) [28% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 43.83 us (22.8 k/s) [23%, 1.04x] | 41.72 us (24.0 k/s) [53% NOISY, 0.99x] | 45.12 us (22.2 k/s) [55% NOISY, 1.07x] | 49.28 us (20.3 k/s) [29% NOISY, 1.17x] | 44.74 us (22.3 k/s) [10%, 1.06x] |
| select_pk (NOISY) | 5000 | 679.54 us (1.5 k/s) [40% NOISY] | 637.95 us (1.6 k/s) [30% NOISY, 0.94x] | 507.88 us (2.0 k/s) [58% NOISY, 0.75x] | 608.31 us (1.6 k/s) [24%, 0.90x] | 665.76 us (1.5 k/s) [34% NOISY, 0.98x] | 754.02 us (1.3 k/s) [11%, 1.11x] | 682.65 us (1.5 k/s) [10%, 1.00x] |
| scan (NOISY) | 50000 | 2.78 us (359.3 k/s) [9%] | 1.03 us (970.6 k/s) [71% NOISY, 0.37x] | 3.75 us (266.5 k/s) [19%, 1.35x] | 1.44 us (694.3 k/s) [86% NOISY, 0.52x] | 908 ns (1.10 M/s) [31% NOISY, 0.33x] | 3.18 us (314.9 k/s) [12%, 1.14x] | 1.31 us (764.2 k/s) [45% NOISY, 0.47x] |
| scan_rich (NOISY) | 50000 | 4.21 us (237.6 k/s) [46% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 7.69 us (130.1 k/s) [29% NOISY, 1.83x] | 2.78 us (360.3 k/s) [51% NOISY, 0.66x] | 1.57 us (635.2 k/s) [18%, 0.37x] | 4.48 us (223.1 k/s) [42% NOISY, 1.06x] | 2.29 us (437.2 k/s) [63% NOISY, 0.54x] |
| pool_read (NOISY) | 20000 | 186.68 us (5.4 k/s) [10%] | 183.46 us (5.5 k/s) [17%, 0.98x] | 183.21 us (5.5 k/s) [10%, 0.98x] | 497.57 us (2.0 k/s) [34% NOISY, 2.67x] | 713.27 us (1.4 k/s) [3%, 3.82x] | 181.65 us (5.5 k/s) [1%, 0.97x] | 168.80 us (5.9 k/s) [11%, 0.90x] |
| batch | 5000 | 864.15 us (1.2 k/s) [20%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 895.18 us (1.1 k/s) [8%, 1.04x] | 805.23 us (1.2 k/s) [8%, 0.93x] | 875.17 us (1.1 k/s) [1%, 1.01x] | skip: no SqlBatch twin over ODBC | 776.23 us (1.3 k/s) [2%, 0.90x] |
| bulk (NOISY) | 100000 | 11.25 us (88.9 k/s) [99% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 14.53 us (68.8 k/s) [63% NOISY, 1.29x] | 9.71 us (103.0 k/s) [52% NOISY, 0.86x] | 9.91 us (100.9 k/s) [75% NOISY, 0.88x] | skip: no bulk_insert twin over ODBC | 16.21 us (61.7 k/s) [68% NOISY, 1.44x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 57.35 us (17.4 k/s) [53% NOISY] | skip: sync ODBC client (see crux_async) | 125.09 us (8.0 k/s) [16%, 2.18x] | skip: sync mysql crate (see rust_sqlx) | skip: sync ODBC client | 49.30 us (20.3 k/s) [20%, 0.86x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref otherwise, `crux_odbc` on MSSQL):

| workload | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|
| insert_bulk | 1.067x [0.944-1.435] | 1.010x [0.958-1.078] | 1.166x [0.889-1.224] | 1.089x [0.942-1.117] | 0.984x [0.886-1.021] |
| insert_batch | 1.145x [0.787-1.173] | 1.090x [0.706-1.359] | 1.071x [0.790-1.675] | 1.287x [0.973-1.492] | 1.164x [0.892-1.169] |
| select_pk | 1.073x [0.713-1.114] | 0.955x [0.812-1.334] | 1.056x [0.980-1.183] | 1.082x [1.037-1.654] | 1.005x [0.938-1.345] |
| scan | 1.348x [1.173-1.546] | 0.498x [0.260-0.741] | 0.314x [0.226-0.345] | 1.097x [1.007-1.198] | 0.494x [0.309-0.502] |
| scan_rich | 2.004x [1.682-2.365] | 0.830x [0.660-0.904] | 0.410x [0.345-0.549] | 1.335x [0.981-1.419] | 0.515x [0.500-0.667] |
| pool_read | 0.987x [0.859-1.057] | 2.665x [1.804-2.991] | 3.749x [3.738-4.115] | 0.974x [0.932-1.048] | 0.899x [0.878-0.930] |
| batch | 1.052x [1.036-1.206] | 0.957x [0.932-1.097] | 1.013x [0.962-1.176] | n/a | 0.890x [0.862-1.058] |
| bulk | 1.168x [0.989-1.291] | 0.834x [0.686-0.974] | 0.840x [0.750-0.881] | n/a | 1.064x [1.023-1.441] |
| concurrent | n/a | 2.181x [1.789-2.626] | n/a | n/a | 0.860x [0.751-1.063] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.5 s | 0.1 s | 4.24 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.2 s | 0.0 s | 4.44 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 1.9 s | 0.0 s | 2.06 MiB |
| Rust sqlx (MySQL) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 21.3 s | 4.5 s | 1.67 MiB |
| Rust mysql (sync) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 21.4 s | 1.6 s | 2.29 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 16.8 s | 1.4 s | 0.35 MiB |
| Go go-sql-driver/mysql | go version go1.26.5 windows/amd64 | 6.5 s | 0.4 s | 16.14 MiB |

Host CPU load per round: 44%, 100%, 40%
