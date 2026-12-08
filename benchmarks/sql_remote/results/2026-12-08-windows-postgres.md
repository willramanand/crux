# PostgreSQL 17 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 84% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 84% at start, 54% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 616.74 us (1.6 k/s) [17%] | 582.57 us (1.7 k/s) [31% NOISY, 0.94x] | 1.28 ms (778.9 /s) [40% NOISY, 2.08x] | 665.70 us (1.5 k/s) [31% NOISY, 1.08x] | 1.34 ms (748.0 /s) [44% NOISY, 2.17x] | 659.82 us (1.5 k/s) [56% NOISY, 1.07x] |
| insert_batch (NOISY) | 5000 | 9.73 us (102.8 k/s) [34% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 12.82 us (78.0 k/s) [88% NOISY, 1.32x] | 8.48 us (117.9 k/s) [152% NOISY, 0.87x] | 12.34 us (81.0 k/s) [89% NOISY, 1.27x] | 7.90 us (126.5 k/s) [141% NOISY, 0.81x] |
| select_pk (NOISY) | 5000 | 667.78 us (1.5 k/s) [92% NOISY] | 554.42 us (1.8 k/s) [90% NOISY, 0.83x] | 676.63 us (1.5 k/s) [46% NOISY, 1.01x] | 647.13 us (1.5 k/s) [68% NOISY, 0.97x] | 638.31 us (1.6 k/s) [19%, 0.96x] | 612.36 us (1.6 k/s) [56% NOISY, 0.92x] |
| scan (NOISY) | 50000 | 804 ns (1.24 M/s) [162% NOISY] | 1.02 us (982.6 k/s) [134% NOISY, 1.27x] | 3.52 us (284.2 k/s) [43% NOISY, 4.37x] | 953 ns (1.05 M/s) [63% NOISY, 1.18x] | 3.03 us (330.1 k/s) [80% NOISY, 3.77x] | 676 ns (1.48 M/s) [441% NOISY, 0.84x] |
| scan_rich (NOISY) | 50000 | 909 ns (1.10 M/s) [15%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 6.57 us (152.1 k/s) [35% NOISY, 7.23x] | 1.17 us (851.7 k/s) [53% NOISY, 1.29x] | 5.14 us (194.6 k/s) [50% NOISY, 5.65x] | 899 ns (1.11 M/s) [119% NOISY, 0.99x] |
| pool_read (NOISY) | 20000 | 172.49 us (5.8 k/s) [55% NOISY] | 168.77 us (5.9 k/s) [29% NOISY, 0.98x] | 171.84 us (5.8 k/s) [47% NOISY, 1.00x] | 159.76 us (6.3 k/s) [50% NOISY, 0.93x] | 692.27 us (1.4 k/s) [48% NOISY, 4.01x] | 187.81 us (5.3 k/s) [50% NOISY, 1.09x] |
| batch (NOISY) | 5000 | 24.32 us (41.1 k/s) [87% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.27 ms (784.5 /s) [79% NOISY, 52.42x] | 34.26 us (29.2 k/s) [79% NOISY, 1.41x] | skip: no SqlBatch twin over ODBC | 21.52 us (46.5 k/s) [173% NOISY, 0.88x] |
| bulk (NOISY) | 100000 | 1.69 us (593.1 k/s) [76% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 10.55 us (94.8 k/s) [39% NOISY, 6.26x] | 1.52 us (658.2 k/s) [62% NOISY, 0.90x] | skip: no bulk_insert twin over ODBC | 1.30 us (770.4 k/s) [61% NOISY, 0.77x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 37.93 us (26.4 k/s) [70% NOISY] | skip: sync ODBC client (see crux_async) | 36.00 us (27.8 k/s) [106% NOISY, 0.95x] | skip: sync ODBC client | 35.41 us (28.2 k/s) [109% NOISY, 0.93x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|---|
| insert_bulk | 0.940x [0.910-1.123] | 2.094x [1.906-2.511] | 1.066x [0.881-1.086] | 2.130x [1.696-2.306] | 0.999x [0.927-1.437] |
| insert_batch | n/a | 1.318x [1.048-1.823] | 0.861x [0.591-1.578] | 1.423x [1.171-1.896] | 0.812x [0.722-1.487] |
| select_pk | 0.951x [0.823-1.029] | 0.916x [0.844-1.750] | 0.969x [0.887-1.392] | 0.956x [0.749-1.819] | 0.904x [0.654-1.138] |
| scan | 0.983x [0.516-3.109] | 3.366x [1.717-5.523] | 1.146x [0.764-1.432] | 2.871x [1.663-4.553] | 0.941x [0.537-1.795] |
| scan_rich | n/a | 7.820x [6.740-9.235] | 1.338x [1.200-2.206] | 6.362x [5.363-8.591] | 1.004x [0.925-2.147] |
| pool_read | 0.999x [0.951-1.315] | 0.996x [0.909-1.049] | 1.011x [0.769-1.070] | 4.013x [3.381-4.747] | 1.093x [0.903-1.180] |
| batch | n/a | 55.590x [23.135-69.034] | 1.170x [0.880-1.685] | n/a | 0.879x [0.786-1.889] |
| bulk | n/a | 7.347x [4.716-11.157] | 1.002x [0.653-1.387] | n/a | 0.980x [0.580-1.108] |
| concurrent | n/a | n/a | 0.949x [0.683-1.687] | n/a | 1.004x [0.735-1.430] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.4 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.7 s | 0.1 s | 5.26 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 3.1 s | 0.1 s | 2.13 MiB |
| Rust tokio-postgres + deadpool | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 53.1 s | 7.8 s | 1.51 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 54.9 s | 2.1 s | 0.35 MiB |
| Go pgx/v5 (native) | go version go1.26.5 windows/amd64 | 8.8 s | 0.5 s | 16.14 MiB |

Host CPU load per round: 96%, 97%, 65%, 97%, 91%
