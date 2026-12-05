# SQLite bench 2026-12-05 (windows)

Repeats: 7 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 100% at start, 100% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql | Crux std::sql [crux_base] | Rust rusqlite (bundled) | Go database/sql + modernc.org/sqlite (pure Go) |
|---|---|---|---|---|---|
| insert_bulk (NOISY) | 1000000 | 969 ns (1.03 M/s) [28% NOISY] | 1.18 us (844.7 k/s) [24%, 1.22x] | 1.00 us (998.4 k/s) [21%, 1.03x] | 2.72 us (367.1 k/s) [12%, 2.81x] |
| insert_autocommit (NOISY) | 10000 | 17.57 us (56.9 k/s) [13%] | 18.21 us (54.9 k/s) [14%, 1.04x] | 17.96 us (55.7 k/s) [239% NOISY, 1.02x] | 25.02 us (40.0 k/s) [167% NOISY, 1.42x] |
| select_pk (NOISY) | 1000000 | 7.81 us (128.1 k/s) [14%] | 9.83 us (101.7 k/s) [72% NOISY, 1.26x] | 7.92 us (126.3 k/s) [41% NOISY, 1.01x] | 15.60 us (64.1 k/s) [114% NOISY, 2.00x] |
| scan_raw | 1000000 | 571 ns (1.75 M/s) [10%] | 2.09 us (478.9 k/s) [21%, 3.66x] | 346 ns (2.89 M/s) [14%, 0.61x] | 950 ns (1.05 M/s) [22%, 1.67x] |
| scan_decode | 1000000 | 482 ns (2.07 M/s) [22%] | 2.05 us (487.5 k/s) [11%, 4.26x] | skip: no reflection row-decode in rusqlite (scan_raw is its typed-getter path) | skip: no reflection row-decode in database/sql (scan_raw is its Scan path) |
| scan_ref (NOISY) | 1000000 | 227 ns (4.40 M/s) [63% NOISY] | skip: failed: rc=3  | 213 ns (4.70 M/s) [24%, 0.94x] | 746 ns (1.34 M/s) [5%, 3.28x] |
| aggregate (NOISY) | 10 | 489.53 ms (2.0 /s) [35% NOISY] | 525.09 ms (1.9 /s) [16%, 1.07x] | 520.03 ms (1.9 /s) [36% NOISY, 1.06x] | 969.52 ms (1.0 /s) [8%, 1.98x] |
| pool_read (NOISY) | 1000000 | 2.37 us (421.9 k/s) [39% NOISY] | 2.68 us (373.5 k/s) [160% NOISY, 1.13x] | 2.86 us (350.2 k/s) [12%, 1.20x] | 6.24 us (160.3 k/s) [79% NOISY, 2.63x] |
| mem_insert_bulk | 1000000 | 774 ns (1.29 M/s) [7%] | 954 ns (1.05 M/s) [4%, 1.23x] | 528 ns (1.89 M/s) [11%, 0.68x] | 2.13 us (469.0 k/s) [9%, 2.76x] |
| mem_select_pk (NOISY) | 1000000 | 1.35 us (740.4 k/s) [10%] | 3.37 us (296.8 k/s) [25%, 2.49x] | 846 ns (1.18 M/s) [11%, 0.63x] | 4.19 us (238.9 k/s) [42% NOISY, 3.10x] |

| impl | sqlite | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql | 3.54.1 | 0.0 s | 0.0 s | 1.49 MiB |
| Crux std::sql [crux_base] | 3.54.1 | 0.0 s | 0.0 s | 1.45 MiB |
| Rust rusqlite (bundled) | 3.54.1 | 29.4 s | 1.4 s | 1.84 MiB |
| Go database/sql + modernc.org/sqlite (pure Go) | 3.54.1 | 30.9 s | 0.4 s | 9.60 MiB |

Paired A/B vs `crux` (median of per-round ns/op ratios; < 1.00 = variant faster; [min-max]):

| workload | crux_base |
|---|---|
| insert_bulk | 1.197x [1.110-1.415] |
| insert_autocommit | 1.039x [0.985-1.108] |
| select_pk | 1.252x [1.095-2.052] |
| scan_raw | 3.665x [3.320-4.311] |
| scan_decode | 4.249x [3.431-4.437] |
| scan_ref | n/a |
| aggregate | 1.035x [0.887-1.158] |
| pool_read | 1.129x [0.879-2.685] |
| mem_insert_bulk | 1.226x [1.172-1.257] |
| mem_select_pk | 2.592x [2.355-2.811] |

Host CPU load per round: 100%, 100%, 100%, 100%, 100%, 100%, 100%
