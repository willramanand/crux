# MySQL 8.4 remote SQL bench 2026-12-08 (windows)

> **WARNING — HOST NOISY**: host CPU load was 99% (above quiet threshold 30.0%) when the timed run began. Rerun on a quiet host before trusting absolute timings.

Server: MySQL 8.4 (docker, scripts/sql_servers.py). ODBC driver: MySQL ODBC 9.5 Unicode Driver. Commit: `aa7db6c3c`. Threads (`pool_read`): 4. Concurrency (`concurrent`): 256 on 1 OS thread. Repeats: 3 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 99% at start, 100% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux MySQL (off) | Crux MySQL (zlib) | Crux MySQL (zstd) |
|---|---|---|---|---|
| insert_bulk | 5000 | 659.34 us (1.5 k/s) [20%] | 665.57 us (1.5 k/s) [8%, 1.01x] | 615.13 us (1.6 k/s) [22%, 0.93x] |
| insert_batch | 5000 | 40.30 us (24.8 k/s) [10%] | 38.37 us (26.1 k/s) [1%, 0.95x] | 38.91 us (25.7 k/s) [13%, 0.97x] |
| select_pk | 5000 | 602.73 us (1.7 k/s) [16%] | 661.24 us (1.5 k/s) [6%, 1.10x] | 609.61 us (1.6 k/s) [20%, 1.01x] |
| scan (NOISY) | 50000 | 592 ns (1.69 M/s) [78% NOISY] | 2.69 us (372.1 k/s) [48% NOISY, 4.54x] | 909 ns (1.10 M/s) [40% NOISY, 1.54x] |
| scan_rich (NOISY) | 50000 | 875 ns (1.14 M/s) [27% NOISY] | 5.78 us (173.0 k/s) [63% NOISY, 6.61x] | 1.63 us (612.5 k/s) [105% NOISY, 1.87x] |
| pool_read | 20000 | 164.76 us (6.1 k/s) [4%] | 172.20 us (5.8 k/s) [4%, 1.05x] | 176.23 us (5.7 k/s) [16%, 1.07x] |
| batch (NOISY) | 5000 | 164.60 us (6.1 k/s) [9%] | 191.31 us (5.2 k/s) [41% NOISY, 1.16x] | 160.16 us (6.2 k/s) [26% NOISY, 0.97x] |
| bulk (NOISY) | 100000 | 11.52 us (86.8 k/s) [43% NOISY] | 9.69 us (103.2 k/s) [32% NOISY, 0.84x] | 9.35 us (106.9 k/s) [14%, 0.81x] |
| concurrent |  | skip: sync client (see crux_async) | skip: sync client (see crux_async) | skip: sync client (see crux_async) |

Paired per-round ratio impl / Crux (median [min-max]; > 1.00 = Crux faster; `crux_async` ref for `concurrent`, `crux_native` ref for other workloads; variants compared against their matching base impl):

| workload | Crux MySQL (zlib) | Crux MySQL (zstd) |
|---|---|---|
| insert_bulk | 1.007x [0.987-1.161] | 1.006x [0.933-1.009] |
| insert_batch | 0.956x [0.890-0.989] | 0.990x [0.966-1.011] |
| select_pk | 1.110x [0.984-1.126] | 1.011x [0.982-1.020] |
| scan | 2.785x [2.567-5.055] | 1.561x [0.595-1.667] |
| scan_rich | 5.757x [3.143-8.318] | 1.866x [1.215-3.799] |
| pool_read | 1.060x [1.004-1.070] | 1.052x [0.979-1.181] |
| batch | 1.162x [1.044-1.428] | 1.041x [0.963-1.210] |
| bulk | 0.697x [0.677-0.841] | 0.814x [0.523-0.861] |
| concurrent | n/a | n/a |

| impl | toolchain | clean build | incr build | binary |
|---|---|---|---|---|
| Crux MySQL (off) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |
| Crux MySQL (zlib) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |
| Crux MySQL (zstd) | cruxc 0.4.1-prototype | 3.3 s | 0.1 s | 5.43 MiB |

Host CPU load per round: 99%, 80%, 94%
