# Crux performance status

History before P1c (0.3.0-0.3.1 observations, runtime / compiler measurements, R1b, P1a phase end, P1b
phase end): `docs/archive/history/PERFORMANCE-pre-p1c.md`.

Current naming: Crux uses `cruxc` for direct compilation and `crux` for project orchestration. The measurements below are historical Cairn checkpoints and retain their original labels, hashes and raw data. Current reproduction scripts accept `cruxc`/`.cx` inputs; no new runtime-parity claim follows from the rename. See [toolchain contracts](TOOLCHAIN.md) for current cache/CLI boundaries.

16 November 2026, compiler 0.2.10-prototype. The authoritative requirement is in the specification's goals, governing rules and section 21. This record reports executed measurements; it does not establish broad runtime parity or completion of v0.

Two supported kernels currently run near the optimized C/C++ baselines on Windows and Linux. The embedded panic runtime and direct `lld-link` reduce Windows cold builds (link 79 -> 39 ms, no runtime compile); matching LLD substantially reduces native Linux link time. Checked arithmetic, ownership analysis and panic behavior remain enabled. No LLVM assumptions, floating-point relaxations or language semantics were changed for these results.

## P1c phase end: builds vs 0.3.12 (2026-11-19)

`benchmark_builds.py`, crux only, paired interleaved A/B, seed 1, under the host lease with `--wait-idle 25`; 10k / 100k 5 samples, 1M 1 sample. A = 0.3.13 (P1c: per-module CGUs + buckets, parallel codegen on all CPUs, per-CGU cache under a keyed BLAKE3 MAC, input-manifest no-op inside crux), B = 0.3.12 (d20eb1e, P1b end), both Release; Linux = WSL ext4 clones. Columns as P1b. CPU ratio = child-tree CPU (Windows: 15.6 ms ticks); above 1 on cold = parallel workers (D38: -jN CPU recorded, not gated).

| Host | Size | Opt | Scenario | 0.3.12 ms | 0.3.13 ms | wall ratio | CPU ratio | spread | cont. |
|---|---|---|---|---|---|---|---|---|---|
| Win | 10k | O0 | noop | 88 | 14 | 0.16 | 0.20 | 0.15-0.18 | 0 |
| Win | 10k | O0 | link-only | 303 | 146 | 0.49 | 0.67 | 0.42-0.51 | 0 |
| Win | 10k | O0 | one-body | 297 | 156 | 0.53 | 0.53 | 0.51-0.54 | 0 |
| Win | 10k | O0 | public | 298 | 159 | 0.54 | 0.55 | 0.52-0.56 | 0 |
| Win | 10k | O0 | cold | 298 | 182 | 0.62 | 1.47 | 0.58-0.78 | 0 |
| Win | 10k | O2 | noop | 88 | 14 | 0.16 | 0.20 | 0.15-0.17 | 0 |
| Win | 10k | O2 | link-only | 1620 | 142 | 0.09 | 0.09 | 0.09-0.09 | 2 |
| Win | 10k | O2 | one-body | 1596 | 1608 | 1.00 | 1.02 | 0.94-1.02 | 0 |
| Win | 10k | O2 | public | 1600 | 1612 | 1.01 | 1.03 | 0.99-1.02 | 0 |
| Win | 10k | O2 | cold | 1628 | 1604 | 0.98 | 0.97 | 0.97-1.06 | 0 |
| Win | 100k | O0 | noop | 702 | 34 | 0.05 | 0.05 | 0.05-0.12 | 0 |
| Win | 100k | O0 | link-only | 2473 | 835 | 0.33 | 0.41 | 0.32-0.34 | 0 |
| Win | 100k | O0 | one-body | 2432 | 761 | 0.32 | 0.32 | 0.29-0.35 | 0 |
| Win | 100k | O0 | public | 2389 | 749 | 0.32 | 0.39 | 0.30-0.38 | 0 |
| Win | 100k | O0 | cold | 2438 | 976 | 0.40 | 1.80 | 0.39-0.42 | 0 |
| Win | 100k | O2 | noop | 665 | 28 | 0.04 | 0.03 | 0.04-0.04 | 0 |
| Win | 100k | O2 | link-only | 17602 | 736 | 0.04 | 0.05 | 0.04-0.04 | 0 |
| Win | 100k | O2 | one-body | 17420 | 17546 | 1.01 | 1.01 | 0.98-1.02 | 0 |
| Win | 100k | O2 | public | 17275 | 17190 | 0.99 | 0.99 | 0.99-1.00 | 0 |
| Win | 100k | O2 | cold | 17356 | 17331 | 1.00 | 1.00 | 0.99-1.00 | 0 |
| Win | 1M | O0 | noop | 6858 | 178 | 0.03 | 0.21 | 0.03-0.03 | 2 |
| Win | 1M | O0 | link-only | 25328 | 7181 | 0.28 | 0.40 | 0.28-0.28 | 0 |
| Win | 1M | O0 | one-body | 24726 | 6747 | 0.27 | 0.30 | 0.27-0.27 | 0 |
| Win | 1M | O0 | public | 24520 | 7818 | 0.32 | 0.97 | 0.32-0.32 | 0 |
| Win | 1M | O0 | cold | 24810 | 9031 | 0.36 | 1.82 | 0.36-0.36 | 0 |
| Win | 1M | O2 | noop | 6763 | 141 | 0.02 | 0.19 | 0.02-0.02 | 0 |
| Win | 1M | O2 | link-only | 296291 | 7100 | 0.02 | 0.03 | 0.02-0.02 | 0 |
| Win | 1M | O2 | one-body | 305393 | 294962 | 0.97 | 0.97 | 0.97-0.97 | 0 |
| Win | 1M | O2 | public | 321843 | 314570 | 0.98 | 0.98 | 0.98-0.98 | 0 |
| Win | 1M | O2 | cold | 308611 | 301516 | 0.98 | 0.98 | 0.98-0.98 | 0 |
| Linux | 10k | O0 | noop | 60 | 4 | 0.07 | 0.09 | 0.06-0.13 | 0 |
| Linux | 10k | O0 | link-only | 287 | 75 | 0.26 | 0.28 | 0.26-0.28 | 0 |
| Linux | 10k | O0 | one-body | 288 | 91 | 0.32 | 0.34 | 0.31-0.33 | 0 |
| Linux | 10k | O0 | public | 288 | 95 | 0.33 | 0.37 | 0.32-0.39 | 0 |
| Linux | 10k | O0 | cold | 287 | 204 | 0.73 | 1.99 | 0.70-0.74 | 0 |
| Linux | 10k | O2 | noop | 58 | 4 | 0.06 | 0.08 | 0.05-0.09 | 0 |
| Linux | 10k | O2 | link-only | 2330 | 73 | 0.03 | 0.03 | 0.03-0.03 | 0 |
| Linux | 10k | O2 | one-body | 2398 | 2369 | 0.99 | 0.99 | 0.98-1.03 | 0 |
| Linux | 10k | O2 | public | 2359 | 2382 | 1.02 | 1.02 | 0.96-1.02 | 0 |
| Linux | 10k | O2 | cold | 2410 | 2363 | 0.98 | 0.98 | 0.97-1.04 | 0 |
| Linux | 100k | O0 | noop | 558 | 10 | 0.02 | 0.02 | 0.02-0.02 | 0 |
| Linux | 100k | O0 | link-only | 2753 | 544 | 0.20 | 0.21 | 0.19-0.20 | 0 |
| Linux | 100k | O0 | one-body | 2740 | 556 | 0.20 | 0.21 | 0.20-0.20 | 0 |
| Linux | 100k | O0 | public | 2729 | 610 | 0.22 | 0.28 | 0.22-0.29 | 0 |
| Linux | 100k | O0 | cold | 2778 | 882 | 0.32 | 1.45 | 0.32-0.32 | 0 |
| Linux | 100k | O2 | noop | 553 | 7 | 0.01 | 0.02 | 0.01-0.01 | 0 |
| Linux | 100k | O2 | link-only | 28577 | 528 | 0.02 | 0.02 | 0.02-0.02 | 0 |
| Linux | 100k | O2 | one-body | 27105 | 27150 | 1.00 | 1.00 | 0.99-1.04 | 0 |
| Linux | 100k | O2 | public | 27108 | 26933 | 0.99 | 1.00 | 0.98-1.00 | 0 |
| Linux | 100k | O2 | cold | 26270 | 26327 | 1.00 | 1.00 | 0.99-1.02 | 0 |
| Linux | 1M | O0 | noop | 5642 | 115 | 0.02 | 0.03 | 0.02-0.02 | 0 |
| Linux | 1M | O0 | link-only | 30869 | 5068 | 0.16 | 0.20 | 0.16-0.16 | 0 |
| Linux | 1M | O0 | one-body | 29292 | 6244 | 0.21 | 0.23 | 0.21-0.21 | 0 |
| Linux | 1M | O0 | public | 31877 | 5757 | 0.18 | 0.77 | 0.18-0.18 | 0 |
| Linux | 1M | O0 | cold | 26907 | 6719 | 0.25 | 1.78 | 0.25-0.25 | 0 |
| Linux | 1M | O2 | noop | 4983 | 29 | 0.01 | 0.02 | 0.01-0.01 | 0 |
| Linux | 1M | O2 | link-only | 561817 | 4735 | 0.01 | 0.01 | 0.01-0.01 | 0 |
| Linux | 1M | O2 | one-body | 559523 | 566327 | 1.01 | 1.01 | 1.01-1.01 | 0 |
| Linux | 1M | O2 | public | 563908 | 561614 | 1.00 | 1.00 | 1.00-1.00 | 0 |
| Linux | 1M | O2 | cold | 563786 | 564569 | 1.00 | 1.00 | 1.00-1.00 | 0 |

- D43 (pass rule: O0 cold + no-op at 10k / 100k): cold Win 182 / 976 ms, Linux 204 / 882 vs 300 / 1000; no-op Win 14 / 34, Linux 4 / 10 vs 20 / 40 (O2 no-op 14 / 28, 4 / 7): **met**. Tightest margin: Win 100k cold 24 ms (14a: 26, 15b: 15). Exact CGU reuse: perf-gate counters match `expected.json` (G7, no re-record; 10k one-body 1 built / 20 reused); 100k one-body 1 / 200, public 115 / 86 (timings below); the 500-sequence differential fuzz checks every op's CGU keys + digests against a clean build.
- One-body / public (recorded, D43): Linux 10k 91 / 95 ms (budget 100 / 150, met); Windows 10k 156 / 159 (missed); 100k 556-761 / 610-749 vs 150 / 400 (missed both hosts) -> D72. Linux 100k one-body split (`--timings`, 3 runs): frontend 418-428 ms (load_modules ~215, resolve_and_typecheck ~111, reference_loans ~94), codegen + cache 34, link 36-38: codegen + link part ~72 ms <= the 150 ms sign-off target; frontend = P2.
- O2 one-body / public / cold 0.97-1.02x: one whole-program CGU at O2 (D33) until P2 step 20; O2 link-only / no-op gain only from the cache and the in-crux no-op check.
- 1M (1 sample, indicative): Windows O0 cold 9.0 s (budget 5000 ms), one-body 6.7 s, no-op 178 ms (budget 250, 2 contended samples); O2 cold 302 s (budget 40 s; O2 = P2). Linux O0 cold 6.7 s, one-body 6.2 s, no-op 115 ms; O2 cold 565 s. 0.3.12 vs 0.3.13 at 1M O0: 0.16-0.36x every edit scenario (P1b deferred 1M; first rows).
- No-op CPU (Windows 100k, job-object CPU, 40 runs): 137-145 ms on 32 workers vs 55 ms at -j1, wall 27 vs 55 ms; pool width, see ROADMAP P1 hardening debt.
- Timed perf gate (`perf_gate.py --timed`, 10k, both sides -j 1, CPU ratio <= 1.10) vs 0.3.12 Release: Linux noop 0.02 / one-body 0.32 / cold 0.96: pass. Windows 5 samples: cold CPU 1.111 > 1.10 (wall 325 vs 297 ms, 1.09; CPU in 15.6 ms ticks = 20 vs 18), FAIL; rerun 9 samples: noop 0.25 / one-body 0.50 / cold 1.00 (wall 321 vs 298, 1.06): pass. Windows serial cold carries ~6-9% wall over 0.3.12 (21 objects + per-CGU cache + input manifest written; Linux 0.95x), margin to the 1.10 CPU bound thin. Cause unmeasured: D73 + ROADMAP P1 hardening debt.
- Raw: [Windows](../benchmarks/performance/2026-11-19/windows-builds-p1c.json), [Windows 1M](../benchmarks/performance/2026-11-19/windows-builds-p1c-1m.json), [Linux](../benchmarks/performance/2026-11-19/linux-builds-p1c.json), [Linux 1M](../benchmarks/performance/2026-11-19/linux-builds-p1c-1m.json). Differential fuzz: [500 sequences](../tests/fuzz/incremental/2026-11-19-windows-10k.log).

## CPU-time gates (T1.6, 2026-11-20)

Method of the timed gates since T1.6 (calls D194-D198 in [gate-speed-t1.md](architecture/gate-speed-t1.md)):

- **What is measured.** CPU time (user + kernel) of the whole build process tree. Windows: each process of the
  build's job object is opened as it starts (job completion port), and `QueryProcessCycleTime` is summed over them
  and divided by the TSC rate (`settings.cpu_method` = `windows-process-cycle-time`). The job's own
  `TotalUserTime + TotalKernelTime` is charged per 15.625 ms tick (a 10k noop read 0 or 15.6 ms), so it is too
  coarse for a 5% ratio. Linux: `getrusage(RUSAGE_CHILDREN)`, which the scheduler charges exactly. A missed process
  gives no CPU sample. The A/B row records `cpu_pairs`, the pairs with a CPU value on both sides, and the CPU
  medians are taken over those pairs only. The verdict fails when `cpu_pairs` is below `pairs`, so one lost sample
  fails the gate rather than leaving a median over the survivors.
- **Verdict.** A/B is paired and interleaved against a live reference binary in the same window. The statistic is
  the median of the per-pair CPU ratios. A ratio over the limit fails only when the CPU medians differ by at least
  5 ms (a 10k noop is about 15-20 ms of process start). perf-gate-timed uses 15 pairs at 1.05 (noise 0.05, below: Windows any load, Linux quiet host only).
  The G9 CPU rows (noop, one-body, public; 10k / 100k / 1M) use 1.10 against the release baseline. On Windows
  neither takes the host lease; on Linux both do (D198, below). The budget rows are wall claims: T3 measures every
  budget scenario (noop, link-only, one-body, public, cold) on wall time with the lease, near-budget rerun included.
- **Why no lease on Windows.** Load changes absolute CPU (SMT siblings and cache sharing: a steady all-core load raised one-body
  from 168 to 245 ms), but it changes both sides of a pair equally. The ratio holds.

A/A noise and RED check (Windows, 0.3.13 Release vs a byte-identical copy, 10k, perf_gate `--timed` defaults:
15 pairs, `-j 1`, noop / one-body / cold). The slowdown is `CRUX_INTERNAL_SLOW_LLVM_IR_MS`, a spin sized at 10% of
that run's baseline one-body CPU median. Load = 32 Python spin processes on the 32 logical CPUs (steady), or the
same processes switching on and off at random intervals (bursty).

| Load | A/A noop | A/A one-body | A/A cold | A/A verdict | 10% slowdown one-body | slowdown verdict |
|------|---------:|-------------:|---------:|-------------|----------------------:|------------------|
| quiet | 1.016 | 0.992 | 1.003 | pass | 1.086 (17 ms of 168) | FAIL |
| steady 32-core | 1.003 | 1.000 | 0.997 | pass | 1.116 (25 ms of 245) | FAIL |
| bursty 32-core | 0.996 | 1.010 | 0.954 | pass | 1.098 (21 ms of 208) | FAIL |

The verdicts were the same under all three loads. Each A/A run took 167-507 s, and no other lane was paused. Earlier
runs agree. Across 15-pair A/A runs, the medians of the pair ratios stayed within 0.954-1.033 under bursty load. With
9 pairs they stayed within 0.92-1.025, and quiet medians stayed within 0.6%. A single pair moves by up to about 0.4
under bursty load, which is why the verdict uses the median. The 0.05 noise bound is the worst 15-pair A/A median
seen above 1 under load (1.033), plus margin. Only a ratio above the limit fails, so a low A/A median (0.954) cannot
fail a gate. The 1.05 limit and these rows are Windows-validated; the Linux measurement follows.

Linux A/A and RED check (WSL2 Ubuntu on the same 32-logical-CPU host, 0.3.17 Release built from this branch vs a
byte-identical copy, 10k, perf_gate `--timed` defaults: 15 pairs, `-j 1`, noop / one-body / cold, `cpu_pairs` 15 of 15
in every run). One-body baseline CPU is about 79 ms quiet and 140-176 ms under load, so the 10% slowdown is 8 ms
quiet and 16 ms under load. Load = 32 Python spin processes (steady). Same defaults and floor as Windows. Each slowdown figure is its own run, not the A/A run on its row.

| Load | A/A noop | A/A one-body | A/A cold | A/A verdict | 10% slowdown one-body | slowdown verdict |
|------|---------:|-------------:|---------:|-------------|----------------------:|------------------|
| quiet | 1.158 | 1.002 | 1.001 | pass | 1.116 (88.3 vs 78.1 ms) | FAIL |
| quiet | 0.936 | 0.992 | 0.998 | pass | 1.111 (88.3 vs 80.2 ms) | FAIL |
| quiet | 0.979 | 1.011 | 0.980 | pass | | |
| steady 32-core | 1.077 | 0.995 | 1.031 | pass | 1.185 (151.9 vs 156.4 ms) | pass (missed) |
| steady 32-core | 0.984 | 1.170 | 0.992 | FAIL (one-body, +19.4 ms) | | |
| steady 32-core | 0.897 | 1.041 | 0.961 | pass | | |

- **Quiet.** Three A/A runs stayed within 0.98-1.011 on one-body and cold, and both seeded 10% slowdowns failed.
  The noop A/A ratio reached 1.158, but a Linux noop is 0.7 ms of CPU, so only the 5 ms floor keeps it from
  gating: the floor is load-bearing on Linux, and noop is effectively ungated there.
- **Steady 32-core load: 1.05 does not hold on Linux.** One of three A/A runs false-failed (one-body 1.170, a 19 ms
  gap between the CPU medians), another sat at 1.041, and the 10% slowdown passed because its CPU medians differed
  by -4.5 ms (under the floor) while the median of the pair ratios read 1.185. Under CFS oversubscription the
  per-pair CPU varies far more than under Windows' scheduler (cold CPU medians 420-830 ms across runs). No single
  limit separates the two: one that passes every loaded A/A (about 1.20) misses a 10% slowdown.
- **Decision (D198).** Linux keeps 1.05 (and 1.10 for the G9 rows), validated on a quiet host only, so the phase-end
  runner runs the Linux T1 part under the host lease (`CRUX_HOST_LEASE`) and the Linux T2 part under
  `--lease --wait-idle 25`; the Windows parts stay lease-free. The lease keeps other lanes off the host while the
  Linux part runs. Until a Linux method holds under load, a Linux verdict taken without the lease is not trusted.

## H1: debug info budgets (H1.4, 2026-11-21)

SH17 budgets for `--debug=full` against `--debug=none` of the same Release binary (0.3.19-prototype, commit
6005ef7), Windows, 100k, paired interleaved, 5 samples, `--clock cpu` (median of per-pair CPU ratios; host
shared with other lanes, 2 O2 link-only samples contended). Result JSON
`benchmarks/performance/2026-11-21/windows-h1-debug.json`.

| 100k | link-only | one-body | cold | wall one-body none -> full |
| --- | --- | --- | --- | --- |
| O0 | 1.08x | 1.08x (budget 1.3x) | 1.04x (budget 1.5x) | 819 -> 881 ms |
| O2 | 1.04x | 1.24x | 1.24x | 17537 -> 21658 ms |

- Budgets met (dev = O0); D298 flipped: dev builds default to `full`, release to `none`. Measuring scripts pin
  `--debug=none` (D506), so earlier rows / counters stay comparable.
- Byte-identical full rebuild: ELF yes (H1.3a test); Windows no, named cause D507 (staged pid-unique exe / PDB
  names in the PDB env block -> PDB GUID). Linux A/B + D288 type units: not measured yet (debt).
- Command: `python scripts/benchmark_builds.py --crux build-release/crux.exe --debug none,full --clock cpu
  --tools crux --sizes 100k --opts O0,O2 --scenarios one-body,cold,link-only --samples 5 --wait-idle 30
  --max-wait 120 --work C:\repos\tmp\h14b` (this run spelled `--debug` as the two `--*-crux-arg` flags).

## R4c phase end: generics vs a monomorphic twin (c8, 2026-11-22)

G9 generics shape (D739): `gen_project.py --size S --generics` (per module a generic `Cell{k}<T>` + `pack{k}` /
`pick{k}` used at u64 and u32 in its own module and from each owning importer, so instances cross CGUs) vs
`--generics mono` (the same code hand-monomorphized). 0.3.22-prototype Release (worktree tip 355eb14b), Windows,
host idle (2% CPU), 5 pairs interleaved, every exe exit = `expected_exit`. Ratio = median of per-pair generic /
mono. JSON `benchmarks/performance/2026-11-22/windows-r4c-generics.json`.

| row | cold CPU g / m | ratio | cold wall g / m | noop CPU ratio | exe bytes g / m |
| --- | --- | --- | --- | --- | --- |
| 10k O0 | 558 / 539 ms | 1.008 | 226 / 217 ms | 1.014 | 1027584 / 1027072 |
| 10k O2 | 1685 / 1695 ms | 0.994 | 1695 / 1707 ms | 0.990 | 390656 / 390656 |
| 100k O0 | 5410 / 5165 ms | 1.053 | 1362 / 1348 ms | 0.991 | 9072640 / 9070080 |

- Met: every CPU ratio <= 1.10 (D195 limit); code size +0.05% at O0 (instance `$g` names + comdat), equal at
  O2. 100k O0 cold CPU +5% = instantiation + per-CGU instance lowering (D116), wall +1%.
- D43 wall budgets on these trees (informational; full rows not run, D739): 10k O0 cold 226 / noop 16 ms met;
  10k O2 cold 1695 > 700, 100k O0 cold 1362 > 1000, noop 45 > 40 miss on both sides equally (mono too), so not a
  generics cost; tracked by the full G9 in ROADMAP "Hardening debt (R4c phase end)".
- A first run under a parallel `ctest -j 6` load gave 100k cold CPU 1.133 (wall ratios 0.5-1.9): CPU ratios
  hold only under steady load, so the table is the idle rerun.
- Command: `python -I scripts/bench_generics.py --crux build-release/crux.exe --work C:\repos\tmp\c8\g9b
  --samples 5`.

## S1 slice 9: Crux formatter vs C++ `crux fmt` (2026-11-23)

Windows, both Release (C++ `-O3`, `fmt-cx` `cruxc --release` = O2), `--check` (no writes), paired interleaved,
warm file cache, host lease held, CPU 24% from other work (no `cl.exe`). CPU = `GetProcessTimes` user + kernel.
Corpus = 134 git-tracked `.cx` files C++ accepts (512 KB; `deep-interpolation.cx` left out: D-C48 cap refusal);
100k = `gen_project.py --size 100k --seed 1` Crux tree (204 files, 103k lines).

| Input | Samples | C++ wall ms | fmt-cx wall ms | wall ratio | C++ CPU ms | fmt-cx CPU ms |
|---|---|---|---|---|---|---|
| corpus (@LIST) | 10 | 154 | 84 | 0.55 | 141 | 78 |
| 100k project (DIR) | 6 | 839 | 519 | 0.62 | 828 | 492 |
| 100k, fmt-cx O0 | 4 | 872 | 1933 | 2.22 | 875 | 1914 |

Audit 2026-11-23 (independent re-run on 0490950f): reproduced 0.53-0.59; perturbed inputs that need real
formatting 0.54-0.58; one 3.7 MB file 1207 -> 550 ms (0.46); outputs byte-identical without `--check` on 6 trees;
no early exit either side (both reparse + signature + idempotence net). Startup equal (~10 ms). Cause: C++ runs the
compiler's full parser twice per file (lex + parse 76% of 795 ms), `std::string` per token (`Token::text`) copied
into layout tokens (lexer ~39 MB/s); fmt-cx = shape parser, no AST, buffers reused. So this is a purpose-built
formatter vs the general front end: algorithm + memory design, NOT a Crux-vs-C++ language-speed claim.

O2 fmt-cx beats C++ by ~1.6-1.8x (budget >= C++ met); an O0 fmt-cx is 2.2x slower, so CMake builds `fmt-cx`
with `--release` in Release configs (slice 9).

S1.9b check (2026-11-24, `r6a-9ef`): fmt-cx after the S1.9b dogfood cleanup (std slice / string fns,
`StringView` source, `split` iterator; Release build of r6a-9ef) vs slice 9a (7890804e, Release), both built
by their own tree. `--check`, paired interleaved (order flipped each round), 8 rounds after a warm run, host
lease held, median; inputs from the 9a tree so both accept them (9a fmt-cx refuses newer syntax).

| Input | 9a wall ms | S1.9b wall ms | wall ratio | 9a CPU ms | S1.9b CPU ms |
|---|---|---|---|---|---|
| 9a `stdlib` + `tools` (28 files) | 61 | 54 | 0.89 | 47 | 47 |
| 100k (9a `gen_project.py --seed 1`) | 593 | 478 | 0.81 | 586 | 453 |

No regression: the cleanup is equal on small input and ~20% faster on the 100k tree (fewer copies once text
is a `StringView`; D787 inlines the accessor calls).

## R5.10b: Map / Set vs Rust + C++ (2026-11-24)

`python scripts/bench_collections.py --crux <cruxc> --lease C:/repos/tmp/host-lease.json` (twins in
`benchmarks/collections/map/`; u64 keys `i * 0x9E3779B97F4A7C15`, misses on `i + n`; ~4 * 10^6 ops
per row; O2 / Release; interleaved, median of 5; shared host under the lease). ns / op:

| row | n | Crux | Rust std | hashbrown | unordered_map | Crux / best |
|---|---|---|---|---|---|---|
| map_insert | 8 | 23.3 | 26.9 | 22.2 | 52.8 | 1.05x |
| map_insert | 10^3 | 26.6 | 27.9 | 19.1 | 40.8 | 1.39x |
| map_insert | 10^6 | 38.2 | 43.9 | 32.5 | 219.2 | 1.18x |
| map_get_hit | 8 | 6.5 | 5.4 | 1.2 | 3.0 | 5.42x |
| map_get_hit | 10^3 | 6.7 | 5.5 | 1.3 | 3.2 | 5.15x |
| map_get_hit | 10^6 | 49.6 | 40.5 | 11.2 | 42.7 | 4.43x |
| map_get_miss | 10^5 | 12.8 | 9.0 | 4.3 | 12.7 | 2.98x |
| map_remove_insert | 10^3 | 16.4 | 13.9 | 6.0 | 43.6 | 2.73x |
| map_remove_insert | 10^6 | 75.7 | 54.2 | 24.7 | 193.1 | 3.06x |
| set_insert | 10^3 | 19.1 | 19.7 | 12.3 | 32.9 | 1.55x |
| set_contains | 10^6 | 43.2 | 27.0 | 7.0 | 43.0 | 6.17x |

(Full 30-row table: script output.) Named cause of the miss (bar target <= 1.00x best ref): the
hash. Crux `Map` and Rust std both hash with SipHash-1-3 (~5 ns per u64 key) and run within 1.0-1.4x
of each other (lookups 1.2x: scalar SWAR groups vs SSE2, D963 / H7); hashbrown's default foldhash
costs ~1 ns, so it is 3-6x faster on lookups. C++ `std::unordered_map` (node based) loses on every
insert / remove row. Follow-up: ROADMAP R5.10b slice 4 (fast hasher option, D962 revisit; absl twin;
P2-P4 / C1 rows).

## H7: SIMD kernels vs a C intrinsics twin (H7.6, 2026-11-27)

`python scripts/benchmark_runtime.py <cruxc> --work DIR --workload simd` (i9-13900K, Windows, one
pinned CPU, `--release` vs `clang -O2 -march=x86-64 -ffp-contract=off`, 7 samples + 2 warmup,
randomized paired order). Crux calls `std::arch::x86_64` (SSE / SSE2, baseline: no guard); C calls
the same `<emmintrin.h>` intrinsics. Both fill their buffers from one xorshift stream and store into
them each rep (nothing hoists); a scalar C oracle (-O0, same lane order) fixes the checksum, so
both programs exit 0 only on the exact bits. Kernel backedges retained in both objects.

| kernel | reps | Crux ms | C ms | Crux / C |
|---|---|---|---|---|
| dot (f32, 4096, one `__m128` accumulator) | 8 * 10^5 | 299 (296-306) | 294 (292-298) | 1.02x |
| saxpy (f32, 4096, `y = 0.5 x + y`) | 1.6 * 10^6 | 324 min (noisy host) | 317 min | 1.02x (min) |
| utf8 validate (64 KiB, `movemask` ASCII path + scalar) | 8 * 10^4 | 295 (288-300) | 409 (404-415) | 0.72x |
| 4x4 matmul (f32, `_mm_shuffle_ps` broadcasts) | 8 * 10^7 | 271 (269-291) | 327 (319-335) | 0.83x |

Band: Crux at 0.72-1.02x of the C twin. utf8 / matmul run faster in Crux; one visible difference
is storage (the C twin's buffers are `static`, Crux's are locals), cause not profiled
(measure-only phase end, no tuning).

H7.10 rerun (like-for-like twin: C buffers now locals, `size_t` indices; `--wait-idle 25 --max-wait 30`,
all 84 samples flagged contended: other lanes' `crux` / `cruxc` processes never left the host). Crux /
C median: dot 0.996x, saxpy 0.934x, utf8 0.693x, matmul 1.004x (vs the `-O2` checked twin; the
`c_ordinary` column: 0.52x / 0.87x / 0.71x / 0.99x). Storage explained matmul (0.83x -> 1.00x); utf8
stays 0.69x, so its gap is code, not buffers (Crux's ASCII fast path; not profiled, debt
`## H7.10`).

Rule 11 inlining cost: every row is an `alwaysinline` thunk carrying its target features, so even
O0 leaves no thunk: `cruxc build` (O0) matmul IR has 0 `crux.arch.*` calls / definitions. O0
run time vs `clang -O0` C twin: dot 1.01x, saxpy 0.92x, matmul 0.68x, utf8 1.99x (the scalar half:
O0 bounds + overflow checks, not the intrinsics). O0 build of one kernel: 92-98 ms (clang 125-133 ms).

Compile A/B, branch vs main a8f56619 (Release `cruxc`, same host, other lanes building:
contended): hello world `--release` cold median 200.7 vs 199.5 ms (+0.6%), output 157184 bytes
both (unchanged: the tables cost only where a row is named); 100k O0 cold CPU median 5208 vs 5187
ms (+0.4%), wall min 1381 vs 1407 ms. `cruxc.exe` grows 9.36 -> 11.35 MB (the 2.7 MB x86 +
0.6 MB aarch64 row tables; debt `## H7.5 slice 4`). Phase record:
`benchmarks/performance/2026-11-27/windows-phase-record.json` (no row >= 2x vs 2026-11-26b).

## H7.9: std::math::linalg vs a glm 1.0 twin (D-H7.13, 2026-11-27)

One loop of 2 * 10^7 iterations: `v = m * v` (Mat4 * Vec4), `p = r * p` (Quat * Vec3),
`q = q * r` (Quat * Quat), and `acc = acc * m` (Mat4 * Mat4) every 1024th iteration, with a
result-dependent exit. Crux `cruxc build` (O0) / `--release` vs glm 1.0.3 `clang++ -O0` / `-O2`
(23.1.1, glm defaults: no `GLM_FORCE_INTRINSICS`). Best of 5 wall time, i9-13900K Windows, quiet
host (CPU load 6 %). Scratch twin, not a committed workload.

| build | Crux ms | glm ms | Crux / glm |
|---|---|---|---|
| O0 | 725 | 2574 | 0.28x |
| O2 / release | 123 | 139 | 0.88x |

D-H7.13 decided by the data: Crux O0 is 3.5x faster than glm O0 (glm's O0 cost is its template
layers: constructor / `operator[]` / `compute_*` calls per lane; Crux std math is plain
`Simd` lane ops). No `alwaysinline` on std math leaves. Correctness twin:
`test_h7m_linalg_vs_glm` (7 bit-exact rows with glm's op order, 10 rows within 1e-5).

## H7.8: std::math::fast vs CR methods vs UCRT (2026-11-27)

Scratch loop, 2 * 10^7 elements, `s += f(x)` with `x` stepping by 3e-8 from 0.001 (in domain), Crux
`--release`, C `clang -O2` UCRT `sinf` / `expf` / `logf`, best of 5, ns per element, Windows
i9-13900K, host contended (other lanes building; three runs agree within 10 %).

| fn | CR `x.f()` | `fast::f(x)` | CR `f32x8` (per lane) | `fast::f(f32x8)` | UCRT C |
|---|---|---|---|---|---|
| sin | 3.45 | 3.33 | 2.10 | 1.11 | 2.10 |
| exp | 3.32 | 3.18 | 3.30 | 1.03 | 2.68 |
| ln | 2.49 | 4.81 | 2.60 | 1.63 | 3.64 |

Fast pays on `Simd`: 1.6-3.2x the CR per-lane methods, 1.9-2.6x UCRT scalar. Scalar fast ~= CR for
sin / exp and 1.9x slower for ln (log reduction + edge selects > libc's table path; debt `## H7.8`).
Before Estrin ordering scalar ln was 5.4 ns (Horner latency chain).

## H7m phase end bands (H7.10, 2026-11-27)

- CR math (H7.7): 0 ulp everywhere (vectors), same bits Win / Linux; scalar speed vs UCRT 0.7-1.6x
  time on this loop (sin 3.45 vs 2.10, exp 3.32 vs 2.68, ln 2.49 vs 3.64 ns).
- Fast tier (H7.8): 1-8 ulp, f32x8 0.4-0.5x UCRT scalar time per element.
- Linear algebra (H7.9): O0 0.28x / O2 0.88x glm time (`## H7.9`).
- Kernels (H7.6 / H7.10): 0.69-1.00x C intrinsics twin (`## H7`).
No glibc band (Windows only; debt `## H7.10`).

## Reproduce

After building the host compiler with `scripts/build.ps1 -Configuration Release` or `bash scripts/build-linux.sh Release`:

```powershell
python scripts/benchmark_runtime.py build-release/cairn.exe --work build/runtime-bench --samples 7 --warmup 2 --cpu 2
python scripts/benchmark_runtime.py build-release/cairn.exe --work build/hash-repeat --workload hash --samples 15 --warmup 2 --cpu 2 --baseline benchmarks/performance/2026-11-16/windows-runtime.json
python scripts/benchmark.py build-release/cairn.exe --work build/build-bench-dev --samples 7 --compiler-build Release
python scripts/benchmark.py build-release/cairn.exe --work build/build-bench-release --samples 7 --compiler-build Release --release
```

```bash
python3 scripts/benchmark_runtime.py build-linux-release/cairn --work /tmp/cairn-runtime-bench --samples 7 --warmup 2 --cpu 2
python3 scripts/benchmark.py build-linux-release/cairn --work /tmp/cairn-build-bench-dev --samples 7 --compiler-build Release
python3 scripts/benchmark.py build-linux-release/cairn --work /tmp/cairn-build-bench-release --samples 7 --compiler-build Release --release
```

These are the executed harness settings with fresh reproduction destinations. Exact expanded compile/link commands and run-specific paths are retained in each JSON. On this Windows host `python` was `C:/Users/willr/AppData/Local/Programs/Python/Python313/python.exe`. The paired control used the same build harness with `--samples 1`, seven shuffled pairs, and `--legacy-link` only for the prior driver control; its companion CMake cache cleared `CAIRN_SELECTED_LLD`. Build source and compiler location also affect WSL-mounted filesystem costs. Harness hashes identify the revisions used for each record; CPU-counter collection and stricter baseline compatibility checks were added after the initial two-workload records.

## Validation and remaining work

Windows and Linux Debug/Release host builds passed all three CTest entries (type/storage, runtime-cache, conformance). Each conformance run had 87 groups with the usual two Windows/one Linux platform skips, testing Cairn O0 and O2. Both hosts passed C++ formatting and clang-tidy. [Checkpoint fingerprints and omissions](validation/native-performance.json). Original seed expectations remain unchanged: core 22 passed/4 unsupported, syntax 9/12, C interoperability 0/35.

This does not validate sanitizer behavior, macOS, ARM64, cross compilation, C ABI performance, generics, arrays/buffers, text, collections, asset processing or concurrency. Those surfaces are unavailable or unimplemented, not performance passes. No idiomatic standard-library or representative application comparison has yet run. Further work must expand beyond these kernels as real features arrive, measure aggregate layout/copy costs and runtime allocation counts, and implement selective module reuse with actual optimization-body dependencies. The current enum/result representation uses separate payload records; compact representation and aggregate ABI costs remain to be measured. The 0.2.11 follow-up implements by-value aggregate result fields; result-bearing indirection and partial moves remain unfinished.
