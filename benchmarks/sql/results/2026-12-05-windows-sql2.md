# SQLite bench 2026-12-05 (windows)

Repeats: 7 (median ns/op, [spread %], ratio vs Crux; lower ns/op = faster).
Host CPU load: 5% at start, 96% at end. `NOISY` = spread above 25% (rerun on a quiet host before trusting that cell).

| workload | ops | Crux std::sql | Crux std::sql [crux_base] | Rust rusqlite (bundled) |
|---|---|---|---|---|
| insert_bulk (NOISY) | 1000000 | 585 ns (1.71 M/s) [177% NOISY] | 657 ns (1.52 M/s) [274% NOISY, 1.12x] | 638 ns (1.57 M/s) [25%, 1.09x] |
| select_pk (NOISY) | 1000000 | 5.06 us (197.6 k/s) [147% NOISY] | 5.20 us (192.3 k/s) [60% NOISY, 1.03x] | 4.94 us (202.4 k/s) [184% NOISY, 0.98x] |
| mem_select_pk (NOISY) | 1000000 | 756 ns (1.32 M/s) [407% NOISY] | 870 ns (1.15 M/s) [154% NOISY, 1.15x] | 566 ns (1.77 M/s) [312% NOISY, 0.75x] |
| scan_raw (NOISY) | 1000000 | 260 ns (3.85 M/s) [15%] | 368 ns (2.72 M/s) [13%, 1.42x] | 244 ns (4.10 M/s) [52% NOISY, 0.94x] |
| scan_decode (NOISY) | 1000000 | 247 ns (4.05 M/s) [339% NOISY] | 317 ns (3.16 M/s) [159% NOISY, 1.28x] | skip: no reflection row-decode in rusqlite (scan_raw is its typed-getter path) |
| scan_ref (NOISY) | 1000000 | 147 ns (6.80 M/s) [143% NOISY] | 154 ns (6.48 M/s) [626% NOISY, 1.05x] | 150 ns (6.69 M/s) [12%, 1.02x] |
| aggregate (NOISY) | 10 | 354.45 ms (2.8 /s) [207% NOISY] | 384.01 ms (2.6 /s) [131% NOISY, 1.08x] | 393.96 ms (2.5 /s) [185% NOISY, 1.11x] |
| pool_read (NOISY) | 1000000 | 1.74 us (574.9 k/s) [108% NOISY] | 1.98 us (504.5 k/s) [338% NOISY, 1.14x] | 1.74 us (575.3 k/s) [205% NOISY, 1.00x] |
| mem_insert_bulk (NOISY) | 1000000 | 292 ns (3.43 M/s) [411% NOISY] | 553 ns (1.81 M/s) [164% NOISY, 1.89x] | 344 ns (2.91 M/s) [56% NOISY, 1.18x] |

| impl | sqlite | clean build | incr build | binary |
|---|---|---|---|---|
| Crux std::sql | 3.54.1 | 0.0 s | 0.0 s | 1.54 MiB |
| Crux std::sql [crux_base] | 3.54.1 | 0.0 s | 0.0 s | 1.49 MiB |
| Rust rusqlite (bundled) | 3.54.1 | 0.1 s | 1.1 s | 1.84 MiB |

Paired A/B vs `crux` (median of per-round ns/op ratios; < 1.00 = variant faster; [min-max]):

| workload | crux_base |
|---|---|
| insert_bulk | 1.103x [1.009-1.521] |
| select_pk | 0.994x [0.432-1.651] |
| mem_select_pk | 1.150x [0.575-1.246] |
| scan_raw | 1.433x [1.331-1.542] |
| scan_decode | 1.252x [0.310-1.315] |
| scan_ref | 1.038x [0.451-7.741] |
| aggregate | 0.942x [0.532-2.366] |
| pool_read | 1.117x [0.562-4.822] |
| mem_insert_bulk | 1.822x [0.950-1.962] |

Host CPU load per round: 52%, 28%, 66%, 37%, 18%, 9%, 1%
