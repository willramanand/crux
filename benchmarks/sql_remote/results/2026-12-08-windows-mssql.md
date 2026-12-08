# SQL Server 2022 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 83% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: SQL Server 2022 (docker, scripts/sql_servers.py). ODBC driver: ODBC Driver 18 for SQL Server. Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 5 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 83% at start, 18% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql (native) | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tiberius + bb8 | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 638.50 us (1.6 k/s) [42% NOISY] | 609.75 us (1.6 k/s) [41% NOISY, 0.95x] | 680.50 us (1.5 k/s) [46% NOISY, 1.07x] | 737.55 us (1.4 k/s) [37% NOISY, 1.16x] | 774.03 us (1.3 k/s) [42% NOISY, 1.21x] | 783.66 us (1.3 k/s) [33% NOISY, 1.23x] |
| insert_batch (NOISY) | 5000 | 143.60 us (7.0 k/s) [52% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 23.47 us (42.6 k/s) [46% NOISY, 0.16x] | 129.68 us (7.7 k/s) [43% NOISY, 0.90x] | 22.07 us (45.3 k/s) [104% NOISY, 0.15x] | 138.81 us (7.2 k/s) [29% NOISY, 0.97x] |
| select_pk (NOISY) | 5000 | 630.69 us (1.6 k/s) [30% NOISY] | 621.34 us (1.6 k/s) [51% NOISY, 0.99x] | 654.54 us (1.5 k/s) [41% NOISY, 1.04x] | 684.21 us (1.5 k/s) [28% NOISY, 1.08x] | 781.16 us (1.3 k/s) [43% NOISY, 1.24x] | 680.11 us (1.5 k/s) [38% NOISY, 1.08x] |
| scan (NOISY) | 50000 | 942 ns (1.06 M/s) [52% NOISY] | 1.05 us (953.5 k/s) [24%, 1.11x] | 1.60 us (623.5 k/s) [186% NOISY, 1.70x] | 1.57 us (638.5 k/s) [105% NOISY, 1.66x] | 1.34 us (745.6 k/s) [32% NOISY, 1.42x] | 1.84 us (544.0 k/s) [27% NOISY, 1.95x] |
| scan_rich (NOISY) | 50000 | 872 ns (1.15 M/s) [61% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 4.46 us (224.2 k/s) [63% NOISY, 5.11x] | 1.58 us (634.3 k/s) [58% NOISY, 1.81x] | 2.44 us (409.0 k/s) [75% NOISY, 2.80x] | 2.10 us (475.1 k/s) [86% NOISY, 2.41x] |
| pool_read (NOISY) | 20000 | 184.24 us (5.4 k/s) [52% NOISY] | 180.87 us (5.5 k/s) [29% NOISY, 0.98x] | 180.04 us (5.6 k/s) [41% NOISY, 0.98x] | 355.47 us (2.8 k/s) [32% NOISY, 1.93x] | 335.00 us (3.0 k/s) [41% NOISY, 1.82x] | 174.87 us (5.7 k/s) [47% NOISY, 0.95x] |
| batch (NOISY) | 5000 | 641.15 us (1.6 k/s) [57% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 543.10 us (1.8 k/s) [62% NOISY, 0.85x] | 630.21 us (1.6 k/s) [51% NOISY, 0.98x] | skip: no SqlBatch twin over ODBC | 680.60 us (1.5 k/s) [39% NOISY, 1.06x] |
| bulk (NOISY) | 100000 | 2.10 us (476.3 k/s) [66% NOISY] | skip: async twin covers insert_bulk/select_pk/scan/pool_read/concurrent | 11.61 us (86.1 k/s) [43% NOISY, 5.53x] | 2.15 us (465.5 k/s) [76% NOISY, 1.02x] | skip: no bulk_insert twin over ODBC | 2.58 us (387.7 k/s) [58% NOISY, 1.23x] |
| concurrent (NOISY) | 20480 | skip: sync client (see crux_async) | 38.76 us (25.8 k/s) [109% NOISY] | skip: sync ODBC client (see crux_async) | 86.03 us (11.6 k/s) [75% NOISY, 2.22x] | skip: sync ODBC client | 53.55 us (18.7 k/s) [53% NOISY, 1.38x] |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux std::sql (async) | Crux std::sql (ODBC) | Rust tiberius + bb8 | Rust odbc-api (ODBC) | Go go-mssqldb (TDS) |
|---|---|---|---|---|---|
| insert_bulk | 0.951x [0.913-0.963] | 1.045x [1.007-1.079] | 1.042x [1.010-1.155] | 1.055x [1.038-1.295] | 1.076x [1.003-1.227] |
| insert_batch | n/a | 0.154x [0.129-0.188] | 1.006x [0.643-1.179] | 0.143x [0.118-0.272] | 1.090x [0.731-1.166] |
| select_pk | 0.907x [0.752-1.085] | 0.918x [0.855-1.151] | 0.986x [0.807-1.099] | 1.042x [0.918-1.268] | 0.980x [0.911-1.157] |
| scan | 1.142x [0.902-1.500] | 1.742x [1.318-3.945] | 1.642x [1.318-2.605] | 1.411x [1.129-1.767] | 1.949x [1.547-2.316] |
| scan_rich | n/a | 4.614x [3.985-5.113] | 1.704x [1.543-1.977] | 2.825x [2.792-3.151] | 2.413x [1.739-2.726] |
| pool_read | 0.987x [0.937-1.258] | 0.992x [0.933-1.151] | 1.841x [1.784-2.209] | 1.839x [1.735-2.174] | 0.951x [0.906-1.095] |
| batch | n/a | 1.094x [0.844-1.123] | 1.029x [0.869-1.155] | n/a | 1.032x [0.917-1.460] |
| bulk | n/a | 5.452x [3.792-7.609] | 1.023x [0.816-1.464] | n/a | 1.229x [1.050-1.480] |
| concurrent | n/a | n/a | 1.711x [1.172-2.496] | n/a | 1.110x [0.900-1.538] |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql (native) | cruxc 0.4.1-prototype | 2.5 s | 0.0 s | 5.43 MiB |
| Crux std::sql (async) | cruxc 0.4.1-prototype | 2.8 s | 0.1 s | 5.27 MiB |
| Crux std::sql (ODBC) | cruxc 0.4.1-prototype | 2.8 s | 0.1 s | 2.14 MiB |
| Rust tiberius + bb8 | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 45.1 s | 9.3 s | 3.75 MiB |
| Rust odbc-api (ODBC) | rustc 1.99.1 (58cf8f9c3 2026-10-13) | 49.7 s | 2.2 s | 0.35 MiB |
| Go go-mssqldb (TDS) | go version go1.26.5 windows/amd64 | 7.4 s | 0.4 s | 16.14 MiB |

Host CPU load per round: 52%, 77%, 90%, 32%, 53%
