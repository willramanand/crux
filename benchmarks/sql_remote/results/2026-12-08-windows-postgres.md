# PostgreSQL 17 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 72% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 72% at start, 93% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|---|---|---|
| insert_bulk | 5000 | 580.37 us (1.7 k/s) [16%] | 530.16 us (1.9 k/s) [17%, 0.91x] | 1.17 ms (854.1 /s) [5%, 2.02x] | 586.88 us (1.7 k/s) [9%, 1.01x] | 1.20 ms (833.5 /s) [7%, 2.07x] | 581.03 us (1.7 k/s) [17%, 1.00x] |
| insert_batch (NOISY) | 5000 | 9.36 us (106.8 k/s) [62% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 15.28 us (65.4 k/s) [40% NOISY, 1.63x] | 13.26 us (75.4 k/s) [79% NOISY, 1.42x] | 16.48 us (60.7 k/s) [41% NOISY, 1.76x] | 8.83 us (113.3 k/s) [68% NOISY, 0.94x] |
| select_pk (NOISY) | 5000 | 604.59 us (1.7 k/s) [58% NOISY] | 561.06 us (1.8 k/s) [13%, 0.93x] | 614.06 us (1.6 k/s) [10%, 1.02x] | 587.02 us (1.7 k/s) [16%, 0.97x] | 616.57 us (1.6 k/s) [42% NOISY, 1.02x] | 603.30 us (1.7 k/s) [33% NOISY, 1.00x] |
| scan (NOISY) | 50000 | 811 ns (1.23 M/s) [129% NOISY] | 983 ns (1.02 M/s) [83% NOISY, 1.21x] | 3.76 us (265.7 k/s) [52% NOISY, 4.64x] | 1.31 us (761.4 k/s) [184% NOISY, 1.62x] | 3.35 us (298.2 k/s) [85% NOISY, 4.13x] | 1.45 us (690.1 k/s) [37% NOISY, 1.79x] |
| scan_rich (NOISY) | 50000 | 1.38 us (724.6 k/s) [136% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 10.43 us (95.9 k/s) [47% NOISY, 7.56x] | 1.39 us (721.2 k/s) [171% NOISY, 1.00x] | 5.27 us (189.9 k/s) [81% NOISY, 3.82x] | 1.27 us (788.7 k/s) [131% NOISY, 0.92x] |
| pool_read (NOISY) | 20000 | 168.27 us (5.9 k/s) [10%] | 156.42 us (6.4 k/s) [27% NOISY, 0.93x] | 168.78 us (5.9 k/s) [34% NOISY, 1.00x] | 156.31 us (6.4 k/s) [43% NOISY, 0.93x] | 645.81 us (1.5 k/s) [18%, 3.84x] | 172.57 us (5.8 k/s) [11%, 1.03x] |
| batch (NOISY) | 5000 | 27.10 us (36.9 k/s) [28% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.19 ms (843.7 /s) [16%, 43.73x] | 32.76 us (30.5 k/s) [41% NOISY, 1.21x] | skip: no SqlBatch twin over ODBC | 23.75 us (42.1 k/s) [33% NOISY, 0.88x] |
| bulk (NOISY) | 100000 | 2.31 us (432.9 k/s) [53% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 10.66 us (93.8 k/s) [16%, 4.62x] | 2.14 us (467.8 k/s) [122% NOISY, 0.93x] | skip: no bulk_insert twin over ODBC | 1.55 us (646.8 k/s) [125% NOISY, 0.67x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 40.06 us (25.0 k/s) [17%] | skip: sync ODBC client (see crux_async) | 39.08 us (25.6 k/s) [35% NOISY, 0.98x] | skip: sync ODBC client | 48.21 us (20.7 k/s) [45% NOISY, 1.20x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|---|
| insert_bulk | 0.909x [0.842-0.983] | 1.984x [1.841-2.170] | 0.996x [0.946-1.099] | 1.999x [1.940-2.245] | 0.963x [0.890-1.081] |
| insert_batch | n/a | 1.940x [1.184-2.137] | 1.274x [0.832-2.025] | 1.994x [0.962-2.311] | 1.046x [0.535-1.380] |
| select_pk | 0.925x [0.864-2.123] | 1.018x [0.906-2.130] | 1.029x [0.873-1.832] | 1.066x [0.847-1.333] | 1.031x [0.941-1.480] |
| scan | 1.311x [0.550-2.545] | 3.165x [1.652-5.687] | 1.620x [0.581-1.916] | 3.003x [1.931-6.410] | 1.608x [0.840-2.172] |
| scan_rich | n/a | 7.241x [3.937-8.197] | 1.441x [0.520-2.378] | 5.595x [1.976-6.576] | 1.046x [0.375-1.795] |
| pool_read | 0.930x [0.684-0.987] | 1.015x [0.663-1.055] | 0.987x [0.615-1.035] | 3.865x [3.124-3.938] | 1.012x [0.963-1.114] |
| batch | n/a | 41.430x [36.099-54.101] | 1.230x [1.209-1.518] | n/a | 0.883x [0.681-0.908] |
| bulk | n/a | 5.000x [3.763-7.670] | 0.968x [0.524-1.722] | n/a | 1.007x [0.491-1.393] |
| concurrent | n/a | n/a | 0.969x [0.936-1.167] | n/a | 1.134x [0.875-1.447] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.6 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.8 s | 0.0 s | 5.27 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 2.8 s | 0.1 s | 2.14 MiB |
| Rust tokio-postgres + deadpool | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 51.9 s | 7.6 s | 1.51 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 49.2 s | 2.3 s | 0.35 MiB |
| Go pgx/v5 (native) | go version go1.26.5 windows/amd64 | 8.9 s | 0.5 s | 16.14 MiB |

Host CPU load per round: 90%, 80%, 85%, 100%, 100%
