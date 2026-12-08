# SQL Server 2022 remote SQL bench 2026-12-08 (windows)

Server: SQL Server 2022 (docker, scripts/sql_servers.py). ODBC driver: ODBC Driver 18 for SQL Server. Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 19% at start, 88% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 821.35 us (1.2 k/s) [32% NOISY] | 652.01 us (1.5 k/s) [26% NOISY, 0.79x] | 771.31 us (1.3 k/s) [29% NOISY, 0.94x] | 617.58 us (1.6 k/s) [59% NOISY, 0.95x] |
| insert_batch (NOISY) | 5000 | 139.99 us (7.1 k/s) [174% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 132.85 us (7.5 k/s) [205% NOISY, 0.95x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk | 5000 | 738.36 us (1.4 k/s) [19%] | 793.07 us (1.3 k/s) [11%, 1.07x] | 704.55 us (1.4 k/s) [14%, 0.95x] | 705.94 us (1.4 k/s) [21%, 0.89x] |
| scan (NOISY) | 50000 | 1.26 us (794.5 k/s) [135% NOISY] | 1.57 us (637.6 k/s) [98% NOISY, 1.25x] | 2.21 us (453.5 k/s) [76% NOISY, 1.75x] | 929 ns (1.08 M/s) [201% NOISY, 0.59x] |
| scan_rich (NOISY) | 50000 | 987 ns (1.01 M/s) [75% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 2.74 us (365.1 k/s) [90% NOISY, 2.78x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 201.46 us (5.0 k/s) [23%] | 189.04 us (5.3 k/s) [9%, 0.94x] | 204.90 us (4.9 k/s) [25%, 1.02x] | 199.02 us (5.0 k/s) [43% NOISY, 1.05x] |
| batch (NOISY) | 5000 | 884.06 us (1.1 k/s) [54% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 844.03 us (1.2 k/s) [48% NOISY, 0.95x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 2.97 us (336.2 k/s) [98% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 4.17 us (239.5 k/s) [104% NOISY, 1.40x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 74.30 us (13.5 k/s) [63% NOISY] | skip: sync client (see crux_async) | 71.82 us (13.9 k/s) [102% NOISY, 0.97x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 0.917x [0.794-1.037] | 0.999x [0.920-1.038] | 1.035x [0.674-1.042] |
| insert_batch | n/a | 0.995x [0.949-1.076] | n/a |
| select_pk | 1.002x [0.945-1.074] | 0.930x [0.911-0.972] | 0.893x [0.890-0.973] |
| scan | 1.246x [1.130-1.744] | 1.752x [1.357-2.349] | 0.833x [0.582-1.049] |
| scan_rich | n/a | 2.775x [2.315-2.791] | n/a |
| pool_read | 0.962x [0.938-1.134] | 0.998x [0.986-1.034] | 1.008x [0.931-1.338] |
| batch | n/a | 0.955x [0.932-1.008] | n/a |
| bulk | n/a | 1.081x [0.958-1.982] | n/a |
| concurrent | n/a | n/a | 1.050x [0.902-1.452] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.4 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.5 s | 0.1 s | 5.27 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 20%, 26%, 100%
