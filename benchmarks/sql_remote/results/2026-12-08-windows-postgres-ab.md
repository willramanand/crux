# PostgreSQL 17 remote SQL bench 2026-12-08 (windows)

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 5% at start, 15% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 308.37 us (3.2 k/s) [18%] | 327.99 us (3.0 k/s) [19%, 1.06x] | 357.93 us (2.8 k/s) [58% NOISY, 1.16x] | 297.10 us (3.4 k/s) [66% NOISY, 0.91x] |
| insert_batch (NOISY) | 5000 | 4.80 us (208.2 k/s) [20%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 4.46 us (224.3 k/s) [64% NOISY, 0.93x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk (NOISY) | 5000 | 338.31 us (3.0 k/s) [19%] | 297.53 us (3.4 k/s) [16%, 0.88x] | 307.27 us (3.3 k/s) [32% NOISY, 0.91x] | 284.59 us (3.5 k/s) [19%, 0.96x] |
| scan (NOISY) | 50000 | 864 ns (1.16 M/s) [30% NOISY] | 1.29 us (772.9 k/s) [39% NOISY, 1.50x] | 1.58 us (632.7 k/s) [23%, 1.83x] | 956 ns (1.05 M/s) [42% NOISY, 0.74x] |
| scan_rich (NOISY) | 50000 | 1.09 us (917.7 k/s) [37% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.94 us (515.2 k/s) [19%, 1.78x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 100.18 us (10.0 k/s) [17%] | 97.42 us (10.3 k/s) [23%, 0.97x] | 100.23 us (10.0 k/s) [26% NOISY, 1.00x] | 110.30 us (9.1 k/s) [41% NOISY, 1.13x] |
| batch (NOISY) | 5000 | 15.06 us (66.4 k/s) [33% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 12.84 us (77.9 k/s) [30% NOISY, 0.85x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 939 ns (1.06 M/s) [26% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 925 ns (1.08 M/s) [11%, 0.99x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 23.20 us (43.1 k/s) [42% NOISY] | skip: sync client (see crux_async) | 26.02 us (38.4 k/s) [34% NOISY, 1.12x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 0.975x [0.918-1.102] | 1.202x [1.064-1.510] | 1.050x [0.811-1.337] |
| insert_batch | n/a | 1.004x [0.805-1.498] | n/a |
| select_pk | 0.879x [0.733-1.053] | 0.908x [0.816-1.321] | 1.038x [0.920-1.089] |
| scan | 1.432x [1.345-2.605] | 1.750x [1.592-2.711] | 0.823x [0.486-0.940] |
| scan_rich | n/a | 1.781x [1.602-2.892] | n/a |
| pool_read | 1.096x [0.894-1.172] | 1.026x [0.944-1.175] | 1.132x [1.102-1.275] |
| batch | n/a | 0.933x [0.849-1.008] | n/a |
| bulk | n/a | 0.903x [0.850-1.065] | n/a |
| concurrent | n/a | n/a | 1.100x [1.044-1.121] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.5 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.4 s | 0.1 s | 5.27 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 17%, 68%, 13%
