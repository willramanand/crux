# Fast builds II (P2): compile speed before Vortex

Status: plan, a0 next. Parent `fast-builds.md` (budgets, P1 notes, Calls 1-18) stays; its steps 17-22 move here.
Anchors = tip a171b9c3. Decisions D-P2.n. Scratch `C:\repos\tmp\p2\`.

## Problem

1M gen (36.5 MB, 2000 modules), Win i9-13900K, 0.3.13, 11-19 (`windows-builds-p1c-1m.json`), wall / CPU:

| Scenario | Crux | C++ twin | Target |
| --- | ---: | ---: | --- |
| O0 cold | 9.0 s / 44 s | 33 s / 954 s | met |
| O0 one-body | 6.7 s / 7.3 s | 0.57 s | < 1 s (budget 500 ms = stretch) |
| O0 public | 7.8 s / 23.5 s | 2.1 s | < 2 s |
| O0 link-only | 7.2 s / 10.0 s | 0.35 s | budget 300 ms |
| O2 cold / one-body | 301 s / 295 s | 40 s | ~ C++ twin, incremental |

Creep (unprofiled): 100k O0 one-body 761 ms (11-19) -> 1081 (11-23) -> 1150 (11-26) -> 1389 (11-26b phase records);
1M one-body CPU 7.3 -> 30.9 s (11-25 `windows-builds-hx1x-cpu.json`, 1 sample, maybe contended); 100k O2
one-body 17.5 -> 32.5 s. 1.8x at 100k vs 4.2x at 1M -> superlinear item landed. Sign-off kept: 100k one-body
<= 150 ms. New: Vortex-size gate (~750k, ~350k `test` lines, generics-heavy).

Where the ~7 s floor goes (code + data, pre-profile):
- One-body CPU ~= wall -> serial path; 1 of ~2000 CGUs rebuilt -> codegen pool idle.
- Link-only (0 CGUs built) 7.2 s ~= one-body -> floor = frontend + hashing + link, not codegen.
- Cold - one-body = 2.3 s wall / 37 s CPU = parallel codegen of all CGUs.
- Linux 100k one-body split (`PERFORMANCE.md:80`): frontend 418-428 ms = 85% (load_modules ~215, typecheck ~111,
  borrow ~94), codegen + cache 34, link 36-38. x10 -> 1M ~4.8 s vs 6.2 s measured -> ~1.4 s superlinear / untimed.
- Frontend 100% serial, re-run every build: one thread (`src/stack.cpp`), `load_program` (`src/modules.cpp:890`),
  `check` -> `run_phases` (`src/checker.cpp:22458`, `:22404`), `check_borrows` (`src/borrowing.cpp:8165`).
  Tests = plain fns (`src/parser.cpp:3131`) -> checked in every dev build.
- Public +16 s CPU over one-body -> ~40% CGUs rebuilt (est.) for a hub imported by ~5%: deep interface hash = own
  interface + each import's deep hash (`src/checker.cpp:23059-23070`), unit key embeds it
  (`src/build_cache.cpp:269-276`) -> transitive cascade, no early cutoff.
- Untimed: driver plan + noop miss + cruxc spawn (`src/project_main.cpp:1362-1400`), `partition`
  (`src/main.cpp:1388`), memos + LLVM init (`:1590-1592`), runtime staging (`:1809`, `:1826`), exe record hash
  (`:1955`), publish (`:1997-2032`). Serial MAC re-hash of every reused object (`:1467` -> `build_cache.cpp:733`,
  ~100 MB at 1M est.). Dev link `/OPT:REF /OPT:ICF` / `--icf=safe` (`scripts/link_command.cmake:26`, `:43`);
  C++ twin links plain `-fuse-ld=lld`.

Own O0 backend verdict: one-body codegen = 1 CGU (~18 KB x ~0.7 s/MB ~= 13 ms) = 1-2% of 1 s; cold codegen 2.3 s
wall -> not needed for < 1 s / < 2 s. Needed: frontend skip, early cutoff, link. -> P2c conditional (D-P2.4).

## Measure + perf-gate method

- Exists: `--timings` (`src/noop.hpp:42`), `benchmark_builds.py` (twins, paired A/B, `--clock cpu`, `--wait-idle`,
  `--lease`), `perf_gate.py` (exact counters + CPU <= 1.10), `phase_bench.py`, `bench_baselines.py` (old release
  binaries -> bisect), `incremental_fuzz.py`. Missing: sampling hook, untimed stages above.
- Profiles: WPR/WPA (Win) + `perf record -g` (Linux ext4, never /mnt/c), RelWithDebInfo cruxc.
- Regression verdict: paired interleaved A/B vs baseline binary, CPU (`--clock cpu --max-cpu-ratio 1.10`, floor
  5 ms), A-A first per session. Keep perf change only at <= 0.98x paired (CPU; wall for parallel work); non-perf
  (timers) <= 1.02x.
- Budgets / twin ratios: wall, quiet host only: `--wait-idle --lease` (Vortex agent may share host; Windows CPU via
  `windows_load`, never WSL loadavg); contended samples re-run (`--update`); 5 samples (1M: 3), medians.
- Every new regression guard shown failing on old binary.

## Approach

1. Measure first (a0): stage split + profiles, tip vs 0.3.13 -> Notes before any change.
2. Stop creep (a2): bisect releases at 1M, fix, pin scaling.
3. O2 (user FIRST): per-module CGUs + ThinLTO (`LTO.dll` `thinlto_*`), per-CGU O2 cache + ThinLTO cache keyed
   (unit key, import-list hash); strategy by data (old step 20 rules).
4. O0 floor: cheap residuals -> frontend throughput + parallel (old 17-18) -> persisted module summaries (checked
   interface, resolved symbols, layouts, template + inline bodies, instance requests): unit key hit -> no parse /
   check / borrow / lower (old 19, evidenced) -> early cutoff (keys on direct imports' interface hashes) -> link.
   1M one-body sketch (ms): driver + miss 100, 1999 summaries 150, check 1 module 50, keys 50, codegen 50,
   link 400, record + publish 50 = ~850. Link = biggest residual -> b6 decision mandatory.
5. Vortex shape (a1) early = the generic-heavy code every later step measures on.

## Steps

One session each (slices allowed, gate per slice); A/B per method above.

P2a (measure, creep, O2):
- a0 [O] Timers + profile: stages `driver`, `partition`, `lowering_setup`, `runtime_stage`, `exe_record`,
  `publish`, checker sub-phases, loader read / lex / parse, `untimed_ms`; counters `modules_checked`,
  `object_bytes_rehashed`, `link_input_bytes`. Profiles 1M O0 one-body / public / link-only / cold + 100k O2
  cold, tip + 0.3.13. Gate: `untimed_ms` <= 5% wall (1M one-body); timings JSON test; `expected.json` re-pinned;
  timers <= 1.02x CPU paired 100k. Output: "where the floor goes" table.
- a1 [O] Vortex shape `gen_project.py --shape vortex`: ~400k main + ~350k `test` blocks, ~1500 modules / 12
  packages; generic structs / enums / interfaces, bounded generic fns at 3-6 type args cross-module, std
  collections, closures, iterators. C++ twin (templates + concepts, per-module `_test.cpp` -> `app_tests`, plain
  runner) + Rust twin (reference only). Bench: `--shape`, `--command test`, scenario `test-body`, one
  `--debug=full` row. Gate: twin exits = evaluator; new digests pinned, old unchanged (`tests/test_gen_project.py`);
  one quiet Win T1 run committed.
- a2 [O] Creep bisect + fix: 1M one-body CPU per release 0.3.13..tip, diff a0 profiles. Gate: new slow-label
  `test_frontend_scaling` (100k -> 1M one-body CPU <= 11x) fails on tip binary, passes after.
- a3 [O] O2 A/B whole / per-module / per-module + ThinLTO (`src/codegen/cgu.cpp:13`, `:36`). Gate: 100k O2 cold
  <= 1.0x C++ twin Win + Linux; 5 kernels in band; generated-program runtime <= 1.05x whole-program; O2 fuzz green.
- a4 [O] O2 incremental: per-CGU O2 + ThinLTO incremental cache. Gate: 100k O2 one-body - O0 one-body <= C++ O2
  one-body (public same); `cgus_built` exact; `incremental_fuzz.py` at O2; cache security tests. Done (D-P2.31,
  Notes `### a4`): exact + fuzz + security met; time gate missed (720 vs 392 ms) = frontend -> a4b.
- a4b [O] Summaries at --release (D-P2.24 lift): skipped units keep parsing / checking copyable bodies (<= 1 KB or
  `inline`) for O2 copies. Gate: a4's time gate; O2 fuzz summaries on vs off differ in path, 0 failed. Done
  (D-P2.32, Notes `### a4b`): keeps exactly the bodies last build copied + per-unit copy deps; O2-O0 one-body
  122 ms (public 202), fuzz 240 seq green, kernels unchanged.
- a5 [O] Linux ~2x Win at O2 (1M 565 vs 302 s): perf vs WPA, same commit. Gate: named cause with data; ours ->
  Linux / Win <= 1.25x, else recorded. Done (D-P2.33, D-P2.34, Notes `### a5`): old 2x = whole-program CGU (gone
  with a3); today 1M O2 1.24x wall, -j1 0.77x; ours = glibc mmap_lock storm (fixed, 0.87x), rest = WSL2 VM
  all-core throughput (recorded); Windows EcoQoS E-core-only state found + opted out.
- a6 [O] Fast-dev O1 profile (old 20b). Gate: 100k one-body 1-2 s; kernels <= 2x O2; budgets row. Done
  (D-P2.35..D-P2.38, Notes `### a6`): `--opt-level=0|1|2` + `[profile.*] opt-level`; O1 = `default<O1>` + CodeGen
  Less + unrolling; 100k one-body 0.46 s, kernels + map twin <= 1.08x O2 (map 1.21x worst row); cold only
  0.92-1.0x O2 (a3 made O2 cheap); LLVM O1 cliff found (unrolling off -> 22x codegen, clang -O1 too).
- a7 [~] Phase end: gates, security review (a4), budgets re-fit (tighten only), phase_bench, ask user re 1M O2.
  Non-timing part done (`p2-a7`, D-P2.39, D-P2.61..63, Notes `### a7`): review found 2 (O1 recipe into
  fingerprints, summary self dep), both fixed + tested; heavy gates on the tip found a3 ELF jump-table gc leak
  (fixed, D-P2.63). Owed: quiet rows + phase_bench +
  budgets re-fit + 1M O2 ask (commands in Notes `### a7`).

P2b (O0 floor, Vortex gate, sign-off):
- b1 [O] Cheap residuals, one A/B each: parallel object + source hashing (`src/main.cpp:1465` loop on pool),
  duplicate miss work crux -> cruxc, dev link w/o ICF (D-P2.5) + lld threads. Gate: kept change <= 0.98x on 1M
  link-only; release link-size ctest unchanged.
- b2 [O] Frontend throughput (old 17). Gate: >= 20 MB/s/thread on 100k; diagnostics JSON identical; fuzz replays.
- b3 [O] Parallel frontend (old 18): parse per file, signatures by DAG layer, bodies + borrow per fn. Gate:
  diagnostics identical + same order vs serial (corpus + fuzz seeds); TSan clean.
- b4 [O] Module summaries (`src/summary.{hpp,cpp}`). Gate: 1M one-body < 1 s; incremental fuzz summaries on vs
  clean: same diagnostics, exit, object bytes; forged / truncated / foreign summary refused (one test each).
- b5 [O] Early cutoff: interface-surface keys (`src/build_cache.cpp:225-281`). Gate: 1M public < 2 s; public
  `cgus_built` exact in `expected.json`; fuzz with body / public / layout / leaf ops.
- b6 [O] Link scaling + in-process lld (old 21). Gate: 1M link-only <= 300 ms, miss -> c2 trigger; adopted ->
  lld twice in one process (`canRunAgain`), exit + exe bytes = spawned.
- b7 [O] Generic instance cost on Vortex shape (`src/codegen/instances.cpp`): one owner CGU per identical instance,
  cache across modules. Gate: Vortex cold CPU + exe size paired; `instances` counter; runtime unchanged.
- b8 [O] Phase end + sign-off (old 22): 100k one-body <= 150 ms, 1M targets, Vortex every row <= C++ twin; security
  review (summaries, lld argv); `PERFORMANCE.md`, `TOOLCHAIN.md`; user checklist -> Vortex go input.

P2c (conditional: only on a b8 miss or trigger; else backlog):
- c1 [O] Own O0 backend. Trigger: codegen >= 25% of Vortex one-body wall, or Vortex debug-full cold > C++ twin.
  x86-64 first, per-CGU LLVM fallback (asm, atomics, SIMD, conventions), H1 debug info. Gate: A/B vs P2b; exits.
- c2 [O] Function-level incremental (per-fn objects, hot relink). Trigger: b6 miss.
- c3 [O] Resident build server reusing `AnalysisSession`. Trigger: 100k sign-off miss.
- c4 [O] Phase end.

## Calls (default taken; user may overrule)

- D-P2.1 Order: a0 + a2 before O2 (creep skews O2 rows), then user FIRST O2, then P2b. Alt: P2b first.
- D-P2.2 Old Call 6 (stateless frontend) superseded by b4: Amdahl on serial checker phases -> parallel alone est.
  1.5-2.5 s at 32 threads, misses 1 s. Alt: resident server only (c3).
- D-P2.3 Early cutoff: interface surface incl. layouts + generic / inline bodies; differential fuzz = proof.
  Alt: keep deep hash.
- D-P2.4 Own O0 backend -> P2c conditional (verdict above). Alt: build in P2b per old roadmap line.
- D-P2.5 Dev link drops `/OPT:ICF` (keeps REF) only at >= 5% of 1M link + size gate held; release unchanged.
- D-P2.6 Vortex gate: every row <= 1.0x C++ twin median wall + caps (one-body < 1 s, public < 2 s); Rust ungated.
  Alt: <= 0.5x.
- D-P2.7 Dev builds keep checking `test` bodies; b4 makes unchanged ones free. Alt: skip outside `crux test`.
- D-P2.8 Rows `--debug=none` (comparable with 11-19); Vortex adds one debug-full row (D506; H1 100k one-body +8%).
- D-P2.9 1M O2 rows off until a3 meets 100k; then ask user (memory `bench-1m-o0-only`).
- D-P2.10 Vortex twins = crux + C++ only (`scripts/gen_vortex.py`); Rust twin left out (brief: optional,
  reference only, ungated per D-P2.6) -> debt line. Alt: add `--shape vortex` Rust emit later.
- D-P2.11 Test scope = root package: `crux test` runs app tests only, so C++ `app_tests` links all module objects
  + app `_test.cpp` only (~5k of ~61k test blocks run; all ~350k test lines still parsed + checked, D-P2.7).
  Alt: every package's tests (needs `crux test --workspace`).
- D-P2.12 `test-body` scenario only under `--command test` (a build-only C++ run never compiles tests -> cache
  hit, false win). `--shape vortex` default size `vortex`, scenarios default all 6 under test, 5 under build.
- D-P2.13 `crux test` launches batch indices under 16 KiB argv (Windows 32 KiB cap): 5073 tests hit PKG0002
  before. Fix in a1 (`src/project_main.cpp` run_unit_tests), guard `test_unit_test_count_is_not_capped`.
- D-P2.14 a2 gate kept at <= 11x (not loosened) though the a2 fixes reach only ~16x: 0.3.13 already scaled
  13x, so the rest is structural. New step a2b (before b4 sizing): hashed program-wide maps (`structures`,
  `enumerations`, `functions`) or per-unit caches, operator `hint` memo, allocator A/B (mimalloc vs segment
  heap), `output_guard` per-unit cost; gate = `frontend-scaling` green. Alt: gate on typecheck ratio only.
- D-P2.20 (b5) Surface names units textually (module-name prefixes of interface text, superset = safe).
  Alt: typed walk of interface Types -> defining units (exact, more code). Lane 2 calls use D-P2.20+.
  b5 fix: `pub import` names `symbol.unit` directly (the identity line's empty loose-build package id hid the
  module), a run's first segment also maps through the unit's import aliases; canonical type names stay textual
  (`Type` has no unit id). Key `crux-iface-1` -> 2.
- D-P2.21 (b4) Summaries predict, then verify: a unit's summary is keyed (keyed BLAKE3) on compile context +
  `unit_input_digest` before its bodies run; after borrow + async every skipped unit's input is recomputed and must
  equal the recorded one, else `SummaryStale` -> one rerun without reading summaries. Alt: key on imports' summaries
  (needs b3's DAG order). Invariant (fix round 1): the prediction sees an import only through
  `interface_surface_hash`, so that surface must cover the importer's CHECK surface, not just the codegen
  surface: every callee flag a call check reads (`unsafe`, `never`, `target_features`, async / gen / const,
  `c_variadic`, abi) is on the `fn` line. A new flag the checker reads off a callee goes on that line too;
  the incremental fuzz `--flags` op toggles them and compares diagnostics against a clean build.
- D-P2.22 (b4) Skip only "plain" fns (no generics / owner generics, not const / async / gen / closure / instance,
  not a single-`return` body = inline_projection candidate); a plain check that bumps `body_effects` (instances,
  closures, dyn slots, async ops, registries) or a diagnostic taints the unit = never summarized. Alt: replay effects.
- D-P2.23 (b4) Summary payload = per plain fn the borrow `replaces_parameters` bits only (spans empty: only read for
  diagnostics, and a summarized unit had none). Alt: full borrow facts.
- D-P2.24 (b4) Summaries only for dev `build` / `run` / `test` without release, emit-obj / llvm, library, header,
  lint, doc, fuzzer, panic gate, borrow facts, fault injection; `CRUX_INTERNAL_SUMMARIES=off` = test hook.
  Alt: every command (check would need diagnostics replay).
- D-P2.25 (b4) b5 nits (interface_text source spellings, textual-prefix false match) left: summaries key on
  unit inputs, not the surface, so no typed surface fell out. Alt: typed walk now.
- D-P2.26 (b4 s2) Lazy bodies = plain free fns only (no method / destructor / conformance / receiver / generics /
  test / c-abi / builtin / main), body parse touched no parser side state (closures, hidden loops / destructures,
  embeds, condition blocks, range / text flags, resyncs, diagnostics) and no hidden-import words. Methods out:
  the checker's `replace_self_in_body` rewrites member bodies before any unit's check. Alt: lazy methods too.
- D-P2.27 (b4 s2) Lazy unit whose prediction misses (an import's surface changed) parses its bodies at
  `enter_unit` (no pass before a unit's bodies reads a plain free fn's body); parse refusal -> SummaryStale.
  Alt: SummaryStale on every miss (2x public-edit cost).
- D-P2.28 (b4 s2) Summary read moves before load (spans steer the lexer); bound = MAC'd size sidecar
  `<slot>/summaries.size`, file must be exactly that size. Alt: fixed representation bound (planted huge file
  read whole).
- D-P2.29 (b4 s2) Entry file (root unit) never lazy: main.cpp parses it before the loader. Alt: route the entry
  through the loader's skips.
- D-P2.30 (a3) O2 default = per-module CGUs (+ D36 buckets) with cross-unit body copies: a call into another
  unit lowers the callee as an `internal` copy in the caller's CGU when small (<= 1 KB source or `inline`, not
  `noinline`), plus every private fn that copy reaches (any size) -> private fns stay `internal` in their own
  CGU (kernels = whole-program machine code). Instances not placed -> own `linkonce_odr` copy. Key folded the import
  closure's source (`crux-cgu-8`; landed after b5's 7; a4 replaces the fold by D-P2.31). `CRUX_INTERNAL_O2_CGUS=whole` = A/B hook. ThinLTO rejected (C API writes no
  summaries; kernels worse); available_externally copies rejected (map 1.10-1.19x). Alt: whole + ThinLTO in a4.
- D-P2.31 (a4) O2 incremental = recorded copy keys, no ThinLTO cache: lowering records every other-unit fn a CGU
  referenced (`IrCounts::cross_unit_callees`); `<slot>/copies` (`crux-cgu-copies 1`, keyed MAC, bound max(16 MiB,
  64 KiB x CGUs)) keeps them per cgu_keys base key; key = `copy_key(base, callees, answers)`: copy -> copied
  unit's unit input (+ instance type-arg layouts), call -> callee unit's interface surface hash. No record ->
  rebuild. Copy reach = per unit (edit any body of a unit -> every CGU that copied anything from it rebuilds).
  Alt: per-function body hashes (exact, but private reach + spans; later if the 100k gate needs it).
- D-P2.32 (a4b) Summaries at --release (per-module O2 CGUs; `whole` stays off) keep exactly the bodies the last
  build copied: `summary_copies` (CGU callees x `copied_from`) -> those plain fns left out of the unit's summary
  record (checked + borrow-checked + parsed every build) + per-unit `dep` lines = predictions of the units its
  CGUs copied from; a summary is taken only if every dep unit took one too (a body edit in A rebuilds copier B,
  so B must not skip). Lowering meeting a skipped body (new copy) -> `SummaryStale` -> one rerun with summaries
  recorded, not read. Format `crux-summary-3` (dep lines ascending, <= unit limit, MAC'd). Context adds
  `release=<o2 mode>`. Alt: static rule (keep every <= 1 KB / `inline` body) = ~72% of 100k bodies kept, slower.
- D-P2.33 (a5) glibc builds of crux + cruxc set `M_TOP_PAD` = 64 MiB at start (`src/process_tuning.cpp`): thread
  arena heaps writable at once + untrimmed -> no mmap_lock storm in the codegen pool (1M O2 wall 0.87x, RSS +2 %).
  Value = one glibc heap (HEAP_MAX 64 MiB); 16 MiB keeps 88 % of the faults. Alt: vendored mimalloc (bigger, own
  audit), `GLIBC_TUNABLES` in the driver env (misses direct cruxc runs).
- D-P2.34 (a5) Windows crux + cruxc opt out of EcoQoS (`ProcessPowerThrottling`, execution speed off = high QoS):
  Windows put a build from a background terminal on the E-cores only (1M O2 38-41 s vs 19-21 s). Alt: leave the OS
  heuristic (battery-friendly for builds nobody waits on); a later `--background` flag could opt back in.
- D-P2.35 (a6) Optimization level = its own setting, orthogonal to the profile: `--opt-level=0|1|2` (cruxc + crux)
  and `[profile.dev|release] opt-level = 0..2` (flag > manifest > default dev 0 / release 2), cargo's spelling.
  `--release` keeps picking the profile (unsafe-checks default, source-plan chain, `@build::profile`); the level
  picks CGU strategy + copies, runtime variant, keys and recipe. O1 = "fast-dev": `opt-level = 1` under
  `[profile.dev]` gives checked dev builds at ~O2 speed. Keys: O0 / O2 spellings unchanged (caches survive), O1 =
  `-O1` (+ `[recipe]` under `CRUX_INTERNAL_O1_PIPELINE`, the A/B hook). Alt: a third `--fast-dev` profile (one
  more profile name for one knob; cargo users expect opt-level), O1 as the dev default (O0 cold 1.35 s vs O1 2.0 s
  at 100k and debuggability -> opt-in).
- D-P2.36 (a6) O1 recipe = `default<O1>` + CodeGenOpt::Less + PassBuilder LoopUnrolling on (vectorizers +
  interleave off). Unrolling off = LLVM cliff on our IR: 100k codegen 705 s summed vs 26 s (22x; clang++ -O1 on the
  C++ twin hits it too: 41 s cold vs -O2 5.3 s); with it on, kernels + map twin ~= O2. Rejected: CodeGen None
  (~O0 compile, array_param 2.5x / simd_dot 4.8x), light `inline + sroa + early-cse + simplifycfg + instcombine`
  (0.78x cold wall, 0.59x codegen CPU, enum_match 2.25x: branch not cmov + kept overflow check; map 3.1x).
- D-P2.37 (a6, a5 nit) `M_TOP_PAD` pins glibc's mmap threshold at 128 KiB (no_dyn_threshold): measured no cost
  (100k + 1M: faults / sys / wall same with `mmap_threshold` = 32 MiB, Notes `### a6`) -> no extra mallopt.
- D-P2.38 (a6, a5 nit) The lld child gets the same EcoQoS opt-out (`process(.., tool = true)`: spawn no-wait,
  `tune_child`, wait). Never the user's program (`crux run`). Cost: one syscall per link.
- D-P2.40 (b3) Loader = serial DFS walk (authoritative: order, notes, errors) + speculative prefetch waves on
  `run_pool` before it: guess each parsed module's import paths, fetch (status, canonical, entry identity, read,
  lex, parse) on workers, walk consumes results + memoized probes. Worker diagnostics renumbered on adoption
  (`adopt_failures`). Workers: `-j N` / `CRUX_FRONTEND_THREADS=N` (1 = serial, no prefetch). Alt: parallel walk
  with ordered merge (rewrites the import resolution; notes order harder).
- D-P2.41 (b3) Checker bodies stay serial: `bodies()` mutates program-global state (type parameters, nominal
  memos, current unit). Cold 1M check bodies ~4 s now the top serial stage -> P3 data-oriented checker. Alt:
  per-unit checker contexts now (deep restructure).
- D-P2.42 (b3) Borrow check per unit (not per fn) on `run_pool`: engine state thread_local, a body writes only
  its Function + unit diagnostics; replacement fixpoint serial after. Serial when log / facts sink / liveness
  report / forced engine / bound thread scopes (editor). Any escape (error-limit Stop, ICE) -> roll back + serial
  rerun. Alt: per fn (finer, but a unit's diagnostics then need a per-fn merge).
- D-P2.43 (b3) Signatures by DAG layer: not done; cold 1M signatures < 0.05 s (profile says no). Alt: layer them.
- D-P2.44 (b6) In-process lld not adopted: LLVM 23.1.1 install ships no lld libraries (only `lld-link.exe`,
  `LLVM-C.dll`, `LTO.dll`), and D19 keeps LLVM out of cruxc's link. Spawn fixed cost ~10 ms (`--version`) of a
  ~300 ms 1M link = 3% < the 5% rule (fast-builds.md "Runtime + link"). Revisit with a pinned llvm-project lld
  static build if spawn cost grows. Alt: build lld from source now (pinned checkout, +link of lldCOFF/Common).
- D-P2.45 (b6) Gate 1M link-only <= 300 ms missed -> c2 trigger fires. lld alone on the captured 1M line (132 MB
  objects, 86 MB exe) = 327-342 ms median quiet (lld `/time` ~270-296), so link-only = lld + no-op check + record
  can never reach 300 ms without fewer link inputs. Measured after b1: link-only 1.25 s contended (driver + load +
  check ~600 ms, link ~330 ms). c2 (per-fn objects, hot relink) is the next lever. Alt: re-scope gate to link stage.
- D-P2.46 (b6) Dev link keeps `/OPT:ICF` (D-P2.5 rule not met): 15 paired lld runs, quiet host: 342 -> 327 ms
  median = 4.4% < 5% (min 334 -> 312). lld threads: default best (`/threads:1` 357, 4 / 8 / 16 = default).
- D-P2.47 (b1) crux -> cruxc no-op hint `CRUX_INTERNAL_NOOP_CHECKED=miss`: cruxc skips its repeat check and
  clears the variable. Trust: env from the parent only; a forged hint only forces the full check path (objects
  rehashed, executable record verified), never a stale hit. Alt: pass the check result in a file / pipe.
- D-P2.48 (b1) Interface-surface memo fill order = the serial `unit_input_digest` loop's (per unit, its
  deep_import_order): a surface folds only named units already memoized, so another order would change key
  values between callers. Alt: make the fold order-independent (format bump).
- D-P2.49 (b7) Owned instances = O0 per-unit CGUs only (`Partition::instances_owned = !optimize`): each instance
  defined once (`hidden`) in an instance shard, users declare it. Whole-program CGU keeps `internal`; a3 O2
  per-module CGUs (D-P2.30, `p2-a3`) keep `linkonce_odr` copies (cross-unit inlining wants bodies). A/B hook
  `CRUX_INTERNAL_INSTANCES=copies`. Alt: owned at O2 too + ThinLTO import (a4).
- D-P2.50 (b7) Owned -> closures + async polls `hidden` too: reached through an instance's type argument (`Fn`
  / operation bound), so the shard CGU calls them across CGUs. Alt: place closures with their instance.
- D-P2.51 (b7) User CGU keys stay coarse: still fold instance providers + layout types though they now only
  declare instances (signature-only would do). Generic body edit rebuilds callers. Alt: signature-surface key.
- D-P2.52 (b7) Shards global, not per declaring unit: per-unit = 1503 CGUs ~3.9 instances each, cold CPU 1.42x
  (per-CGU fixed cost). Global: B = smallest power of 2 with B * 128 >= instances, bucket = fnv(link name) % B
  (Vortex 64 shards ~91 each). Shard named `<instances>#b`, keyed by lowest declaring unit + providers +
  member link names. Alt: per-package shards; tune 128.
- D-P2.53 (b7) Instance shards scheduled first in the codegen pool (~5x a unit CGU's fns; last = tail).
- D-P2.54 (b7) Brief's "`instances` counter down" -> `instances` = distinct instances (unchanged by placement);
  new timings counter `instances_placed` = definitions across CGUs (copies 25170 -> owned 5836 on Vortex).
  In perf_gate COUNTERS, expected 0 every scenario (perf-gate project has 0 instances, so it only pins
  the field). Alt: redefine `instances`.
- D-P2.55 (b7) `CRUX_INTERNAL_INSTANCES` not in the no-op / input-manifest fingerprint (internal A/B hook, like
  other CRUX_INTERNAL_*); CGU keys fold the mode, so only a no-op hit can mask a switch. Alt: fold env.
- D-P2.56 (b8) Kill switch reads no incremental state but still writes it (input manifest, summaries, CGU
  manifest + objects), as a clean build does: the next normal build reuses the fresh state. Env
  `CRUX_NO_INCREMENTAL` = any value but empty / `0`. Alt: read-only cache (no writes) or a separate cache root.
- D-P2.57 (b8) Windows debug builds: `--verify-incremental` does not compare the exe (PDB path differs per output
  dir; CGU objects are identical) and forces the no-op off (`CRUX_INTERNAL_NOOP_CHECKED=miss`) so objects are
  compared. Alt: build the shadow at the same output path (swap files) to compare exe + PDB bytes.
- D-P2.58 (b8) Verify = two re-exec children of the same cruxc (incremental as asked, then `--no-incremental` +
  fresh cache root + temp output under `%TEMP%`/`$TMPDIR` `crux-verify-<pid>-<ticks>`); match -> dir removed;
  mismatch -> dir kept as repro dump. Costs one clean build. crux passes the flag through and skips its own
  in-process no-op. Alt: in-process second session (needs global-state audit).
- D-P2.59 (b8) Two failing builds compare exit codes only, not diagnostics text (b3 differential test covers
  diagnostics order). Alt: compare normalized stderr.
- D-P2.60 (b8) Build record (`CRUX_INTERNAL_BUILD_RECORD`, `crux-build-record-1`: output, noop, per CGU index /
  name / key / digest / reused / object) = what verify compares; CGU objects by digest in CGU order, then exe.
  Stale-cache mutant `CRUX_INTERNAL_CACHE_FAULT=stale-object` (test only) reuses the previous manifest's object
  at a missing CGU's index. Alt: compare object bytes directly (digest already = content MAC).
- D-P2.39 (a7, security) `CRUX_INTERNAL_O1_PIPELINE` = printable ASCII without spaces, <= 1 KiB; anything else keys
  as the fixed `-O1[!malformed]` and is E9001 before LLVM (it reached newline-joined fingerprints: a newline could
  spell another slot). Alt: escape it into the key (keeps odd recipes; no pass pipeline needs them).
- D-P2.61 (a7, security) A `crux-summary-3` dep naming the unit's own prediction refuses the file (grammar break;
  the writer never emits one). No format bump: the writer is unchanged. Alt: ignore the line (it was fail-closed).
- D-P2.62 (a7) Phase end split: security review, debt sweep and heavy gates here; the quiet timing rows (a5 pair, a6
  O1 rows), phase_bench, budgets re-fit and the 1M O2 question wait for a lead quiet window (commands in Notes
  `### a7`). Alt: time on the shared host (a5 / a6 rows were all CONTENDED already).
- D-P2.63 (a7, G4 link-size fix) ELF functions get the nodeduplicate COMDAT COFF already had (on top of
  `.text.<name>`): LLVM moves a switch jump table to `.rodata.<name>` only for FunctionSections or a comdat, so one
  shared `.rodata` per CGU kept every switch function alive; a3 per-module O2 CGUs exposed it (std.fs write /
  atomic / remove survived the release fs link). Cost: Linux link_input_bytes +~27 KB (group sections). Alt: a
  vendored FunctionSections setter on the target machine (C API has none, D-C40); `no-jump-tables` (runtime cost).

## Format-bump plan

- `crux-cgu-5` (`src/build_cache.cpp:283`) -> 7 at b5, 8 at a3, 9 at b7 (owned instances, on top of a3 / a4) (a3 done: O2 strategy + import-closure bodies; 6 skipped; a4 drops the fold
  inside 8: unmerged, old keys only miss) + new `<slot>/copies` `crux-cgu-copies 1` (a4); `crux-cgu-unit-3` (`:240`) -> 4 at b5;
  `crux-deep-12` (`src/checker.cpp:23062`) -> `crux-iface-1`; surface audit (b4 s2): `crux-iface-2` -> 3,
  `crux-deep-12` -> 13.
- Slot `crux-cache-5` -> 6 when slots gain `summaries/` / `thinlto/` (old orphaned, D40 precedent, no migration).
- New `crux-summary-1`: versioned header, keyed MAC, bounded sizes; any field change bumps. b4: one file
  `<slot>/summaries` (no directory), so slot stays `crux-cache-5` until a4 / a3 adds `thinlto/`. b4 slice 2:
  `crux-summary-2` (source key + body spans) + sidecar `<slot>/summaries.size` (`crux-summary-size-1`). a4b:
  `crux-summary-3` (per-unit `dep` lines; MAC domain `crux-summary-mac-3`; old files refused -> rebuilt).
- Timings JSON stays 0.2 (additive, D15). Bench JSON `/1` additive (`shape`, `command`); MEASURE_VERSION only on a
  method change. `budgets.json` `/1` + `vortex` block. `gen_project.py` FORMAT_VERSION stays 3 (old shapes
  byte-identical); vortex `vortex_format: 1`. Compiler minor bump per phase end.

## Security review points

- a4: O2 + ThinLTO caches under P1c 14 rules (keyed MAC, forged / foreign, bounds, lock + rename). Done (no
  ThinLTO cache): `copies` reader = size bound before read, MAC (constant time) before parse, count <= bytes / 5,
  bases distinct, names ascending; record only picks a key (object still needs a MAC'd manifest entry + re-hash);
  written by replace_file under the output lock, before the manifest. Tests: `tests/hash.cpp` copies_format,
  `test_release_copy_keys_rebuild_exactly_the_copying_cgus` (forged file -> full rebuild, correct exit).
- b4: summaries parsed every build, may ship in a cloned tree: MAC before parse, size / count bounds, depth guards,
  reader fuzz target, one test per mitigation.
- a4b: `dep` lines under the summary MAC; count <= summary_unit_limit, 64 lowercase hex, strictly ascending,
  after fn lines only (tests/hash.cpp summary_format 25 grammar cases + fuzz seeds `refuse-dep-order`,
  `refuse-v2-header`). A forged dep can only make a unit check its bodies (never skip more): verify + copy
  check still throw SummaryStale.
- b6: in-process lld argv never from cache records.

## File map

- Driver / stages: `src/project_main.cpp:1362-1400`, `src/noop.cpp:527`, `src/noop.hpp:42`, `src/main.cpp:1043`,
  `:1090-1169`, `:1388`, `:1446-1490`, `:1580-1597`, `:1734`, `:1802-1945`, `:1955-2032`.
- Keys / cache: `src/build_cache.cpp:225-283`, `:733`; `src/checker.cpp:23019-23090`; new `src/summary.{hpp,cpp}`.
- Frontend: `src/modules.cpp:890`, `src/checker.cpp:22404`, `src/borrowing.cpp:8165`, `src/parser.cpp`, `src/stack.cpp`.
- Codegen / link: `src/codegen/{cgu,pool,instances,emit,llvm_sink,link}.cpp`, new `src/codegen/thinlto.{hpp,cpp}`,
  `scripts/link_command.cmake`.
- Harness: `scripts/{gen_project,benchmark_builds,phase_bench,perf_gate,incremental_fuzz,bench_baselines}.py`,
  `benchmarks/budgets.json`, `benchmarks/perf-gate/expected.json`, `tests/test_gen_project.py`.

## Verification

- Per commit: targeted ctest + fast tier; step end: full Debug on tip.
- Correctness: incremental fuzz vs clean (diagnostics, exit, object bytes) at O0, O2, summaries on; serial vs
  parallel diagnostics identical + ordered; TSan (b3); summary reader fuzz.
- Perf: phase ends run `benchmark_builds.py` 10k / 100k / 1M O0 + 100k O2 + vortex, Win + Linux ext4, C++ twin,
  paired vs previous release; `phase_bench.py` record.
- User sign-off: generate 100k + vortex; `crux build`; edit one body -> rebuild <= 150 ms (100k) / < 1 s (vortex)
  in `--timings`; edit a test block -> `crux test` rebuild <= C++ twin.

## Notes

(a0 fills "where the floor goes"; each step adds its measured result.)

### a0 where the floor goes (2026-11-27, Win, Release, `--debug=none`, CONTENDED host)

Data: `benchmarks/performance/2026-11-27/p2-a0-floor-{tip,0.3.13}-windows.json` (3 samples, medians,
`--timings` per build; tip = a0 before `output_guard`, 0.3.13 on its own generator = same seed / shape, old
syntax). Host busy all session (lane 2 + ~20 stray `crux fmt` processes): ratios hold, absolutes ~+10-30%.

| 1M O0 stage (ms)          | one-body tip | one-body 0.3.13 | cold tip | public tip | link-only tip |
|---------------------------|-------------:|----------------:|---------:|-----------:|--------------:|
| wall                      |        14014 |            8344 |    17570 |      16956 |         14002 |
| load_modules (read/lex/parse 128/769/2067) | 3993 | 3368 |   4848 |       4927 |          4191 |
| resolve_and_typecheck (bodies 4689) | 4764 |           1314 |     4590 |       5140 |          4501 |
| reference_loans           |         2199 |            1393 |     2216 |       2725 |          2120 |
| output_guard (a1397d25)   |          ~550 |       untimed |     ~550 |       ~550 |          ~550 |
| artifact_validation       |          324 |             316 |       43 |        192 |           310 |
| link                      |          386 |             298 |      355 |        429 |           324 |
| metadata + exe_record + driver + input_manifest | 350 | 55+ | 250 |  340 |           680 |
| cgu_codegen (wall) / llvm_ir + object_generation (CPU sum) | 15 / 15 | - | 1671 / 53214 | 865 / 27274 | 0 |
| untimed_ms (before / after output_guard) | 883 / ~25 | - |     2110 |       1168 |          1218 |

- Frontend = 78% of 1M one-body (load 4.0 + check 4.8 + loans 2.2 s): every build re-loads, re-checks and
  re-borrow-checks all 2001 modules (`modules_checked` 2001 on a one-body edit) -> b4 summaries = the lever.
- Creep vs 0.3.13 (input for a2): one-body 1.68x; `resolve_and_typecheck` 3.6x (bodies phase), loans 1.6x,
  load 1.2x; codegen + link flat. `object_bytes_rehashed` 132 MB on one-body / link-only (artifact_validation
  ~0.32 s) + `output_guard` 0.55 s (one `same_path` per unit, twice) -> b1 cheap residuals.
- 100k O2 cold: tip 20.1 s vs 0.3.13 18.8 s (1.07x); `cgu_codegen` 18.9 s of it (one O2 CGU) -> a3.
- noop: tip 321 ms vs 0.3.13 415 ms (input_manifest 276 vs 322).
- Gates: untimed_ms 1M one-body 23-27 ms of 12.5-13 s wall (0.2%, 6 runs; one 1.1 s outlier = first run of a
  freshly linked cruxc.exe) <= 5% PASS. Timers A/B (`p2-a0-timers-ab-windows.json`, 100k O0, 9 paired samples,
  `--clock cpu`, vs c5fa1945): CPU noop 0.950x, one-body 0.990x <= 1.02 PASS (4 rows contended).
  `expected.json` counters re-pinned Windows (393f0caf); Linux not re-pinned (debt).
- Cold untimed 2.1 s (12%): codegen pool / store publish outside named stages; not gated (one-body only), split
  in b1 if it matters there. Profiles (WPR) not taken: needs an elevated shell (debt); stage split stands in.

### a1 Vortex shape (2026-11-27)

- `gen_project.py --shape vortex` seed 1: 1512 files, 411k main + 354k test lines (765k, 20 MB), 60919 test
  blocks (5073 in the root package = what `crux test` runs, D-P2.11), exit 131, tests exit 0. Digest pinned
  (`tests/test_gen_project.py` VORTEX_SEED1_DIGEST); classic digests unchanged.
- `crux test` on Vortex failed PKG0002 at 5073 tests (one launch argv > 32 KiB) -> batched (D-P2.13).
- T1 Win O0 (`benchmarks/performance/2026-11-27/p2-a1-vortex-{build,test,debug-full}-windows.json`, Release
  crux a1397d25 vs clang 23.1.1 + ninja C++20 twin; medians; all rows CONTENDED by process count (19 stray
  `crux` procs, CPU 5-17%) -> quiet rerun owed):

| row (ms)                     |  crux |   C++ | crux / C++ | D-P2.6 cap |
|------------------------------|------:|------:|-----------:|-----------:|
| build noop                   |   181 |    26 |       7.0x |            |
| build link-only              |  8796 |   390 |      22.6x |            |
| build one-body               | 10180 |   753 |      13.5x |     < 1 s  |
| build public                 |  8734 |  2527 |       3.5x |     < 2 s  |
| build cold                   | 10712 | 37711 |      0.28x |            |
| test noop                    |   251 |    30 |       8.4x |            |
| test test-body               | 10210 |   472 |      21.6x |            |
| test cold                    | 10820 | 37429 |      0.29x |            |
| build one-body `--debug=full` |  8463 |   692 |      12.2x |            |

- Read: cold already beats C++ 3.5x (C++: 1501 TUs, each re-parsing its headers); every incremental row is the
  whole-frontend floor (~8-10 s: re-check all 1517 modules + ~350k test lines) vs C++'s one-TU rebuild -> b4
  summaries + b5 cutoff own the D-P2.6 gate. Bench `rebuilt` for crux = cache entries touched, not CGUs.

### a2 creep bisect + fix (2026-11-27, Win, Release, `--debug=none`, CONTENDED host)

Data: `benchmarks/performance/2026-11-27/p2-a2-{bisect,fix-ab}-windows.json` (interleaved seeded order, each
release on its own generator, process-tree CPU; host busy with another lane -> compare within one run only).
Profiles: cdb non-invasive stack sampler on a `-O2 -g` cruxc (WPR needs elevation), 6-22 builds per binary.

| 1M one-body (median of 3) | 0.3.13 | 0.3.16 | 0.3.17 | 0.3.18 | 0.3.19 | 0.3.20 | 0.3.21 | 0.3.22 | 0.4.0 | tip |
|---------------------------|-------:|-------:|-------:|-------:|-------:|-------:|-------:|-------:|------:|----:|
| CPU ms                    |  12945 |  13214 |  13836 |  14062 |  14684 |  14878 |  21190 |  21051 | 25602 | 26512 |
| resolve_and_typecheck ms  |   2344 |   2452 |   2590 |   2461 |   2434 |   2430 |   7346 |   7266 | 11966 | 12544 |
| reference_loans ms        |   2636 |   2929 |   2990 |   3640 |   3577 |   3835 |   3955 |   5265 |  4152 |  4311 |

Causes (typecheck flat to 0.3.20, two steps after):
- 0.3.20 -> 0.3.21 (+4.9 s): 8652c6d0 `Wide = _BitInt(256)` (R1d). `Checker::integer`'s per-digit range check
  divided 256 bits (compiler-rt loop): 28% exclusive of the tip bodies phase. Fix b3d98670: multiply, then compare.
- 0.3.22 -> 0.4.0 (+4.7 s; 74b313d5 R4c c7, in 0.3.23 by ancestry, release not timed): `ops_interface` scanned every unit per operator expression
  (modules x operators): 16% of tip bodies. Fix 02b6ed02: std module units found once per unit count.
- Next in the fixed profile: `user_operand` / `distinct_structure` walked `program.structures` +
  `enumerations` (program-wide string-keyed std::map) for every scalar operator. Fix 28aaf5b5: scalar names
  are reserved (E0101) -> early out.
- Heap: ~31% of `reference_loans` + 7% of bodies in the NT heap. Fix f10d96a0: cruxc manifest `SegmentHeap`.

| A/B, 1M one-body (paired run)           | CPU ms | ratio | resolve_and_typecheck | load | loans |
|-----------------------------------------|-------:|------:|----------------------:|-----:|------:|
| tip 6f0a3dce / fix1 (integer + ops)     | 26569 / 20486 | 0.77x | 12801 / 6974 | 5199 / 5265 | 4444 / 4339 |
| fix1 / fix2 (+ scalar early out)        | 20486 / 19415 | 0.95x |  6974 / 5435 | flat | flat |
| fix2 / + segment heap (5 samples)       | 19304 / 18411 | 0.95x |  flat        | 0.82x | 0.92x |
| fix2 / + segment heap, 100k (9 samples) | 1686 / 1659   | 0.98x (noise) | | | |

Tip -> a2: 1M one-body CPU ~0.69x, typecheck ~0.43x. Gate `frontend-scaling` (ctest label `perf-target`, not `slow`: known red, so G3 / G4 / G10 exclude it; a2b moves it back to `slow` once it passes; run it with `ctest -L perf-target`): tip 19.4x FAIL (100k
1430 ms, 1M 27706 ms); a2 tip 15.6-17.9x, still FAIL (D-P2.14). Not superlinear by creep alone: 0.3.13 is
already 13.2x (100k 978 ms; typecheck 18.6x), and local-only phases scale > 10x too (parse 12x, loans 20x)
-> program-wide std::map lookups (`structures`, `functions`, scopes) + heap growth + cache misses at 1M,
plus `output_guard` (~2.3 s at 1M, b1). Typecheck vs 0.3.20 still ~2.2x (diffuse: c7 operator `hint`
re-walks each operand subtree, Type / shared_ptr copies, `local_root` substr).

### b2 (wrap, `p2-b2`, user order 2026-11-27: incremental wins first)

- Kept: `same_path` skipped for units whose size cannot match the output (100k CPU 0.904x paired), loader lists
  each directory once per load (100k load_modules 378 -> 365 ms), integer literal range check without 256-bit
  division (0.922x paired). No further win started (rest = b2 slice 2, after b3 / b5).
- Reached: 100k frontend stages (load + check + borrow) 853 ms quiet-ish / 905 ms contended on 3.61 MB user source
  = 4.0-4.2 MB/s/thread (gate >= 20 missed). Profile split in `C:\repos\tmp\p2b2` was scratch, not kept.

### b5 early cutoff (`p2-b2`)

- Key change: `cgu_keys` folds `interface_surface_hash` (`crux-iface-1`, `src/checker.cpp`) of each direct import
  instead of `deep_interface_hash`. Surface = interface_text + re-exports + sorted surfaces of the units that text
  names (module-name dot prefix of any `module.Item` run, `::` read as `.`; whole run for re-export lines; a unit
  with a `const fn` names all its direct imports). Post-order walk over deep_import_order hashes every import
  ancestor first, so a named ancestor is always folded; a false textual match only adds a surface. Generic bodies
  stay on `providers` (their unit_input folds the provider's import surfaces), instance layouts on `layout_text`.
- Bumps: `crux-cgu-unit-3` -> 4, `crux-cgu-5` -> 7 (6 left for a3), new `crux-iface-1`; deep hash kept (tests,
  LSP-free). Conformance methods need the conformance module imported (E0102), so a method reached through a
  named type never comes from an unnamed unit.
- Counters (cgus_built, base -> b5): 10k public 7 -> 2, layout 9 -> 3; 100k public 115 -> 11, layout 26 -> 7;
  1M public 934 -> 102 (wall 17.6 -> 11.3 s, one sample each, contended), layout 1M 11. perf-gate `public`
  scenario pinned (10k: 2 built / 19 reused, Windows measured, Linux copied).
- Paired CPU A/B (benchmark_builds `--clock cpu`, contended: lane 1 builds, `--wait-idle` blocked 300 s/sample
  so dropped): 100k one-body 0.991x, public 0.953x; 1M one-body 1.015x, public 0.990x (3 pairs). The bench's
  baseline public rows cost only ~1.7 s CPU over one-body at 1M (cnt.py base rebuilt 934 CGUs, +6 s wall): its
  salted public samples rebuild far fewer CGUs than salt 1; not chased (Left).
- Gate: 1M public < 2 s missed: floor = frontend (1M one-body ~11 s contended), needs b3 / b4. Fuzz 10k: 80 plain
  + 40 `--generic` sequences, 0 failed. Example test `test_early_cutoff_interface_surface` (implementation-only
  import stops at mid; a type named by mid's struct field still reaches main).
- Left: quiet-host 1M rerun (`benchmark_builds.py --sizes 1M --scenarios public,one-body --wait-idle 25`),
  bench public-salt discrepancy, debt `## P2 b2 wrap + b5 early cutoff`.
- Surface audit (`p2-b4s2`, 2026-11-27): every item kind an importer can see -> on `interface_text` or a
  named unit. Gaps fixed (stale incremental on 17f59778, both loose + project unless noted): pub static type
  (20 vs 10), `params` parameter (ok vs E0102), borrow `from` list (ok vs E0204), gated enum variant (loose; ok
  vs E0100), c enum member value (1 vs 5), extern fn link name (97 vs 65). Keys `crux-iface-2` -> 3,
  `crux-deep-12` -> 13. Guard: `test_early_cutoff_surface_completeness` (table, loose + project per row,
  incremental == clean, gap rows stale on old), `test_early_cutoff_surface_ignores_docs_and_tests`. Fuzz
  `--static` overlay (provider `pub static SROOT` of an origin struct, field-order op).
- Verifier fix (`p2-b4s2`): a conformance const without `pub` (`const S.N`) is read by importers through a
  bound (`T.N` in an instance main builds) -> printed whatever its visibility (dotted name = conformance
  const), ` private` marks it (pub -> private edit still rekeys `b::S.N` users). Stale on d34a3b01 (4 vs 5,
  loose + project). Siblings checked: assoc type defs already printed for every visibility (guard row);
  impl methods of a pub interface for a pub type must be `pub` (E0417), bodies not surface (plain one in b's
  object, generic one via providers fold; guard rows). Keys `crux-iface-3` -> 4, `crux-deep-13` -> 14. Fuzz
  `--conform` overlay (private `const Cnfs.N` read by main's `cnf_get<T: Cnf>`, value-toggle op).

  | Kind | Covered | How |
  |---|---|---|
  | fn signature (params, ret, generics, flags) | yes | `fn` line; flags since b4 r1; now + `params`, borrow `from` more, `carried` |
  | extern / export fn (c abi) | fixed | `fn` line + ` link=` name + directives |
  | const fn / inline projection bodies | yes | unit names all direct imports; body text on line |
  | generic fn / type bodies | yes | `providers` fold, not surface |
  | struct / union / c struct fields | yes | struct line + layout_text; now + `ref` / `reflect` / `opaque` |
  | field defaults | yes | struct field line |
  | enum variants + payloads | yes | enum line; now + `linear` / `ref`, ` off` for gated-out variants |
  | c enum members | fixed | struct line ` cenum name=value` |
  | interface (assoc types, consts, reqs) | fixed | generics, bounds, `const N:type`, req generics / params / borrow / flags |
  | generic params (bounds, defaults, const) | fixed | generic_names: `const`, `:type`, bounds + args, fn bounds, `=T` |
  | conformance list / markers | yes | conformance lines |
  | conformance assoc consts (`const S.N`, pub or not) | fixed | const line; non-pub ones too (` private`) |
  | conformance assoc types (`type S.Name`, pub or not) | yes | assoc lines |
  | alias | yes | alias line |
  | const | yes | const line (type + value) |
  | pub static / c extern let | fixed | globals block `static|extern name:type link var tls` + directives; size / align set later by static_value (not signature phase) -> left out, layout via type |
  | pub(std) items | yes | `std_only name` lines |
  | pub import / re-export | yes | re-export lines name `symbol.unit` (b5 fix) |
  | embed const | yes | const line value; embedded file on unit input (guard row) |
  | test blocks | n/a | not on surface (test proves edit builds same CGU count as body edit) |
  | doc comments | n/a | not on surface (same test) |
  | interface default methods / explicit enum discriminants | n/a | no such syntax |

### b4 module summaries slice 1 (`p2-b4`)

- Shape: `src/summary.{hpp,cpp}`, file `<slot>/summaries` (`crux-summary-1`). Bodies phase: `enter_unit` predicts
  (D-P2.21) and a match skips the unit's plain fns (D-P2.22) in check + borrow; `apply_summary_bits` restores their
  replace bits (D-P2.23). `summary_verify` (after async) recomputes every unit input, a skipped unit's must match,
  and its CGUs must all hit; else `SummaryStale` -> one rerun reading none. Written after publish (only untainted
  units, bytes unchanged -> no write). Counter `units_summarized`; perf-gate re-pinned (one-body borrow_work
  384441 -> 19223, public 384498 -> 57976).
- Security (points b4): MAC before parse, read bound 4x source + 16 MiB, flat grammar (no depth to guard), unit /
  fn / parameter / name bounds, distinct predictions, increasing indices; `check_cache_links` before read and
  write. Tests: `tests/hash.cpp` `summary_format` (foreign secret, every flipped byte, every truncation, bound,
  10 authenticated-malformed bodies); `test_module_summaries` (planted forged / truncated / foreign file refused,
  build correct, counter 0; `CRUX_INTERNAL_SUMMARIES=off` same exits).
- Measured (host contended: lane 1 ctest, 62-82% CPU; Debug binaries): 100k one-body check 34.6 s -> 0.49 s,
  borrow 8.6 s -> 49 ms, 200 / 201 units summarized; 1M one-body paired CPU (benchmark_builds `--clock cpu`, 3
  pairs) off 291.8 s vs on 86.6 s = 0.297x. Rest = load_modules (read + lex + parse every file) + verify hash.
- Gate 1M one-body < 1 s missed (a0 floor: load 4.0 s of 14 s release): slice 2 = lazy body parse / lex skip for
  summarized units, then b3. Fuzz 10k summaries on vs clean: 62 plain (185 ops) + 40 `--generic` (135 ops), 0
  failed.
- Left: quiet-host 1M rerun (`benchmark_builds.py --sizes 1M --scenarios one-body --clock cpu --wait-idle 25`,
  Release), slice 2, debt `## P2 b4 module summaries`.
- Fix round 1 (review blocker): `interface_surface_hash` lacked `unsafe` / `never` / `target_features` / async /
  gen / const, so flipping a callee to `unsafe` silently accepted the unchanged importer (E0830 lost, summaries
  on; same with summaries off for a `never` drop: stale `unreachable` in the importer's cached CGU, exit 3 not 5).
  Now on the surface line (D-P2.21 invariant). Tests: `test_module_summaries_callee_flags` (E0830 / E0851 / never
  vs a fresh summaries-off build; CGU case), fuzz op `flag` (`--flags`, in `incremental-fuzz-smoke`); each shown
  failing on the old surface. Surface hashes change (cache keys), no format bump (cache miss only).

### b4 slice 2 lazy bodies (`p2-b4s2`)

- Measured first (Release, 100k one-body, summaries on): load_modules 450-530 ms of ~0.6 s; inside it lex 84,
  parse 241, validate 4, rest = file reads (temp instrumentation, removed). So both lex and parse skip.
- Shape: `crux-summary-2` adds per unit `source` = keyed BLAKE3(context, path, text) and per plain fn the body's
  `{..}` span when `Function::body_portable` (D-P2.26). Summaries read before load (D-P2.28) -> `BodySummaries`
  is the loader's `BodySkips`: a unit whose source key matches lexes those spans as one `lazy_body_text` token
  each (`lex_skipping`); the parser keeps a placeholder block + `Function::lazy_body`. Loader falls back to a
  full lex + parse when any span is refused or not taken by a portable fn. `enter_unit`: summary taken -> bodies
  never parsed; else `parse_lazy_body` each (D-P2.27). `collect_summaries` re-records lazy spans as is.
- Counter `bodies_unparsed` (fns still lazy after the CGU check). Tests: `test_module_summaries_lazy_bodies`
  (skip counts, prediction-miss materialization, SummaryStale rerun via deleted object store, re-record; each
  vs `CRUX_INTERNAL_SUMMARIES=off` diagnostics), `tests/hash.cpp` `summary_size_format` + v2 grammar cases,
  libFuzzer target `crux-fuzz-summary` (replay ctest `fuzz-replay-summary`, seeds `tests/fuzz/summary/`).
- Result (Release, contended host): 100k one-body wall 0.63 -> 0.32 s (load_modules 360 -> 87 ms); 1M one-body
  wall 2.2 s (load 960, link 330, artifact_validation 255, check 150 ms); paired CPU A/B vs slice 1 (`--clock cpu
  --wait-idle 25`, 3 samples, host partly busy: other crux / cruxc waited out) 7046 -> 2316 ms = 0.329x;
  perf-gate one-body `bodies_unparsed` 342. Gate 1M < 1 s still missed: load is now
  file reads + signature lex / parse + source-key hash, serial -> b3 parallel frontend; link -> b6.
### a3 O2 CGU strategy (2026-11-27, Release, `--debug=none`, CONTENDED host -> paired ratios only)

Data: `benchmarks/performance/2026-11-27/p2-a3-ab-{windows,linux}.json` (`benchmark_builds.py`, candidate =
`CRUX_INTERNAL_O2_CGUS=whole`, baseline = same binary default; `--wait-idle 30`, every sample flagged
contended: another lane's ctest / cruxc on the host). Win i9-13900K; Linux = WSL ext4 mirror, same commit.

| 100k O2 cold (median of 3, wall ms) | crux default (module) | crux whole | C++ twin | module / C++ |
|-------------------------------------|----------------------:|-----------:|---------:|-------------:|
| Windows                             | 2422                  | 20441      | 6005     | 0.40x        |
| Linux                               | 2390                  | 29204      | 2631     | 0.91x        |

Earlier quiet Win run (plain per-module, no copies): module 2080 / whole 35278 / C++ 5543 ms.

| Arm (Win, 100k cold wall / map twin runtime vs whole) | 100k s | map    | 100k exe |
|--------------------------------------------------------|-------:|-------:|---------:|
| whole (old default)                                    | 33.2   | 1.00x  | 2.60 MB  |
| per-module, no copies                                  | 2.1    | 1.26x  | 3.20 MB  |
| + available_externally copies <= 1 KB                  | -      | 1.10-1.19x | -    |
| + internal copies <= 1 KB (shipped, + forced private)  | 2.2-2.4 | 0.83-0.98x | 3.26 MB |
| + internal copies <= 4 KB                              | 48.1   | 1.01x  | 2.65 MB  |
| + internal copies <= 16 KB                             | 47.0   | -      | -        |
| per-module + ThinLTO (C++ side, no summaries)          | -      | -      | kernels worse (array_param 1.22x) |

- 4 KB+ copies chain transitively (each copy reaches more small fns) -> each CGU re-lowers most of std.
- First copies cut: a private fn reached from a copy was made `hidden` ("hidden-all") -> kernels lost IPSCCP
  (`kernel(n)` no longer specialized, out-of-line `step`). Fix: copy every private fn a copy reaches; only
  non-copyable private fns (test / C ABI / async / builtin) are `hidden`.
- Kernels (`benchmark_runtime.py --workload aggregates`): all 5 kernels' object code identical to whole
  (disassembly hash, addresses stripped) -> in band by construction; timings contended, not used.
- Generated 100k program runtime module / whole: 1.01-1.04x (3 paired runs x 41; ~8 ms run = process start
  dominated, exe +25%). Map twin (real work): 0.83-0.94x CPU.
- O2 incremental fuzz (`incremental_fuzz.py --release --generic`): 40 sequences, 148 ops, 0 failed.
- Guards: `test_release_body_edit_rebuilds_the_callers_copy` (fails with the deep-import fold removed: stale
  copy links, exit 0 not 1); link-size `multi` O2 pin back to `{main}` (copied private `utf8::step` inlines).

### a4 O2 incremental (2026-11-27, Win, Release, `--debug=none`, quiet: 0 of 20 samples contended)

Data: `benchmarks/performance/2026-11-27/p2-a4-ab-windows.json` (`benchmark_builds.py --clock cpu --wait-idle 30`,
5 paired samples, candidate = a4 tip, baseline = a3 tip `c8722766`). Design D-P2.31 (copy keys, no ThinLTO).

| 100k (median ms)      | a4 wall | a4 CPU | a3 wall | a3 CPU | A/B CPU | C++ wall |
|-----------------------|--------:|-------:|--------:|-------:|--------:|---------:|
| O0 one-body           | 294     | 350    | 290     | 341    | 1.05x   | 338      |
| O0 public             | 338     | 489    | 334     | 501    | 0.98x   | 440      |
| O2 one-body           | 1014    | 1127   | 1056    | 1962   | 0.57x   | 392      |
| O2 public             | 1091    | 2964   | 1584    | 16665  | 0.18x   | 525      |

- Gate MISSED: O2 one-body - O0 one-body = 720 ms > C++ O2 one-body 392 ms (public 753 > 525). Cause (one
  `--timings` run, salt 3): `cgus_built` 2 of 201, `cgu_codegen` 100 ms + link 66 ms; the rest = frontend
  (load 310 + typecheck 237 + reference_loans 185 ms) because summaries / lazy bodies are dev-only (D-P2.24):
  O2 copies need other units' bodies. Fix = summaries at --release keeping copyable bodies (a4b).
- Exact: copy keys rebuild the edited unit + exactly the CGUs that copied from it (unit granularity); a3's
  closure fold rebuilt every importer (O2 public CPU 16.7 -> 3.0 s). `copies` file 128 KB at 100k (bound 16 MiB).
- O2 fuzz (`incremental_fuzz.py --release --generic --flags --reexport`, 10k): summaries default 120 seq / 401
  ops, `CRUX_INTERNAL_SUMMARIES=off` 120 seq / 429 ops, 0 failed. At --release both arms run without summaries
  (D-P2.24), so "on vs off" is the same path until a4b.
- Guards: `test_release_copy_keys_rebuild_exactly_the_copying_cgus` (both directions: body edit -> copier only,
  call-only -> callee only, callee turning copyable -> caller, forged `copies` -> full rebuild then reuse);
  `tests/hash.cpp` copies_format (round trip, foreign secret, every flipped byte, 14 grammar cases, bounds,
  writer drops malformed / repeated bases). a3 nit (providers hashed twice) gone with the fold.

### a4b summaries at --release (2026-11-27, Win, Release, `--debug=none`; 2 of 20 samples contended)

Data: `benchmarks/performance/2026-11-27/p2-a4b-ab-windows.json` (`benchmark_builds.py --clock cpu --wait-idle 30`,
5 paired samples, candidate = a4b tip, baseline = a4 tip `dac105b2`). Design D-P2.32. C++ = a4 Notes twin numbers.

| 100k (median ms)      | a4b wall | a4b CPU | a4 wall | a4 CPU | A/B CPU | C++ wall |
|-----------------------|---------:|--------:|--------:|-------:|--------:|---------:|
| O0 one-body           | 301      | 347     | 297     | 350    | 1.02x   | 338      |
| O0 public             | 347      | 512     | 347     | 515    | 1.00x   | 440      |
| O2 one-body (2 cont.) | 423      | 545     | 1032    | 1149   | 0.42x   | 392      |
| O2 public             | 549      | 2466    | 1086    | 2989   | 0.50x   | 525      |

- Gate MET: O2 one-body - O0 one-body = 122 ms <= C++ O2 one-body 392 ms; public 202 <= 525. The 2 contended
  samples (host 29% / 12%, lane 2 link) sit in both arms; margin 3x.
- Mechanism (probe, 100k, salt 3): one-body takes 199 of 201 unit summaries, 3204 bodies unparsed; public 178 /
  2867. Kept bodies = exactly what last build copied (static <= 1 KB rule would keep ~72%: 1872 of 3558 fns <= 1
  KB). `cgus_built` exact, summaries on = off (fresh cache: one-body 2, public 18).
- O2 fuzz (`incremental_fuzz.py --release --generic --flags --reexport`, 10k, seed 1): summaries on 120 seq /
  446 ops, `CRUX_INTERNAL_SUMMARIES=off` 120 seq / 446 ops, 0 failed (paths now differ).
- Kernels: 5 aggregate kernels O2 `.text` (llvm-objdump, addresses stripped) same for a4 cold, a4b cold, a4b
  comment-edit rebuild (summaries taken).
- Guards: `test_release_summaries_keep_the_copied_bodies` (on vs off apps: warm build skips units + bodies;
  copied body edit -> copier unit checked, `cgus_built` 2 both arms, same exit; new copy of a skipped body ->
  SummaryStale rerun, same exit); `tests/hash.cpp` summary_format (dep round trip, 25 grammar cases); fuzz seeds
  `refuse-dep-order`, `refuse-v2-header` (21 replayed).

### a5 Linux O2 gap (2026-11-27, Release, `--debug=none`, cold O2; shared host: lanes 2 + lead G3 -> flags below)

Data: `benchmarks/performance/2026-11-27/p2-a5-linux-gap.json` (raw samples + stage ms + probe / A/B logs). Same
commit both sides (a4b tip `a1515689`); Linux = WSL2 5.15 ext4 mirror build (G12), LLVM 23.1.6 (apt) vs Win 23.1.1.
Win / Linux interleaved per round. CPU: Win = process cycle time, Linux = rusage (VM: no steal clock) -> compare
wall + stage ratios, not CPU across OS. No `perf` in WSL (agents never install) -> stage timers + probes.

| Cold O2, median of 3 (r1: quietest, Win high QoS) | Win wall | Linux wall | Linux / Win |
|---------------------------------------------------|---------:|-----------:|------------:|
| 100k                                              | 2037     | 2439       | 1.20x       |
| 1M                                                | 19357    | 23968      | 1.24x       |
| 100k `-j 1` (one codegen worker, 2 rounds)        | 31014    | 24027      | 0.77x       |

- Old 2x (1M 565 vs 302 s) = whole-program O2, one CGU (D55); a3 per-module CGUs took 1M O2 to ~20 s. `whole` is an
  A/B hook only now, not re-profiled.
- Per thread Linux is faster (`-j 1`: object_generation 0.78x, llvm_ir 0.52x). The gap opens only with all 32
  workers: 1M object_generation (summed per CGU) 1.48x, llvm_ir 1.22x. Serial frontend: lex 1.48x, parse 1.43x,
  typecheck 1.16x, loans 1.08x, file read 2.9x (2000 small files, ext4 in the VM); link 0.55x.
- Cause 1 (ours, fixed D-P2.33): glibc arena growth / trim = mmap_lock storm. Base 1M: 1.21 M minor faults, 24 k
  voluntary switches, sys 3.4-5.6 s; `GLIBC_TUNABLES` sweep on the base binary: top_pad 64 / 256 MiB both cut faults
  to ~19 k and switches to ~1.2 k (16 MiB keeps 1.06 M faults); trim / mmap threshold alone do nothing. Shipped
  `mallopt(M_TOP_PAD, 64 MiB)`: faults ~30 k, switches ~6 k (rest = child link), 8 paired 1M rounds base vs cand
  wall median 0.87x (every pair <= 1.01x; contended), CPU same, RSS 4.80 -> 4.88 GB.
- Cause 2 (recorded, WSL2): VM all-core throughput. Same-binary probes (clang -O2 C, `C:\repos\tmp` scratch):
  compute loop 1 thread Linux / Win 0.98-1.34x (median 1.01), 32 concurrent 1.11-1.43x (1.16) quiet and 1.59-2.72x
  with the host at 76-93 % (the host scheduler favours native threads over vmmem vCPUs). Not the cause: memory
  (32 concurrent 64 MiB pointer chases Linux 0.73x), first-touch faults (0.32 vs 0.37 us/page), malloc speed (small
  block churn Linux 0.14x: glibc vs UCRT). Guest sees 16 cores x 2 threads for 8P(HT)+16E -> no hybrid hints.
- After D-P2.33 estimate in the r1 state: Linux 24.0 s x 0.87 = ~20.9 s vs Win 19.4 s = ~1.08x <= 1.25x gate.
  Final quiet paired Win / Linux A/B still owed (lead quiet window; f2 pair here contended 97-99 %, unusable):
  `pair.ps1`-style interleave, 1M + 100k cold O2, 3 rounds, Windows terminal in the foreground.
- Found on the way (D-P2.34): Windows runs alternated between 19-21 s and 38-41 s at 1M for the same binary. Per-CPU
  sample in the slow state: CPUs 16-31 (E-cores) 100 %, 0-15 (P) 0-36 %, serial typecheck 2x, `cruxc` ~15 cores of
  work. Forcing EcoQoS on the base binary reproduces it (41.1 s, same per-CPU split) -> Windows inferred EcoQoS for a
  build launched from a non-foreground terminal. Opt-out shipped; neutral in the high-QoS state (3 paired 1M rounds,
  CPU 298-305 s both arms, contended). Untested: the opt-out against the inferred state (cannot trigger on demand).
- Measurement lesson: `Win32_Processor.LoadPercentage` read 1-20 % while cruxc used 15 cores -> use the
  `\Processor(_Total)\% Processor Time` counter for quiet checks. WSL wall clock jumped once (user > 32 x wall).

### a6 fast-dev O1 (2026-11-27, Win, Release, `--debug=none`; shared host 30-90 % CPU -> every row CONTENDED)

Data: `benchmarks/performance/2026-11-27/p2-a6-o1-windows.json` (kernel min / median per recipe, 100k scenario
rows, paired cold rounds, map twin rows, Linux mmap A/B). Design D-P2.35..D-P2.38. Recipes via the A/B hook
`CRUX_INTERNAL_O1_PIPELINE=<pipeline>;cg=none|less|default;vec;slp;interleave;unroll` (keyed, so no cache mix-up).

Runtime, variant / O2 min-of-5 (interleaved rounds, kernels pinned to one CPU):

| Kernel      | O1 shipped (O1 IR, cg Less, unroll) | cg None | cg None + unroll | light inline pipeline |
|-------------|------:|------:|------:|------:|
| hash        | 0.93 | 0.93 | 0.93 | 1.02 |
| particle    | 1.07 | 1.86 | 1.29 | 1.05 |
| struct_step | 0.99 | 1.98 | 2.03 | 0.94 |
| result_try  | 1.00 | 1.53 | 1.52 | 1.11 |
| optional    | 1.00 | 1.34 | 1.29 | 1.05 |
| enum_match  | 1.02 | 0.95 | 0.95 | 2.14-2.25 |
| array_param | 1.06 | 2.53 | 2.59 | 1.03 |
| simd_dot    | 1.03 | 4.80 | 1.84 | 1.01 |
| simd_saxpy  | 1.01 | 2.24 | 1.54 | 1.27 |
| simd_utf8   | 0.92 | 1.32 | 1.16 | 0.67 |
| simd_matmul | 1.01 | 2.50 | 1.28 | 1.58 |
| map twin (30 rows, geomean / worst) | 1.01 / 1.21 | - | - | 3.14 / 4.50 |

- Earlier round (O1 IR + cg Less, unrolling off = the first draft): saxpy 1.67x, matmul 1.49x; vectorizers (`vec`,
  `slp`) changed nothing until `unroll` + `interleave` came in; `unroll` alone closes it. O0 map twin = 11.8x.
- enum_match under the light pipeline: random-parity branch where O2 forms a cmov, and the loop keeps its overflow
  check (no indvars); `gvn`, `jump-threading`, `licm` added one at a time: still 2.2x.

Compile, 100k (gen_project), ms:

| Paired cold, 5 rounds, median | wall | codegen CPU (summed object_generation) |
|-------------------------------|-----:|------:|
| O0                            | 1375 | 4287  |
| O1 shipped                    | 2465 | 28487 |
| O2                            | 2451 | 32938 |
| light inline pipeline         | 1921 | 19540 |
| per-pair O1 / O2              | 0.93x | 0.86x |

| benchmark_builds 100k, min of 3 | O0 | O1 | O2 | clang++ -O1 twin | clang++ -O2 twin |
|---------------------------------|---:|---:|---:|---:|---:|
| one-body                        | 366 | 461 | 439 | 1503 | 437 |
| public                          | 402 | 559 | 569 | 5288 | 582 |
| cold                            | 1329 | 1987 | 2157 | 41366 | 5334 |
| no-op / link-only               | 60 / 392 | 96 / 434 | 38 / 343 | 28 / 145 | 13 / 115 |

- Gate: one-body 0.46 s (1-2 s gate met); kernels <= 1.08x O2 (<= 2x met); budgets row = O2 cells (fast-builds.md).
- The LLVM O1 cliff: `default<O1>` with PassBuilder LoopUnrolling off -> SelectionDAG time 705 s summed at 100k
  (vs 26 s with it on; cg None 13 s). clang++ -O1 on the C++ twin shows the same (cold 41 s vs -O2 5.3 s), so the
  cause is upstream O1 IR shape, not our lowering. Not bisected to a pass (fast mode; debt).
- Honest read: since a3 (per-module CGUs) O2 is already cheap at 100k -> O1 buys only ~7 % wall / ~14 % codegen
  CPU. Its value = optimized dev builds with dev checks (`[profile.dev] opt-level = 1`), not speed over O2. The
  cheap levels that would beat O2 by 25-40 % (cg None, light pipeline) fail the 2x runtime gate.
- a5 nit 1 (D-P2.37), Linux, p2-a5 Release binaries (M_TOP_PAD on), arms pad vs pad + `mmap_threshold` 32 MiB:
  100k x 5: minor faults 9.1 k / 9.0 k, sys 0.22 / 0.22 s, wall 2.25 / 2.28 s. 1M x 3: faults 30.0 k / 27.7 k
  (-8 %), sys 1.84 / 1.71 s, wall 22.8 / 22.8 s, RSS 4.88 GB both. The pinned 128 KiB threshold costs nothing
  measurable -> no extra mallopt.
- a5 nit 2 (D-P2.38): lld opted out of EcoQoS like crux / cruxc; untested against the inferred state (as a5).

### b3 parallel frontend (`p2-b3`)
- Profile first (Release, `--timings`, 32 logical CPUs): 1M one-body load_modules ~970 ms, ~700 of it serial
  filesystem probes (exists / regular / canonical / equivalent per import candidate), rest read + lex + parse;
  cold 1M: load 5.6 s, check bodies 4.7 s, reference_loans 3.7 s, signatures < 0.05 s (no DAG layering, D-P2.43).
- Scheme (P3 copies it): serial authoritative pass + speculative or per-unit work on `run_pool`, results adopted
  in the serial order. (1) Loader (D-P2.40): waves of import-path guesses (local, dependency, std, parent of
  `import m::Item`), each fetched on a worker (one `status`, `canonical` reused as weak form, entry `FileIdentity`
  once per package, bounded read, validate, lex, parse; `Stop` kept as `stopped`); the DFS walk takes them by path
  and memoizes probes; misses and unused results fall back / are released (`BodySkips::forget`). (2) Borrow
  (D-P2.42): one task per unit, marks taken first, any escape -> roll back + serial rerun. (3) Both renumber
  worker diagnostics on adoption (`adopt_failures`, `Diagnostic::sequence` is a thread_local counter), so
  `merge_diagnostics` order = serial. Workers: `frontend_workers(n)` = `-j` / `CRUX_FRONTEND_THREADS` (1 = serial).
- Windows filesystem calls serialize across threads (4 / 8 / 16 / 32 workers all ~300 ms prefetch): the win
  there came from fewer calls per file, not threads.
- Result (paired A/B vs 01666b19, `benchmark_builds.py --wait-idle 25 --max-wait 60 --clock cpu`, 3 samples,
  ALL CONTENDED: lane 1 a3 + other lanes' ctest on host): wall 100k one-body 424 -> 301 ms, 100k cold
  2.80 -> 2.13 s, 1M one-body 2.71 -> 1.73 s, 1M cold 13.7 -> 8.3 s; CPU 1M cold 1.18x, one-body ~1.0x (threads
  cost CPU, buy wall). O2 rows (one-body 1.35x CPU) = codegen noise: the new vs base stage split shows only
  `object_generation` moved. Quiet runs: 1M one-body total 1.55 s (load 271 ms), cold 1M 19.2 -> 10.4 s with
  1 vs default threads (loans 3734 -> 190 ms, load 5568 -> 867 ms).
- Gate: diagnostics identical + ordered: `test_parallel_frontend_matches_serial` (parse / lex, semantic,
  borrow in 3 units, borrow under `--error-limit 1`, clean; 1 vs 8 threads: exit, envelope, stderr). TSan (Linux,
  WSL ext4, `build-linux.sh --tsan`, `halt_on_error=1`): differential + lazy-bodies tests and a 100k cold build at
  `CRUX_FRONTEND_THREADS=8` clean, 0 reports; full G10 suite not run.
  Gate 1M one-body < 1 s still missed: artifact_validation ~290 ms (b1) + link ~340 ms (b6) + metadata ~170 ms;
  cold 1M top serial stage = check bodies ~4 s (D-P2.41 -> P3).

### b6 + b1 (`p2-b6`, 2026-11-27, Win, Release, `--debug=none`)
- Profile 1M (2001 modules, 132 MB objects, 86 MB exe), base 3ddde137, CONTENDED: one-body ~1.5 s =
  artifact_validation 260-310, link 310-457, load 235, metadata 165, check 140, driver 72, exe_record 60,
  summary_verify 56, input_manifest 40; link-only ~1.9 s, of it cruxc's repeat of crux's no-op check 179.
- lld on the captured 1M line (`lld.py`, rsp): base 342 / NOICF 327 / NOREF ~291 ms median quiet; `/threads:1`
  357, 4 / 8 / 16 = default; `/time` ICF 15-16 ms; spawn fixed ~10 ms. -> D-P2.44 (no in-process lld), D-P2.46
  (ICF kept), D-P2.45 (link-only gate missed, c2 trigger).
- b1 kept changes (each A/B'd alone on 1M one-body, all <= 0.98x): parallel `ObjectStore::get` 261 -> 70 ms,
  + Win32 `stream_file` (one handle, no-follow open, attribute-tag check, thread-local 1 MiB block; a per-call
  1 MiB vector cost 2 s CPU in page faults) -> ~27 ms; `unit_input_digests` on the pool (memo filled serially,
  D-P2.48) 56 -> 49; executable digest reused by the input manifest 60 -> 44; metadata (source fingerprints on
  the pool, interface fingerprint from the surface memo; a parallel `interface_text` was slower, 55 -> 250 ms
  in-stage, MSVC stream contention) 165 -> 52; no-op hint (D-P2.47) link-only 1.88 -> 1.25 s.
- Result `benchmark_builds.py --baseline-crux <3ddde137> --clock cpu --wait-idle 30 --debug none,none`, 5 samples,
  medians wall / CPU (1M block quiet; 100k noop CONTENDED): 1M one-body 1464 -> 1056 ms (0.72x) / 2913 -> 2488
  (0.85x); 1M link-only 1771 -> 1194 (0.67x) / 4283 -> 3175 (0.74x); 1M noop 280 -> 241 (0.86x) / 0.91x; 100k
  one-body 252 -> 210 (0.83x) / 0.92x; 100k link-only 256 -> 209 (0.82x) / 0.84x; 100k noop 0.94x / 0.94x.
  Gates: 1M one-body < 1 s (b4) still missed by ~60 ms = link ~320; link-only 300 ms missed (D-P2.45). Release
  link-size ctest unchanged. Tests: `test_prefetch_fault_refetches` (b3 nit; fails without the `answered` guard, E0110),
  `test_noop_miss_hint_skips_cruxc_check`.

### b7 generic instance cost (`p2-b7`, 2026-11-27, Win, Release, `--debug=none`)
- Measure (Vortex seed 1, base c6709ec0, cold): 1517 CGUs, 5836 distinct instances, 25170 placed (4.31x copies,
  ~16.6 per CGU), functions_lowered 49886, IR 4.29 M, objects 63.2 MB, link input 64.0 MB, exe 26.72 MB.
- Owned (D-P2.49): per declaring unit first = +1503 CGUs ~3.9 instances each, cold CPU 1.42x paired -> global
  shards (D-P2.52): 64 shards ~91 each, 1581 CGUs, functions_lowered 30556 (-39%), IR 3.20 M (-25%), objects
  49.6 MB (-21%), link input 50.4 MB, exe 26.09 MB (-2.4%), runtime exit 131 unchanged. Shards first (D-P2.53).
- Result `benchmark_builds.py --shape vortex --baseline-crux <c6709ec0> --clock cpu --wait-idle 30`, 7 pairs,
  CONTENDED (lane 1 ctest / builds): cold CPU 52.2 -> 46.9 s (paired 0.918x), wall 8.99 -> 7.62 s median (paired
  0.991x); one-body CPU 0.980x, wall 0.971x. Earlier 7-pair global run (before shards-first): CPU 0.907x, wall flat.
- Rebase seam a3 (merged at the b-stack rebase, key `crux-cgu-9`): a3's O2 per-module CGUs go through `place_instances_in` with
  `instances_owned = false` (optimize), so they keep copies; on merge check `O2Cgus::module` sets no `instances`
  CGU and its key base carries `instances=copies`. Format: `crux-cgu-9` (b5 = 7, a3 = 8).
- Tests: `test_generic_instances_owned` (copies vs owned counts, new instance rebuilds caller + shard only,
  one `<instances>` metadata CGU), `test_generic_instances_lowered` (`hidden` only), cache tests' counters.

### b8 phase end (`p2-b8`, 2026-11-27, Win, Release, `--debug=none`)
- Kill switch `--no-incremental` / `CRUX_NO_INCREMENTAL=1` (D-P2.56): no cache reads (no no-op, no summaries,
  no CGU reuse; `cgus_reused` 0), writes kept, so the next normal build reuses the fresh state. Build still correct.
- `--verify-incremental` (D-P2.58, D-P2.60): build as asked, then clean shadow build (`--no-incremental`, fresh
  cache root, output under TEMP `crux-verify-<pid>-<n>/`); compares per-CGU digests in CGU order, then the exe.
  Match -> prints "matches a clean build", dir removed. Mismatch -> exit 1 naming the CGU / module, dir kept as
  repro dump. Costs one clean build. Two failing builds compare exit code only (D-P2.59). Windows debug exe not
  compared (D-P2.57; PDB records output path; objects compared, no-op forced off).
- `CRUX_VERIFY_INCREMENTAL=1` fix: crux passes it through and skips its own in-process no-op (it hid the verify).
- Stale-bug sweep (`test_verify_incremental`): 7 probe cases (pub const, inline body, const fn, struct field
  order, enum variant order, generic body, transitive const) all match a clean build; no new stale bug. Mutant
  `CRUX_INTERNAL_CACHE_FAULT=stale-object` shows verify catches a stale object.
- Carried (not fixed, see debt `## P2 b8`): D-P2.55 instances env outside no-op fingerprint; D-P2.20 textual
  surface names; b4 hand-kept effect list; b4s2 surface audit (interface requirements / statics / struct
  members); PDB checked by existence only; foreign-impl incremental test.
- Sign-off script `scripts/p2_signoff.py` smoke only, CONTENDED (not a verdict): 100k noop 71 ms vs cpp 46 ms,
  link-only 1067 ms vs 426 ms. Final timing waits for a quiet window (ROADMAP P2 Sign-off checklist).
- Docs: TOOLCHAIN documents both flags.

### a7 phase end, non-timing part (`p2-a7`, 2026-11-27; timing rows owed to a lead quiet window)

Security review of the a-lane (`8de355b6..ed3f42e0`: a3 CGUs + copies, a4 copy keys, a4b summaries, a5 / a6
process tuning, a6 opt-level):

| Surface | Verdict | Mitigation + test |
|---------|---------|-------------------|
| `<slot>/copies` (`crux-cgu-copies 1`) | ok | size bound before read (`copies_size_bound`: max(16 MiB, 64 KiB x CGUs)), MAC before parse, count <= bytes / 5, bases distinct, names ascending; a record only picks a key (a4 rows above) |
| CGU manifest `crux-cgu-8` | ok | `manifest_read_entries(cgus)` bound, MAC'd entries, object re-hash (P1c rules unchanged) |
| `crux-summary-3` `dep` lines | **fixed** (D-P2.61) | a dep naming the unit's own prediction was accepted (fail-closed: unit never skipped). Writer never emits it -> refused as a grammar break; hash.cpp `dep self` + `dep self after another`, seed `refuse-dep-self`, both fail on the old parser |
| `[profile.*] opt-level` (crux.toml) | ok | integer 0..2 only, else one PKG0001, value never echoed; a7 pins int64 edges, -1, 3, float, bool, array + `--opt-level=` empty / `01` / `1x` / `-1` (coverage, no bug) |
| `CRUX_INTERNAL_O1_PIPELINE` | **fixed** (D-P2.39) | raw text reached newline-joined fingerprints (`cache_slot`, link identity) -> a newline could spell another build's slot. Now printable ASCII, no space, <= 1 KiB; else keyed `-O1[!malformed]` + E9001 before LLVM; `test_o1_pipeline_override_refusals` (newline / control / space / 1.4 KiB fail on old) + grammar cases (unknown token, `cg=fast`, no pipeline) |
| `tune_process` / `tune_child` | ok | no input; best-effort syscalls (mallopt, SetProcessInformation on own / spawned-lld handle); never the user's program |

Debt sweep: `BodySummaries::taken` map<string, bool> -> unordered_set (a4b nit); O1 recipe grammar tests (a6 debt);
`incremental_fuzz.py --opt-level N` (a6 debt "no O1 fuzz") + O1 fuzz run (below).

Gates on the tip (Windows Debug + WSL Linux Debug / TSan), run on `cd1d6673` under ~70 % host load: G1 PASS, G8 PASS
(132 files; `-TidySince` re-run after D-P2.63), O1 incremental fuzz (`--release --opt-level 1`, 40 seq, 1500 lines,
5 modules) 148 ops 0 failed. G3 163 / 166, G4 157 / 161, G10 TSan 156 / 161 (0 ThreadSanitizer reports). After
D-P2.63: Linux link-size PASS, Windows link-size + perf-gate PASS, G8 `-TidySince` PASS, Linux std / incremental / lsp subset 10 / 10, sanitizer / coverage / debug / cgu subset 27 / 28
(perf-gate, below); Windows ir-sink re-run timed out at 1500 s under load (COFF path unchanged). Failures:
- lsp-incremental-full (G10 only): 600 s ctest timeout, twice (gate + isolated rerun); same test 190 s on Linux
  Debug (G4 PASS) -> TSan slowdown x host load, no race report; not compared against base under TSan. Open for the lead.
- conformance + ir-sink-equivalence (G3 + G4 + G10): only `test_std_alloc_ref_heap_path_has_no_indirect_call` (> 1 `.ll`
  since a3 per-module CGUs) -> **fixed on main 57637d06 (test expectations)** (was failing on `57f15568` / `d1e34801`); not an a7 defect.
- borrow-scaling (G3): widematch pass ratio 6.04..7.19 > 6, mixed pass / fail in isolated reruns on the tip; base
  `8de355b6` (pre-a-lane) fails worse every rerun (10.06 / 10.78 / 10.73) -> pre-existing load-sensitive, not a-lane.
- link-size (G4 + G10 Linux; Windows passes): **a-lane regression, fixed** (D-P2.63). `--why-live` showed std.fs
  `write_atomic_view` / `File.write` / `remove_file_view` kept by the CGU's one `.rodata` (switch jump tables of every
  function in it); base `8de355b6` passes, tip fails, fixed tip passes.
- perf-gate (G4 + G10 Linux, identical numbers; Windows passes): same failure on base `8de355b6` (link_input_bytes +372 KB,
  object_bytes_rehashed +367 / +388 KB): the Linux record is copied from Windows (reason line in expected.json) and
  ELF objects are larger -> pre-existing, not re-recorded here. D-P2.63 adds ~+27 KB Linux link_input_bytes (Windows
  unchanged). Owed: a real Linux record (separate step, needs a quiet run).

Quiet-window rows (owed; NOT run here, host shared with 2 builders). `scripts/p2_signoff.py` is not on main, so the
exact commands live here. Release builds of the a7 tip first: Windows `pwsh -NoProfile -File <wt>/scripts/build.ps1
-Configuration Release -SkipTests` (-> `<wt>/build-release`), Linux
`pwsh -NoProfile -File scripts/gates.ps1 -Gates G12 -Worktree <wt>` (mirror `build-linux-release`). Quiet check =
`\Processor(_Total)\% Processor Time` (a5 lesson), Windows terminal in the foreground (EcoQoS, D-P2.34).

1. a5 Win / Linux 1M + 100k cold O2 pair, 3 rounds, interleaved per round (Win round, then Linux round):
   - Win: `python scripts/benchmark_builds.py --crux <wt>/build-release/crux.exe --work C:/repos/tmp/a7q/win
     --label p2-a7-o2-win --sizes 100k,1M --opts O2 --opts-1m O2 --scenarios cold --tools crux --samples 1
     --samples-1m 1 --wait-idle 10 --max-wait 1800 --quiet-cpu 10`
   - Linux (mirror path from `gates.ps1 -MirrorOnly`): `wsl bash -lc "cd <mirror> && python3
     scripts/benchmark_builds.py --crux build-linux-release/crux --work ~/tmp/a7q/lin --label p2-a7-o2-linux
     --sizes 100k,1M --opts O2 --opts-1m O2 --scenarios cold --tools crux --samples 1 --samples-1m 1"`
   - x3 rounds; gate: 1M Linux / Win median <= 1.25x (estimate ~1.08x, Notes `### a5`).
2. a6 O1 / O2 quiet rows, Windows 100k, paired:
   - compile: `python scripts/benchmark_builds.py --crux <wt>/build-release/crux.exe --work C:/repos/tmp/a7q/o1
     --label p2-a7-o1 --sizes 100k --opts O0,O1,O2 --scenarios one-body,public,cold,noop,link-only --samples 3
     --wait-idle 10 --max-wait 1800 --quiet-cpu 10` (C / C++ twins included: `--tools` default)
   - runtime: `python scripts/benchmark_runtime.py <wt>/build-release/cruxc.exe --work C:/repos/tmp/a7q/rt
     --crux-variant o1=--opt-level=1 --samples 7 --wait-idle 10 --max-wait 1800` (gate: O1 / O2 <= 2x per kernel)
   - gate: one-body O1 1-2 s, rows quiet (0 contended samples) -> replace the CONTENDED a6 tables.
3. phase_bench record: `python scripts/phase_bench.py --crux <wt>/build-release/crux.exe` (memory
   `bench-1m-o0-only`: 1M O0 only); then budgets re-fit, tighten only (`benchmarks/budgets.json`).
4. Ask the user: re-enable 1M O2 rows in the T1 bench (1M O2 cold ~20 s since a3).

### P2 Final Sign-Off & Benchmark Summary (2026-12-01)
Artifacts saved under `benchmarks/performance/2026-11-30/`:
- **Phase record (`windows-phase-record.json`, exit 0 — `0.14x–0.90x` vs `2026-11-28b`)**:
  - `10k O0`: cold `199.2 ms`, public `140.3 ms`, one-body `135.0 ms`, link-only `113.9 ms`, noop `20.2 ms`.
  - `100k O0`: cold `860.2 ms`, public `308.6 ms`, one-body `239.7 ms`, link-only `228.1 ms`, noop `40.0 ms`.
- **Sign-off runs (`p2_signoff.py` on `d925b061c`, medians in ms)**:
  - `classic-100k O0`: cold `845.7` (C++ `4052.9`), public `264.9` (C++ `478.0`), one-body `229.6` (C++ `367.8`), link-only `216.2` (C++ `122.0`), noop `39.2` (C++ `14.0`).
  - `classic-1m O0`: cold `6875.7` (C++ `47663.6`), public `1581.6` (C++ `2473.1`), one-body `1231.7` (C++ `653.6`), link-only `1380.8` (C++ `401.1`), noop `248.6` (C++ `29.6`).
  - `vortex-build O0`: cold `6557.2` (C++ `32936.3`), noop `163.9`, one-body `4637.1`, public `4875.4`, link-only `5313.4`.
  - `vortex-test O0`: cold `6594.0` (C++ `34823.4`), noop `226.8`, test-body `4449.4`.
  - `vortex-debug (full)`: one-body `4736.2` (C++ `673.1`).
- **`P2 a7` Windows & Linux `O1` / `O2` Release (`20/20 PASS` on each host)**:
  - Windows (`e9a2a5b7e`): `10k O1` cold `308`, one-body `237`, public `189`; `10k O2` cold `314`, one-body `252`, public `203`; `100k O1` cold `1534`, one-body `357`, public `506`, link-only `238`, noop `41`; `100k O2` cold `1742`, one-body `387`, public `511`, link-only `241`, noop `39` ms.
  - Linux (`7b09f65f7`): `10k O1` cold `286.6`, one-body `184.8`, public `153.6`; `10k O2` cold `324.2`, one-body `207.5`, public `173.6`; `100k O1` cold `1877.4`, one-body `337.1`, public `464.0`, link-only `175.2`, noop `12.2`; `100k O2` cold `2210.5`, one-body `362.5`, public `499.0`, link-only `158.6`, noop `12.2` ms.
- **One-body acceptance (user 2026-11-30)**: `100k` one-body at `229.6–239.7 ms` meets the user's accepted `< 300 ms` bar; `benchmarks/budgets.json` is kept unmodified (not loosened) so future gains can tighten further cleanly.
