# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 6% at start, 7% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 383.84 us (2.6 k/s) [106% NOISY] | 340.38 us (2.9 k/s) [16%, 0.89x] | 347.88 us (2.9 k/s) [3%, 0.91x] | 312.37 us (3.2 k/s) [26% NOISY, 0.92x] |
| insert_batch (NOISY) | 5000 | 33.65 us (29.7 k/s) [38% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 33.31 us (30.0 k/s) [11%, 0.99x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk (NOISY) | 5000 | 297.77 us (3.4 k/s) [33% NOISY] | 280.06 us (3.6 k/s) [59% NOISY, 0.94x] | 320.35 us (3.1 k/s) [18%, 1.08x] | 313.61 us (3.2 k/s) [61% NOISY, 1.12x] |
| scan (NOISY) | 50000 | 628 ns (1.59 M/s) [18%] | 749 ns (1.34 M/s) [26% NOISY, 1.19x] | 1.58 us (631.1 k/s) [23%, 2.52x] | 814 ns (1.23 M/s) [14%, 1.09x] |
| scan_rich (NOISY) | 50000 | 987 ns (1.01 M/s) [19%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.97 us (508.0 k/s) [40% NOISY, 1.99x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 141.18 us (7.1 k/s) [47% NOISY] | 100.12 us (10.0 k/s) [50% NOISY, 0.71x] | 109.47 us (9.1 k/s) [32% NOISY, 0.78x] | 112.38 us (8.9 k/s) [42% NOISY, 1.12x] |
| batch (NOISY) | 5000 | 135.68 us (7.4 k/s) [106% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 124.54 us (8.0 k/s) [29% NOISY, 0.92x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 5.71 us (175.1 k/s) [66% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 5.84 us (171.1 k/s) [9%, 1.02x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 23.87 us (41.9 k/s) [46% NOISY] | skip: sync client (see crux_async) | 26.34 us (38.0 k/s) [9%, 1.10x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 0.887x [0.414-1.055] | 0.878x [0.460-1.003] | 0.906x [0.851-1.247] |
| insert_batch | n/a | 0.976x [0.782-0.990] | n/a |
| select_pk | 0.958x [0.929-1.130] | 1.016x [0.817-1.237] | 1.068x [1.017-1.120] |
| scan | 1.207x [0.809-1.245] | 2.402x [2.170-3.032] | 1.092x [0.899-1.377] |
| scan_rich | n/a | 1.995x [1.671-2.796] | n/a |
| pool_read | 1.013x [0.600-1.052] | 0.921x [0.580-1.108] | 1.015x [0.994-1.122] |
| batch | n/a | 0.918x [0.584-1.025] | n/a |
| bulk | n/a | 1.009x [0.619-1.109] | n/a |
| concurrent | n/a | n/a | 1.094x [0.819-1.103] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.4 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.4 s | 0.0 s | 5.27 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 46%, 0%, 90%
