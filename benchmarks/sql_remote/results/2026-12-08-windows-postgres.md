# PostgreSQL 17 remote SQL bench 2026-12-08 (windows)

Server: PostgreSQL 17 (docker, scripts/sql_servers.py). ODBC driver: PostgreSQL Unicode(x64). Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 7% at start, 100% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 513.73 us (1.9 k/s) [43% NOISY] | 466.89 us (2.1 k/s) [63% NOISY, 0.91x] | 1.04 ms (962.3 /s) [36% NOISY, 2.02x] | 506.95 us (2.0 k/s) [70% NOISY, 0.99x] | 1.15 ms (871.0 /s) [37% NOISY, 2.23x] | 511.63 us (2.0 k/s) [52% NOISY, 1.00x] |
| insert_batch (NOISY) | 5000 | 9.75 us (102.5 k/s) [111% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 15.89 us (62.9 k/s) [71% NOISY, 1.63x] | 13.73 us (72.8 k/s) [130% NOISY, 1.41x] | 20.77 us (48.2 k/s) [43% NOISY, 2.13x] | 8.79 us (113.7 k/s) [46% NOISY, 0.90x] |
| select_pk (NOISY) | 5000 | 630.47 us (1.6 k/s) [32% NOISY] | 506.42 us (2.0 k/s) [26% NOISY, 0.80x] | 612.25 us (1.6 k/s) [47% NOISY, 0.97x] | 516.29 us (1.9 k/s) [39% NOISY, 0.82x] | 484.02 us (2.1 k/s) [55% NOISY, 0.77x] | 652.78 us (1.5 k/s) [13%, 1.04x] |
| scan (NOISY) | 50000 | 1.60 us (625.9 k/s) [69% NOISY] | 1.05 us (950.7 k/s) [146% NOISY, 0.66x] | 2.87 us (348.8 k/s) [80% NOISY, 1.79x] | 827 ns (1.21 M/s) [198% NOISY, 0.52x] | 2.22 us (450.6 k/s) [143% NOISY, 1.39x] | 616 ns (1.62 M/s) [95% NOISY, 0.39x] |
| scan_rich (NOISY) | 50000 | 2.05 us (487.9 k/s) [98% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 10.57 us (94.6 k/s) [57% NOISY, 5.16x] | 2.87 us (348.6 k/s) [87% NOISY, 1.40x] | 4.93 us (202.9 k/s) [105% NOISY, 2.40x] | 1.18 us (845.4 k/s) [78% NOISY, 0.58x] |
| pool_read (NOISY) | 20000 | 151.81 us (6.6 k/s) [18%] | 153.67 us (6.5 k/s) [21%, 1.01x] | 143.86 us (7.0 k/s) [14%, 0.95x] | 131.76 us (7.6 k/s) [29% NOISY, 0.87x] | 160.96 us (6.2 k/s) [19%, 1.06x] | 141.72 us (7.1 k/s) [30% NOISY, 0.93x] |
| batch (NOISY) | 5000 | 25.83 us (38.7 k/s) [15%] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 1.36 ms (733.1 /s) [56% NOISY, 52.82x] | 55.74 us (17.9 k/s) [80% NOISY, 2.16x] | skip: no SqlBatch twin over ODBC | 49.26 us (20.3 k/s) [12%, 1.91x] |
| bulk (NOISY) | 100000 | 2.03 us (493.0 k/s) [93% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 12.63 us (79.2 k/s) [41% NOISY, 6.23x] | 2.16 us (463.3 k/s) [113% NOISY, 1.06x] | skip: no bulk_insert twin over ODBC | 2.32 us (430.4 k/s) [95% NOISY, 1.15x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 48.25 us (20.7 k/s) [46% NOISY] | skip: sync ODBC client (see crux_async) | 39.10 us (25.6 k/s) [37% NOISY, 0.81x] | skip: sync ODBC client | 47.35 us (21.1 k/s) [58% NOISY, 0.98x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref otherwise, `crux_odbc` on MSSQL):

| workload | Crux std::sql (ODBC) | Rust tokio-postgres + deadpool | Rust odbc-api (ODBC) | Go pgx/v5 (native) |
|---|---|---|---|---|
| insert_bulk | 1.864x [1.829-2.055] | 0.987x [0.802-1.043] | 2.090x [2.058-2.270] | 1.012x [0.936-1.025] |
| insert_batch | 1.586x [1.223-1.630] | 1.408x [1.295-1.535] | 2.129x [1.418-2.591] | 0.902x [0.614-1.101] |
| select_pk | 1.038x [0.971-1.143] | 0.981x [0.795-1.001] | 0.867x [0.768-0.992] | 1.035x [0.966-1.180] |
| scan | 1.794x [1.588-1.805] | 0.518x [0.488-0.917] | 1.521x [1.374-2.096] | 0.385x [0.376-0.442] |
| scan_rich | 3.597x [3.291-5.157] | 0.924x [0.599-1.400] | 2.499x [2.390-2.524] | 0.440x [0.425-0.577] |
| pool_read | 0.945x [0.937-0.990] | 0.892x [0.868-0.979] | 0.977x [0.901-1.108] | 0.976x [0.901-1.045] |
| batch | 51.383x [29.370-52.895] | 1.880x [1.451-3.189] | n/a | 1.891x [1.661-2.129] |
| bulk | 6.131x [3.770-6.969] | 0.728x [0.644-1.727] | n/a | 0.937x [0.634-1.145] |
| concurrent | n/a | 0.810x [0.758-0.831] | n/a | 0.888x [0.850-1.120] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.3 s | 0.1 s | 4.24 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.3 s | 0.1 s | 4.44 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 2.1 s | 0.1 s | 2.06 MiB |
| Rust tokio-postgres + deadpool | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 28.0 s | 7.6 s | 1.53 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 19.6 s | 1.8 s | 0.35 MiB |
| Go pgx/v5 (native) | go version go1.26.5 windows/amd64 | 6.7 s | 0.3 s | 16.14 MiB |

Host CPU load per round: 40%, 69%, 100%
