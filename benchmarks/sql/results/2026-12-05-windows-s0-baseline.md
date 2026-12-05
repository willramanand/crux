# SQLite bench 2026-12-05 (windows-s0-s1)

Repeats: 9 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 5% at start, 94% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql | Crux std::sql [crux_a] | Crux std::sql [crux_s1] | Rust rusqlite (bundled) | Go database/sql + modernc.org/sqlite (pure Go) |
|---|---|---|---|---|---|---|
| insert_bulk (NOISY) | 1000000 | 1.10 us (909.2 k/s) [321% NOISY] | 1.69 us (592.1 k/s) [154% NOISY, 1.54x] | 1.24 us (806.6 k/s) [174% NOISY, 1.13x] | 2.65 us (378.0 k/s) [138% NOISY, 2.41x] | 3.31 us (302.2 k/s) [263% NOISY, 3.01x] |
| insert_autocommit (NOISY) | 10000 | 19.99 us (50.0 k/s) [40% NOISY] | 20.94 us (47.8 k/s) [91% NOISY, 1.05x] | 17.69 us (56.5 k/s) [62% NOISY, 0.88x] | 19.84 us (50.4 k/s) [51% NOISY, 0.99x] | 26.74 us (37.4 k/s) [629% NOISY, 1.34x] |
| select_pk (NOISY) | 1000000 | 13.92 us (71.9 k/s) [147% NOISY] | 13.91 us (71.9 k/s) [87% NOISY, 1.00x] | 10.30 us (97.1 k/s) [97% NOISY, 0.74x] | 8.92 us (112.1 k/s) [175% NOISY, 0.64x] | 20.50 us (48.8 k/s) [83% NOISY, 1.47x] |
| scan_raw (NOISY) | 1000000 | 2.21 us (452.9 k/s) [270% NOISY] | 2.07 us (483.5 k/s) [124% NOISY, 0.94x] | 1.15 us (867.6 k/s) [355% NOISY, 0.52x] | 686 ns (1.46 M/s) [239% NOISY, 0.31x] | 777 ns (1.29 M/s) [696% NOISY, 0.35x] |
| scan_decode (NOISY) | 1000000 | 2.30 us (434.0 k/s) [201% NOISY] | 1.65 us (607.2 k/s) [152% NOISY, 0.71x] | 733 ns (1.36 M/s) [274% NOISY, 0.32x] | skip: no reflection row-decode in rusqlite (scan_raw is its typed-getter path) | skip: no reflection row-decode in database/sql (scan_raw is its Scan path) |
| aggregate (NOISY) | 10 | 803.88 ms (1.2 /s) [102% NOISY] | 844.50 ms (1.2 /s) [95% NOISY, 1.05x] | 673.43 ms (1.5 /s) [156% NOISY, 0.84x] | 737.65 ms (1.4 /s) [148% NOISY, 0.92x] | 905.29 ms (1.1 /s) [126% NOISY, 1.13x] |
| pool_read (NOISY) | 1000000 | 3.65 us (273.7 k/s) [160% NOISY] | 4.53 us (220.7 k/s) [158% NOISY, 1.24x] | 3.85 us (259.7 k/s) [272% NOISY, 1.05x] | 2.27 us (440.2 k/s) [239% NOISY, 0.62x] | 6.95 us (144.0 k/s) [344% NOISY, 1.90x] |
| mem_insert_bulk (NOISY) | 1000000 | 865 ns (1.16 M/s) [216% NOISY] | 874 ns (1.14 M/s) [144% NOISY, 1.01x] | 784 ns (1.28 M/s) [81% NOISY, 0.91x] | 469 ns (2.13 M/s) [328% NOISY, 0.54x] | 1.84 us (544.4 k/s) [391% NOISY, 2.12x] |
| mem_select_pk (NOISY) | 1000000 | 4.33 us (230.7 k/s) [121% NOISY] | 3.59 us (278.5 k/s) [231% NOISY, 0.83x] | 1.22 us (818.6 k/s) [286% NOISY, 0.28x] | 838 ns (1.19 M/s) [314% NOISY, 0.19x] | 5.78 us (173.1 k/s) [102% NOISY, 1.33x] |

| impl | sqlite | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql | 3.54.1 | 0.9 s | 0.3 s | 1.45 MiB |
| Crux std::sql [crux_a] | 3.54.1 | 1.0 s | 0.3 s | 1.45 MiB |
| Crux std::sql [crux_s1] | 3.54.1 | 4.4 s | 0.7 s | 1.46 MiB |
| Rust rusqlite (bundled) | 3.54.1 | 42.0 s | 1.3 s | 1.84 MiB |
| Go database/sql + modernc.org/sqlite (pure Go) | 3.54.1 | 24.3 s | 0.3 s | 9.60 MiB |

Paired A/B vs `crux` (median of per-round ns/op ratios; < 1.00 = variant faster; [min-max]):

| workload | crux_a | crux_s1 |
|---|---|---|
| insert_bulk | 1.004x [0.295-4.311] | 0.741x [0.201-3.795] |
| insert_autocommit | 1.012x [0.998-1.729] | 1.007x [0.760-1.180] |
| select_pk | 0.831x [0.477-1.738] | 0.668x [0.363-1.172] |
| scan_raw | 0.918x [0.253-2.219] | 0.411x [0.128-0.984] |
| scan_decode | 0.814x [0.326-2.787] | 0.482x [0.089-1.768] |
| aggregate | 1.049x [0.529-2.198] | 0.963x [0.378-2.397] |
| pool_read | 1.435x [0.560-4.352] | 1.244x [0.437-3.369] |
| mem_insert_bulk | 0.968x [0.447-2.050] | 0.931x [0.356-1.833] |
| mem_select_pk | 1.038x [0.436-2.379] | 0.497x [0.139-1.037] |

Host CPU load per round: 96%, 91%, 36%, 99%, 100%, 100%, 100%, 99%, 100%
