# SQL Server 2022 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 100% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: SQL Server 2022 (docker, scripts/sql_servers.py). ODBC driver: ODBC Driver 18 for SQL Server. Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 100% at start, 51% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 1.67 ms (599.1 /s) [68% NOISY] | 1.48 ms (674.8 /s) [84% NOISY, 0.89x] | 1.38 ms (726.2 /s) [93% NOISY, 0.83x] | 1.37 ms (732.4 /s) [74% NOISY, 0.92x] |
| insert_batch (NOISY) | 5000 | 222.72 us (4.5 k/s) [192% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 443.59 us (2.3 k/s) [75% NOISY, 1.99x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| select_pk (NOISY) | 5000 | 2.10 ms (476.0 /s) [62% NOISY] | 1.13 ms (888.1 /s) [167% NOISY, 0.54x] | 1.65 ms (605.1 /s) [71% NOISY, 0.79x] | 1.17 ms (854.4 /s) [253% NOISY, 1.04x] |
| scan (NOISY) | 50000 | 4.69 us (213.0 k/s) [81% NOISY] | 3.84 us (260.7 k/s) [153% NOISY, 0.82x] | 4.18 us (239.5 k/s) [109% NOISY, 0.89x] | 3.73 us (267.9 k/s) [133% NOISY, 0.97x] |
| scan_rich (NOISY) | 50000 | 2.61 us (383.2 k/s) [151% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 3.49 us (286.8 k/s) [168% NOISY, 1.34x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| pool_read (NOISY) | 20000 | 291.19 us (3.4 k/s) [202% NOISY] | 319.65 us (3.1 k/s) [215% NOISY, 1.10x] | 331.39 us (3.0 k/s) [116% NOISY, 1.14x] | 357.40 us (2.8 k/s) [238% NOISY, 1.12x] |
| batch (NOISY) | 5000 | 1.13 ms (884.1 /s) [25%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.30 ms (772.2 /s) [44% NOISY, 1.14x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| bulk (NOISY) | 100000 | 5.07 us (197.1 k/s) [41% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 7.96 us (125.6 k/s) [46% NOISY, 1.57x] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 91.05 us (11.0 k/s) [128% NOISY] | skip: sync client (see crux_async) | 100.09 us (10.0 k/s) [55% NOISY, 1.10x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux [crux_native_preopt] | Crux [crux_async_preopt] |
|---|---|---|---|
| insert_bulk | 0.988x [0.729-1.089] | 0.966x [0.825-1.041] | 0.926x [0.860-1.122] |
| insert_batch | n/a | 1.200x [0.865-1.992] | n/a |
| select_pk | 0.969x [0.269-0.991] | 0.743x [0.312-1.423] | 1.039x [0.321-6.611] |
| scan | 1.200x [0.781-1.536] | 1.501x [0.850-2.232] | 0.934x [0.863-0.973] |
| scan_rich | n/a | 1.763x [1.336-3.283] | n/a |
| pool_read | 1.098x [1.097-1.150] | 1.138x [0.830-1.427] | 1.359x [1.072-1.864] |
| batch | n/a | 1.145x [0.890-1.776] | n/a |
| bulk | n/a | 1.511x [1.353-1.569] | n/a |
| concurrent | n/a | n/a | 1.110x [0.617-1.170] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 20.5 s | 0.2 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 13.8 s | 0.2 s | 5.26 MiB |
| Crux [crux_native_preopt] | prebuilt | 0.0 s | 0.0 s | 5.43 MiB |
| Crux [crux_async_preopt] | prebuilt | 0.0 s | 0.0 s | 5.26 MiB |

Host CPU load per round: 100%, 100%, 100%
