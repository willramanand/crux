# Fast builds I (P1)

Core goal: edit-build far faster than C++/Rust. Roadmap `ROADMAP.md:58-71`. Self-hosting S3 reuses the LLVM layer
(`ROADMAP.md:144`). Seams cite main @21ad098 (pre-R1c): line refs approximate, locate by symbol.
Measurements = 0.3.9; step 2 re-baselines on current main.

## Problem

Today the whole program is one LLVM module. The pipeline: frontend -> `llvm_ir()` text (`module.cpp:89-138`) -> clang
process `-x ir -c` (`main.cpp:656-660`) -> clang driver process -> lld (`main.cpp:706-727`). The cache key holds every
source byte (`modules.cpp:377-385`, `main.cpp:530-533`), so any edit = full rebuild. No-op still runs the whole
frontend + hashes all artifacts (`main.cpp:625-638`). All functions are `internal` (`abi.cpp:60`). Counters are
program-wide (`ir.cpp:27` slots, `ir.cpp:54` `@.msgN`, `builder.cpp:367` labels, `module.cpp:91` `@.source.<index>`).

### Measured baseline

Host i9-13900K (32 logical), Win 11, LLVM 23.1.1. Absolutes = committed `benchmarks/performance/2026-11-17/
windows-compile-ir-builder-9b.json` (0.3.9, 7 samples, fresh cache root per sample). Today's A/B ratios: worktree
Release `cruxc` @f85d19d copied to `C:\p1`. The host ran 20-40% above the committed JSON -> ratios from today,
absolutes from JSON. Process timings = Python `perf_counter`, 7 samples.

`lowering_mix` (64 KiB label): 277,529 B, 1031 lines (1024 dense fns, ~270 B/line), IR text 8.26 MB (~8 KB, 155 IR
lines per fn).

| Stage (ms, median) | O0 | O2 |
| --- | ---: | ---: |
| frontend (lex 9.3, parse 15.2, resolve 15.4, loans 10.8) | 51 | 52 |
| `llvm_ir` (Crux side, unprofiled) | 441 | 441 |
| `object_generation` (clang process) | 565 | 3618 |
| `runtime_compilation` (miss per fresh root; cached in real use) | 44 | 47 |
| `link` (clang driver -> lld) | 73 | 72 |
| wall | 1224 | 4278 |

Tiny programs (`binding` 64 KiB): wall ~180 ms = obj 27 + runtime 43 + link 71. The fixed costs dominate.

Findings:
- **O0 ISel = the cost, not text.** `-ftime-report`: X86 ISel 0.43 s of 0.51 s pass time. Every function falls back
  from FastISel. First misses: FCA `store %crux_user_main.P %arg0` (`-fast-isel-abort=1`) and arg lowering of
  `{ i1, %P }` (`=3`).
  - C twin of the same shape (`C:\p1\cref\mix.c`, same IR size 7.6 MB): ISel 0.07 s. Whole `clang -O0 -c mix.c`
    256 ms vs Crux frontend + `llvm_ir` + obj ~1060 ms -> **Crux 4.1x slower than clang C today**.
  - The C IR also reports fallback in all 1028 fns (argument/call level) -> gate on ISel ms + `-fast-isel-abort=1`
    clean, not the warning count.
  - Constant `memcpy` lengths are `ptrtoint(gep null)` exprs and the module has no datalayout. FastISel may not fold
    them (untested).
- **Text round trip is small.** `ll->obj` 591 vs `bc->obj` 530 -> text parse ~60-80 ms + clang start ~20 ms.
  In-process recovers ~80-100 of 565 ms. The rest = IR shape + Crux-side `llvm_ir` 441 ms.
- **O2 3.6 s = benchmark shape.** Single-caller `internal` chain `step_i -> step_{i-1}` -> inliner collapses 1024
  fns into 25 symbols (inliner 27%, optimizer 82% of time). A/B (3 samples):
  - `internal` 4106 ms; `noinline` on each define 1572 ms; external linkage 1621 ms;
  - C twin -O2 5175 ms (same collapse, 23 symbols).
  - True residual ~1.5 ms/fn at O2.
- **Process + link fixed costs.**
  - Starts: `clang --version` 20.7 ms; `lld-link --version` 10.7 ms; `cruxc --version` 5.5 ms.
  - Link via clang driver 74.8 ms vs direct `lld-link` 40.4 ms (static CRT). The object barely matters: tiny 38.4.
  - Dynamic CRT, tiny: 27.8 ms. No CRT, tiny: 22.6 ms.
  - `LLVM-C.dll` load + X86 init ~4 ms.
- **No-op `lowering_mix` 86 ms**: frontend 51 + `artifact_validation` 15.5 (hashes 8 MB IR + obj + exe) + runtime
  check 2. `check` alone 66 ms.
- **Frontend ~5.4 MB/s serial** (lex ~30, parse ~18, check ~18, loans ~26 MB/s). 1M lines (~35 MB) -> ~6.5 s serial.
- **`struct_step`** (`windows-runtime-aggregates-r1b.json`, 1e8 iterations): Crux 119 ms (1.2 ns/iter = same as the
  hash kernel) vs C 1464 ms (14.6 ns/iter).
  - C is 2x slower than Crux's own all-Indirect variant (737-770 ms). So the anomaly looks to be on the C side.
  - Step 4 (2026-11-18, `PERFORMANCE.md` "`struct_step` sanity"): both sides make exactly 1e8 out-of-line calls
    (static proof + Linux callgrind). C by pointer = Crux (124 vs 127 ms Win, 120 vs 120 Linux). C by value is
    slow because of clang's overlapping copies (4-byte `x` + 28-byte tail): `x` widened -> 530 ms Win. Consistent with
    store-forwarding failures; no PMU -> not proven.
- Extrapolation at `lowering_mix` density: 100k lines (3.5 MB) O0 ~13 s cold, and a one-body edit costs the same
  (whole-program rebuild). 1M: likely unbuildable (one module, IR ~1 GB est.). Step 2 measures it.

## Budgets

Unit: generator line = `crux fmt` output, mean 30-40 B. 10k ~0.35 MB / 20 modules / 1 package. 100k ~3.5 MB /
200 modules / 4 packages. 1M ~35 MB / 2000 modules / 16 packages. Import DAG depth 8-12, real fan-in.

Scenarios:
- cold = empty cache.
- no-op = nothing changed.
- one-body = private fn body in a mid-DAG module.
- public = signature change in a module imported by ~5% of modules.
- link-only = all objects cached, exe deleted.

All scenarios: no debug info (IR has no `!dbg`, no `/DEBUG`; reference twins built to match). Same host, Release
`cruxc`, warm OS cache, all cores. Wall ms:

| Scenario | 10k O0 | 100k O0 | 1M O0 | 10k O2 | 100k O2 | 1M O2 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| no-op | 20 | 40 | 250 | 20 | 40 | 250 |
| one-body | 100 | 150 | 500 | 300 | 400 (was 600) | 600 (was 2000) p |
| public | 150 | 400 | 2000 | 400 (was 600) | 500 (was 2500) | 2500 (was 15000) p |
| cold | 300 | 1000 | 5000 | 700 (was 1000) | 5000 (was 6000) | 40000 (was 60000) p |
| link-only | 30 | 60 | 300 | 30 | 60 | 300 |

Re-fit at step 2 (baselines `benchmarks/performance/2026-11-17/{windows,linux}-builds-baseline*.json`, all rows
quiet): budget tightened to the smallest of 1 / 1.5 / 2 / 2.5 / 3 / 4 / 5 / 6 / 7 / 8 x 10^k at or above the
clang++ twin median (max of Win, Linux) wherever the old budget was looser; never loosened. Every O0 one-body /
public / cold budget was already at or below clang++ -> unchanged. No-op exempt: its reference is Go (whole-project
staleness check, 100k 179 ms), budget already below it; ninja / cargo no-op only stats a prebuilt graph (10k / 100k
1-46 ms, 1M cargo 149-155 ms) (lead decision: exemption accepted).
p = provisional: 1M = 1 sample, Windows only (WSL 1M deferred to the P1a phase end); p cells are re-fitted at the
P1a end from multi-sample Win + Linux data and may move either way without counting as loosening (lead decision:
accepted). Link-only 30 / 60 ms sits below the C twin's own link (clang driver + lld: Win 65-67 / 88-91, Linux
70-81 ms) -> lead decision: kept as the stretch target for direct lld (step 5). Crux today (whole program, one
codegen unit, rebuilt every time except no-op): 100k O0 one-body 3.7 s Win / 4.0 s Linux, O2 19.7 / 27.6 s; no-op
745 / 546 ms -> every row misses, as expected before P1.

Model behind the numbers (target rates, re-fit at step 2):
- frontend >= 20 MB/s/thread (4x today), parallel;
- O0 codegen ~0.7 s per source MB at `lowering_mix` density (FastISel fix ~6x on ISel, no text, `llvm_ir` halved);
- O2 ~1.5 ms/fn residual, parallel;
- one-body = hash all inputs (35 MB at >= 1 GB/s) + parallel frontend + one module's codegen + link;
- 1M link ~100 MB objects -> lld 200-300 ms est. This is the 1M bottleneck -> P2 incremental link.

References:
- Measured at step 2 on the generated twins (C, C++ clang; Rust 1.99.1 cargo debug-incremental + release; Go; c3c).
  Target: one-body at 100k <= 0.2x clang++ and <= 0.1x rustc incremental, no-op <= Go.
  Win quiet medians, 100k O0 (ms): one-body C 117, C++ 321, Rust 866, Go 706, c3c 638 (always full); no-op Go 179.
  -> 0.2x clang++ = 64 ms, 0.1x rustc = 87 ms, both under the 150 ms budget and under the C twin's own link
  (88 ms) -> lead decision: keep 150; ratio targets stay aspirational (they need step 5 direct lld + P2
  incremental link).
  No-op <= Go already holds in the budget (40 vs 179).
- Unsourced claims, to be verified by web-reader before any external quote:
  - Jai: "~1M lines/s" goal (Blow streams);
  - Zig: millisecond incremental rebuilds (devlog);
  - TCC: "~9x faster than GCC" (homepage);
  - Go: "fast" (no figure).

Budgets = targets checked at phase ends + sign-off. Step 2 may tighten them; loosening needs the user's OK.
Regression gate = relative (step 3).

## Approach

### Measure + gate
- `scripts/gen_project.py`: seeded, deterministic. Crux + C/C++/Rust/Go twins with identical semantics + exit code.
  Edit ops: body, public, layout, leaf. Shape `lowering_fanin` (multi-caller, cross-module) beside `lowering_mix`.
- `scripts/benchmark_builds.py`: scenarios x sizes x O0/O2, paired interleaved A/B vs a baseline binary,
  JSON per `benchmarks/performance/<date>/`.
- `--timings` gains `counters`: fns lowered, IR instructions, CGUs built / reused, processes spawned, bytes hashed.
- Gate `scripts/perf_gate.py`: exact counters vs `benchmarks/perf-gate/expected.json` on the 10k project (pre-push)
  + paired median CPU-time ratio <= 1.10 vs baseline binary (`perf_gate.py --timed`, phase ends / by hand; not
  pre-push, decision in step 3 notes). No `.github/workflows` exists and pre-push shares the host with builders
  -> no absolute wall gate.

### O0 IR shape (FastISel)
A/B variants, judged by ISel ms + `-fast-isel-abort=1` clean + runtime kernels:
- (a) no FCA load / store / arg in bodies (fieldwise / memcpy);
- (b) Direct (<= 32 B, `backend.hpp:116`) passed as scalar pieces;
- (c) literal `memcpy` lengths + module datalayout;
- (d) result FCA returns.

Direct-32 came from a runtime A/B (`aggregate-memory.md:265`) -> `struct_step` must stay in band. One ABI for O0 and
O2 (mixing objects stays legal).

### In-process LLVM (C API)
- Win: installed `LLVM-C.dll` (1238 exports incl. `LLVMRunPasses`, `LLVMTargetMachineEmitToMemoryBuffer`,
  `LLVMVerifyModule`, `LLVMInstallFatalErrorHandler`) + `LLVM-C.lib`.
  - Headers from the pinned checkout `C:\repos\llvm-cairn-23` (commit 6dfe1677 = installed 23.1.1).
  - Generated `llvm/Config/*.h` + `Targets.def` from its configured `build/include` (X86-only today; reconfigure
    with X86;AArch64).
- Linux: `libLLVM-23.so` + `/usr/lib/llvm-23/include` (llvm-23-dev 23.1.6, existing version skew).
- C ABI only -> no Debug-cruxc / Release-LLVM STL mismatch. S3 calls the same functions.
- Load on first use -> no-op never pays the load. Done as p1b-plan D19: function table (`llvm_api.def`), absolute
  configured path, Win `LoadLibraryExW` (DLL dir + System32 only) / Linux `dlopen`; no `LLVM-C.lib`, no
  `/DELAYLOAD`.
- Builder: `Value` / `Addr` carry a sink handle instead of text (19 `.text` uses outside `builder.cpp`).
  - `TextSink` = current printer, canonical: snapshots, ICE dump, `--emit-llvm`, S3 byte identity.
  - `LlvmSink` = C API.
  - Equivalence gate: LLVM-printed module from `LlvmSink` == LLVM parse + print of `TextSink` output, whole corpus.
- Driver: `LLVMVerifyModule` always before codegen. Verify fail -> E9000 + dump via `TextSink` (same bounds as
  `typed-ir-builder.md:103-129`). Fatal-error handler -> E9001, never a silent abort. `-O0` codegen: FastISel default.
  O2 = `LLVMRunPasses("default<O2>")`. Object to memory -> file.
- Fault hooks move: `ir-text` -> parse via `LLVMParseIRInContext` path in a test-only mode; `ir-verify` -> builder
  emits use-before-def.

### Runtime + link
- Runtime `panic.c` precompiled at `cruxc` build time per target x opt x trace and embedded. Removes the clang + SDK
  header need at run time and the 44 ms miss (`main.cpp:570-623`).
- Link: direct `lld-link` / `ld.lld` with an explicit lib list captured at configure time (from `clang -###`):
  -35 ms measured.
- In-process lld (C++ `lld::lldMain`, `lld/Common/Driver.h:44`, `canRunAgain`) saves ~10 ms spawn = 7% of the 100k
  one-body budget. Adopted at step 21 when the measured saving >= 5% of that budget. Needs lld libs built from the
  pinned checkout behind a C shim `crux_lld_link()`.
- Static CRT stays (dynamic saves ~10 ms but needs the VC redist).

### Codegen units + parallelism
- CGU = one Crux module. Modules > 64 KB source -> K buckets by stable fn-name hash.
- CGU-local counters and names. Cross-CGU fns: external `hidden` / `dso_local`.
- Drop helpers, `@.msg`, type-label globals: `linkonce_odr` + comdat per CGU (deduped at link).
- Thread pool: one `LLVMContext` + `TargetMachine` per worker. `Program` is read-only during lowering.
- Determinism: object bytes identical across `-j1` / `-jN` and runs. Link with `/Brepro` (COFF timestamps).
- Panic sites carry absolute line / col (`i32 507, i32 145`). Any unit smaller than a module is dirtied by line shifts
  above it -> P1 caches per module. Per-bucket reuse needs a location table (P2).

### Incremental cache (persistence = untrusted input)
- Key per CGU = MAC(compiler build id, target, opt, trace, CGU source hash after target selection, partition params,
  **deep interface hash** of each import).
  - Deep = H(post-check `interface_text`, `checker.cpp:2382`, + deep hashes of its imports). Transitive because
    `interface_text` prints field type names only: a layout change two imports away leaves the direct import's text
    unchanged.
  - Inferred facts (`replace=`, `from:`) are in the text -> key on post-check text.
- Store: content-addressed `objects/<digest>.o`. Manifest v4 maps CGU key -> digest.
  - Atomic rename; output lock kept (`main.cpp:540-543`).
  - Names in records = hex digests only, never paths.
- No-op: manifest of input contents.
  - All sources + source plan + toolchain hashed every build (no mtime trust).
  - Equal -> skip the frontend + link; check the output digest.
  - IR no longer written by default (removes the 15.5 ms hash; done in P1b 11a, D21).
- Hash: BLAKE3 (vendored C, CC0 / Apache-2.0), keyed mode with a per-user secret (`%LOCALAPPDATA%\crux\cache-key`,
  `$XDG_CACHE_HOME/crux/cache-key`, 0600).
  - Foreign or committed `.crux` caches never validate -> rebuild, so they cannot inject objects.
  - Today: FNV non-crypto (`source.cpp:321`), forgeable.

### Frontend scale
- Throughput: profile lexer / parser / checker on 100k; target >= 20 MB/s/thread.
- Parallel: parse per file. Signatures by DAG layer. Bodies + `BorrowChecker` per fn (`borrowing.cpp:1866-1871`)
  with per-task diagnostics merged in source order. The `replaces_parameters` fixpoint (`:1881+`) stays serial.
- Clean-module body skip (key unchanged + previously clean -> skip body check / borrow / lowering; facts from a
  summary file): only if budgets are missed after the steps above (call 6).

### O2
Single CGU vs per-module CGUs vs per-module + ThinLTO (`LTO.dll` exports 24 `thinlto_*` C fns). Pick by
build-time budgets + runtime kernels + generated-program runtime.

## File map

- New scripts: `scripts/gen_project.py`, `scripts/benchmark_builds.py`, `scripts/perf_gate.py`.
  - Gate data: `benchmarks/perf-gate/expected.json`.
  - Hook: `.githooks/pre-push` (counter gate after ctest).
- Updated scripts:
  - `scripts/benchmark_compile.py`: `lowering_fanin`;
  - `scripts/benchmark_runtime.py:114-121`: `struct_step` C by-pointer variant + disassembly / call-count evidence.
- `src/lowering/`:
  - `builder.{hpp,cpp}`: handles, sinks; `:367` labels per fn;
  - `abi.cpp`: `:12` Direct, `:60` linkage;
  - `ir.cpp`: `:27`, `:54` per-CGU names;
  - `module.cpp`: `:76-131` per-CGU run, `:91` source global;
  - `backend.hpp`.
- New: `src/codegen/{llvm_sink,emit,link,cgu,pool}.{hpp,cpp}` (C API only) and `src/build_cache.{hpp,cpp}`
  (manifest v4, store, MAC).
  - Tests: `tests/build_cache.cpp` (+ fuzz target `fuzz-manifest`), `tests/llvm_sink.cpp`.
- `src/main.cpp`:
  - `:493-533` toolchain / key;
  - `:570-623` runtime -> embedded;
  - `:625-638` validation;
  - `:650-704` codegen + ICE;
  - `:706-732` link;
  - `:751-775` metadata;
  - `:122` capabilities.
- Frontend: `src/modules.cpp:377` (per-module input hash), `src/checker.cpp:2382` (deep interface),
  `src/borrowing.cpp:1865`, `src/source.cpp:321` (BLAKE3), `src/parser.cpp` / lexer hot paths.
  `src/runtime_cache.cpp` retired at step 5.
- `CMakeLists.txt`:
  - `:10-40` LLVM C API / headers / lib detection;
  - `:92` `crux_codegen` lib;
  - runtime-embed custom command;
  - version.
- `third_party/blake3/`, `third_party/llvm/LICENSE.TXT` (Apache-2.0 WITH LLVM-exception + NOTICE).
- Docs: `PERFORMANCE.md` (new "Fast builds (P1)" section; fix stale line 3), `TOOLCHAIN.md:81` (cache contract),
  `IMPLEMENTATION.md`, ROADMAP P1 boxes, this doc's notes.

## Steps

Cadence (memory `test-tiers`): targeted tests per edit, full Win Debug ctest per commit, Release + Linux per phase end.
Every step after 3: perf gate green or an intended counter change re-recorded in the same commit with the reason.
Agents use private `cruxc` copies + short dirs.

Reorder (user 2026-11-18): P1 ends after P1c (steps 1-16) + a borrow-check work bound (stopgap). Steps 17-19
(frontend scale) and 20-22 (O2 + link) move to P2 (after generics); step 1c borrow scaling moves to R4's CFG
worklist rewrite. See `ROADMAP.md` P1 / R4 / P2.

Phase P1a: measure + cheap wins (no new deps):

1. [O] Generator: Crux + C twin, sizes 10k / 100k / 1M, edit ops, seeded.
   Check: same seed -> same bytes (hash test); 10k Crux + C build and run with equal exit codes; mean B/line in
   [30, 40].
2. [O] Remaining twins (C++, Rust, Go, c3c) + `benchmark_builds.py` + baselines.
   Check: all twins build and run with equal exits; Win + Linux baseline JSON for Crux (1M recorded as fail / timeout
   if so) and references; budgets re-fit, recorded here.
3. [O] Counters in `--timings` (schema 0.2) + `perf_gate.py` + pre-push hook.
   Check: gate fails on a counter drift fixture and on a deliberately slowed build (env-gated busy-wait in `llvm_ir`,
   test-only), passes clean.
4. [O] `struct_step` sanity. Print C vs Crux medians; disassemble both; count `step` calls per loop (assert 1e8
   calls via the call-site loop); add C by-pointer + Linux variants; perf counters (instructions / iteration).
   Check: report with evidence in `PERFORMANCE.md`; harness asserts that Crux's loop contains the call.
5. [S] Direct `lld-link` / `ld.lld` + embedded runtime objects (`crux-runtime-4`).
   Check: link stage <= 45 ms Win (from 73); `runtime_compilation` gone (counter `processes_spawned` -1); Linux link
   parity; runtime-cache tests replaced by embed tests.
6. [O] O0 IR shape A/B (variants a-d) + re-freeze `ir_snapshot`.
   Check: `-fast-isel-abort=1` clean on `lowering_mix`; ISel <= 1.5x the C twin; `object_generation` O0 <= 50% of
   baseline; all 5 kernels in band; suite O0 + O2 green.

Phase P1b: in-process LLVM:

7. [O] Profile `llvm_ir` (WPR / `perf`, 100k project) + fix non-printing hotspots. Record the printing share ->
   expected gain of steps 8-10. Check: `llvm_ir` <= 70% baseline; snapshot diff 0.
8. [O] LLVM supply: CMake finds C API lib + pinned headers + generated config (Win, Linux), delay-load, licenses.
   Check: ctest `llvm-smoke` builds a module via C API -> object -> links -> exits 42, Win + Linux; no-op build
   does not load the DLL (module list check).
9. [O] Builder handles + `TextSink`. Check: snapshot diff 0 (plain + trace); `ir-builder` ctest; escapes count
   not raised.
10. [O] `LlvmSink`. Check: ctest `ir-sink-equivalence` (LLVM-printed `LlvmSink` == parse + print of `TextSink`) on
    the whole corpus, Win + Linux.
11. [O] Driver switch + ICE rework + fault hooks; clang no longer spawned for Crux code. **Security review here.**
    Check: suite O0 + O2; `ir-failure` + ICE e2e (fail-on-old shown); A/B `llvm_ir` + `object_generation` on
    `lowering_mix` <= step-7 value minus text / process share; phase end.

Phase P1c: parallel + incremental codegen:

12. [O] CGU partition + per-CGU naming + linkage, re-freeze snapshot. Check: suite; CGU count == modules (+ buckets);
    object bytes identical over 5 runs.
13. [O] Parallel lowering + codegen. Check: `-j1` vs `-jN` objects byte-identical; Linux TSan run clean; cold O0
    100k <= budget.
14. [O] Per-CGU cache, manifest v4, keyed BLAKE3, deep interface hash. **Security review here.**
    Check: body edit -> 1 CGU rebuilt; public / layout edit -> exact transitive importer set; corrupt / truncated /
    oversized / forged manifest or object -> rebuild, no crash (`fuzz-manifest`); foreign-key cache never hits.
15. [O] No-op content manifest. Check: no-op 10k / 100k within budget; content change with preserved mtime
    detected; touch-only -> no rebuild. (IR not written by default: done in 11a, p1b-plan D21; `--emit-llvm`
    writes it.)
16. [S] Phase end: differential fuzz (500 random edit sequences; incremental exe behavior + objects == clean build),
    budgets 10k / 100k O0, docs, bump.

Phase P1d: frontend scale:

17. [O] Frontend throughput. Check: >= 20 MB/s/thread on 100k; diagnostics JSON identical on corpus; fuzz replays
    green.
18. [O] Parallel frontend. Check: diagnostics identical + same order vs serial on corpus + fuzz seeds; TSan;
    1M one-body measured.
19. [O] Clean-module body skip only if 1M one-body or 100k public is over budget (else record "not needed" with data).
    Check: budgets; differential fuzz; phase end.

Phase P1e: O2, link, sign-off:

20. [O] O2 strategy A/B (single / per-module / ThinLTO) on `lowering_mix` + `lowering_fanin` + generator.
    Check: O2 budgets; 5 kernels in band. O2 goal: cold <= 1.0x clang -O2 on the C twin (same host, cores);
    one-body / public edits re-optimize only changed / dependent CGUs.
20b. [O] Fast-dev profile (user 2026-11-17): `-O1`-class pipeline, per-CGU cached, for games / apps that are
    unplayable at O0. Profile name + pass pipeline picked by A/B (build time vs kernel + generated-program
    runtime). Check: 100k one-body rebuild 1-2 s; kernels within ~2x of O2; budgets row added to the table.
21. [O] Link scaling at 1M + in-process lld decision (rule in "Runtime + link"). Check: link-only budgets; if
    adopted: lld runs twice in one process (`canRunAgain`), exits match the spawned result.
22. [S] Sign-off: `PERFORMANCE.md`, `TOOLCHAIN.md`, roadmap ticks. User checklist: generate 100k, `crux build`,
    edit one body in the editor, rebuild feels instant (<= 150 ms shown by `--timings`).

## Verification

- Every phase end: `benchmark_builds.py` paired vs the previous phase-end binary, Win + Linux, O0 + O2, 10k / 100k
  (1M at P1c-P1e ends). Results JSON committed.
- Correctness: full suite O0 + O2; `ir_snapshot` (re-freezes only at steps 6, 12); `ir-sink-equivalence`; runtime
  kernels within band; incremental differential fuzz (step 16, rerun at 19).
- Gate shown failing on old / slowed code (step 3). Cache mitigations each have a test (step 14).
- Host is shared (other build sessions, Win + WSL) -> gates prefer paired interleaved A/B ratios (wall
  `ratio_median` + child-tree `cpu_ratio_median`) over absolute wall ms. Absolute budgets = trend targets, checked
  only on rows with `contended: false`. Timed runs take the host lease (`--lease`, `scripts/host_lease.py`) and
  `--wait-idle` / `--max-wait`; contended samples stay in the JSON, flagged, and are re-timed with `--update`.

## Risks

- **Version skew.** Win 23.1.1 vs Linux 23.1.6 (exists today). The C API is stable within a minor version.
  `CRUX_LLVM_VERSION` checked per platform.
- **Generated LLVM config.** Must match the installed DLL's target set. Configure-only run of the pinned checkout;
  hash-check headers.
- **LLVM global state.** `LLVMParseCommandLineOptions` is process-global: call once, before threads.
- **Licensing.** LLVM / lld Apache-2.0 WITH LLVM-exception: ship LICENSE + NOTICE with `cruxc`. The exception covers
  runtime pieces in user binaries. BLAKE3 CC0 / Apache-2.0.
- **Determinism.** Thread order, hash-map iteration in lowering, COFF timestamps -> byte-equality checks at
  steps 12-13.
- **Cache correctness.** Missed dependency -> stale object = silent miscompile. Deep interface hash (conservative)
  + differential fuzz + `crux build --clean` escape.
- **Cache security.** The cache is persistence: the trust boundary is the manifest + store.
  - Bounds: manifest <= 16 MiB, <= 2^20 entries, digest-only names, regular files only, streamed hashing.
  - Keyed MAC per user.
  - Same-user attacker = out of scope (they can edit sources).
- **Debug info out of scope.** Budgets exclude debug info. Adding `!dbg` later costs time -> P2 budget row.
- **Cross-module inlining loss at O2** with per-module CGUs -> step 20 decides with data.
- **The developer's own build.** Linking LLVM into `cruxc` must not slow the dev loop: C API import lib only, LLVM
  code isolated in `crux_codegen`.

## Bump plan

- Cache key `crux-cache-3` -> `crux-cache-4` (P1b in-process codegen) -> `crux-cache-5` (14b: layout + manifest
  v4, objects in `<cache_root>/objects`). Older slots never read -> rebuild.
- `crux-runtime-3` -> `crux-runtime-4` at step 5 (embedded); old slots ignored.
- Timings JSON 0.1 -> 0.2 at step 3 (`counters`). `runtime_compilation` gone at step 5. Stages `cgu_codegen`,
  `input_manifest` added at steps 13 / 15. Bench scripts read both versions.
- `metadata.json` 0.1 -> 0.2 at step 14 (CGU list + object digests).
- Capabilities (`main.cpp:122`): + `inprocess_llvm` (11), `parallel_codegen` (13), `module_incremental_cache` (14);
  `whole_source_cache` removed (14).
- CMake version: patch bump per phase end (after R1c's 0.3.10: P1a 0.3.11 ... P1e 0.3.15).
- Diagnostics envelope unchanged. E9000 / E9001 meanings kept.

## Security review points

- Step 11: in-process ICE path. Verify before codegen; fatal handler; dump bounds (kept whole and published by
  rename since step 1c, fixed name, under the output lock) unchanged. Done: `docs/audits/2026-11-18-p1b-security.md`.
- P1a (done, `docs/audits/2026-11-18-p1a-security.md`): input caps + depth guards, `@LIST` / `fmt DIR`, link argv,
  embedded runtime staging, timings paths. Fixes: POSIX fallback stack budget follows `RLIMIT_STACK`; cache root /
  staging / `.crux/build` reached through a link refused (`require_no_links`, `test_cache_links_are_refused`,
  `test_build_tree_links_are_refused`).
- Step 14: cache manifest / store parsing, MAC, forged / foreign entries, bounds, lock + rename protocol. Each
  mitigation has a test. Poisoned contents count: a cloned tree may ship real `.crux/compiler/cache/<fp>` +
  `.crux/build` dirs with a forged `module.o` / executable + matching `inputs` / `artifacts`. Today only the
  unkeyed key (host paths, linker mtime: guessable on a known setup) stands between that and a cache hit that
  runs the forged program -> the keyed MAC (Calls 7) must reject foreign entries. Done (P1c 14c):
  `docs/audits/2026-11-19-p1c-cache-security.md`.
- Step 21 (if in-process lld): argument construction never takes paths from cache records.

## Calls (planner defaults; user may overrule)

1. Regression gate = exact counters + paired CPU-time ratio <= 1.10. Absolute budgets only at phase ends / sign-off.
2. LLVM through the C API only. Use the installed `LLVM-C.dll` / `libLLVM-23.so` + pinned headers; no own LLVM
   build in P1 (measured: DLL load ~4 ms, full export set present). Alt: static LLVM in `cruxc` (bigger, CRT-flavour
   clash in Debug).
3. lld spawned directly. In-process only at >= 5% of the one-body budget (now ~7% -> likely adopted at step 21,
   which then builds lld libs from the pinned checkout).
4. `TextSink` stays the canonical printer (snapshots, ICE, S3 identity).
5. One ABI for O0 + O2. The FastISel fix through IR shape, not an O0-only ABI.
6. Stateless frontend (re-parse everything, parallel). Body skip only on a budget miss. Serialized interfaces -> P2.
7. Content hashes always (no mtime trust); keyed BLAKE3 per user. Alt: unkeyed BLAKE3 (forgeable by committed caches).
8. O2 default picked by step 20 data. Provisional: per-module CGUs, ThinLTO only if kernels regress.
9. Static CRT kept. Precompiled runtime embedded (clang needed only to build `cruxc`).
10. References measured locally on twins; outside claims marked unsourced.
11. CGU = module (+ hash buckets for > 64 KB). Per-bucket caching waits for the P2 location table. Settled at P1c
    as `docs/archive/fast-builds-p1c-plan.md` D33 (O0 per-module CGUs, O2 one whole-program CGU until P2 step 20) and D36
    (bucket rule: > 65536 source bytes -> ceil(bytes / 65536) buckets by `fnv_pair(link_name)`).
12. Doc rules inferred (no project CLAUDE.md; precedent `typed-ir-builder.md` Calls #8): <= ~350 lines, <= 6 steps
    per phase, 22 steps -> 5 phases.
13. Fast-dev optimized profile (step 20b, user OK 2026-11-17): O0 too slow to play-test games -> devs live in
    optimized builds -> needs incremental O1-class builds. O2 cold target = clang parity, not better (LLVM-bound).
14. D14 (step 4): `struct_step` C reference. The R1 `c` (by value) stays the band / continuity reference.
    Speed claims quote `c_byptr` (like-for-like; Crux ~= C), never the 12x vs `c`. Alt: retire `c` as a
    reference, or make `c_byptr` the band reference.
15. D15 (step 5): timings JSON drops `runtime_cache_hit` (no runtime cache left) + stages `runtime_compilation` /
    `runtime_cache_validation`; schema stays 0.2 (fields only removed, readers ignore absence). Alt: keep the
    field as constant `true`, or bump to 0.3.
16. D16 (step 6): `object_generation` O0 0.504x of base (target <= 0.50; ISel 0.18x, rest = clang process +
    codegen outside ISel). Step 6 counts as done; the `i1` call-argument follow-up (1023 call-level FastISel misses
    in `lowering_mix`) is expected to close the gap, and P1b in-process LLVM drops the process cost. Alt: hold the
    phase end until the `i1` fix lands and re-measure.
    Measured (step 6b, resolved): bool args as `i8 zeroext` -> `object_generation` O0 0.478x of base (580.0 ->
    279.6 ms, 10 paired rounds, A-A 0.985x) -> target <= 0.50 met; no open call left.
17. D17 (P1a phase-end fix): build directories (`.crux`, cache root -> slot -> `staging`, `.crux/build`) refuse
    symlinks + Windows *name-surrogate* reparse points (junctions, mount points, symlinks) only. Other reparse
    tags (cloud-file placeholders such as OneDrive, dedup, WOF) do not redirect paths -> allowed, so repos in
    synced folders keep building. Alt: refuse every `FILE_ATTRIBUTE_REPARSE_POINT` (stricter, breaks those repos).
18. D18 (step 7): `llvm_ir` 0.83x of base (10k) / 0.81-0.84x (100k), target <= 0.70 missed. The rest is text:
    ~80% of the stage's instructions build IR text (Linux callgrind), no non-text item above ~2%. Reaching 0.70
    needs nearly all remaining lowering logic gone -> the gain comes from steps 9-10 (sinks). Step 7 counts as
    done. Alt: printer mechanics now (no IR change): `std::string` body instead of `ostringstream`, one append
    per line instead of the `call` -> `instruction` -> `line` copies, `param_text` / `result_text` cached per
    `Callee`, `crux_panic` callee cached per guard.

## Implementation notes

Step 1 (generator): `scripts/gen_project.py --size 10k|100k|1M --seed N --out DIR [--edit OP]`, test
`tests/test_gen_project.py` (ctest `gen-project`).
- One program model emits Crux + C twin; a Python evaluator runs the same model, asserts every value stays in u64
  (Crux traps, C wraps) and writes `expected_exit`, `expected_total` (pre-`% 200`), `dynamic_calls`,
  `functions_reached` to `project.json`. Twins must match the evaluator, not just each other.
- Feature set = what R1c compiles (from tests + `lowering_mix`): u64/u32/usize/bool, structs, payload enums +
  `match`, `[v; N]` arrays, `.slice()` / `Slice<u64>`, `for` / `while`, casts, modules, path deps. No text.
- Shape: levels = depth (8-12 from seed), chain edge per level, every lower module imported, preferential extra
  edges (cap 6 (+ hub): the hub edge skips the cap, 2 modules have 7 imports at 1M), plus one level-0 hub imported
  by ~5% of upper modules (preferential alone peaks ~sqrt(n): 34 of 2000 at 1M, too low for `public`). At 1M
  `public` and `leaf` both pick the hub (unit16, 101 importers). Packages = contiguous index ranges -> package DAG;
  app depends on every package holding a root. Every module gets >= 2 fns (1 pub + 1 private) whatever the budget.
- Determinism: seed-1 10k tree digest pinned in the test. Rule: output bytes change -> bump `FORMAT_VERSION` +
  re-pin the digest.
- Coverage: each module's `pub fn run{k}` calls all its fns once + `run` of modules it owns (owner = lowest-index
  importer); main runs the roots. All fns execute, calls linear (10k ~2.0k, 1M ~200k); guarded cross-module calls give
  the fan-in. The pre-fix draft reached 2 of 322 fns -> equal exits proved nothing; `functions_reached ==
  functions` is now asserted.
- Edits: body / leaf = `+ 1` in a Seed statement (always executed), public = extra param on `process{k}_0` of the
  module closest to 5% importers (+ call sites in importers and its own `run`), layout = rotate pub struct fields.
  Test asserts exact changed-file sets, `expected_total` moves (layout: unchanged), both twins build + exit equal.
  40-seed sweep x 5 ops x 10k/100k: coverage full, edits always live, no overflow, depth 8-12 all hit.
- Measured (seed 1, Release `crux`, Win): 10k = 20 modules, 10,283 lines, 34.66 B/line, exit 108. 100k = 200 / 4,
  103,293 lines, 35.13 B/line, C twin clang -O0 6.2 s, exit 30 = evaluator. 1M = 2000 / 16, 1,031,413 lines,
  36.5 MB, 35.35 B/line, generate 3.0 s, C twin 74 s, exit 23 = evaluator. `crux fmt --check` clean at all three
  sizes (1M also with `public` / `body` applied); the test checks fmt after every op.
- Test also covers multi-package: `--lines 3000 --modules 32 --packages 16` puts roots in 2 packages; base +
  `public` (call sites across packages) build, twins exit-equal.
- **Blocker for step 2 (removed by step 1b):** at step 1 cruxc caps a program at 128 modules and 16 MiB module
  source (`src/modules.cpp` `load`; `crux fmt` takes <= 128 files). 100k / 1M Crux builds failed
  `E0002 module count exceeds prototype limit of 128`. Step 1b removes the caps (no arbitrary limits). Interim
  multi-package evidence only: `--size 100k --modules 120` (4 packages, 101,933 lines) built in 4.3-5.9 s (cache
  hit 0.7 s), all ops exit-equal with C.
- C twin links with plain clang; the ctest passes the configured `CRUX_HOST_INCLUDE` / `CRUX_HOST_LIB` as
  `include=` / `lib=` args (never empty, so CMake 3.25 keeps them on Linux) and runs without a vcvars shell.
- Not done here: `lowering_fanin` in `benchmark_compile.py` (file map) - read as outside step 1.

Step 1b (program-size limits): rule = no arbitrary caps on a source tree (trusted input; OOM / Ctrl-C acceptable).
Keep only representation limits (checked, diagnosed), recursion-depth guards (crash protection) and bounds on
external metadata / `crux migrate`.

| Limit (old) | Now | Reason |
| --- | --- | --- |
| 128 modules per program (`modules.cpp`) | removed | arbitrary |
| 16 MiB total module source (`modules.cpp`) | removed | arbitrary |
| import depth 64 (`modules.cpp` `visit`) | removed | walk is an explicit stack, no native recursion |
| 4 MiB per source file (`source_size_limit`) | INT32_MAX - 1 bytes, E0002 | representation: panic line / column are i32, both <= bytes + 1 |
| `crux fmt` 1..128 files; `crux test` 128 files | removed | arbitrary (callers batch only for OS command-line length) |
| 128 packages, dependency depth 64 (fresh graph + lock cycle walk, `project.cpp`) | removed | arbitrary; both walks are explicit stacks |
| 128 lock selections (`project.cpp` `locked_selection`) | removed; kept only for legacy-lock migration | migrate bounds unchanged |
| 128 packages per source plan (`source_plan.cpp`) | removed | arbitrary |
| checker binding ids (`int`, per module) | checked `fresh_id`, E0002 at 2^31 - 1 | representation; no boundary test (2^31 bindings infeasible) |
| lowering temporaries / labels / counters (`int`, program-wide) | `uint64_t` | representation; program-wide count could pass 2^31 |
| type alias expansion 64 MiB per program (`checker.cpp`) | max(64 MiB, 16 B per source byte) (interim) | work guard; must scale with program size. Still a work cap on trusted source -> deferred: intern resolved alias types (O(1) per use), then delete the budget |
| cache-hit key read via `read_file` (256 MiB default) | `read_bounded(key, key.size())` | key embeds every source byte; longer or shorter record = miss |
| manifest / lock 1 MiB; source plan 1 MiB | 256 MiB (`metadata_size_ceiling`), checked on read and on write; writes staged + renamed (lock, then manifest) | lock + plan are written by `crux` and grow with packages (~250 B / package, plan holds absolute roots): never write what the next read refuses, never leave a truncated pair |
| formatter config 64 KiB; root legacy manifest / lock read by `crux migrate` 1 MiB | kept | external metadata / migrate bounds |
| legacy dependency manifests read by `crux migrate` (`package_at(..., migration=true)`) | 256 MiB | shared metadata read path; not split out (migration is a one-off path) |
| `crux migrate`: 4 MiB per file, 10000 files, 256 MiB total | kept (`project.cpp:39-43`) | migrate bounds unchanged by policy |

- Boundary tests: test-only `CRUX_INTERNAL_SOURCE_LIMIT` (decimal bytes, may only lower the bound; garbage or
  larger ignored) gives exactly-limit accepted / limit+1 rejected at 64 KiB for entry, import, `fmt` file + stdin.
  `CRUX_INTERNAL_METADATA_LIMIT` (same rules) gives manifest exactly-limit accepted / limit+1 rejected, `crux add`
  refused before writing when the new manifest / lock would not fit, and an oversized source plan refused before
  cruxc starts. New guards, each failing on the pre-1b binary: 300 modules, 100-module import chain (> old depth
  64, < old count 128), 20 MiB over 5 files, one 5 MiB file without override (`test_program_size_is_not_capped`),
  300-file `fmt --check`, 130 `crux test` files, 130-package path-dep chain + `--locked` re-run. Also: alias
  budget scaled branch (expansion over 64 MiB refused in a small program, accepted with 6 MiB of padding), cache
  key one byte longer / shorter -> miss, rewrite, hit.
- Frontend `Span` is `size_t`: no program-wide 32-bit offset exists.
- Measured (seed 1, Release `cruxc` / `crux`, Win, O0, cold cache):
  - 100k (200 modules / 4 packages): `crux run` 3.8 s, exit 30 = evaluator. `--timings` ms: load_modules 270,
    resolve_and_typecheck 128, reference_loans 141, llvm_ir 428, object_generation 2436, link 90, runtime 44.
    `fmt --check` 204 files 0.7 s.
  - 1M (2000 / 16, 36.5 MB): `crux run` 37.1 s, exit 23 = evaluator. ms: load_modules 2753, resolve_and_typecheck
    1368, reference_loans 1356, llvm_ir 5067 (8603 before the position fix), object_generation 24608, link 172.
    `fmt --check` 2016 files in 2 command lines 5.4 s.
- Scaling sweep (200k lines fixed, 4 packages, modules 50 / 200 / 800 / 2000): before the fix llvm_ir was
  6541 / 2302 / 1312 / 1395 ms - `Source::position` rescanned the file from byte 0 per runtime guard ->
  O(guards x file bytes) per file. Now a u32 line-start index built by `Source::validate` (binary search + in-line column scan): llvm_ir
  872 / 883 / 967 / 990. resolve_and_typecheck (254-313) and reference_loans (275-303) flat -> suspected linear
  scans (`owner_unit`, `symbol()`) not quadratic at this scale. load_modules 465 -> 972: linear, ~0.26 ms/module
  (per-file IO + canonicalization). object_generation ~4.9 s flat (bytes-bound; steps 6+).
- Deferred to step 1c (done there, see below): large-stack frontend / lowering thread (64-256 MiB) with depth guards derived from it;
  today's depth guards stay fixed: parser nesting 256 (`parser.cpp:164`), expression tree depth 256 (`:474`,
  also hit by a 300-term left-assoc sum), type nesting 512 / alias chain 64 (`checker.cpp:230-231`), aggregate
  nesting 64 (`checker.cpp:2682`, `:2710`). Language-level count caps still to audit for removal or derivation:
  array length 2^31 (`checker.cpp:219`), type name 64 KiB (`:229`), enum variants + payload fields 4096
  (`:2532`), value storage 1 MiB (`crux.hpp:585`), parser diagnostics 32 (`parser.cpp:209`), target predicates
  64 (`:297`), array literal 65536 elements (`:611`); borrow checker per function: liveness 4096 bindings
  (`borrowing.cpp:75`, `:151`, `:169`), projections 4096 / 128 components (`:508`, `:580`, `:631`, `:639`),
  analysis steps 1e6 (`:767`), loans 16384 (`:862`, `:1899`), deferred calls 4096 (`:1437`), returned origins
  16384 (`:1443`), loop fixpoint 256 iterations (`:1807`). Tool bounds: runtime cache 4096 paths
  (`runtime_cache.cpp:52`), `capture_process` 4 MiB output (`crux.hpp:115`), failed IR dump 32 MiB
  (`crux.hpp:651`). Type alias expansion budget (`checker.cpp`, `alias_expansion_per_source_byte`): intern
  resolved alias types so each use is O(1), then delete the budget. Host bounds stay: over-long import paths
  (`modules.cpp:91`).
- Untested by design: `fresh_id` 2^31 (infeasible).

Step 2 (twins + benchmark): `scripts/gen_project.py` emits C++ / Rust / Go / c3c twins beside Crux + C;
`scripts/benchmark_builds.py` (schema in its docstring); `scripts/host_lease.py`; ctests `gen-project`,
`bench-builds` (10k, 1 sample, O0, `--check`, ~60 s Debug -> not `fast`), `host-lease` (`fast`).
- `FORMAT_VERSION` 2: full-tree digest re-pinned; `crux/` + `c/` subtree digests pinned too and byte-identical to
  v1 at 10k / 100k / 1M. `--salt N` varies body / public / leaf edits per sample so content-keyed caches
  (ccache-like, cargo fingerprints, GOCACHE) never hit a previous sample's result.
- Every twin builds + exits = evaluator at 10k after every op (test); missing toolchain -> skipped, printed. Twin
  builds: C / C++ via a generated `build.ninja` outside the tree (`-MD` depfiles, clang driver + `-fuse-ld=lld`,
  no `-g`); Rust cargo workspace (dev = opt 0 debug 0 incremental, release = opt 2 debug 0); Go `-ldflags=-w`,
  O0 `-gcflags=all=-N -l`, std pre-built into a template GOCACHE copied for cold (so cold = project only);
  c3c `-O0|-O2 -g0` (calls: c3c O2 is its "unsafe, high optimization" level - closest to the others' O2; c3c has
  no incremental cache, every build is full). C++ idiom (C++20): `.hpp` + `.cpp` per module, namespace per
  module, `std::array`, `std::span`, `enum class`.
- Rebuild evidence per tool (counts in `rebuilt`): ninja `CC` lines, cargo `Compiling`, go `-v` package lines,
  crux = cache entries whose `module.o` mtime changed. Crux cache dirs are keyed per build output, not content ->
  one dir rewritten each rebuild, so entry-name diffs showed a false "cache hit"; mtime fixes that.
- Crux today: whole program = 1 codegen unit, `rebuilt` = 1 on every non-no-op scenario, link-only = full rebuild
  (cache keyed on output exe). No-op = hash + lookup: 10k 98 ms, 100k 745 ms, 1M 7.4 s Win (Linux 55 / 546).
- Host contention: the host runs other build sessions (Win + WSL). Load read before every sample + after the
  last (Win processor LoadPercentage; Linux /proc/stat busy % over 1 s - 1-min loadavg flagged our own previous
  cold build as contention); contended = known build tool running or busy > `--quiet-cpu` 25 %.
  `--wait-idle` / `--max-wait` per sample, `--update` re-times rows into an existing JSON (`reruns` log).
  Child-tree CPU ms per build (Win job object, CREATE_SUSPENDED then assign; POSIX RUSAGE_CHILDREN) -> `cpu_ms`,
  A/B `cpu_ratio_median`. Final baselines: 0 contended rows.
- Host lease (cross-session, cross-OS: WSL cannot see Windows processes): `host-lease.json` {owner, purpose,
  start, until}; waiter writes `<stem>.wait.json` {owner, since, poll_s} (re-asserted each poll while missing;
  another waiter's file is never overwritten); acquire = O_EXCL temp + exclusive link (free) / rename of our own
  active lease (renew, only while >= 6 min remain: > the 5 min skew a peer may run ahead) / stale (expired,
  corrupt, `until` past start + 60 min = capped, `start` > 5 min in the future = clock skew or bad writer; or
  ours about to expire) -> rename to a unique tombstone, bytes must equal the stale record read, else put back
  (retried) -> link; read-back. Release uses the same tombstone check (never deletes a takeover). Known
  limit: a third party that links a new record while a changed one is moved aside wins; the moved one is
  dropped, logged. Stamps carry a UTC offset (Win and WSL time zones may differ); an offset-less `start` /
  `until` = invalid. Corrupt / missing = free, logged; Windows sharing violations retried, never read as free.
  Renew only if nobody waits, else yield: release, then back off while the lease is free but another owner's
  wait file is up, until it holds the lease or withdraws (max 2 x the slower of our poll and its `poll_s`
  (missing = 60 s, cap 600 s) + 15 s; a changed wait record restarts it; then presumed gone and exactly the
  record seen is removed, so a hard-killed waiter cannot lock out a live one; a live waiter re-asserts).
  Owner default `crux-<platform>-<host>-<pid>` (unique per run; every other owner, crux siblings included, is
  a separate party). The bench renews before every build (margin 10 min >= 1.5x the longest build, 1M O2
  ~5.2 min); at each sample boundary, after the idle gate, it also renews - or, with a waiter, yields - when
  the lease ends before 1.5x the longest sample + restore measured for that scenario, kept per (size, opt,
  scenario) across salts (first sample: the block's warm-up). A lease that expired or is no longer ours in
  the file (re-read before every build) during a sample or its untimed restore is logged (`lease_events`
  "lapsed", reason) and flags that sample contended. At a sample boundary such a loss flags nothing (no
  sample runs): the bench drops its in-memory lease and queues again (`lease_events` "requeued"). After a
  yield or requeue it re-reads the load, then checks the lease again (repeat until it holds). POSIX SIGTERM ->
  SystemExit so the lease drops; a killed bench takes its build tree with it on SIGTERM (POSIX process group)
  and on any kill on Windows (job with KILL_ON_JOB_CLOSE). A hard kill leaks the lease until `until`, and a
  POSIX SIGKILL of the harness leaves the running build's process group alive (it finishes or is killed by
  hand). Normal builds and tests take no lease (ctest uses a private lease file).
- Build-tool detection: names lowercased, `.exe` and version suffix stripped (`clang++-23` -> `clang++`),
  `cc` / `c++` included; our own ancestors (ctest, the shell) never count. Pure functions (merge, ratios,
  contention, /proc/stat, process matching) plus lease keeping on a temp lease file covered by ctest
  `bench-units` (`fast`).
- `harness_sha256` = sha256 of `scripts/benchmark_builds.py` at run start (each `--update` rerun records its
  own). `--update` refuses another seed / generator format, keeps an ok row over an unavailable / skipped one
  (`--allow-downgrade` overrides), records the rerun's `tools`, marks A/B pairs `stale` when crux is re-timed
  without `--baseline-crux`.
- Baselines (32-thread i9-13900K, 64 GB, WSL2 VM 32 GB; Win 11 clang 23.1.1 / Rust 1.99.1 / Go 1.26.5 /
  c3c 0.7.10; WSL2 Ubuntu clang 23.1.6 / Rust 1.94.1, no Go / c3c): 10k + 100k x 5 samples, 1M x 1 sample (Win only). Median wall ms,
  100k O0: one-body Crux 3668 / C 117 / C++ 321 / Rust 866 / Go 706 / c3c 638; cold 3855 / 901 / 3695 / 4050 /
  1456 / 657. 1M O0 one-body Crux 36.8 s / C 347 / C++ 568 / Rust 3714 / Go 1159 / c3c 4895; 1M O2 one-body
  Crux 304 s. Linux 100k O0 one-body Crux 3959 / C 103 / C++ 197 / Rust 548; O2 Crux 27.6 s vs Win 19.7 s. Rust
  link-only ~= no-op on both hosts: cargo re-copies the deleted exe from `deps/`, no relink -> not a link time.
  Provenance: both Windows baselines predate the host lease (`settings.lease` null, no lease events; quiet
  windows checked by load reads only); `cpu_ms` is null in all Windows 10k / 100k rows and in the 1M O2 public /
  cold / link-only rows. Linux rows were taken under the lease, with `cpu_ms`. Not re-timed after the lease / merge
  fixes. Harness hashes (then taken at run end): Linux = fe0a9ea, its rerun 0d52ef9; Windows 1M reruns =
  51d17ec; the Windows 10k / 100k run, its rerun and the 1M first run match no commit (uncommitted script
  between 22c4a0b and 51d17ec, edited while they ran).
- Deferred: WSL 1M (host never quiet long enough; runs at the P1a phase end); Go + c3c + rustup on WSL (not
  installed; lead decision: deferred to the user).
- WSL run: `wsl -e` is a non-login shell -> `~/.cargo/bin` not on PATH -> Rust silently "unavailable". Invocation
  used: `PATH=~/.cargo/bin:$PATH python3 -I scripts/benchmark_builds.py --crux build-linux-release/crux
  --clang /usr/bin/clang-23 --sizes 10k,100k --wait-idle 25 --max-wait 600 --lease /mnt/c/repos/tmp/host-lease.json
  --work ... --out ...`. Clone from the main checkout, not a worktree (its `.git` file holds a Windows path).

Step 3 (counters + gate): `--timings` schema 0.2 `counters` (`src/main.cpp` `Counters`; schema in `TOOLCHAIN.md`),
`crux build|run --timings` pass-through, `scripts/perf_gate.py`, `benchmarks/perf-gate/expected.json`, ctests
`perf-gate` (label `perf-gate`, ~5 s Debug / 1.5 s Release Win, 2 s Linux) + `perf-gate-tests` (~1 min, unlabelled) + `perf-gate-timed` (opt-in, label `perf-timed`),
`.githooks/pre-push` runs `ctest -L '^perf-gate$'` after the fast subset.
- Counters: `functions_lowered` (`define`s in the module, helpers + entry included), `ir_instructions` (indented
  non-comment lines in bodies), `cgus_built` / `cgus_reused`, `processes_spawned` (cruxc children; not the `run`
  program), `bytes_hashed`. All counted in the driver (`main.cpp` call sites); no change in `crux.hpp`,
  `runtime_cache.cpp` or lowering.
- `bytes_hashed` = compiler-determined content only (module sources + interfaces in metadata, IR on produce /
  validate). Excluded although hashed: object, executable, runtime object + its SDK headers (`runtime_record`),
  path / environment / context strings - host- or directory-dependent. Panic paths are module-root-relative
  (`runtime_path`), so IR bytes do not depend on the checkout dir. Checked: same counters from a 2nd, longer
  work dir, Debug vs Release cruxc (Win), and twice on Linux. Win vs Linux differ in `bytes_hashed` only (IR
  target text, ~9.7 KB) -> `expected.json` keyed per platform (`windows-amd64`, `linux-x86_64`); `--record`
  rewrites the current platform's entry only + appends `history`. Entry also pins generator `format_version` +
  crux-subtree digest (generator change -> fail, re-record).
- Gate states (10k, seed 1): cold (no `.crux`), noop, one-body (`--edit body --salt 1`, runtime cached); each
  program run, exit = evaluator. 10k now: 362 fns, 95,113 instrs; spawns 3 / 0 / 2.
- Timed: `perf_gate.py --timed --baseline-crux B --lease L` -> `benchmark_builds.main` (crux only, 10k, O0,
  noop / one-body / cold, 5 samples) -> fail if any `cpu_ratio_median` > 1.10, or missing (fail closed: failed
  build, no CPU sample, no pair). Contended rows printed, not failed (CPU ratio is the contention-robust measure).
  Measured caveat: 1 sample, identical binaries, host at 85 % (other session's `cl` x33) -> CPU ratio 1.17; 3
  samples at 68 % -> 0.99. So timed runs use >= 3 samples, ideally `--wait-idle` quiet windows.
- Decision (pre-push): counters only. Deterministic -> no false fails on the shared host, ~5 s. Timed ratio =
  phase ends + by hand (`--timed`), never pre-push: shared host -> noisy, and it needs a baseline binary.
- Slow hook: `CRUX_INTERNAL_SLOW_LLVM_IR_MS` (decimal <= 600000, else ignored) = busy-wait in `llvm_ir`: a sleep
  adds no CPU time, so the CPU ratio would not see it. `benchmark_builds.py --crux-env NAME=VALUE` applies env to
  the candidate only (baseline inherits the plain env).
- Tests (`tests/test_perf_gate.py`): verdict units (exact compare both directions, fail-closed timed verdict),
  `--record` needs a reason; end to end: clean pass, drift fixtures (counter +1, spawn count, project digest,
  missing platform) -> exit 1; slowed candidate (3000 ms spin, one-body) -> exit 1; identical binaries (3
  samples, opt-in, see review fixes) -> exit 0. `test_compiler` cache test pins schema 0.2 + counter relations;
  `test_project` pins the pass-through; `bench-units` pins `--crux-env`.
- Shown failing without the gate: compare / verdict stubbed to pass -> 4 of 5 targeted tests FAIL (drift,
  slowed, both verdict units). Pre-step binary: no `--timings` in crux -> gate setup error (exit 2); as slowed
  candidate it ignores the env -> timed gate passes (ratio 0.99) -> the slowed test would fail.
- Hook path tested (`sh .githooks/pre-push` from the worktree, Win): clean -> exit 0, perf-gate step +4.98 s
  (whole hook 260 s, mostly build + check-cpp). `expected.json` cold `ir_instructions` +1 -> hook fails at the
  perf-gate step (`cold.ir_instructions: expected 95114, got 95113 (-1)`), earlier steps pass.
- Merge-order caveat: `expected.json` recorded on this step's base. Any change to lowering / std / generator
  output (e.g. step 1c) can move counters legitimately -> re-record (`--record --reason`) in that change, else
  pre-push fails on main. `core.hooksPath` = main tree's `.githooks` (absolute) -> worktree pushes run main's
  hook: after this merges, every worktree runs the perf-gate step, so a pre-step-3 branch (no `crux --timings`,
  schema 0.1) must rebase onto main before a push. Branches are not pushed in our flow -> note only.
- Review fixes: `crux build|run --timings` on package metadata (`crux.toml` / `crux.lock` / legacy names /
  links to them) -> PKG0003, same guard as `-o` (before: exit 0, manifest overwritten with JSON).
  `perf_gate.py`: corrupt / unreadable `expected.json` or timings JSON, hung build -> exit 2 (before:
  traceback, exit 1); stale `timings.json` unlinked before each build. Timed clean pass (identical binaries)
  = opt-in: ctest `perf-gate-timed` (label `perf-timed`), skipped unless `CRUX_TIMED_TESTS=1`, under the shared
  host lease (`CRUX_HOST_LEASE`, default `C:/repos/tmp/host-lease.json`); `perf-gate-tests` forces it off. Slow
  hook checked deterministically (`llvm_ir` ms of a tiny build: `1500` -> >= 1500; `600001`, `999999`,
  7 digits, garbage -> no spin), not by ratio. The slowed-candidate test stays per commit (3 s spin, private
  lease: per-commit ctest must not queue on the shared lease; contention cannot hide a 3 s spin).

Step 1c (language + tool caps, large-stack frontend): same rule as 1b. Each removal has a test above the old cap
that fails on the pre-1c binary, except the ones listed as untested under "Borrow-checker scaling" below.

Frontend stack (`src/stack.{hpp,cpp}`): `cruxc` and `crux` run the frontend + lowering on one thread with a 256 MiB
reservation (`frontend_stack_size`; Windows reserves lazily, Linux `pthread_attr_setstacksize`). `depth_limits()` =
thread budget / per-level bytes. Per-level bytes = ~8x the worst measured cost of one level across parse, check,
borrow and lower; five kinds, so all at their limits at once (nested in each other) use < 5/8 of the stack.
Measurement: guards disabled, binary search on the crash depth at a 32 MiB stack, Debug builds (Release frames are
smaller). Test hook `CRUX_INTERNAL_STACK_SIZE` (may only lower, floor 8 MiB) makes the absurd-depth tests cheap.
If the thread cannot start, the body runs on the calling thread under the main-thread budget: 8 MiB on Windows
(`/STACK`), min(8 MiB, `RLIMIT_STACK` soft limit) on POSIX (guards shrink, no failure; hook
`CRUX_INTERNAL_STACK_THREAD=fail`). Every Windows exe linking `crux_frontend` gets `/STACK:8388608`
from its link interface (`stack-reserve` test reads the PE headers). Dotted field chains (`v.a.b...`, one name
token) count one expression level per segment. The thread-local type-interning table is reset at each `check()`
(and per fuzz input), so a long-lived thread holds one compilation's types; interning keys include the parts'
alias spellings so diagnostics name the alias the user wrote.

| Kind (shape) | Win clang 23 Debug (MSVC STL) B/level | Linux clang 23 Debug (libstdc++) B/level | Budget / level | Limit @ 256 MiB (old) |
| --- | --- | --- | --- | --- |
| nesting (`if` / `while` / blocks) | 20.6 K | 20.2 K | 192 KiB | 1365 (256) |
| expression (sum / neg / call) | 28.7 K | 26.2 K | 256 KiB | 1024 (256; a 300-term sum failed) |
| type (`T[1]`, `T?`, `Result`) | 7.6 K | 7.6 K | 64 KiB | 4096 (512; arrays 256) |
| alias chain (`type A1 = A0`) | 8.5 K | no crash found (search timed out at 25 min; source reached 52 MB) | 64 KiB | 4096 (64) |
| aggregate (`struct S1 { v: S0; }`) | 1.9 K | no crash found (same run; 3.7 MB) | 16 KiB | 16384 (64) |

Absurd depth (100k levels of each shape) -> E0002 naming the limit, never a stack overflow; the same legit sources
are refused on the 8 MiB hook stack (the smallest a host gives). `crux fmt` runs the same parser on the same thread.

| Limit (old) | Now | Reason |
| --- | --- | --- |
| parser nesting 256, expression tree 256, type nesting 512, alias chain 64, aggregate 64 | stack-derived (table above) | crash guard derived from the real stack |
| array length 2^31 (`fold_length`) | INT64_MAX, E0002 | representation: lowering indexes / counts in i64; storage limit still bounds by-value arrays of non-empty types |
| type name 64 KiB | removed; distinct interned type-name bytes <= max(64 MiB, 16 B / source byte) | names are interned (`TypeName`, shared text) -> one copy per distinct type; the program-wide budget is a work guard against doubling aliases and scales with source |
| type alias expansion budget (1b interim) | deleted; resolved aliases interned (O(1) per use) | each use charged its target's nested result positions (memoized, saturating) against max(2^22, source bytes) -> E0002; result obligations are tracked per position, so this is the real cost |
| enum variants + payload fields 4096 | INT32_MAX variants | representation: the tag is i32 |
| value storage 1 MiB (`storage_limit`) | kept, rationale fixed | derived: one eighth of the 8 MiB target main stack (by-value locals live there); heap storage is not bounded by it |
| parser diagnostics 32 | default 32, `--error-limit N` (0 = unlimited) on `cruxc` and `crux check/build/run/test` | user cutoff, not a cap; bad value -> E0005 / PKG0001 |
| target predicates 64 per declaration | removed | arbitrary |
| array literal 65536 elements | removed | arbitrary (constant literals stay constant, step 1b) |
| borrow checker: liveness 4096 bindings, projections 4096 / 128 components, tag facts 4096, analysis steps 1e6, loans 16384, deferred calls 4096, returned origins 16384, loop fixpoint 256 rounds | removed; loan ids checked at 2^31 - 1, returned origins at 2^62 | fixpoints are ascending chains over finite per-function fact sets (termination argued in `borrowing.cpp`); nested loops restart from the previous head (polynomial, was 2^depth) |
| runtime cache 4096 depfile paths | removed | depfile is written by our own compiler run (trusted), already size-bounded on read; each path is stat'ed once |
| `capture_process` 4 MiB output | unbounded by default (`SIZE_MAX`); callers keep explicit bounds (verify excerpt 64 KiB; user program output 4 MiB per stream, now flagged `program_output_truncated`) | compiler output is our own child (`cruxc` reports grow with `--error-limit 0`: 15000 errors -> > 4 MiB JSON); the user's program is not, and a print loop must not grow `crux` memory |
| failed IR dump 32 MiB (truncate) | kept whole, published by rename | the dump is our own module, already on disk; renaming costs nothing, truncating lost the failing tail |
| `crux migrate` 4 MiB / 10000 files / 256 MiB; formatter config 64 KiB; metadata 256 MiB | kept | external metadata / one-off migration bounds |

Borrow-checker scaling after the removals (Release unless noted, Win):
- lets 8000: 2.0 s -> 0.15 s Debug (linear). `ifs` 8000: linear. 4097 reference params: 0.35 s (4000).
- nested loops: was exponential (16 levels 14.8 s Debug; base refused via the steps cap) -> 64 levels 0.8 s Debug.
- Open (pre-existing, not caps): n simultaneously live borrows quadratic (4000 = 1.45 s); sequential loops
  quadratic via `State` copy / unite / close O(locals) per loop (4000 = 15 s; base 1000 = 1.1 s); `nloops2` (loops
  nested with locals per level) ~d^4 (64 levels 48 s Debug). Fix = persistent / shared borrow state -> roadmap.
- Loop-round cap: `loop-rounds` ctest (label `slow`, beside `conformance`): a 260-link loan chain needs 261+
  rounds (accepted; writing `y` after it -> E0902 only once the loan reached the end). ~cubic, 55 s per compile
  Debug. `test_nested_loop_verdicts`: 9 loops (3 accept, 6 reject) keep their verdict nested 1 and 3 deep.
- Untested in ctest: returned-origins 16384 (base hits the loan cap first) and tag facts 4096 (covered indirectly by
  `layers(13)`, 8192 positions) have no dedicated test. Program-output truncation end to end
  (`program_output_truncated` / per-test `output_truncated` true): Crux has no output API yet, so no test program
  can print 4 MiB; the `capture_process` flag itself is unit-tested (`process-capture`: cut, flag, exact-limit
  boundary per stream).
- Result positions reached through struct fields / enum payloads (`struct L1 { a: L0; b: L0; }` doubles them per
  level) are memoized per distinct type and charged per spelled use (signatures once traits are final, later
  `resolve_type` uses) against the alias budget (one per source byte, >= 2^22) -> E0002. Review repro `L16`
  (65536 positions per use): 1 / 10 / 40 uses 0.4 / 4.0 / 16.2 s Debug (cost = borrow tracking per position);
  80 uses refused in 0.01 s (was accepted after ~32 s). Superseded by the value charge below: `discard x` now
  spends x's positions again, so 40 uses are refused (10 uses: 4.2 s Debug / 0.4 s Release, accepted).
- Verifier finding: values whose type is never spelled (inferred `let`, call results, moves, match / if-let
  bindings) were never charged, yet borrow tracking walks every position of each value: 600 `let aI = a(I-1);` of
  `L16` accepted after 36.8 s Debug (spelled `let aI: L16` refused). Now every checked expression charges its
  type's structural + nominal result positions (`charge_value_results`, `checker.cpp`, after
  `expression_value`), and so do match / if-let bindings. Probes (Debug, 80 values each, old binary all
  accept): inferred lets ~5 s, call temporaries 50 s, match bindings 133 s, if-let bindings 119 s -> all E0002
  in <= 0.07 s. Charged positions per program <= max(2^22, source bytes): one walk of every value is linear in
  source only while no value stays live across control flow (see open item below). A spelled value spends its positions more than once (its type use, then each expression or binding
  that carries it). Worst accepted at the 2^22 floor (1-2 KB programs): 60 `discard mk();` call temporaries
  22.4 s Debug / 1.8 s Release, 20 `match mk() { .v{p} => ... }` 19.7 s Debug / 1.7 s Release (30 refused);
  ~5-7.5 us per position in Debug. Loop fixpoint rounds re-walk a body (rounds bounded by facts, no iteration
  cap): `let a = mk(); let b = a;` of `L16` inside 1 / 2 / 3 nested `while` loops 0.84 / 0.84 / 0.85 s Debug.
- Open (pre-existing at 3175187, deferred to P1d): cost = control-flow statements x positions of values live
  across them, and only positions are charged. `fn g(x: L16, c: bool)` + N empty `if (c) { }`: N = 20 / 40 / 80
  -> 5.5 / 10.6 / 21.0 s Debug (~0.26 s per `if`); N empty `while (c) { }`: 20 / 40 -> 15.8 / 31.1 s, 300 > 138 s
  (1.1 KB source at N = 40). Suspect state merge at joins (`unite`, `src/borrowing.cpp`); fix = charge joins /
  loop rounds by live positions, or make the merge cost proportional to changed facts.
- Bounded since 0.3.14 (borrow stopgap S2, `borrow-stopgap.md`): every case above stops with E0002 after
  max(5.2e6, 9 x body bytes) work units (~0.5 s Release, 1.5-7 s Debug); `--borrow-work-scale 0` lifts it (the
  260-link `loop-rounds` chain and `test_nested_loop_verdicts` run that way). Real fix: R4 CFG worklist.
- Deep alias uses: storage facts (layout, element result / cleanup / copy traits, validation) memoized per
  distinct type; 100 uses of a 4000-deep `A[1]` alias 33 s -> 0.5 s Debug.

`crux fmt` project-scale input (`src/format_main.cpp`, `project::package_sources` / `directory_sources`):
- No operand -> discover the manifest upward from cwd; format the package's `source_root`, `tests/`, `examples/`
  and entry. Outside a package -> FMT0001.
- `DIR` -> every `.cx` under it. `@LIST` -> one path per line, relative to cwd (UTF-8 BOM, CR, blank lines
  ignored), size-bounded by the metadata limit; unreadable list -> FMT0002; a line with NUL or invalid UTF-8 ->
  FMT0001 `@LIST:LINE` (a NUL used to cut the path silently).
- Walks skip hidden dirs, `third_party`, `vendor`, `build{,-release,-linux,-linux-release}`, nested packages (package walk only), links
  and special files. A file named twice explicitly -> error; a file reached again via a directory -> deduped.

Measured after the review fixes (100k gen project, seed 1, Release, Win, `cruxc check` with the captured source
plan, base = main 10c5e2f, 20 paired interleaved rounds under `scripts/host_lease.py`, medians): wall 669.3 ->
651.0 ms (paired 0.974), child CPU 656.2 -> 640.6 ms (paired 0.965). Phases: load_modules 282.3 -> 292.5 (+3.6%;
suspected `TypeName` interning per parsed type, not profiled), resolve_and_typecheck 137.5 -> 132.9,
reference_loans 150.2 -> 132.7 (-12%). Net frontend -3.5% CPU, inside the 3% gate. Primitive names share one
static allocation (`TypeName::builtin_text`). Result positions through structs (review item 4): `L16` (65536
positions per use) x 40 uses is accepted in 1.6 s Release / 17 s Debug; 80 uses exceed the 2^22-position floor
of the budget -> E0002 at once (main refused every use via the removed 4096-projection prototype cap). Since the
value charge (verifier finding above) 40 such uses are refused too.

Cost tests assert child CPU time (`invoke` records `last_cpu`), not wall: the conformance ctest failed once under
`ctest -j 8` on the shared host at the commit that cut the refused-alias wall bound to 5 s (failing subtest not
captured, not reproduced in 2 reruns); suspected cause: the refused absurd alias chain alone costs 4.2-4.5 s CPU
in Debug, so a 5 s wall bound measures host load. Native-build wall bounds (8 s constant array, 5 s 1 MiB array)
remain wall-clock (their CPU is in clang / linker grandchildren). Thin margins use
a scaling ratio instead (absurd chain 4x length <= 8x CPU; deep alias D=4000 x U=3000 uses <= 3x (D alone + U
alone) + 1 s). The 20 s invoke timeout is the hang guard.

Step 4 (`struct_step` sanity): `scripts/benchmark_runtime.py` `call_site_evidence` + `callgrind_counts`; ctest
`runtime-struct-step` (fast, ~1 s). Results + reading: `PERFORMANCE.md` "`struct_step` sanity"; call D14.
- Proof of 1e8 calls = static + oracle: `kernel` has no shift, `step` = one straight-line round (3 shifts), one
  `step` call inside `kernel`'s loop, and the output oracle needs 1e8 rounds. Runs on every variant, C included.
- Callee lookup: objdump now runs with `-r`. COFF calls resolve by relocation; ELF in-section calls have no
  relocation, so they resolve by the exact `<symbol>` target. ELF `.text.step-0x4` section relocations are stripped.
- Instructions/iteration: `perf` is impossible here (WSL2 has no `cpu` PMU device; `perf_event_paranoid` irrelevant).
  Used callgrind instead (valgrind 3.22 extracted from the .deb without root, `VALGRIND_LIB` set):
  exact `calls=`, Ir. Static hot-path count == callgrind Ir on all 7 Linux variants -> Windows static count trusted.
- `QueryProcessCycleTime` ticks at TSC rate (~2.7 GHz effective here), not core clock -> named
  `tsc_cycles_per_iteration`. `GetProcessTimes` CPU is 15.6 ms granular.
- First `c_nohole` try (explicit `pad` field) gave byte-identical code: SROA still splits `x` from a 28-byte
  tail. Replaced by `c_x64` (`x` widened).

Step 5 (direct link + embedded runtime): `runtime/panic.c`, `scripts/embed_runtime.cmake`,
`scripts/link_command.cmake`, `src/runtime_embed.{hpp,cpp}`; ctest `runtime-embed` replaces `runtime-cache`.
- Axes = host triple only (`native_target_available` = host x86_64 win/linux) x O0/O2 x trace = 4 objects
  (3-7 KB each on Windows). The 5 non-host profiles stay check-only; `build` for them still stops at E0901. A
  native target with no embedded runtime -> E9000 "rebuild the compiler on that host".
- Link capture: configure runs `clang -### -target <triple> <flags> crux-link-input.o -o crux-link-output[.exe]`,
  parses the one link line into argv (tokens quoted `"..."`, `\"` / `\\` unescaped), argv[0] = linker. cruxc
  swaps the input placeholder for `object + panic.o` and the output placeholder (whole token or `-out:` suffix).
  Windows: `LIB` set to the host lib dirs during capture + `-L` each -> no relative `-libpath:lib\amd64` from the
  driver; any relative libpath is dropped anyway. Cruxc started outside vcvars links the same. Linux: the
  configured LLD (`--ld-path`) flows into the captured argv. Linker path + mtime join the toolchain key.
- Runtime bytes: written into the per-build staging dir on each miss, linked, then published as
  `cache/<slot>/panic.o` (unrecorded, outside the artifact list). `scripts/benchmark.py` link-only reuses it
  and times the captured lld argv from the build's `generated/config.hpp` (= cruxc's link); `--legacy-link` =
  clang driver control. No shared runtime slot, lock or header records; old `runtime/` slots ignored. `runtime_cache.cpp` 4096-path bound
  retired with it. Runtime fingerprint (<= 7 KB/build) not in `bytes_hashed` (like the old runtime record).
- Measured (Release, paired interleaved, 9 pairs + warm-up, fresh cache root, host lease; base = main 5a3924e):
  Win `link` median 78.8 -> 38.9 ms tiny, 79.2 -> 39.0 `lowering_mix` 64 KiB (paired delta -41.5 / -37.9);
  cold wall tiny 181 -> 85 ms (runtime compile gone). Linux (WSL2, ld.lld) 19.5 -> 11.5 / 22.5 -> 14.1 ms (-8.2 /
  -8.7): driver spawn removed. Counters: `cold.processes_spawned` 3 -> 2 both platforms; no other drift.
- One commit for embed + link (deviation from 2): both rewrite the same `main.cpp` build block.
- Review fixes: E9002 names the configure-time link capture (SDK / toolchain update -> reconfigure);
  `LINK` / `_LINK_` (read by lld-link) join the environment key; capture unescapes every `\x` (clang `-###`
  also escapes `$`); `panic.c` carries a `crux_runtime_variant` marker (opt from `__OPTIMIZE__`, trace) that
  `runtime-embed` checks per slot (fails on a swapped O0/O2 map), GC'd from linked programs; runtime bytes
  fingerprinted / written as a view (`fingerprint`, `write_file` take `std::string_view`).

Step 6 (O0 IR shape): `src/lowering/{builder,abi,expressions,statements}.cpp`, `src/target.cpp` (datalayout per
profile, from clang `-emit-llvm`), `IrTypes::{alloc_size,alignment,leaves}`, `FunctionBuilder::{at,store_leaves,
load_leaves,extract}`.
- Probe facts (LLVM 23, x86-64, `-Rpass-missed=isel`): FastISel misses `insertvalue`, FCA load / store, FCA `ret`
  and `switch` (terminator miss -> whole block to DAG, invisible to `-fast-isel-abort=1`), `icmp i128`, calls
  returning > 3 integer leaves (sret demotion), calls with an `i1` argument. `extractvalue` off a call result is
  fine; `memcpy` with either length form is fine. Win64 argument lowering never fast (abort >= 2 always fails).
- ISel ms (`-ftime-report` "X86 DAG->DAG Instruction Selection", `lowering_mix` 64 KiB, interleaved medians,
  cumulative): base 354 -> (c) literal sizes + datalayout 341 -> (a) leaf stores, no FCA load / store 294 ->
  (b) scalar leaf params 260 -> conversions range-checked in the source type (no `i128`) 257 -> (d) results > 3
  leaves sret 118 -> switches <= 4 cases as `icmp` + `br` chains 63. C twin 70 -> 0.9x (target <= 1.5x). clang
  wall 665 -> 349 ms (C twin 308). `-fast-isel-abort=1` clean from (b)+i128; remaining misses: call-level only
  (`pick(i1)` x1023) + 4 FCA `ret` of <= 3 leaves (block-level, not aborting).
- All four variants kept: none moved a kernel out of band (below). One ABI for O0 and O2. Register-level ABI
  unchanged for (b): a `{i64,i64}` FCA param and two `i64` params take the same registers; (d) only for > 3 leaves,
  which LLVM already demoted to a hidden sret. Size proof: `alloc_size` vs llc `.quad` of the old constant expr
  over 276 type / datalayout pairs, 0 mismatches; now a fast ctest `layout-vs-llvm` (`tests/layout_probe.cpp` +
  `tests/test_layout.py`): 6 datalayouts == clang `-emit-llvm`, 292 types' size / ABI align == LLVM under each.
- Gates re-baselined with reason: `tests/test_compiler.py` aggregate IR gate (extractvalue only off a call
  result; `%argN.J` signatures), `tests/ir_builder.cpp` (literal sizes, switch chain + > 4-case switch),
  `lowering-escapes` abi.cpp value 1 -> 2 (the `%argN.J` leaf spill), perf-gate Windows `ir_instructions` 95113 ->
  101920, `bytes_hashed` 4759848 -> 5127084 (more, but selectable instructions).
- `ir_snapshot` re-frozen (Windows, same frozen corpus as base): 4038 builds, 2362 with IR, all 2362 differ from
  base (every module gains the datalayout line + literal sizes; intended). `verify` (WSL llvm-as 23): 0 rejected.
- Kernels (Release, O2, 6 paired interleaved rounds base / A-A / new, 3 samples each, host lease), new / base
  median: struct_step 0.979, result_try 1.050, optional 0.982, enum_match 0.988, array_param 0.963 (A-A 0.96-1.00;
  per-round spread +-20%). Machine code: result_try / optional / enum_match / array_param byte-identical
  disassembly; struct_step = 10 lines of scheduling reorder -> all in band (result_try +5% = noise).
- `object_generation` O0 (`lowering_mix`, 10 paired interleaved rounds base / A-A / new, host lease): 586.6 ->
  295.5 ms = 0.504x (A-A 0.999x; doc baseline 565 -> 0.52x). Target <= 0.50 missed by 0.4 pt -> D16. `llvm_ir`
  56.2 -> 68.2 ms (+21%, +7% instructions, leaf traffic); stage sum 739 -> 463 ms (0.63x).
- History reshaped after review: each variant commit carries its own gate change, so every commit passes fast
  ctest. Review guards: IR gate call exemption reset per function; > 3-leaf Direct cases (`AGGREGATE_LEAVES`:
  i64x4, i32x4, nested, `Result<Pair,i32>`, deferred owned sret / Direct results); conversion range edges in
  `test_runtime_checks`; `layout-vs-llvm`; `phi()` rejects an edge from a compare-chain switch block.
- Follow-ups: `i1` call args -> pass `i8` (1023 call misses in `lowering_mix`; done in step 6b); <= 3-leaf FCA `ret` ->
  store leaves to `%retslot`, `ret` via one exit block; views `{ptr,i64}` still built with `insertvalue`;
  `Backend::direct_result_leaves = 3` is the x86-64 integer case only (AArch64 returns up to 8 leaves in x0-x7,
  float leaves in XMM / v registers) -> make it per target before arm64 codegen.

Step 6b (bool call ABI): `src/lowering/abi.cpp` (`signature`, `begin_function`, `operands`, `widen_bool`),
`statements.cpp` (deferred calls), `Callee::{param_attributes,result_attribute}` printed by `define` and `call`.
- C reference (clang 23 `-O0 -emit-llvm`, `bool pick(bool, long)`): `zeroext i1 @pick(i1 noundef zeroext ...)` on
  both `x86_64-pc-windows-msvc` and `x86_64-unknown-linux-gnu`; a `struct {bool; long}` passes `{i8, i64}` on Linux
  (`i64` coerced on Win). Probe (LLVM 23, `-Rpass-missed=isel`, both triples): `i1` call args miss with or without
  `zeroext`; `i8 zeroext` call args fast; plain `ret i1` = terminator miss, `ret zeroext i1` fast; any `i8` / `i1`
  formal = "didn't lower all arguments" on SysV (only `i32` / `i64` formals are fast; Win64 never) -> neutral.
- Chosen: bool param (scalar or `i1` leaf of a Direct value) = `i8 zeroext` (call: `zext`, constants folded to
  `i8 0` / `1`; callee: `trunc` before the slot store); bool result = `zeroext i1`. Register contract = C `bool`
  (0/1 in the low byte, caller zero-extends); a callee reads only the low byte -> also MSVC-safe for a future
  `extern "C"`. One ABI for O0 and O2. Aggregate FCA results with bool leaves unchanged (`{i1, ...}`; Crux structs
  are not C-layout yet).
- `lowering_mix` 64 KiB (Release `cruxc`, base / main / new): FastISel call misses 0 / 1023 / 0 (base: 3072 instr +
  3075 terminator misses, abort=1 fails); `-fast-isel-abort=1` clean on main + new; remaining misses = 4 FCA `ret`
  (block-level) + per-function argument lowering. ISel ms (7 interleaved, `-ftime-report`) 349 / 64.1 / 48.8. IR
  lines +0.7% (one `zext` per non-constant bool arg).
- `object_generation` O0 (10 paired interleaved rounds base / main A / main B / new, 3 samples each, host lease):
  580.0 / 301.4 / 297.4 / 279.6 ms; new / base 0.478x, main / base 0.514x, new / main 0.929x, A-A 0.985x -> D16 met.
  `llvm_ir` 69.1 -> 69.7 ms.
- Kernels (Release, O2, `benchmark_runtime.py` per kernel, main vs new): `crux_checked` disassembly of all 5
  (struct_step, result_try, optional, enum_match, array_param) instruction-identical in order (objdump, no raw bytes) -> in band by construction; the
  paired timing rounds were stopped after round 0 as redundant (bool args inline away at O2).
- Gates: aggregate IR gate `res` signature `i1 %arg1` -> `i8 zeroext %arg1` (intended); new `test_bool_call_abi`
  (scalar, Direct leaf, > 3-leaf sret, optional, 6 bool args, deferred call; both modes; signature shape, no `i1`
  in user call / define params, constants folded, zero FastISel call misses) fails on main (IR shape). perf-gate
  counters unchanged (corpus passes no bool). `ir_snapshot` re-frozen
  (Windows, step 6's frozen corpus, main vs new): 2362 IR files, 2172 byte-identical, 190 differ (sampled diff kinds: only modules
  with a bool param / result (`i8 zeroext` + `zext` / `trunc`, `zeroext i1`; no `i1` param left); `verify` (WSL llvm-as 23): 0 rejected.
  Full Win Debug ctest 30/30; Linux Debug (WSL native fs) 29/29 after re-running `test_type_aliases` alone (its
  compile-time scaling ratio failed once while the Windows suite + snapshot loaded the host).
- <= 3-leaf FCA `ret` follow-up skipped: 4 blocks in `lowering_mix`, cannot move `object_generation`.

Step 7 (`llvm_ir` profile): `src/source.cpp` (`Type::bits`), `src/lowering/types.cpp` (`ir_type`),
`expressions.cpp` + `module.cpp` + `backend.hpp` (`Backend::memory` -> `memory_names`), `builder.cpp` / `.hpp`
(`IrTypes::integer` cache, `call` / `expect` check text).
- Tooling: no admin -> no WPR; WSL has no `perf`. Callgrind from `apt-get download valgrind` + `dpkg -x` (no root,
  `VALGRIND_LIB` set), Linux Release + `-g -fno-omit-frame-pointer` on WSL native fs,
  `--toggle-collect='crux::llvm_ir*' --dump-line=yes`, children traced, clang skipped. Self cost bucketed by the
  file an inlined line comes from (string headers = text). Windows split: temporary `steady_clock` timers in the
  `llvm_ir` lambda (removed).
- Profile, 100k (base 4.10 G instr in `crux::llvm_ir`): text building ~67% (string / ostream 44, memcpy 10, malloc /
  free 16 minus non-text share); non-text ~28%: type queries 10% inclusive (`Type::bits` = up to 14 strlen +
  compare; called twice per scalar by `ir_type`), `Backend::memory` 6% + 4% memcmp (two ordered-map walks per
  expression), `IrTypes::integer` 4% ("iN" built + hashed per scalar), eager check text in `call` ("call @f
  argument N" per argument, `expect` op `std::string`), lowering logic 9%.
- Fixes (instr, 100k): bits by length + fixed views, floats first + bits once -> 3.25 G; + check text only on
  failure + `expect(const char*)` + `integer` array cache (<= 128) -> 2.96 G = 0.72x.
- After: ~80% of the stage's instructions are text building (string / ostream 47, memcpy 13, malloc / free 18);
  non-text ~20% (lowering logic 11, type queries 2, rest <= 1 each). Printing share (Linux, upper bound for steps
  8-10's gain): ~80% of today's `llvm_ir`, ~58% of base. Windows inside-`lower` attribution not measured;
  instructions fell 28% but Windows `lower` only ~20% -> Windows text share likely higher (MSVC streams).
- Windows split (Release, 6 interleaved rounds, lease), 100k: `lower` 455 -> 358 ms, `count_ir` 7-10, `write_file`
  ~21 (48.9 MB IR); 10k: 42.5 -> 34.9, 0.8, 2.2. `write_file` + `count_ir` leave with steps 11 + 15.
- `llvm_ir` stage A/B (Windows Release, base = b6f81f4 build, paired interleaved base / A-A / new, cold, lease;
  `benchmarks/performance/2026-11-18/windows-llvm-ir-p7.json`): 10k 44.4 -> 37.1 ms, paired median 0.825x (A-A
  1.03); 100k run 1 513 -> 460 ms, paired 0.835x (A-A 1.02), run 2 609 -> 559 ms, paired 0.806x (A-A 1.01;
  host contended, raw medians 0.895 / 0.918). Target <= 0.70 missed -> D18.
- Gates: `ir_snapshot` (Windows, step 6's frozen corpus, base vs new): 2362 IR files, 2362 byte-identical. perf-gate
  counters match (no re-record). Linux Debug not run: no platform-specific code.

Steps 8-11 (P1b) + 12-16 (P1c): per-step notes in `docs/archive/fast-builds-p1b-plan.md` / `docs/archive/fast-builds-p1c-plan.md`
Implementation notes. P1c phase end (0.3.13): differential fuzz `scripts/incremental_fuzz.py` (ctest
`incremental-fuzz-smoke`), G9 results `PERFORMANCE.md` "P1c phase end".
