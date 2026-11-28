# Fast builds I (P1) + P2 plan

Condensed at D4 (docs-consolidation.md): P1a-P1c (steps 1-16) are done (0.3.11-0.3.13). Full original text
(measured baseline, file map, P1 steps, verification, risks, bump plan, per-step implementation notes):
`docs/archive/design/fast-builds.md`. Live here: budgets, the P2 plan (steps 17-22), security points, Calls.

## Problem
Today the whole program is one LLVM module. The pipeline: frontend -> `llvm_ir()` text (`module.cpp:89-138`) -> clang
process `-x ir -c` (`main.cpp:656-660`) -> clang driver process -> lld (`main.cpp:706-727`). The cache key holds every
source byte (`modules.cpp:377-385`, `main.cpp:530-533`), so any edit = full rebuild. No-op still runs the whole
frontend + hashes all artifacts (`main.cpp:625-638`). All functions are `internal` (`abi.cpp:60`). Counters are
program-wide (`ir.cpp:27` slots, `ir.cpp:54` `@.msgN`, `builder.cpp:367` labels, `module.cpp:91` `@.source.<index>`).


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

| Scenario | 10k O0 | 100k O0 | 1M O0 | 10k O2 | 100k O2 | 1M O2 | 100k O1 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| no-op | 20 | 40 | 250 | 20 | 40 | 250 | 40 |
| one-body | 100 | 150 | 500 | 300 | 400 (was 600) | 600 (was 2000) p | 400 |
| public | 150 | 400 | 2000 | 400 (was 600) | 500 (was 2500) | 2500 (was 15000) p | 500 |
| cold | 300 | 1000 | 5000 | 700 (was 1000) | 5000 (was 6000) | 40000 (was 60000) p | 5000 |
| link-only | 30 | 60 | 300 | 30 | 60 | 300 | 60 |

100k O1 (P2 a6, D-P2.36: `--opt-level=1`, fast-dev) = the 100k O2 cells: O1 never may cost more than
O2. The clang++ -O1 twin is no tighter (LLVM O1 cliff: cold 41 s, one-body 1.5 s; fast-builds-p2.md Notes
`### a6`). First data (contended): one-body 461, public 559, cold 1987, no-op 96, link-only 434 ms.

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


### Done in P1 (full text in the archive copy)
- O0 IR shape (FastISel-friendly IR, step 6), in-process LLVM C API codegen (P1b, steps 7-11;
  `fast-builds-p1b-capi-audit.md`), codegen units + parallel codegen + per-CGU cache keyed BLAKE3 (P1c, steps
  12-16; `docs/archive/fast-builds-p1c-plan.md`).

### Runtime + link
- Runtime `panic.c` precompiled at `cruxc` build time per target x opt x trace and embedded. Removes the clang + SDK
  header need at run time and the 44 ms miss (`main.cpp:570-623`).
- Link: direct `lld-link` / `ld.lld` with an explicit lib list captured at configure time (from `clang -###`):
  -35 ms measured.
- In-process lld (C++ `lld::lldMain`, `lld/Common/Driver.h:44`, `canRunAgain`) saves ~10 ms spawn = 7% of the 100k
  one-body budget. Adopted at step 21 when the measured saving >= 5% of that budget. Needs lld libs built from the
  pinned checkout behind a C shim `crux_lld_link()`.
- Static CRT stays (dynamic saves ~10 ms but needs the VC redist).


### Frontend scale
- Throughput: profile lexer / parser / checker on 100k; target >= 20 MB/s/thread.
- Parallel: parse per file. Signatures by DAG layer. Bodies + `BorrowChecker` per fn (`borrowing.cpp:1866-1871`)
  with per-task diagnostics merged in source order. The `replaces_parameters` fixpoint (`:1881+`) stays serial.
- Clean-module body skip (key unchanged + previously clean -> skip body check / borrow / lowering; facts from a
  summary file): only if budgets are missed after the steps above (call 6).

### O2
Single CGU vs per-module CGUs vs per-module + ThinLTO (`LTO.dll` exports 24 `thinlto_*` C fns). Pick by
build-time budgets + runtime kernels + generated-program runtime.

## Steps

Steps 1-16 (P1a measure + cheap wins, P1b in-process LLVM, P1c parallel + incremental codegen) done: see the archive
copy and `ROADMAP.md` P1. Reorder (user 2026-11-18): steps 17-22 run as P2 (after generics); step 1c borrow scaling
moved to R4's CFG worklist rewrite.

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


## Implementation notes (P1, condensed)

Per-step notes for steps 1-16 (generator, twins, counters + gate, direct link, O0 IR shape, sinks, CGUs, cache):
archive copy. Kept here: the rules code comments cite.

Step 1b (program-size limits): rule = no arbitrary caps on a source tree (trusted input; OOM / Ctrl-C acceptable).
Keep only representation limits (checked, diagnosed), recursion-depth guards (crash protection) and bounds on
external metadata.
(limit table: archive copy).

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


Borrow-checker scaling after the removals (Release unless noted, Win):
- lets 8000: 2.0 s -> 0.15 s Debug (linear). `ifs` 8000: linear. 4097 reference params: 0.35 s (4000).
- nested loops: was exponential (16 levels 14.8 s Debug; base refused via the steps cap) -> 64 levels 0.8 s Debug.
- Open (pre-existing, not caps): n simultaneously live borrows quadratic (4000 = 1.45 s); sequential loops
  quadratic via `State` copy / unite / close O(locals) per loop (4000 = 15 s; base 1000 = 1.1 s); `nloops2` (loops
  nested with locals per level) ~d^4 (64 levels 48 s Debug). Fix = persistent / shared borrow state -> roadmap.
  Done R4a+ (`borrow-sparse.md`, 2026-11-21): the sparse engine makes every D106 shape linear in units (sequential
  loops, nloops2 / nloops3, chain n log n pools); only live borrowers (n^2 by definition) and defers x joins stay
  superlinear, bounded by the S2 budget (D445 k = 32, D449 8e6 ceiling).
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
