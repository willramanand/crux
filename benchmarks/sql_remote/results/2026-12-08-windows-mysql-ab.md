# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 24% at start, 100% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 842.80 us (1.2 k/s) [273% NOISY] | 706.13 us (1.4 k/s) [490% NOISY, 0.84x] | 786.47 us (1.3 k/s) [176% NOISY, 0.93x] | 677.27 us (1.5 k/s) [572% NOISY, 0.96x] |
| insert_batch (NOISY) | 5000 | 47.60 us (21.0 k/s) [340% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 51.40 us (19.5 k/s) [595% NOISY, 1.08x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk (NOISY) | 5000 | 820.20 us (1.2 k/s) [256% NOISY] | 960.25 us (1.0 k/s) [542% NOISY, 1.17x] | 815.81 us (1.2 k/s) [414% NOISY, 0.99x] | 687.36 us (1.5 k/s) [617% NOISY, 0.72x] |
| scan (NOISY) | 50000 | 622 ns (1.61 M/s) [158% NOISY] | 1.46 us (683.3 k/s) [213% NOISY, 2.35x] | 2.38 us (420.6 k/s) [68% NOISY, 3.82x] | 1.45 us (689.2 k/s) [73% NOISY, 0.99x] |
| scan_rich (NOISY) | 50000 | 1.70 us (588.1 k/s) [226% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 3.72 us (268.7 k/s) [18%, 2.19x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 349.40 us (2.9 k/s) [56% NOISY] | 251.76 us (4.0 k/s) [59% NOISY, 0.72x] | 272.04 us (3.7 k/s) [51% NOISY, 0.78x] | 252.92 us (4.0 k/s) [72% NOISY, 1.00x] |
| batch (NOISY) | 5000 | 277.63 us (3.6 k/s) [40% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 298.52 us (3.3 k/s) [35% NOISY, 1.08x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 13.19 us (75.8 k/s) [56% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 15.18 us (65.9 k/s) [42% NOISY, 1.15x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 75.51 us (13.2 k/s) [213% NOISY] | skip: sync client (see crux_async) | 63.46 us (15.8 k/s) [190% NOISY, 0.84x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 0.970x [0.838-1.380] | 0.900x [0.713-1.114] | 0.988x [0.959-1.099] |
| insert_batch | n/a | 1.204x [0.978-1.723] | n/a |
| select_pk | 1.171x [0.755-2.079] | 1.278x [0.638-1.426] | 0.860x [0.676-1.427] |
| scan | 2.513x [1.083-2.780] | 2.923x [2.274-4.516] | 0.992x [0.588-1.729] |
| scan_rich | n/a | 2.189x [0.728-2.332] | n/a |
| pool_read | 1.003x [0.586-1.098] | 0.859x [0.633-0.969] | 0.952x [0.784-1.005] |
| batch | n/a | 1.077x [1.029-1.089] | n/a |
| bulk | n/a | 0.951x [0.848-1.240] | n/a |
| concurrent | n/a | n/a | 0.864x [0.840-1.356] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 3.6 s | 0.1 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 4.3 s | 0.1 s | 5.26 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 15%, 71%, 100%
