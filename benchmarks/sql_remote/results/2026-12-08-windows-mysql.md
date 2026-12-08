# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 80% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 80% at start, 5% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 389.25 us (2.6 k/s) [80% NOISY] | 583.81 us (1.7 k/s) [56% NOISY, 1.50x] | 600.08 us (1.7 k/s) [56% NOISY, 1.54x] | 633.54 us (1.6 k/s) [50% NOISY, 1.63x] | 645.18 us (1.5 k/s) [57% NOISY, 1.66x] | 459.18 us (2.2 k/s) [74% NOISY, 1.18x] | 431.95 us (2.3 k/s) [69% NOISY, 1.11x] |
| insert_batch (NOISY) | 5000 | 35.62 us (28.1 k/s) [30% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 38.16 us (26.2 k/s) [33% NOISY, 1.07x] | 41.33 us (24.2 k/s) [32% NOISY, 1.16x] | 36.13 us (27.7 k/s) [23%, 1.01x] | 37.87 us (26.4 k/s) [26% NOISY, 1.06x] | 36.68 us (27.3 k/s) [23%, 1.03x] |
| select_pk (NOISY) | 5000 | 488.01 us (2.0 k/s) [78% NOISY] | 357.82 us (2.8 k/s) [89% NOISY, 0.73x] | 377.04 us (2.7 k/s) [80% NOISY, 0.77x] | 359.99 us (2.8 k/s) [101% NOISY, 0.74x] | 380.53 us (2.6 k/s) [98% NOISY, 0.78x] | 446.12 us (2.2 k/s) [81% NOISY, 0.91x] | 584.91 us (1.7 k/s) [63% NOISY, 1.20x] |
| scan (NOISY) | 50000 | 549 ns (1.82 M/s) [104% NOISY] | 800 ns (1.25 M/s) [67% NOISY, 1.46x] | 2.15 us (464.9 k/s) [54% NOISY, 3.92x] | 798 ns (1.25 M/s) [112% NOISY, 1.45x] | 780 ns (1.28 M/s) [110% NOISY, 1.42x] | 1.78 us (563.2 k/s) [10%, 3.24x] | 609 ns (1.64 M/s) [74% NOISY, 1.11x] |
| scan_rich (NOISY) | 50000 | 910 ns (1.10 M/s) [62% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 4.20 us (238.3 k/s) [50% NOISY, 4.61x] | 1.93 us (518.4 k/s) [85% NOISY, 2.12x] | 827 ns (1.21 M/s) [78% NOISY, 0.91x] | 2.69 us (371.1 k/s) [30% NOISY, 2.96x] | 1.43 us (698.6 k/s) [65% NOISY, 1.57x] |
| pool_read (NOISY) | 20000 | 162.42 us (6.2 k/s) [41% NOISY] | 160.57 us (6.2 k/s) [45% NOISY, 0.99x] | 163.72 us (6.1 k/s) [44% NOISY, 1.01x] | 273.65 us (3.7 k/s) [44% NOISY, 1.68x] | 265.68 us (3.8 k/s) [42% NOISY, 1.64x] | 326.00 us (3.1 k/s) [63% NOISY, 2.01x] | 139.28 us (7.2 k/s) [62% NOISY, 0.86x] |
| batch (NOISY) | 5000 | 153.83 us (6.5 k/s) [91% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 600.45 us (1.7 k/s) [38% NOISY, 3.90x] | 513.46 us (1.9 k/s) [66% NOISY, 3.34x] | 748.30 us (1.3 k/s) [46% NOISY, 4.86x] | skip: no SqlBatch twin over ODBC | 758.62 us (1.3 k/s) [49% NOISY, 4.93x] |
| bulk (NOISY) | 100000 | 6.47 us (154.6 k/s) [90% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 9.25 us (108.1 k/s) [68% NOISY, 1.43x] | 6.26 us (159.7 k/s) [94% NOISY, 0.97x] | 6.83 us (146.4 k/s) [118% NOISY, 1.06x] | skip: no bulk_insert twin over ODBC | 6.49 us (154.0 k/s) [80% NOISY, 1.00x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 36.77 us (27.2 k/s) [86% NOISY] | skip: sync ODBC client (see crux_async) | 73.18 us (13.7 k/s) [54% NOISY, 1.99x] | skip: sync mysql crate (see rust_sqlx) | skip: sync ODBC client | 33.54 us (29.8 k/s) [76% NOISY, 0.91x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust sqlx (MySQL) | Rust mysql (sync) | Rust odbc-api (ODBC) | Go go-sql-driver/mysql |
|---|---|---|---|---|---|---|
| insert_bulk | 0.984x [0.904-1.707] | 1.012x [0.913-1.793] | 0.934x [0.903-1.633] | 1.088x [1.016-1.728] | 1.006x [0.922-1.180] | 0.945x [0.913-1.167] |
| insert_batch | n/a | 1.148x [1.071-1.172] | 1.013x [0.959-1.347] | 0.926x [0.874-1.178] | 1.067x [0.943-1.141] | 0.953x [0.852-1.091] |
| select_pk | 0.982x [0.603-1.071] | 1.047x [0.773-1.218] | 0.934x [0.738-1.118] | 1.139x [0.736-1.236] | 0.977x [0.914-1.110] | 1.051x [0.929-1.199] |
| scan | 1.458x [0.592-2.264] | 3.919x [1.664-5.525] | 1.539x [0.734-3.003] | 1.037x [0.729-2.550] | 3.286x [1.609-3.399] | 1.118x [0.379-1.571] |
| scan_rich | n/a | 4.796x [3.002-7.466] | 2.135x [1.430-3.268] | 1.007x [0.852-1.061] | 3.416x [1.998-3.468] | 1.599x [0.723-2.169] |
| pool_read | 1.039x [0.964-1.138] | 1.059x [0.968-1.785] | 1.941x [1.254-2.657] | 2.002x [1.336-2.580] | 2.171x [1.301-4.180] | 1.080x [0.562-1.352] |
| batch | n/a | 5.034x [2.347-5.551] | 3.767x [1.722-4.863] | 4.760x [1.697-4.948] | n/a | 4.815x [1.652-5.157] |
| bulk | n/a | 1.292x [1.141-1.487] | 1.007x [0.840-1.142] | 1.098x [0.934-1.221] | n/a | 0.952x [0.556-1.150] |
| concurrent | n/a | n/a | 1.872x [1.543-2.237] | n/a | n/a | 0.912x [0.893-1.022] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 3.5 s | 0.1 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 3.1 s | 0.1 s | 5.27 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 3.0 s | 0.0 s | 2.14 MiB |
| Rust sqlx (MySQL) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 54.5 s | 6.1 s | 1.68 MiB |
| Rust mysql (sync) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 43.4 s | 1.5 s | 2.29 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 42.0 s | 1.7 s | 0.35 MiB |
| Go go-sql-driver/mysql | go version go1.26.5 windows/amd64 | 6.8 s | 0.5 s | 16.14 MiB |

Host CPU load per round: 91%, 8%, 34%, 93%, 85%
