# Crux performance status

Current naming: Crux uses `cruxc` for direct compilation and `crux` for project orchestration. The measurements below are historical Cairn checkpoints and retain their original labels, hashes and raw data. Current reproduction scripts accept `cruxc`/`.cx` inputs; no new runtime-parity claim follows from the rename. See [toolchain contracts](TOOLCHAIN.md) for current cache/CLI boundaries.

16 November 2026, compiler 0.2.10-prototype. The authoritative requirement is in the specification's goals, governing rules and section 21. This record reports executed measurements; it does not establish broad runtime parity or completion of v0.

Two supported kernels currently run near the optimized C/C++ baselines on Windows and Linux. The embedded panic runtime and direct `lld-link` reduce Windows cold builds (link 79 -> 39 ms, no runtime compile); matching LLD substantially reduces native Linux link time. Checked arithmetic, ownership analysis and panic behavior remain enabled. No LLVM assumptions, floating-point relaxations or language semantics were changed for these results.

## Crux local-package observations (0.3.0)

Five independent copied two-package workspaces were built through installed native tools using Windows Debug bootstrap, LLVM 23.1.1, Crux O0 and offline/locked mode. Each workspace had one artifact-cold build, one no-op and one dependency-body edit. Native correctness suites were running concurrently. Cold means artifact cache, not OS cache. All measured builds reused locked selections without rewriting the lock. Object mtimes proved no-op reuse and invalidation after the dependency edit.

| Case | Wall median (ms) | Lock validation median (ms) | Compiler process median (ms) |
| --- | ---: | ---: | ---: |
| cold artifact cache | 505.481 | 3.088 | 474.386 |
| no op | 181.629 | 3.080 | 159.237 |
| dependency body edit | 453.304 | 3.229 | 424.740 |

[Raw samples and tool fingerprints](../benchmarks/performance/2026-11-16/windows-coval-local-packages.json). These are observations, not a regression-budget pass or a controlled comparison with older Cairn workloads. The compiler-process portion includes startup and work outside its measured frontend stages; its remaining no-op cost needs profiling. The larger compiler binary and current byte-at-a-time input helper are possible contributors, not measured attribution. No native recipe/binding cache or new runtime parity is claimed.

## Buffered compiler input follow-up (0.3.1)

Profiling the 0.3.0 Windows Debug compiler's 2.3 MB executable found a median 54.836 ms in the character-iterator reader and 37.071 ms hashing those bytes. An 8192-byte buffered reader reduced the read portion to 3.460 ms with identical bytes/fingerprints; hashing stayed at 36.629 ms. The production reader now uses buffered binary reads and checks incomplete I/O. Unit tests cover empty inputs, NUL/CRLF bytes, exact block boundaries and partial final blocks. Compiler timings now expose `compiler_identity` and `artifact_validation` separately; cache validation and safety checks are unchanged. Superseded (Q milestone, 2026-11-16): the compiler no longer hashes its own executable; the identity is a build-time hash of sources, toolchain and flags embedded as `CRUX_BUILD_ID`, so the `compiler_identity` timing stage was removed (no binary read or hash remains to measure).

The paired project harness is `scripts/benchmark_project.py`. It copies the same two local packages for each shuffled pair, builds offline/locked, verifies unchanged lock bytes, asserts object reuse/invalidation and executes the final program. The before compiler is the pushed 0.3.0 checkpoint; candidate binaries contain only the subsequent I/O/timing changes, before returned-borrow implementation. Tool hashes and exact commands identify both. Initial Windows no-op medians, milliseconds:

| Bootstrap / Crux mode | Before | Buffered |
| --- | ---: | ---: |
| Debug / O0 | 163.371 | 91.657 |
| Debug / O2 | 161.989 | 94.117 |
| Release / O0 | 48.820 | 43.028 |
| Release / O2 | 47.704 | 42.767 |

Five pairs per initial dataset. Windows Release O0 artifact-cold median regressed from 300.934 to 323.849 ms; that observation is retained. Initial Linux mounted-filesystem results also contained regressions, prompting nine-pair sequential repeats with both compiler binaries and workspaces on the native Linux filesystem:

| Crux mode / compiler | Cold artifact cache | No-op | Dependency edit |
| --- | ---: | ---: | ---: |
| O0 / before | 53.055 | 6.407 | 36.835 |
| O0 / buffered | 51.444 | 4.632 | 34.700 |
| O2 / before | 56.833 | 6.061 | 38.534 |
| O2 / buffered | 55.056 | 4.631 | 36.463 |

The repeated mounted Linux O0 medians were 831.821/748.260/801.191 ms before and 731.077/752.321/745.194 ms after for cold/no-op/edit. Its no-op result did not improve, and that repeat overlapped a quality check. Initial Windows Release O2 and Linux Debug O0 also overlapped briefly. Mounted-filesystem timing remains variable; neither those samples nor the native repeat establish broad performance acceptance. No host cache flushing or CPU affinity was used. These compiler-I/O observations change no generated-program runtime behavior and do not replace the remaining application/runtime comparisons.

[All initial samples, repeat samples, reader profile and limitations](../benchmarks/performance/2026-11-16/input-reader/index.json) are retained, including unfavorable results. Reproduce a pair using `python scripts/benchmark_project.py --before PATH/TO/BASELINE/crux --after PATH/TO/CANDIDATE/crux --compiler-build Release --samples 9 --work BUILD_WORK --output RESULTS.json`; append `--release` for Crux O2. Use sibling `cruxc` binaries from each corresponding build and record filesystem placement explicitly.

A further nine-pair Windows Release repeat compares the entire verified 0.3.1 checkpoint, including returned-borrow analysis, against the pushed 0.3.0 baseline. It ran after the requested correctness suites and quality checks finished. Cold/no-op/dependency-edit medians were 308.296/48.873/240.447 ms before and 309.816/43.184/237.820 ms after for Crux O0. Crux O2 medians were 333.025/49.580/235.041 ms before and 305.747/38.584/234.201 ms after. The earlier O0 cold regression did not reproduce at the same magnitude; this repeat measures the whole checkpoint rather than isolating I/O. [O0 samples](../benchmarks/performance/2026-11-16/windows-returned-borrows.json) and [O2 samples](../benchmarks/performance/2026-11-16/windows-returned-borrows-O2.json) retain exact tool hashes, commands, object/lock checks and observations. No absolute performance-budget or runtime-parity pass is claimed.

## Runtime measurements

Host: Intel Core i9-13900K, 32 logical CPUs. Each runtime benchmark and its children used logical CPU 2. Windows 11 build 26300 used Clang/LLD 23.1.1, MSVC 14.51.36231 and SDK 10.0.26100.0. Ubuntu 24.04 under WSL2 used Clang/LLD 23.1.6 and its installed libc/GCC support. Rust was 1.99.1 on Windows (LLVM 23.1.1) and 1.94.1 on Linux (LLVM 21.1.8); exact compiler, linker, LLVM, platform and imported-library records are in the raw JSON.

All variants use O2, generic x86-64/SSE2, LTO off and ordinary IEEE floating-point operations without fast math or FMA contraction. C and C++ use the same Clang installation as Cairn. Rust's backend version is recorded separately; the WSL Rust/Clang installations are not asserted to have identical LLVM revisions. All programs are single-threaded with no explicit heap operations in the workload. CRT startup allocation counts have not been instrumented.

Workloads:

- Hash: 200,000,000 xorshift32 iterations from `0x12345678`. An independent GF(2) jump-ahead oracle is checked against short direct iterations before calculating the expected full result.
- Particle: 150,000,000 updates of one four-f64 struct, with identical field order, constants, update order and full floating-point checksum. The oracle executes the same defined IEEE operations in Python. This is a focused arithmetic kernel, not an array scan or representative graphics application.

Every executable must produce the expected full result before timing, and every timed invocation checks it again. Native disassembly must retain an inspectable kernel backedge; the captured assembly shows the full loop, including hash unrolling and packed particle operations. Sources mark kernels noinline for inspection in every language. This guard is stronger than relying on an unused output, but a backedge alone is not a general proof against every possible benchmark transformation.

Two warmups precede seven timed invocations per variant, in randomized order with seed 1729. Times include process startup and shutdown. The ordinary C/C++/Rust variants use valid inputs with their ordinary arithmetic semantics. Separately labeled checked variants check the loop counter increment (and Rust overflow checks are enabled); in these bounded loops optimization can prove that increment safe. They do not simulate a general bounds/borrow workload. On Windows C/C++ and Cairn use static CRT linkage; Rust's default dynamic CRT and explicit static CRT variants are both published.

Median wall times in milliseconds; all ordinary and checked baselines are shown:

| Variant | Windows hash | Windows particle | Linux hash | Linux particle |
| --- | ---: | ---: | ---: | ---: |
| Cairn checked | 258.342 | 227.735 | 225.482 | 202.268 |
| C ordinary | 256.986 | 224.637 | 225.810 | 203.878 |
| C checked | 258.735 | 225.875 | 225.197 | 202.245 |
| C++ ordinary | 256.353 | 224.049 | 227.384 | 203.191 |
| C++ checked | 257.876 | 223.063 | 227.822 | 204.203 |
| Rust ordinary | 259.121 | 247.214 | 223.931 | 214.944 |
| Rust checked | 246.440 | 245.106 | 225.659 | 214.510 |
| Rust ordinary, static CRT | 251.893 | 243.498 | n/a | n/a |
| Rust checked, static CRT | 257.043 | 235.006 | n/a | n/a |

Raw records: [Windows](../benchmarks/performance/2026-11-16/windows-runtime.json), [Linux](../benchmarks/performance/2026-11-16/linux-runtime.json). Each contains all trials, ratios, median/min/max, median absolute deviation (MAD), standard deviation, observed p95, throughput, commands, source/compiler/binary hashes, object text size, kernel assembly, binary size, library inventory and sampled peak resident memory. Seven samples provide a rough observed tail, not a statistically established p95.

The first Windows hash dataset put Cairn 4.8% behind checked Rust with its default CRT. The compared 64-byte hash kernels have identical instructions, operands and relative instruction offsets. A separate 15-sample repeat after the correctness suites completed gave these medians and MADs:

| Variant | Median ms | MAD ms |
| --- | ---: | ---: |
| Cairn checked | 255.638 | 10.823 |
| C ordinary / checked | 256.567 / 252.824 | 8.792 / 5.184 |
| C++ ordinary / checked | 258.459 / 258.102 | 8.729 / 9.032 |
| Rust ordinary / checked | 258.161 / 257.087 | 11.349 / 6.011 |
| Rust static CRT ordinary / checked | 254.796 / 251.383 | 6.017 / 6.226 |

The repeat's process cycle medians were approximately 664–666 million across variants, including 665.281 million for Cairn. Thus the earlier wall-time gap did not reproduce as a persistent kernel instruction cost. Scheduling, frequency, process layout and startup effects have not been individually attributed; the remaining static-CRT median differences are retained rather than declared solved. Both datasets remain published. [Repeat with raw CPU/cycle counters](../benchmarks/performance/2026-11-16/windows-hash-repeat.json). CPU counters include process overhead; Windows cycle counts are not converted to elapsed time or clock frequency. A separate short Linux instrumentation smoke run validates CPU-time collection, not another performance baseline.

For these Windows workloads, unused runtime section removal reduced Cairn executables from 147,456 to 114,688 bytes, matching the C/C++ executable size in the final dataset. Rust default-CRT binaries were 122,368/122,880 bytes (hash/particle); static-CRT binaries were 226,816/227,328 bytes. Library inventories differ, so executable size alone is not a deployment footprint comparison. Sampled process peak RSS is approximately 3.4–3.8 MiB for Cairn on Windows and 1.1 MiB on Linux. Memory sampling every 5 ms is a lower bound and is not an allocation count. No explicit workload allocations means zero source-level allocation calls, not measured zero process allocations.

Each variant's observed maximum establishes its initial regression review threshold. `--baseline` compares a new median with that recorded maximum on compatible hardware/host/ISA/affinity/settings and work count; exceeding it requests repetition and investigation. This is a measured noise band, not a confidence interval or a universal allowed slowdown. No percentage budget or CI performance pass has been invented from these small samples.

## Compiler measurements and changes

The benchmark uses three local modules: an entry point, a public API and 32 chained integer helpers. It records cold artifact-cache misses, no-op builds, imported private-body edits, public-return-type edits and link-only work. Each timed build's program executes afterward and must return its expected result. Cold does not flush OS filesystem caches. Host compiler optimization is Release in the following tables; Cairn program O0/O2 is stated separately.

Windows medians, milliseconds:

| Program mode / driver | Cold | No-op | Private edit | Public edit | Link only |
| --- | ---: | ---: | ---: | ---: | ---: |
| O0 before | 254.240 | 22.136 | 246.593 | 249.307 | 128.817 |
| O0 current | 257.519 | 28.674 | 197.799 | 200.306 | 126.584 |
| O2 before | 261.691 | 24.656 | 257.808 | 252.640 | 130.100 |
| O2 current | 261.622 | 27.564 | 201.932 | 198.040 | 127.913 |

Seven samples each. Reusing the fixed runtime eliminates its previously measured roughly 56 ms compilation on source edits. Private edits improved roughly 20–22%; cold builds were essentially unchanged. Reading transitive runtime headers adds several milliseconds to no-op validation. The older before harness did not execute outputs after timing, and runs were not interleaved; these are before/after observations, not an isolated causal experiment. Raw before/current O0/O2 records are in the [result directory](../benchmarks/performance/2026-11-16/).

Linux native-filesystem O0 comparison, seven randomized control/candidate pairs:

| Driver | Cold | No-op | Private edit | Public edit | Link only |
| --- | ---: | ---: | ---: | ---: | ---: |
| Prior driver control | 163.279 | 3.638 | 169.659 | 169.942 | 140.579 |
| Runtime reuse + matching LLD + section removal | 52.175 | 4.753 | 34.516 | 36.041 | 19.010 |

The control uses `eac8941`'s driver with the same frontend objects, Release host compilation and current generated configuration, retaining its prior runtime compilation/system linker behavior. Its version macro therefore also reports 0.2.10; it is not a stock 0.2.9 binary. Both compilers and generated work lived in a fresh `/tmp` directory. Output checks ran for both. [All paired samples, stages and hashes](../benchmarks/performance/2026-11-16/linux-native-paired-builds.json).

Earlier cache-only experiments on both the mounted and native filesystem had worse total medians, dominated by variable external linking despite removing runtime compilation. Both diagnostic datasets are retained. Investigating that bottleneck led to selecting the already installed, version-matched LLD. The final result measures the combined driver changes; it does not assign the entire gain to caching. Native-filesystem O2 control/candidate pairing was not run.

WSL work on `/mnt/c` has substantially different filesystem costs. Current medians there were:

| Program mode | Cold | No-op | Private edit | Public edit | Link only |
| --- | ---: | ---: | ---: | ---: | ---: |
| O0 | 268.024 | 174.981 | 280.999 | 274.310 | 51.212 |
| O2 | 272.658 | 181.573 | 269.265 | 282.284 | 51.986 |

These are separate environmental observations, not comparable native compiler CPU times. Raw mounted before/current and cache-only diagnostic results remain available. Stage samples separate loading/parsing/checking, ownership, LLVM IR, object generation, runtime validation/compilation and linking. No-op builds still parse and analyze the graph; source edits still rebuild its one shared object. Actual body dependencies and selective caller/object reuse remain unfinished. Generic-specialization timing is unsupported because generics are not implemented.

Since fast-builds step 5 the panic runtime is embedded in `cruxc` (no runtime compile, no header records); the build key carries `crux-runtime-4` plus the embedded object's fingerprint and the configured linker's path and mtime. The text below describes the retired runtime cache. Runtime reuse validated the compiler/toolchain/target/options/runtime/environment context, runtime object content and every header recorded by Clang `-MD`. Ambient include override variables forced runtime and whole-graph misses. Missing or malformed records rebuilt. This follows the configured version-pinned SDK model; SDK/toolchain replacement requires reconfiguration. Fingerprints are cache identities, not a security boundary. Native unit tests cover escaped dependency paths, header/object/context changes and malformed/missing dependencies; integration tests cover graph edits, damaged object/depfile records and include-override bypass/recovery.

Compiler follow-up for 0.2.11 aggregate-result tracking: five shuffled before/after Windows pairs per program mode, using the same Release host compiler settings, SDK, three-module workload and harness. Both programs executed after every timed build. Medians in milliseconds:

| Mode / version | Cold | No-op | Private edit | Public edit | Link only |
| --- | ---: | ---: | ---: | ---: | ---: |
| O0 / 0.2.10 | 194.605 | 21.850 | 135.191 | 139.843 | 81.334 |
| O0 / 0.2.11 | 186.203 | 22.318 | 133.072 | 136.332 | 77.365 |
| O2 / 0.2.10 | 184.952 | 21.367 | 136.342 | 133.224 | 74.527 |
| O2 / 0.2.11 | 187.965 | 21.693 | 141.342 | 133.408 | 77.174 |

Use the [raw comparison](../benchmarks/performance/2026-11-16/windows-aggregate-build-comparison.json) for the authoritative samples and stage medians. Type/ownership stages remain well below one millisecond on this small scalar graph; it does not measure large result-bearing graphs. Some O2 cold/link medians exceed the prior five-sample observed maximum and need repetition before attribution; no compiler-performance budget pass is claimed. These source paths and host activity differ from the earlier seven-sample dataset, so compare versions within the paired experiment. The 0.2.10 runtime kernels above were not rerun for this follow-up.

## Aggregate values in memory (R1b)

R1 lowered structs, arrays, enums, optionals and results as LLVM SSA aggregates; clang's -O0 instruction selection was superlinear in their size and crashed at 64 KiB, so array-bearing values were capped at 4096 bytes. R1b (0.3.8, design `docs/architecture/aggregate-memory.md`) keeps them in stack memory, passes values up to 32 array-free bytes Direct and the rest by `ptr noalias` caller copy / `sret`, and lifts the cap to 1 MiB of exact layout.

Compile wall time, Windows, Release host compiler, `benchmark_compile.py` quiet 3-sample medians in seconds (whole `cruxc` invocation including clang and link). Old = R1 baselines from 2026-11-16 (16/64 KiB quiet run; 256 KiB and 1 MiB from the patched-limit runs; R1 HEAD rejects > 4 KiB with E0002). "timeout" = R1 exceeded the run's timeout; "-" = not run after a smaller size timed out; "crash" = clang crashed.

| Shape | O0 16 KiB | O0 64 KiB | O0 256 KiB | O0 1 MiB | O2 16 KiB | O2 64 KiB | O2 256 KiB | O2 1 MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| binding | 0.25 (0.52) | 0.18 (4.22) | 0.22 (92.9) | 0.30 (E0002) | 0.19 (0.23) | 0.19 (0.33) | 0.21 (1.15) | 0.30 (3.95) |
| assign | 0.18 (0.86) | 0.19 (10.7) | 0.21 (timeout) | 0.29 (-) | 0.19 (0.22) | 0.20 (0.32) | 0.22 (0.78) | 0.31 (2.93) |
| param | 0.20 (0.74) | 0.19 (5.67) | 0.21 (124.3) | 0.29 (E0002) | 0.19 (0.23) | 0.19 (0.30) | 0.21 (0.72) | 0.31 (2.82) |
| return | 0.18 (1.06) | 0.20 (15.1) | 0.22 (timeout) | 0.30 (-) | 0.19 (0.19) | 0.23 (0.21) | 0.25 (0.34) | 0.36 (0.68) |
| optional | 0.23 (1.06) | 0.25 (15.5) | 0.27 (timeout) | 0.35 (-) | 0.23 (0.96) | 0.27 (2.02) | 0.28 (34.8) | 0.38 (crash) |
| enum_match | 0.24 (0.68) | 0.24 (7.92) | 0.28 (timeout) | 0.37 (-) | 0.23 (0.34) | 0.25 (2.04) | 0.29 (35.6) | 0.34 (crash) |
| result_try | 0.25 (0.69) | 0.21 (8.44) | 0.23 (175.8) | 0.29 (E0002) | 0.19 (0.36) | 0.19 (2.13) | 0.21 (31.5) | 0.32 (E0002) |
| zero_literal | 0.20 (0.44) | 0.22 (3.92) | 0.22 (91.5) | 0.31 (E0002) | 0.19 (0.20) | 0.20 (0.26) | 0.22 (0.33) | 0.29 (0.63) |
| const_literal | 0.20 (0.46) | 0.20 (4.16) | 0.25 (108.1) | 0.42 (E0002) | 0.20 (0.21) | 0.23 (0.25) | 0.27 (0.34) | 0.43 (0.77) |

Every shape now compiles, runs and returns its expected result at 1 MiB in both modes, in under 0.5 s; compile time is roughly flat in value size (1 MiB / 64 KiB <= 2.1x). Every median is at or below R1's except `return` at 64 KiB -O2 (0.23 s vs 0.21 s, within process-launch noise). A first full run was discarded: from its midpoint every stage, including runtime compilation and linking that R1b does not touch, ran about 2x slower (host interference); the committed run is the clean repeat. The zero literal lowers to `llvm.memset`, so the 1 MiB binding program's IR stays under 64 KiB (asserted by `test_large_aggregate_values`). [Raw R1b runs](../benchmarks/performance/2026-11-17/windows-compile-r1b.json); the harness now reserves 24 header bytes instead of 16, so each R1b value is 8 bytes smaller than the R1 value at the same label.

Largest stack frame at 64 KiB, as a multiple of the value size (R1 in parentheses):

| Shape | -O0 | -O2 |
| --- | ---: | ---: |
| binding | 5 (11) | 1 (0) |
| assign | 4 (11) | 1 (0) |
| param | 2 (8) | 1 (0) |
| return | 1 (3) | 1 (0) |
| optional | 3 (11) | 2 (1) |
| enum_match | 2 (4) | 1 (1) |
| result_try | 2 (3) | 0 (0) |
| literals | 1 (3) | 1 (0) |

-O0 frames shrank on every shape: copies are built straight into their destination, and a scratch copy (argument copy, discarded or viewed rvalue, assignment source) goes back to a per-function pool once its call returns, its scalar is read or its statement ends (-O0 has no stack colouring, so lifetime markers would not help). Match scrutinees, `if let` and arm bindings, checker temporaries (rvalue method receivers, rvalue array bases) and owned temporaries (rvalues that need cleanup) take the same pool as statement slots, returned when their statement ends, after every drop that reads them has been emitted on every path out (checked at release). The pool is keyed by IR type and never shrinks, so the -O0 frame is one slot per block `let` / `var` local and per `defer` (captured arguments + one result), plus, for each IR type, the most pooled slots of that type in use at once: what one statement and the statements enclosing it hold (a scratch copy taken while lowering a memory-context value stays until its statement ends, even once dead). Sites of many distinct large types therefore still add one slot per type. Scalar per-site slots (borrowed arm bindings, owner pointers, slices, drop flags) stay per site at <= 16 bytes each. The milestone review's 14 discarded or viewed calls of a ~600 KB value, or one such `defer` re-emitted at 14 returns, took 14-15 slots and overflowed the stack; so did 14 matches, `if let`s, rvalue method calls, rvalue array indexings or owned-rvalue field reads. Each now takes one slot per type (`test_aggregate_scratch_reuse`). Large block locals still cost one slot each (binding 5x = five locals). Measured after the scratch fix ([raw](../benchmarks/performance/2026-11-17/windows-frames-scratch-reuse.json), same multiples at 1 MiB): assign 5x -> 4x and optional 4x -> 3x at -O0, optional 3x -> 2x at -O2, the rest unchanged. Statement slots changed none of the nine shapes ([raw](../benchmarks/performance/2026-11-17/windows-frames-statement-slots.json)): each has one site per slot kind. -O2 frames are larger than R1's on several shapes: with SSA returns LLVM deleted dead whole-value copies outright, while a memory slot keeps one. This misses the design's "-O2 <= baseline" target; on these shapes it is at most 2x value size against the 8 MiB stack R1b reserves on Windows, and is recorded rather than tuned.

Runtime kernels (`benchmark_runtime.py --workload aggregates`, O2, CPU 2, 7 samples + 2 warmup, medians in ms). The internal Direct limit was chosen by A/B:

| Kernel | Direct 0 B | Direct 16 B | Direct 32 B | R1 observed max |
| --- | ---: | ---: | ---: | ---: |
| struct_step | 737 | 770 | 121 | 120.3 |
| result_try | 215 | 126 | 123 | 128.4 |
| optional | 131 | 158 | 160 | 162.0 |
| enum_match | 237 | 160 | 156 | 210.3 |
| array_param | 136 | 137 | 138 | 153.1 |

At 16 bytes the 32-byte `struct_step` state goes Indirect and runs about 6x slower (store-forwarding stalls on the `sret` copy); at 32 bytes the A/B build (before argument-copy reuse) put struct_step at 121 ms, marginally over R1's 120.3 ms maximum, and every other kernel inside R1's band; the final binary is inside the band on all five. Final binary vs R1, paired alternating runs, medians in ms:

| Kernel | R1 | R1b | Change |
| --- | ---: | ---: | ---: |
| struct_step | 118.5 | 120.3 | +1.6% |
| result_try | 123.9 | 124.3 | +0.4% |
| optional | 157.8 | 159.5 | +1.1% |
| enum_match | 196.4 | 157.1 | -20% |
| array_param | 139.9 | 136.6 | -2.4% |

All medians are at or below R1's observed maximum. A separate 7-sample `--baseline` run of the final binary reports every kernel `within_observed_band` (struct_step 119.5, result_try 123.3, optional 157.1, enum_match 156.7, array_param 136.5 ms; [raw](../benchmarks/performance/2026-11-17/windows-runtime-aggregates-r1b.json)). `enum_match` gains because match arms write their payload into the destination instead of merging whole aggregates with phi.

Conformance wall time, Windows Release, the R1 suite (`tests/test_compiler.py` at `75ee66b`, 151 test groups, O0 + O2), two alternating rounds: R1 281.5 s / 263.0 s, R1b 256.5 s / 268.2 s. The difference is within round-to-round noise. The only R1b failures are R1's 4096-byte rejection cases, which R1b now accepts; the R1 benchmark binary predates the R1 milestone-review fixes and fails those ten cases (all fast rejections). The current suite (155 groups, including the 64 KiB and 1 MiB aggregate tests) took 258.7 s on R1b.

Linux (WSL, ext4 build dir, clang 23, Release host compiler, 3 samples at 64 KiB and 1 MiB): every shape compiles and runs at both levels in at most 0.27 s. Frames from `-fstack-size-section` + `llvm-readobj --stack-sizes` match the Windows multiples on every shape except `result_try` at -O2 (1x on Linux, 0x on Windows), before and after the scratch-pool fix and after statement slots ([scratch, 64 KiB](../benchmarks/performance/2026-11-17/linux-frames-scratch-reuse.json), [statement slots, 64 KiB](../benchmarks/performance/2026-11-17/linux-frames-statement-slots.json)). [Raw Linux runs](../benchmarks/performance/2026-11-17/linux-compile-r1b.json). Of the Linux runtime kernels only `struct_step` has been run (next section).

## `struct_step` sanity (P1a step 4, 2026-11-18)

Question: is the R1b gap (Crux 119 ms vs C 1464 ms) a fair comparison, or did one side lose or inline its `step` calls? Answer: fair as a call-for-call comparison. Both sides make exactly 1e8 out-of-line calls. The C reference is slow because of how clang copies its by-value 32-byte state, not because Crux skips work. C passing the state by pointer runs at Crux's speed.

Method: `benchmark_runtime.py --workload struct_step` (harness `1714dff5`, O2, CPU 2, 7 samples + 2 warmup, shuffled paired rounds, under the host lease), Release `cruxc` 0.3.10 from main `3bb324d`. Two new C references (the R1/R1b `c` text is unchanged):
- `c_byptr` updates the state in place through `struct State*`;
- `c_x64` is the by-value twin with `x` widened to `uint64_t`.

Every variant passes `call_site_evidence` (asserted by the harness and by ctest `runtime-struct-step`):
- `kernel` contains no shift;
- `step` is one straight-line xorshift round (3 shifts, no backedge);
- exactly one call to `step` sits inside `kernel`'s loop.

The output oracle needs 1e8 rounds, so this forces 1e8 calls. Load-proof: the live ctest builds the Crux kernel with `noinline` dropped from `step`. LLVM then inlines it (no `step` symbol, the shifts move into `kernel`) and the check fails.

On Linux, callgrind (valgrind 3.22, one run per variant) counted exactly 100,000,000 `kernel -> step` calls on every variant. Its retired instructions per iteration equal the static hot-path count (loop body + `step` entry to `ret`) on all 7 variants. WSL2 exposes no hardware PMU, so `perf stat` cycle and stall counters are unavailable. Windows has only the static count plus `QueryProcessCycleTime` ticks (TSC rate, not core clock).

| Variant | Win median ms | Win ns/iter | Win instr/iter (static) | Linux median ms | Linux instr/iter (callgrind) |
| --- | ---: | ---: | ---: | ---: | ---: |
| crux_checked | 127.0 | 1.27 | 29 | 119.9 | 25 |
| c_ordinary | 1505.7 | 15.06 | 37 | 1074.4 | 34 |
| c_checked | 1528.5 | 15.28 | 37 | 1065.6 | 34 |
| c_byptr_ordinary | 124.4 | 1.24 | 17 | 120.2 | 17 |
| c_byptr_checked | 127.1 | 1.27 | 17 | 120.2 | 17 |
| c_x64_ordinary | 530.0 | 5.30 | 35 | 772.0 | 32 |
| c_x64_checked | 548.3 | 5.48 | 35 | 764.1 | 32 |

Raw: [Windows](../benchmarks/performance/2026-11-18/windows-runtime-struct-step.json), [Linux](../benchmarks/performance/2026-11-18/linux-runtime-struct-step.json) (disassembly, call-site and callgrind evidence per variant). Reproduce: `python scripts/benchmark_runtime.py <cruxc> --work DIR --workload struct_step --samples 7 --warmup 2 --cpu 2`, adding `--callgrind <valgrind>` on Linux. Crux / C medians: Windows 0.084 (`c_ordinary`), 1.02 (`c_byptr_ordinary`); Linux 0.112 and 0.998.

Reading:
- Instruction count does not explain the gap. C by value retires 1.3x Crux's instructions per iteration but takes 9-12x the time. C by pointer retires fewer instructions than Crux (17) at the same 1.2 ns. Crux's 32-byte state is Direct: it travels in registers, with `sret` only on return, and the loop reloads four aligned fields.
- The by-value C code splits the state into `x` (4 B) plus a 28-byte tail. It copies the tail as overlapping 8/4/16-byte pieces at `+4` / `+0xc` (Win) or as 16-byte pieces at `+0x18` (Linux). So per iteration there are loads that straddle two older stores, e.g. `movq 0x4(%rdx)` after `movl (%rdx)` and `incq 0x8(%rdx)`. On Windows `c_x64` copies 8-byte-aligned field pieces instead, so the straddling `+4` / `+0xc` loads disappear. Time drops 1506 -> 530 ms with 2 fewer instructions. The remaining 4x over Crux is consistent with the Win64 by-reference argument + `sret` memory round trip, the same order as Crux's own all-Indirect A/B (737 ms). On Linux `c_x64` keeps one straddling 16-byte load (`movaps 0x18(%rsp)`) and stays at 772 ms.
- This is consistent with store-to-load-forwarding failures, but not proven. Without PMU counters (`ld_blocks.store_forward`) the mechanism is inferred from disassembly + the A/B.
- The comparison is fair as a call-for-call test of each compiler's default by-value ABI. As a "Crux vs C speed" claim, the by-pointer C reference is the like-for-like one: Crux ~= C there (ratio 0.998-1.02).

## P1a phase end: builds vs 0.3.10 (2026-11-18)

`benchmark_builds.py`, crux only, paired interleaved A/B, 5 samples, seed 1, under the host lease with `--wait-idle 25`; no contended samples. A = 0.3.11 (P1a: direct lld, embedded runtime, O0 IR shape, bool call ABI), B = 0.3.10 (R1c merge 9efb6c0), both Release. 0.3.10 refuses the 100k project (`E0002 module count exceeds prototype limit of 128`, removed in step 1b), so the 100k rows use 0.3.10 with only its 128-module and 16 MiB program caps lifted (`if (false)` at the two checks in `src/modules.cpp`); its 10k rows are identical code either way. Windows 10k = plain 0.3.10, Windows 100k = cap-lifted rerun (`--update`, logged under `reruns`); Linux (WSL ext4) = cap-lifted for both sizes. Wall ms medians, ratio = A / B (wall, then child-tree CPU).

| Host | Size | Opt | Scenario | 0.3.10 ms | 0.3.11 ms | wall ratio | CPU ratio |
|---|---|---|---|---|---|---|---|
| Win | 10k | O0 | noop | 103 | 96 | 0.95 | 1.20 |
| Win | 10k | O0 | one-body | 550 | 412 | 0.79 | 0.77 |
| Win | 10k | O0 | public | 536 | 410 | 0.77 | 0.74 |
| Win | 10k | O0 | cold | 571 | 436 | 0.76 | 0.81 |
| Win | 10k | O2 | one-body | 1847 | 1807 | 0.98 | 0.94 |
| Win | 10k | O2 | cold | 1925 | 1807 | 0.93 | 0.94 |
| Win | 100k | O0 | noop | 780 | 775 | 1.00 | 0.98 |
| Win | 100k | O0 | one-body | 4235 | 3380 | 0.80 | 0.80 |
| Win | 100k | O0 | public | 4217 | 3384 | 0.80 | 0.81 |
| Win | 100k | O0 | cold | 4288 | 3409 | 0.79 | 0.80 |
| Win | 100k | O2 | one-body | 19756 | 19280 | 0.98 | 0.98 |
| Win | 100k | O2 | cold | 19922 | 19282 | 0.97 | 0.96 |
| Linux | 10k | O0 | noop | 60 | 61 | 1.00 | 0.96 |
| Linux | 10k | O0 | one-body | 467 | 344 | 0.73 | 0.74 |
| Linux | 10k | O0 | public | 469 | 348 | 0.74 | 0.72 |
| Linux | 10k | O0 | cold | 491 | 349 | 0.71 | 0.71 |
| Linux | 10k | O2 | one-body | 2490 | 2408 | 0.97 | 0.97 |
| Linux | 10k | O2 | cold | 2511 | 2460 | 0.98 | 0.98 |
| Linux | 100k | O0 | noop | 573 | 588 | 1.04 | 1.03 |
| Linux | 100k | O0 | one-body | 4562 | 3421 | 0.75 | 0.75 |
| Linux | 100k | O0 | public | 4569 | 3458 | 0.75 | 0.75 |
| Linux | 100k | O0 | cold | 4596 | 3456 | 0.75 | 0.75 |
| Linux | 100k | O2 | one-body | 29591 | 29002 | 0.98 | 0.98 |
| Linux | 100k | O2 | cold | 29752 | 28783 | 0.97 | 0.97 |

- O0 edit / cold builds: 0.71-0.80x on both hosts, both sizes (link-only rows match: 0.73-0.80). O2: 0.93-0.98x (LLVM O2 dominates; P1e). No-op: flat (0.95-1.04; the 10k Win CPU ratio 1.20 is ~100 ms runs at timer granularity; Linux 100k noop +4 % wall / +3 % CPU is within the run's spread but worth a look in P1b step 7's profile).
- Runtime kernels: no lowering or runtime source change since step 6b (46aef87; `git diff 46aef87..` touches only `src/stack.cpp` / `stack.hpp`, frontend depth budget), so O2 code is the step-6b code measured in band there.
- Raw: [Windows](../benchmarks/performance/2026-11-18/windows-builds-p1a.json), [Linux](../benchmarks/performance/2026-11-18/linux-builds-p1a.json). 1M rows deferred (ROADMAP P1 hardening debt).

## `llvm_ir` profile (P1b step 7, 2026-11-18)

Callgrind on the 100k generated project (Linux Release + symbols), Windows A/B. Detail:
`docs/architecture/fast-builds.md` implementation notes "Step 7"; raw:
[Windows](../benchmarks/performance/2026-11-18/windows-llvm-ir-p7.json).

- Base: ~67% of the stage's instructions build IR text, ~28% do not. Non-text hotspots fixed: `Type::bits` string
  chain, `Backend::memory` map walks, `IrTypes::integer` spelling + hash, check text built per call argument.
  Instructions 4.10 G -> 2.96 G (0.72x); IR text byte-identical (`ir_snapshot` 2362 / 2362).
- `llvm_ir` stage, Windows Release, paired vs b6f81f4: 10k 44.4 -> 37.1 ms (0.83x), 100k 0.81-0.84x. Target 0.70
  missed -> D18: what is left is ~80% text (Linux instruction share; Windows likely higher) -> steps 9-10.
- Windows 100k split after: lowering 358 ms, `count_ir` ~8, `write_file` ~21 (48.9 MB).

## P1b phase end: builds vs 0.3.11 (2026-11-18)

`benchmark_builds.py`, crux only, paired interleaved A/B, 5 samples, seed 1, under the host lease with `--wait-idle 25`. A = 0.3.12 (P1b: in-process LLVM C API codegen, no clang spawn, `module.ll` only under `--emit-llvm`), B = 0.3.11 (30a74de, P1a end), both Release; Linux = WSL ext4 clones. Wall ms medians, ratio = A / B (wall, then child-tree CPU), spread = min-max of the 5 per-pair wall ratios, cont. = samples flagged contended (Vortex builds; Windows 100k O2 one-body 2 of 10).

| Host | Size | Opt | Scenario | 0.3.11 ms | 0.3.12 ms | wall ratio | CPU ratio | spread | cont. |
|---|---|---|---|---|---|---|---|---|---|
| Win | 10k | O0 | noop | 97 | 88 | 0.89 | 0.83 | 0.65-0.96 | 0 |
| Win | 10k | O0 | one-body | 440 | 299 | 0.72 | 0.73 | 0.67-0.73 | 0 |
| Win | 10k | O0 | public | 430 | 297 | 0.69 | 0.70 | 0.66-0.84 | 0 |
| Win | 10k | O0 | cold | 414 | 302 | 0.73 | 0.71 | 0.72-0.74 | 0 |
| Win | 10k | O2 | one-body | 1836 | 1637 | 0.91 | 0.94 | 0.89-0.95 | 0 |
| Win | 10k | O2 | cold | 1840 | 1660 | 0.89 | 0.91 | 0.88-0.91 | 0 |
| Win | 100k | O0 | noop | 782 | 711 | 0.91 | 0.90 | 0.83-0.98 | 0 |
| Win | 100k | O0 | one-body | 3400 | 2404 | 0.71 | 0.72 | 0.70-0.94 | 0 |
| Win | 100k | O0 | public | 3371 | 2391 | 0.70 | 0.71 | 0.67-0.72 | 0 |
| Win | 100k | O0 | cold | 3459 | 2401 | 0.69 | 0.70 | 0.68-0.71 | 0 |
| Win | 100k | O2 | one-body | 19671 | 17792 | 0.91 | 0.91 | 0.88-0.95 | 2 |
| Win | 100k | O2 | cold | 19201 | 17575 | 0.92 | 0.92 | 0.89-0.93 | 0 |
| Linux | 10k | O0 | noop | 61 | 53 | 0.88 | 0.90 | 0.88-0.89 | 0 |
| Linux | 10k | O0 | one-body | 345 | 275 | 0.80 | 0.79 | 0.78-0.81 | 0 |
| Linux | 10k | O0 | public | 350 | 272 | 0.78 | 0.78 | 0.76-0.79 | 0 |
| Linux | 10k | O0 | cold | 342 | 266 | 0.78 | 0.79 | 0.77-0.82 | 0 |
| Linux | 10k | O2 | one-body | 2433 | 2285 | 0.94 | 0.94 | 0.91-0.97 | 0 |
| Linux | 10k | O2 | cold | 2450 | 2272 | 0.92 | 0.92 | 0.90-0.94 | 0 |
| Linux | 100k | O0 | noop | 605 | 533 | 0.88 | 0.89 | 0.87-0.90 | 0 |
| Linux | 100k | O0 | one-body | 3469 | 2681 | 0.77 | 0.77 | 0.74-0.78 | 0 |
| Linux | 100k | O0 | public | 3516 | 2674 | 0.76 | 0.76 | 0.75-0.80 | 0 |
| Linux | 100k | O0 | cold | 3452 | 2683 | 0.76 | 0.76 | 0.74-0.79 | 0 |
| Linux | 100k | O2 | one-body | 29408 | 27571 | 0.94 | 0.94 | 0.94-0.94 | 0 |
| Linux | 100k | O2 | cold | 29486 | 27713 | 0.94 | 0.94 | 0.93-0.95 | 0 |

- O0 edit / cold: Windows 0.69-0.73x, Linux 0.76-0.80x (smaller Linux gain not profiled). O2: 0.89-0.94x (LLVM O2 passes dominate; P2). No-op: 0.88-0.91x on both hosts (no `module.ll` written or hashed, D21). O2 no-op rows (0.87-0.91) are in the raw JSON.
- Since before P1a (0.3.10 -> 0.3.12): Windows 100k O0 cold 4288 -> 2401 ms (0.56x), Linux 4596 -> 2683 ms (0.58x); paired runs in different sessions, so this is indicative only.
- D23 (`docs/archive/fast-builds-p1b-plan.md` Calls 23), Windows Release, `lowering_mix` 64 KiB O0, 15 paired interleaved rounds vs main before 8a (080eb07), host lease, 0 contended: base `llvm_ir` 60.5 + `object_generation` 272.9 ms; new 77.0 + 108.6 = 185.6 ms (0.56x; A/A 1.01x). P (clang `-x ir -c` on an empty module, spawn + exit) = 28.2 ms, T = 0.80 -> bound 60.5 + 272.9 - 48.4 - 28.2 = 256.8 ms: met (185.6 <= 256.8). `llvm_ir` grew (C API build + verify replace text printing) while object generation lost clang's parse + process.
- Timed perf gate (`perf_gate.py --timed`, 10k, CPU ratio <= 1.10) vs 0.3.11 Release: Windows noop 0.80 / one-body 0.71 / cold 0.70; Linux 0.90 / 0.80 / 0.81: pass.
- Raw: [Windows](../benchmarks/performance/2026-11-18/windows-builds-p1b.json), [Linux](../benchmarks/performance/2026-11-18/linux-builds-p1b.json), [D23](../benchmarks/performance/2026-11-18/windows-d23-p1b.json). 1M rows still deferred (ROADMAP P1 hardening debt).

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
