# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 82% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `4e64a59d7`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 82% at start, 63% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux MySQL (off) | Crux MySQL (zlib) | Crux MySQL (zstd) |
|---|---|---|---|---|
| insert_bulk (NOISY) | 5000 | 492.05 us (2.0 k/s) [51% NOISY] | 445.92 us (2.2 k/s) [51% NOISY, 0.91x] | 531.67 us (1.9 k/s) [30% NOISY, 1.08x] |
| insert_batch (NOISY) | 5000 | 41.40 us (24.2 k/s) [57% NOISY] | 39.05 us (25.6 k/s) [10%, 0.94x] | 37.43 us (26.7 k/s) [20%, 0.90x] |
| select_pk (NOISY) | 5000 | 511.92 us (2.0 k/s) [37% NOISY] | 447.67 us (2.2 k/s) [51% NOISY, 0.87x] | 537.20 us (1.9 k/s) [35% NOISY, 1.05x] |
| scan | 50000 | 659 ns (1.52 M/s) [14%] | 1.46 us (686.3 k/s) [4%, 2.21x] | 468 ns (2.14 M/s) [12%, 0.71x] |
| scan_rich (NOISY) | 50000 | 1.26 us (792.5 k/s) [41% NOISY] | 2.30 us (434.9 k/s) [9%, 1.82x] | 853 ns (1.17 M/s) [19%, 0.68x] |
| pool_read (NOISY) | 20000 | 125.88 us (7.9 k/s) [39% NOISY] | 119.87 us (8.3 k/s) [41% NOISY, 0.95x] | 118.51 us (8.4 k/s) [33% NOISY, 0.94x] |
| batch (NOISY) | 5000 | 138.05 us (7.2 k/s) [46% NOISY] | 174.21 us (5.7 k/s) [28% NOISY, 1.26x] | 135.96 us (7.4 k/s) [11%, 0.98x] |
| bulk | 100000 | 6.46 us (154.8 k/s) [13%] | 7.03 us (142.2 k/s) [15%, 1.09x] | 6.70 us (149.2 k/s) [13%, 1.04x] |
| concurrent |  | skip: sync client (see crux_async) | skip: sync client (see crux_async) | skip: sync client (see crux_async) |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux MySQL (zlib) | Crux MySQL (zstd) |
|---|---|---|
| insert_bulk | 1.019x [0.867-1.149] | 1.081x [0.910-1.094] |
| insert_batch | 0.943x [0.676-1.006] | 0.803x [0.676-1.024] |
| select_pk | 1.173x [0.874-1.190] | 1.075x [1.049-1.118] |
| scan | 2.164x [2.152-2.526] | 0.710x [0.687-0.890] |
| scan_rich | 1.822x [1.723-3.122] | 0.676x [0.642-1.267] |
| pool_read | 1.012x [0.952-1.021] | 0.924x [0.890-1.041] |
| batch | 1.031x [0.903-1.470] | 0.985x [0.771-1.027] |
| bulk | 1.126x [1.061-1.142] | 0.978x [0.973-1.037] |
| concurrent | n/a | n/a |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux MySQL (off) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |
| Crux MySQL (zlib) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |
| Crux MySQL (zstd) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |

Host CPU load per round: 88%, 36%, 59%
