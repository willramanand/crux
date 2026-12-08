# PostgreSQL 17 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 97% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 97% at start, 74% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 869.20 us (1.2 k/s) [105% NOISY] | 789.76 us (1.3 k/s) [191% NOISY, 0.91x] | 747.63 us (1.3 k/s) [185% NOISY, 0.86x] | 818.89 us (1.2 k/s) [45% NOISY, 1.04x] |
| insert_batch (NOISY) | 5000 | 10.08 us (99.2 k/s) [75% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 9.93 us (100.7 k/s) [50% NOISY, 0.99x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk (NOISY) | 5000 | 752.17 us (1.3 k/s) [35% NOISY] | 819.74 us (1.2 k/s) [35% NOISY, 1.09x] | 916.89 us (1.1 k/s) [39% NOISY, 1.22x] | 899.78 us (1.1 k/s) [40% NOISY, 1.10x] |
| scan (NOISY) | 50000 | 917 ns (1.09 M/s) [119% NOISY] | 1.12 us (895.0 k/s) [31% NOISY, 1.22x] | 2.18 us (458.9 k/s) [46% NOISY, 2.38x] | 1.67 us (599.8 k/s) [102% NOISY, 1.49x] |
| scan_rich (NOISY) | 50000 | 1.23 us (810.1 k/s) [51% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 3.42 us (292.3 k/s) [19%, 2.77x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 299.65 us (3.3 k/s) [37% NOISY] | 261.45 us (3.8 k/s) [67% NOISY, 0.87x] | 219.74 us (4.6 k/s) [50% NOISY, 0.73x] | 205.42 us (4.9 k/s) [14%, 0.79x] |
| batch (NOISY) | 5000 | 27.05 us (37.0 k/s) [2%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 28.38 us (35.2 k/s) [41% NOISY, 1.05x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 1.66 us (601.7 k/s) [15%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.25 us (798.1 k/s) [29% NOISY, 0.75x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 55.16 us (18.1 k/s) [22%] | skip: sync client (see crux_async) | 45.02 us (22.2 k/s) [29% NOISY, 0.82x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 1.095x [0.909-1.434] | 0.933x [0.860-1.286] | 0.961x [0.458-1.037] |
| insert_batch | n/a | 0.921x [0.828-1.034] | n/a |
| select_pk | 0.954x [0.899-1.090] | 1.039x [0.999-1.376] | 1.081x [1.028-1.207] |
| scan | 1.384x [0.650-1.469] | 3.215x [1.131-3.464] | 1.526x [1.492-2.446] |
| scan_rich | n/a | 2.771x [2.357-3.288] | n/a |
| pool_read | 0.919x [0.873-1.149] | 1.006x [0.691-1.083] | 0.766x [0.634-1.102] |
| batch | n/a | 1.036x [1.023-1.443] | n/a |
| bulk | n/a | 0.811x [0.754-0.905] | n/a |
| concurrent | n/a | n/a | 0.735x [0.728-1.079] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 6.6 s | 0.1 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 6.5 s | 0.1 s | 5.26 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 100%, 100%, 71%
