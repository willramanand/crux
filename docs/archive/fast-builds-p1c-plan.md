# Fast builds P1c plan: steps 12-16 (parallel + incremental codegen)

Builder-ready breakdown of `fast-builds.md` steps 12-16 (ROADMAP.md:78, 0.3.13). Parent doc wins on goals; this doc
wins on sub-steps, seams, tests, calls D33-D43. Starts after P1b 11d (0.3.12). One builder per sub-step (= one
commit). Seams cite main @5e4e7da; locate by symbol if off.

## Problem
- One LLVM module per program: `lower()` module.cpp:167 runs `Backend::run` :97-158 over every unit into one sink;
  driver main.cpp:726-808 = one context, one module, one `module.o`, one thread.
- Program-wide names: `@.source.<index>` module.cpp:111, `crux_user_drop_<N>` types.cpp:64, `@.resource_type.<N>`
  types.cpp:52, labels / counters never reset (builder.hpp:482, builder.cpp:556, :915). All fns `internal`
  (abi.cpp:98, module.cpp:6). Every signature + every type of every unit declared eagerly (module.cpp:102,
  types.cpp:72-95).
- Key = every source byte (`program_inputs` modules.cpp:418, key main.cpp:584-588) -> any edit = full rebuild.
  No-op still runs the whole frontend (main.cpp:444-507) before the key check (:642-658).
- FNV fingerprints (source.cpp:402-443) are forgeable. Default cache root sits inside the project
  (`.crux/compiler`, main.cpp:323, project_main.cpp:341-349) -> a cloned tree can ship a poisoned cache.

## Approach
12a: CGU = module, per-CGU names + linkage, serial loop over CGUs. 12b: buckets for > 64 KB + link rsp.
13: worker pool. 14a: BLAKE3 + keyed MAC + deep interface hash. 14b: per-CGU store + manifest v4.
14c: security review. 15: no-op input manifest. 16: differential fuzz + phase end.

## Calls (planner defaults; user may overrule)
33. D33 (12a): CGU = one module, O0 only. O2 stays one whole-program CGU (cached as one) until P2 step 20 data;
    keeps kernels + cross-module inlining. Alt: per-module O2 CGUs now (parent Calls 8 provisional).
34. D34 (12a): linkage. `pub` fns + destructors `external hidden`; other fns `internal`; drop helpers
    `crux_drop$<type name>` `linkonce_odr hidden` + comdat any (full type name: no collisions). Data (panic text,
    type labels, constants of imported units as private copies, `@.source`) `private` per CGU -> no COMDAT data, so
    D25 stays inert. C API has no dso_local setter; hidden implies it (GlobalValue::isImplicitDSOLocal).
    Alt: helpers `internal` per CGU (duplicate code, no comdat header).
35. D35 (12a): `--emit-llvm` writes `ir/<cgu-index>.ll` per CGU; `ir_snapshot.py` concatenates them in CGU order.
    Failed dump = failing CGU's text under the existing fixed name. Alt: one merged `.ll` via `llvm-link`.
36. D36 (12b): bucket rule: source bytes > 65536 -> K = ceil(bytes / 65536); fn -> `fnv_pair(link_name).first % K`
    (source.cpp:410; partition parameter, not security). All fns of a bucketed module `external hidden`.
37. D37 (13): `-j N` on cruxc + `crux build` pass-through; default min(hardware_concurrency, CGUs). One
    LLVMContext + module + TargetMachine per CGU task (memory freed per CGU, deterministic). Workers reserve
    `frontend_stack_size` (stack.hpp). Stages `llvm_ir` / `object_generation` = summed per-CGU ms, new
    `cgu_codegen` = pool wall; timings stays 0.2 (additive). Alt: context per worker.
38. D38 (13): perf gate: `-j1` paired CPU ratio <= 1.10 vs base (Calls 1 unchanged); `-jN` judged on wall vs
    budget (uncontended rows); `-jN` CPU recorded, not gated (parallel overhead expected).
39. D39 (14a): BLAKE3 vendored C (latest 1.x tag, sha256 MANIFEST). `fingerprint` / `file_fingerprint` -> BLAKE3;
    `lock_fingerprint` stays FNV (persisted in crux.lock). Secret = 32 bytes per user; wrong size -> regenerated
    (old caches miss). Test-only `CRUX_INTERNAL_CACHE_SECRET_FILE` (absolute path).
40. D40 (14b): store `<cache_root>/objects/<hex64>.o`, shared by slots; manifest per slot:
    `crux-cgu-manifest 4\nmac <hex64>\n` + `cgu <key hex64> <digest hex64> <size>\n`* + `exe <hex64>\n`; MAC =
    keyed BLAKE3 of the bytes after the mac line. Reused objects re-hashed every build (no mtime trust). No GC in
    P1c (store grows) -> ROADMAP P2 item "cache GC". Alt: per-slot store.
41. D41 (14b): CGU key = keyed BLAKE3("crux-cgu-1", build id main.cpp:558, LLVM identity :546-562, target JSON,
    opt, trace, emit_llvm, unit path + package_id + runtime_path + module name, source bytes, entry flag, bucket +
    K, deep hash of each direct import). Fault-injected builds never read / write the store.
42. D42 (15): no-op manifest records every file read and every probe (negative lookups too); hit -> checks
    reported `passed`, metadata.json untouched, LLVM not loaded (no warnings exist to replay: errors only).
43. D43 (16): phase passes on O0 cold + no-op budgets (10k / 100k) + exact CGU reuse counts. One-body / public
    rows recorded; misses -> call with data (frontend scale moved to P2); never loosened without user.
55. D55 (12a, builder default): whole-program CGU (O2) keeps every function + drop helper `internal` (no
    cross-CGU refs -> O2 IR = pre-12a modulo names); `@.source.<i>` there, `@.source` per module CGU. A module
    with no functions is still a CGU (one object; cgus_built = modules at O0). Entry point + fault injections in
    unit 0's CGU. Alt: drop empty CGUs (12b drops empty buckets only).
56. D56 (13, builder default): crash containment is per thread: only the guard's own thread + threads inside
    `CrashGuard::ThreadScope` are covered; a fault elsewhere takes the default action (POSIX signal default,
    Windows next filter). `-j 1` (or one CGU) runs on the calling thread, no pool thread. `-j 0` / non-digits ->
    E0005 (crux: PKG0001); no upper cap (workers = min(N, CGUs); threads that cannot start -> fewer).
    Alt: process-wide containment (any thread), always pool threads.
57. D57 (14a, builder default): `fingerprint` / `file_fingerprint` = full BLAKE3-256, 64 hex digits (was 2 x 16
    FNV hex). Whole-program cache slot names (main.cpp:622) grow 32 -> 64 chars; old slots orphaned (14b replaces
    them). Alt: 128-bit truncation, 32 hex.
58. D58 (14a, builder default): cache-key file mode = owner only: POSIX 0600 (dir `crux` 0700); Windows protected
    DACL `O:<user sid>D:P(A;;FA;;;<user sid>)`, SID read from the process token (TokenUser): owner + one full-access
    ACE for the user, nothing inherited, no SYSTEM / Administrators ACE. Not `OW` (OWNER RIGHTS): an elevated admin
    token owns new files as BUILTIN\Administrators, so a later non-elevated run of the same user could not read the
    key. Test reads owner + DACL back (protected, 1 allow ACE, user SID). A non-regular file at the key path -> error
    (not replaced). Alt: inherit the `%LOCALAPPDATA%` ACL.
59. D59 (14b, builder default): `--emit-llvm` builds never read / write the store or the manifest (like fault
    builds, D41): IR text comes from lowering, so every CGU is rebuilt; a later default build (hit or miss)
    removes the stale `ir/`. Alt: store `.ll` beside `.o` per key and reuse both.
60. D60 (14b, builder default): manifest retention: current CGU entries, then the previous manifest's other
    entries (most recent first) up to `min(100000, max(4096, 4 x CGUs))`, so reverting an edit reuses the earlier
    objects (every one still re-verified). Store unbounded (GC = P2). Alt: current entries only (revert rebuilds).
61. D61 (14c, builder default): manifest read bound scales with the build: entries = min(2^20, max(2 x CGUs,
    100000 = D60 ceiling)), bytes = 158 + 148 x entries (<= 14.8 MB < 16 MiB for any program of <= 100000 CGUs,
    proportional above). A slot whose program shrank by more than half (and is > 100000 CGUs) gets a full miss +
    rewrite once. > 2^20 CGUs: no manifest written (stale one removed), stderr note, every build rebuilds.
    Alt: fixed 16 MiB (= ~113k entries: caching would stop for larger programs, an arbitrary cap).
62. D62 (14c, builder default): cache key reuse checks: POSIX key owned by euid, mode & 077 == 0; key dir `crux`
    owned by euid, not group / world writable (0755 ok); Windows key owner == token user (dir ACL inherited, not
    checked). Mismatch -> error naming the fix (remove / chmod), never silent regenerate (a drvfs / FAT home where
    modes cannot hold errors every build: set `XDG_CACHE_HOME` to a native fs). Win denied replace
    (ACCESS_DENIED / SHARING_VIOLATION) = lost race, retried within the 16 rounds (a concurrent reader holding the
    wrong-size key open, no FILE_SHARE_DELETE, also fails a replace); only a denial on the last round -> error
    "access denied" (~80 ms for a read-only key). Alt: regenerate a too-open key (silent cache loss), error on the
    first / second denial (rejected: 14c review, breaks the concurrent-regenerate race). Another user's key / dir
    while euid 0 (sudo keeping HOME): message says leave it, give root its own cache (`XDG_CACHE_HOME`, `sudo -H`),
    never "remove it" (would wipe / take over the invoking user's cache).
63. D63 (14c, lead): concurrent regeneration of a wrong-size key may diverge: replace is not compare-and-swap (Win
    `MoveFileExW` REPLACE_EXISTING, POSIX `rename`), so racers A + B both read WrongSize, A publishes KA + returns
    it, B overwrites with KB. A builds with KA, disk holds KB -> A's manifest / objects fail MAC on the next build
    -> at most one extra full rebuild per divergent racer; no security effect (both keys secret, owner-only). Every
    later call returns the on-disk key. A key the reader cannot open (Win: replace in flight) = retried, error only
    if it lasts all 16 rounds. Missing-key creation stays create-new (all racers agree). Alt: lockfile / handle CAS
    (rejected: machinery for a one-time cache loss on a rare path).
64. D64 (15): input manifest = slot file `input-manifest`, own MAC domain, length-prefixed fields, strict canonical
    grammar; read bound = `metadata_size_limit()` (256 MiB; a 1M-line project's records stay far below). Alt: bound
    from the recorded file count (unknown before reading).
65. D65 (15): request slot = CGU slot keyed by the requested output: with `-o` the same dir; default output (no
    `-o`) = slot keyed by "" + working directory in the context; the resolved output is recorded in the manifest
    (it is named after the entry module, whose bytes are checked). Alt: resolve the entry module name before the
    fast path (needs a parse).
66. D66 (15): context = keyed digest of toolchain + linker env, runtime, target, options, trace, source path,
    absolute module root / output / cache root, `CRUX_INTERNAL_*` limits, and the source plan as resolved (plan
    re-read on the fast path; identity + packages + roots + entries + deps), not the plan path (`crux build` writes
    a fresh temp path each build).
67. D67 (15): reads logged implicitly: every loader read becomes a unit, the driver records units (path, size,
    keyed digest of the compiled bytes); probes logged explicitly (`Program::inputs_log`: exists / regular /
    canonical / weakly-canonical / equivalent, negative answers too) and replayed by value.
68. D68 (15): the fast path is skipped for `check`, `--emit-llvm`, fault-injection envs, missing LLVM / linker; it
    verifies exe + CGU manifest digests, never the object store (a damaged object surfaces on the next CGU-path
    build). Any exception or mismatch = miss into the unchanged slow path; manifest written last under the output
    lock, removed when the build bypassed the store.
69. D69 (15): diagnostic order: the source plan is read (and fails, E0005) before the entry source is read;
    missing LLVM / linker still reported after the frontend, as before. Alt: keep plan after entry (fast path
    could not use the resolved plan).
70. D70 (15, resolved by lead: option a): the no-op check runs inside crux.exe; cruxc is spawned only on a miss
    (or when crux cannot decide). Why: the first G9 run missed 20 / 40 ms by 3 ms (23 / 43 medians vs 85 / 651
    on main) while cruxc's own hit was ~4 / ~17 ms: the rest was two process starts (crux.exe -> cruxc.exe,
    ~11 ms each at 10k). (a) removes one start and keeps the budget (D43, never loosened); (b) start cost is
    mostly the OS loader, (c) blocks P1c, (d) is user only. Exactly one implementation: `src/noop.*` (static lib
    `crux_noop`, no LLVM) used by both; parity test per no-op case. Kept in STATE User review.
71. D71 (15b): the input-manifest context names cruxc by its file (absolute path, size, mtime), like LLVM (D19),
    instead of `CRUX_BUILD_ID` + the embedded runtime digest: crux cannot read those without running cruxc, and
    the file covers both. A rebuilt cruxc = one miss. Alt: hash the cruxc bytes (~5 MB per no-op, ms).
72. D72 (16, per D43): one-body / public totals miss their budgets at 100k (Win 761 / 749 ms, Linux 556 / 610 vs
    150 / 400) and on Windows at 10k (156 / 159 vs 100 / 150); Linux 10k meets both. Cause = frontend: Linux 100k
    one-body 418-428 ms of ~510 (load_modules ~215, typecheck ~111, reference_loans ~94); codegen + cache 34 +
    link 37 = ~72 ms, inside the sign-off's 150 ms codegen + link part. Default: budgets kept (never loosened),
    totals re-gated when the P2 frontend steps land; P1c passes on D43's O0 cold + no-op rule (met).
73. D73 (16, per D38 / the 1.10 CPU gate): Windows serial (`-j 1`) cold 10k carries ~6-9% wall over 0.3.12
    (325 vs 297 ms, 321 vs 298; Linux 0.95x). The timed gate failed at 5 samples (cold CPU 1.111 > 1.10; 15.6 ms
    ticks: 20 vs 18) and passed at 9 (1.00): tick quantization, but the margin to the bound is thin. Cause NOT
    measured; suspects: 21 objects instead of 1, per-CGU cache store, input manifest written, each also paid
    at -j 1. Default: accepted for 0.3.13 (the default build is parallel, cold wins on wall), measure first
    thing in P2 / the next perf step (per-phase `--timings` A/B at -j 1, 15+ samples, A/A) and fix or let the
    user accept it; ROADMAP P1 hardening-debt row. Kept in STATE User review.

## File map
- New: `src/codegen/{cgu,pool}.{hpp,cpp}`, `src/{hash,build_cache}.{hpp,cpp}`, `third_party/blake3/**`,
  `tests/{hash.cpp,fuzz/fuzz_manifest.cpp,fuzz/manifest/}`, `scripts/incremental_fuzz.py`,
  `docs/audits/<date>-p1c-security.md`.
- Changed: src/lowering/{module,types,abi,builder,text_sink}.cpp, src/codegen/{llvm_sink.cpp,llvm_api.def,emit.cpp,
  link.cpp}, src/{main,stack,crash,source,modules,project_main}.cpp, CMakeLists.txt, scripts/{vendor_llvm_headers.py:25,
  ir_snapshot.py}, tests/test_compiler.py, benchmarks/perf-gate/expected.json.

## Gates
G1-G9 as P1b plan "Gates" (G5 ref becomes `snap-12a` after 12a). G10 Linux TSan suite (`CRUX_SANITIZE_THREAD`).
Every sub-step: G1 G2 G7 G8; tip G3; codegen / link / thread touch + G4. Plan gap -> stop + report.

### 12a [O] Per-module CGUs, serial
- `cgu.{hpp,cpp}`: `Cgu{unit, bucket, buckets, fns}`; `partition(program, opt)` in `program.order` (D33).
- `lower(program, cgu, ...)` (module.cpp:167): only `cgu.fns`; signatures declared on first `module.callee` miss
  through a program-wide `link_name -> Function*` index built once (replaces :101-105); named types on first use
  (types.cpp:72); imported constants copied per D34 (types.cpp:97-104); `emit_entry_point` (abi.cpp:231) only in
  unit 0's CGU; drop queue per CGU (module.cpp:141).
- Names: `@.source` (module.cpp:111); `define` resets label / counter ids (builder.cpp:522); labels + helpers D34.
- Sinks take `linkonce_odr`, visibility, comdat: TextSink :94, LlvmSink llvm_sink.cpp:422-431 (+ `LLVMSetVisibility`,
  `LLVMGetOrInsertComdat`, `LLVMSetComdat` in llvm_api.def; `llvm-c/Comdat.h` added to vendor ROOTS + MANIFEST).
- Driver main.cpp:726-808 loops CGUs: verify + emit each -> `staging/cgu-<i>.o`; link all; lld-link `/Brepro`.
  Sink check per CGU (:767-795). Counters summed; re-record expected.json "P1c 12a per-module CGUs".
- Check: suite O0 + O2; G5 re-freeze (diff vs `snap-10a-d26` = names / linkage / decls only); test
  `test_cgu_objects_deterministic` (10k: cgus_built 21 = 20 units + main; 5 cold builds -> all objects + exe sha256 equal);
  `objdump -dr`: no GOT-indirect cross-CGU call or load.
- Stop if: per-thread interning (crux.hpp:382-385) makes output depend on lowering order; a cross-unit fact
  lowering reads is absent from `interface_text` (checker.cpp:3093) -> list it for 14a.
- Link response file (pulled forward from 12b: per-module objects alone pass Windows' 32767-char argv at ~300
  modules under a deep cache path): `link_command` (link.cpp): joined argv > 30000 chars -> `staging/link.rsp`
  (one quoted arg per line), argv = linker + `@rsp`. Test-only `CRUX_INTERNAL_LINK_RSP_THRESHOLD=N` forces it.
  Check: 301-module case links; full suite with threshold 0 green (Win + Linux).

### 12b [S] Buckets
- `partition`: D36; empty buckets dropped; order (program.order position, bucket).
- Check: generated 200 KB module -> cgus_built == modules + 3, exit == O2 build.

### 13 [O] Parallel lowering + codegen (gating)
- `pool.{hpp,cpp}`: generalize `start_and_join` (stack.cpp:93-120) to start N workers with `frontend_stack_size`.
- On main before the pool: `initialize_target` (emit.cpp:36), `LlvmFatalScope` once. Per worker: new
  `CrashGuard::ThreadScope` (POSIX sigaltstack per thread, crash.cpp:137); first fault wins (atomic), others park.
- Results by CGU index; first error = lowest index; counters summed after join. Capability `parallel_codegen`.
- Audit Program writes during lowering (memo maps crux.hpp:786-789, interning): precompute serially or per-worker.
- CMake `CRUX_SANITIZE_THREAD` (Linux Clang, excludes CRUX_SANITIZE), LLVM-C suppressions file if needed.
- Check: `-j1` vs `-j8` objects + exe byte-identical (10k + conformance sample); G10 clean; fault `llvm-crash` /
  `llvm-fatal` in CGU k at `-j4` -> E9001, exit 70 / 1, 2nd build ok. RED: POSIX worker without ThreadScope ->
  signal exit. G9 vs main-before-12a on 100k cold O0 per D38 (budget 1000 ms).

### 14a [S] BLAKE3 + keyed MAC + deep interface hash
- Vendor blake3.{c,h}, blake3_{dispatch,portable,sse2,sse41,avx2,avx512}.c, blake3_impl.h, LICENSE_A2 / _CC0,
  test_vectors.json, MANIFEST; `enable_language(C)`, lib `crux_blake3`, per-file SIMD flags as upstream CMake.
- `hash.{hpp,cpp}`: one-shot + streaming `Hasher`, keyed, hex; source.cpp:421-443 switch per D39.
- `cache_secret()`: `%LOCALAPPDATA%\crux\cache-key` / `$XDG_CACHE_HOME` (else `~/.cache`)`/crux/cache-key`; exact
  32 bytes; else BCryptGenRandom / getrandom -> unique temp (0600, CREATE_NEW / O_EXCL) -> rename; race loser re-reads;
  `require_no_links` on the directory chain.
- `deep_interface_hash(program, unit)` = BLAKE3("crux-deep-1\n" + interface_text + deep hex of each import by unit
  index), memoized. Not wired into the cache yet.
- Check: ctest `hash`: all vendored vectors (hash + keyed); streaming == one-shot at 1023 / 1024 / 1025 bytes;
  secret create / reuse / regenerate / link refused; gen `--edit layout` 2 imports deep changes importer hash,
  `--edit body` does not. G4; G7 unchanged.

### 14b [O] Per-CGU cache + manifest v4
- `build_cache.{hpp,cpp}`: key (D41), manifest read / write (D40), store get (regular file, size == record, keyed
  hash == digest) / put (unique staging + rename; existing name kept).
- Driver: frontend -> partition -> keys -> reuse verified objects -> pool builds misses -> put -> link when any CGU
  rebuilt or exe digest differs -> manifest replaced last under the output lock (main.cpp:617-619).
- Remove whole-program key :584-588, `inputs` / `artifacts` (:622-658, :834-850); metadata.json 0.2 (CGU name, key,
  digest, reused) :865-890; `crux-cache-5`; capabilities + `module_incremental_cache`, - `whole_source_cache` (:78).
- Check: 10k body edit -> built 1, reused 19; public / layout -> built == self + transitive importers (from
  project.json); revert -> all reused; exe deleted -> link only. RED: shallow hash (interface_text only) -> layout
  test exe differs from clean build. G3 G4; G7 re-record.

### 14c [O] Security review (cache = untrusted input)
- Audit doc, one test per row, each shown failing with its check disabled:
  - manifest: `read_bounded` 16 MiB; MAC compared constant-time before parsing; <= 2^20 entries; exact grammar
    (hex only, size <= 2^40, no paths); any failure -> full miss + rewrite, never crash.
  - store: names hex digests only; `require_no_links` covers `objects/` (extend main.cpp:603-616); `symlink_status`
    regular file; streamed hash.
  - foreign cache (tree copied between two secrets) -> 0 reused; forged exe beside valid manifest -> relinked.
  - interrupted write (`CRUX_INTERNAL_CACHE_FAULT=before-manifest`) -> next build correct.
  - link argv built from cache root + hex only. Same-user swap between verify and link: out of scope (parent Risks).
- `fuzz_manifest.cpp`: libFuzzer (Linux) + ctest `fuzz-replay-manifest` over `tests/fuzz/manifest/` (valid,
  truncated, oversized, bad MAC, duplicate keys, non-hex). 10 min Linux run; findings -> regressions.
- Check: G3 G4 + fuzz log.

### 15 [O] No-op input manifest (gating)
- Loader logs reads (modules.cpp:152) + probes (:102-108, :134, :200, :344, :356) into `Program::inputs_log`.
- Slot `input-manifest` (MAC'd, 14c bounds code): toolchain + env (main.cpp:546-578), options, source plan bytes,
  canonical module_root, files (path, size, keyed hash), probes (path, result), exe digest, CGU manifest digest.
- Fast path before main.cpp:444: all equal -> D42, stage `input_manifest`. IR off by default: done (D21).
- Check: no-op counters (functions_lowered 0); edit + mtime restored -> rebuild; touch-only -> no frontend stage;
  new `.crn` counterpart -> E0115; new file shadowing a symbol import -> rebuild. RED: probes unlogged -> stale hit.
  `test_noop_build_does_not_load_llvm` kept. G7 re-record; G9 no-op 10k / 100k vs 20 / 40 ms (`crux build`).

### 16 [O] Phase end: differential fuzz
- `incremental_fuzz.py`: seeded, 500 sequences x 1-6 ops (gen body / public / layout / leaf, revert, touch,
  mtime-kept edit, add / drop import) on 10k; each op: incremental vs clean (fresh `--cache-root`) -> exit +
  stdout, objects, exe equal; failure -> seed saved as regression. ctest `incremental-fuzz-smoke` (10, fast).
- G9 `benchmark_builds.py` Win + Linux vs 0.3.12, 10k / 100k / 1M, O0 + O2; perf-gate-timed; budgets per D43.
- CMakeLists:2 -> 0.3.13; PERFORMANCE, TOOLCHAIN.md:81, ROADMAP P1c, parent notes + Calls 11 -> D33 / D36.
- Check: G3 G4 G10, Release suite O0 + O2, fuzz log committed.

## Format-bump plan
0.3.12 -> 0.3.13 at 16. `crux-cache-4` -> `crux-cache-5` at 14b (12a / 13 slot changes covered by build id).
metadata.json 0.1 -> 0.2 at 14b. Timings stays 0.2 (`cgu_codegen` 13, `input_manifest` 15). Capabilities:
+ `parallel_codegen` (13), + `module_incremental_cache` / - `whole_source_cache` (14b). expected.json re-recorded
at 12a, 14b, 15. Snapshot re-freeze 12a only. Diagnostics unchanged.

## Builders + order
- Opus `builder`: 12a, 13, 14b, 14c, 15, 16. Sonnet: 12b, 14a. Reviewer high: all except 12b / 14a (medium).
- Order: 12a -> 12b -> 13 -> 14a -> 14b -> 14c -> 15 -> 16. 14a may run beside 12b-13 when parallel lanes are on
  (disjoint files except CMakeLists).

## Implementation notes

### 12a (branch `p1c-12a-cgu`)
- Slot layout: `cgu-<i>.o` per CGU (i = position in `partition().cgus`), `ir/<i>.ll` under `--emit-llvm`; stale
  higher indexes + pre-12a `module.o` / `module.ll` removed at publish; `failed-module.ll` = failing CGU's text.
  Key stays `crux-cache-4` (build id covers it, Format-bump plan). Hit -> `cgus_reused` += CGU count.
- O0 CGU count = module count incl. main (10k: 20 units + main = 21, not 20 as `### 12a` said); empty modules keep
  an (empty) object (D55). Entry point + IR fault hooks (ir-text / verify / crash / abort) live in CGU of unit 0 /
  CGU 0. One `LlvmFatalScope` over the loop; stage times `+=` per CGU.
- Cross-CGU: callee miss -> `ModuleBuilder::resolve` -> `declare hidden` (full signature + attrs); imported
  constants -> `private` copy under the same name; named types on first use (`IrTypes::on_named`).
- `crux_drop$<type>` names hold spaces / parens / `<>` (`own (m.T)`): TextSink quotes `@"..."` (`\XX` for `"`, `\`,
  controls), comdat `$"..." = comdat any`. Objects: Windows direct `REL32`, Linux `PLT32` / `PC32`; 0 GOT relocs.
- Stop-if checks clean: interning is name-keyed (output order-independent; 5 cold 10k builds byte-identical incl.
  exe with `/Brepro`); every cross-unit fact lowering reads (layouts, pub signatures, pub constants, destructor
  flag -> link name) is in `interface_text`.
- G5 re-freeze `snap-12a` vs `snap-10a-d26` (sink check on), classifier `C:\repos\tmp\p12a\classify.py` (scratch):
  2360/2362 files differ, 0 residue after classes: names 2360 (`@.source.<i>` -> `@.source`, drop helpers by
  body), linkage 2360 (`internal` / `hidden` / `linkonce_odr hidden` + comdat, `private` constant copies),
  labels 1394 (per-function `%bN` / counter renumbering), decls 570 (`declare hidden`, `$x = comdat any`, named
  types + `@.source` / constants no function in the CGU uses). First freeze missed 2 files:
  `run-c5wldbwe/case_1` (301 modules) -> lld-link argv > 32767 chars at the snapshot's deep paths -> "cannot
  launch" E9000 -> link response file pulled into 12a (below). Re-frozen `snap-12a` complete: 2362 files, status
  == `snap-10a-d26` for all 4038 fixtures; the 2360 earlier files byte-identical to the first freeze; the 2
  `case_1` files (plain + trace) == `snap-10a-d26` after the same classes (302 defines each).
- Link response file: `link_command(objects, output, response_file)`; length = quoted args (Windows rules, as
  `process()` quotes) joined + 1 each. > `link_response_threshold()` (30000; `CRUX_INTERNAL_LINK_RSP_THRESHOLD`
  via `environment_value`, bad value -> default) -> `response_file` written, argv = linker + `@path`. Quoting by
  host: Windows -> CommandLineToArgvW rules (lld-link default tokenizer), else GNU (ld.lld default on a non-Windows
  host: `\` escapes `\` / `"`, newline kept inside quotes). cruxc passes `staging/link.rsp` (staging checked by
  `require_no_links` before creation, emptied, under the output lock; removed with staging); llvm-smoke passes
  `link-<level>.rsp` beside its object. Not in the artifact fingerprint (only exe + objects + IR).
  Test `test_link_response_file`: 301 modules under a deep `--cache-root` (E9000 with the threshold raised past
  the line = old behaviour) + threshold 0 / 1e6 through paths with spaces (POSIX: also `"`, `\`, `'`).
  Suite with threshold 0: Win full ctest 34/34; Linux Debug ctest green except (`perf-gate-timed` skipped as
  usual) `project-tool` `test_migrate_refuses_directories_it_cannot_inspect` failed (known WSL drvfs gotcha, unrelated).

### 12b (branch `p1c-12b-buckets`)
- `partition` (cgu.cpp): bytes = `unit.source->text.size()`; > 65536 -> K = ceil(bytes / 65536); fn bucket =
  `fnv_pair(link_name).first % K` (`fnv_pair` moved out of source.cpp's anonymous namespace, declared in crux.hpp).
  Empty buckets dropped; a bucketed unit with no functions keeps bucket 0 (every unit has a CGU). `Cgu::bucket`
  keeps its original number (may skip). Slots `cgu-<i>.o` unchanged (i = position in `cgus`).
- Linkage: `Backend::linkage` -> `hidden` for every fn when `cgu.buckets > 1` (private fns are called across
  buckets; resolved through `partition.functions` -> `declare hidden`). Constants / `@.source` / drop helpers: as
  12a (private per CGU / linkonce_odr comdat), so each bucket carries its unit's private constant copies.
- Entry point + fault hooks: new `Cgu::entry` (whole-program CGU, else the first CGU of unit 0) replaces
  `unit == 0 && bucket == 0` (bucket 0 may be dropped).
- Test `test_buckets_large_module`: 200000-byte module, 3000 private fns calling `g(i/2)` across buckets -> O0
  `cgus_built` 5 (= 2 modules + 3), O2 1, both exit codes == expected.
- G5 vs `snap-12a` (sink check on): the corpus has > 64 KB modules (the 4038-fixture runs `fe1g11hz`, `5zf57swf`
  ...), so 76 of 2362 IR files differ + index (compiler path only; status identical for all 4038). Classes,
  checked by `C:\repos\tmp\b12\classify2.py` (scratch): same define set + bodies per function; linkage
  `internal` -> `hidden`; decls (`declare hidden`, headers, `@.source`, named types) of the extra CGUs; per-CGU
  counters (`@.resource_type.N` renumbered per bucket). Re-frozen `p6-snap/snap-12b` (the G5 ref from here on).
- `test_aggregate_scratch_reuse` (+ 3 sibling sites) found a function by `ir.index("@name(")`: a bucketed module
  declares a callee in an earlier CGU than its definition -> `function_body()` matches the `define` line.
- 12a review nits folded in: comments 12b -> 12a; `link_response_threshold` rejects a non-digit first char
  (strtoull skipped spaces, " -1" wrapped); 301-module test proves the response file was needed (Windows: same
  build with threshold 1e6 fails E9000; POSIX has no 32767 limit, so no such proof there).

### 13 (branch `p1c-13-parallel`)
- Threads: `run_on_frontend_threads(n, body)` (stack.cpp; `run_on_frontend_stack` = n 1) starts up to n threads
  with the frontend reservation + budget, stops at the first that cannot start, joins all. `run_pool(workers,
  count, task)` (codegen/pool.cpp): atomic next index (increasing), `lowest_failed` atomic min -> no index above
  a failure starts; per-index exception_ptr; 0 threads started (or `CRUX_INTERNAL_STACK_THREAD=fail`) -> caller
  drains in order. Each worker holds a `CrashGuard::ThreadScope`.
- Crash: `guarded` thread_local (POSIX `initial-exec`, read in the handler); CrashGuard ctor + ThreadScope set it.
  Unguarded POSIX thread -> SIG_DFL + re-raise; Windows filter -> CONTINUE_SEARCH, abort handler returns (D56).
  `claim_report()` (atomic exchange) in write_crash + crash_fatal_error: first fault writes + exits, later park
  (pause / Sleep). ThreadScope POSIX = own 64 KB sigaltstack (`install_alternate_stack`, shared with the guard).
- Driver (main.cpp): before the pool `settle_lowering_memos(program)` + `initialize_llvm_target(triple)`, guard +
  `LlvmFatalScope` already up. `build_cgu(i)` writes only `outcomes[i]` + its staged files (`cgu-<i>.o`,
  `ir/<i>.ll`); after the join, in CGU order: stage ms `+=`, rethrow escaped, counters `+=`, reject / sink
  mismatch / emit error -> same diagnostics as 12b. `cgu_codegen` = `run_pool` wall. Workers = `-j` (min CGUs)
  else `default_workers` = min(hardware_concurrency, CGUs).
- Program writes audit: lowering's only write through `const Program&` was `contains_array`'s
  `nominal_contains_array` emplace (abi.cpp:12). Now `nominal_contains_array(name, enum)` memoizes structures /
  enumerations only (other names: false, no write) and `settle_lowering_memos` fills every structure +
  enumeration first -> workers only `find`. `type_facts` / `result_position_memo`: checker only. Interning
  (source.cpp `type_table`, thread_local): lowering builds no composite types (grep: no `Type::compose/array/
  result`, `canonical_type` in src/lowering, src/codegen). `nominal_layouts`: `at` only. llvm_api / ir.cpp
  tables: magic statics, built on main first.
- Faults: `CRUX_INTERNAL_IR_FAULT_CGU=k` (test-only, decimal; past the last CGU = no fault) moves llvm-fatal /
  llvm-crash / llvm-abort into CGU k (default: fatal -> entry CGU, crash / abort -> CGU 0; ir-text stays CGU 0,
  ir-verify entry). `LoweringOptions::fatal_fault` set per CGU by the driver; module.cpp no longer gates it on
  `entry`.
- Tests: `test_parallel_codegen_matches_serial` (8 CGUs: -j1 / -j8 / -j3 objects + exe sha256 equal, counters
  equal, `cgu_codegen` present, no-thread fallback same objects, `-j 0|x|-1` E0005), `..._contains_worker_faults`
  (-j4, k = 3 / 6 x fatal 1 / crash 70 / abort 70, one E9001, next build ok; k = 8 no fault), bucket test -j1 ==
  -j8, gen-project 10k determinism over -j 1 / 8 / default / 4 / 1, bench `--crux-arg` unit test.
  RED: ThreadScope removed from the worker -> Windows llvm-crash k=3 exit 3221225477 (0xC0000005), not 70.
- CMake `CRUX_SANITIZE_THREAD` (`sanitize=thread` in identity), `build-linux.sh --tsan` -> build-linux-tsan,
  gates.ps1 G10. Bench: `benchmark_builds.py --crux-arg` / `--baseline-crux-arg` (one side, recorded
  `extra_args`). `perf_gate.py --timed` passes `-j 1` to each side whose cruxc has `parallel_codegen` (D38): at
  default -j a Debug 10k build burns 21 s CPU for 2 s wall (heap / lock contention), which hid the 3 s spin of
  `test_timed_gate_fails_on_slowed_build` (CPU ratio 1.07, gate passed; now fails as intended).
- G9 (Win, Release, 100k cold O0, 7 paired samples, uncontended, shared lease) vs afc27c2:
  `-j1` wall 2714 vs 2457 ms (1.09), CPU 2688 vs 2422 ms -> ratio 1.072 <= 1.10 PASS.
  `-jN` (32 threads, 201 CGUs) wall 1039 vs 2436 ms (0.43), CPU 4281 ms (1.79, recorded). Budget 1000 ms: MISS
  by 39 ms (closed by the `_Exit` commit, below). Temp trace (removed) of a -jN build, ms from cruxc start: frontend 530 (load 280, typecheck 110,
  loans 130), key 49 (FNV over sources -> 14a BLAKE3), pool 160-240 (serial 1787 -> ~7.5-11x), link 63,
  artifact fingerprints 31, publish 30, report -> process exit 63 (teardown: `_Exit` after flush measured
  ~-50 ms), crux wrapper ~60. Pool scaling: -j8 251, -j16 184, -j32 174 ms (summed object_generation 1.3 s ->
  4-6 s: allocator / LLVM contention).
  Fix round 1 (`perf(cruxc)` _Exit commit): `run_compiler` ends the build success path with `_Exit(0)` after flushing the report
  (lock released, files published; skips destroying program / token / module tables). Paired A/B, 7 samples,
  100k cold O0 `-jN`, uncontended, shared lease, same host: 976 ms vs 1015 ms (0.968, pre-fix tip 994a36f).
  Budget 1000 ms MET, margin 24 ms. Thin: re-check at 14a (BLAKE3 replaces the 49 ms FNV key).
  Fix round 2: `_Exit` skips sanitizer finalizers (TSan exit 66, ASan/LSan leak check), so sanitized builds (clang
  `__has_feature`, gcc `__SANITIZE_*`) return normally instead; `build-linux.sh --tsan` also greps the ctest log
  for `WARNING: ThreadSanitizer`.

### 14a (branch `p1c-14a-blake3`)
- Vendor: `third_party/blake3` = upstream tag 1.8.7 (f3149ec5) files per plan + MANIFEST (`sha256  name`, then
  `source BLAKE3-team/BLAKE3 1.8.7 <commit>`), `.gitattributes -text`. Checked by ctest `hash` (no separate
  vendor script: files are copied verbatim, no closure). Install ships LICENSE_A2 as `LICENSE-BLAKE3.txt`.
- CMake: `enable_language(C)` (C compiler defaults to `CRUX_CLANG` unless CC / CMAKE_C_COMPILER set), lib
  `crux_blake3` linked PUBLIC by `crux_frontend` (+ `crux-type-tests`, which compiles source.cpp directly);
  x86-64: sse2 / sse41 / avx2 / avx512 sources with upstream x86-intrinsics flags (`-msse2`, `-msse4.1`, `-mavx2`,
  `-mavx512f -mavx512vl`; MSVC frontend: none / none / `/arch:AVX2` / `/arch:AVX512`); other arches portable only
  (`BLAKE3_NO_*`). Windows links bcrypt + advapi32.
- `hash.{hpp,cpp}`: `Digest` (32 bytes), `Hasher` (plain / keyed; `digest()` non-consuming), `hash_bytes`,
  `keyed_hash`, `to_hex`, `hash_hex`, `cache_secret_path`, `cache_secret`. source.cpp `fingerprint` =
  `hash_hex`, `file_fingerprint` streams 64 KiB into a `Hasher` (D57); `fnv_pair` (D36 buckets) and
  `lock_fingerprint` (crux.lock) stay FNV.
- `cache_secret()`: location = override (`CRUX_INTERNAL_CACHE_SECRET_FILE`, absolute; trusted base = its
  grandparent) / `%LOCALAPPDATA%` (UTF-16 env read) / absolute `$XDG_CACHE_HOME` else `$HOME/.cache`, + `crux/
  cache-key`. Loop <= 16 rounds: `require_no_links(base, crux/cache-key)` -> read (symlink_status regular, read
  33 bytes, exactly 32 = key) -> missing: create base + owner-only dir; missing / wrong size: 32 CSPRNG bytes
  (BCryptGenRandom / getrandom, getentropy elsewhere) -> `<key>.tmp-<pid>-<16 hex>` (CREATE_NEW + D58 DACL /
  O_EXCL|O_NOFOLLOW 0600, flushed) -> publish: new key no-replace (MoveFileExW w/o REPLACE / POSIX `link()`;
  exists = race lost), wrong size replaces (rename / MOVEFILE_REPLACE_EXISTING); Windows access / sharing
  denied = lost; temp removed -> re-read (every racer returns the key on disk). POSIX fs without hard links
  falls back to rename (last writer wins, all re-read).
- `deep_interface_hash(program, unit)` (checker.cpp, beside `interface_text`): BLAKE3("crux-deep-1\n" +
  decimal byte count of interface_text + "\n" + interface_text + deep hex of each distinct direct import in
  unit index order). The length prefix keeps interface text and the import hex run unambiguous. Iterative
  post-order walk (no recursion depth limit); memo `Program::deep_interface_hashes` (mutable, one thread).
- Tests (`ctest hash`, fast; `tests/hash.cpp` + `tests/test_hash.py`): MANIFEST; 35 upstream vectors x hash /
  keyed / derive (extended output via C API; 32-byte API one-shot + 5 chunkings); 6158 split / byte-wise
  stream checks at 1023 / 1024 / 1025; `file_fingerprint` == `fingerprint` across 64 KiB buffers; secret
  create (0600 / 0700 on POSIX, run in system temp: drvfs keeps no modes), reuse (mtime kept), regenerate at
  0 / 31 / 33 / 4096 bytes, directory at key path refused, relative override refused, 8-thread race -> one
  key; junction (Win) / dir symlink on the chain refused + target empty; symlinked key file refused + victim
  intact; gen 10k `--edit layout` (unit12): changed = unit12 + its 8 transitive importers (9/21, max import
  distance 4), `--edit body` 0 changed, `--edit none` restores.
  RED (Win): link guard removed -> 3 failures (dir link followed, key created in target); size check removed
  -> `regenerate: file must hold the new key (size 0)`.
- Gates: G1, G8 48 files, G2 28/28, G7 perf-gate 1/1 (counters unchanged: `bytes_hashed` counts bytes, not
  algorithm), G3 35/35, G4 Linux: hash pass (after native-fs fix), project-tool
  `test_migrate_refuses_directories_it_cannot_inspect` fails = known drvfs issue (STATE gotchas), pre-existing.
- G9 re-check (Win Release, 100k cold O0 default -jN, 7 paired samples vs main c31a7ff, uncontended, shared lease): wall 974 vs 972 ms (ratio 1.003), CPU ratio 0.99. Budget 1000 ms MET, margin 26 ms (step 13: 24). BLAKE3 neutral end to end (SIMD hash vs FNV byte loop; key + fingerprints are a small share).


### 14b (branch `p1c-14b-cgu-cache`)
- `src/build_cache.{hpp,cpp}`: `cgu_keys` (D41; per unit once: "crux-cgu-unit-1", path, package id, runtime path,
  module name, BLAKE3(source), imports in `deep_import_order` with name + package + deep hash; per CGU:
  "crux-cgu-1" + context (build id, LLVM identity, target JSON, triple, opt, trace, emit_llvm) + unit digests (all
  units in program order for the whole-program CGU) + entry flag + bucket / K; fields length-prefixed, keyed).
  `file_product_digest` / `product_digest` = keyed "crux-file-1". `executable_record` = keyed "crux-exe-1" over
  link identity (toolchain incl. env + linker, triple, option, runtime context) + CGU keys in link order + exe
  bytes. Manifest (D40) `format` / `parse` / `read_manifest`: MAC checked before parsing (constant-time compare),
  lowercase hex, size without leading zeros <= 2^40, no duplicate keys, <= 2^20 entries, byte bound derived from
  those (148-byte longest `cgu` line), exactly one trailing `exe`. `ObjectStore` get = `symlink_status` regular ->
  file_size == record (size guard) -> keyed stream of exactly `size` bytes, nothing after -> digest guard; put =
  verified existing kept (link from staging), else rename staging over the name (rename failure, e.g. Windows
  open file -> link from staging, best effort).
- Driver (main.cpp): frontend -> partition -> keys (`artifact_validation`) -> manifest read -> each CGU reused iff
  manifest has its key and the store object verifies -> hit iff no misses and exe record matches -> else pool over
  misses only (LLVM init / crash guard only when misses exist) -> put -> link -> exe record -> publish -> manifest
  replaced last (under the output lock) with `next_manifest` (D60). metadata.json 0.2 `cgus[]` {name (module,
  `#bucket` when split, `<program>` at O2), key, digest, reused}. Slot prefix `crux-cache-5`; `inputs` /
  `artifacts` / slot `cgu-*.o` gone; `panic.o` stays in the slot. Capability `module_incremental_cache`.
  `require_no_links` also covers `<root>/objects`. Slow-`llvm_ir` hook spins in the first rebuilt CGU (was CGU 0,
  which a one-body edit no longer rebuilds). A hit removes a stale `ir/` (D59).
- 14a nits folded: deep hash cycle guard (`open` marker, throws; RED: guard removed -> `hash deep` hangs, killed
  at 30 s) + imports folded by (module name, package id, path) (`ok deep index`: swapping two units' indices keeps
  all 21 hashes).
- Tests: `hash manifest` (round trip, foreign secret, every byte flip, trailing / truncated / empty, 14 MAC'd grammar
  cases, oversized; retention order; store put / get / append / truncate / flip / wrong size / replace damaged /
  keep verified / directory at name). conformance `test_cache_invalidation`: manifest +1 / -1 byte -> miss, then hit;
  store object append / truncate / flip -> exactly that CGU rebuilt (1 built, 0 reused), entry repaired.
  `test_emit_llvm_cache_slot` per D59. gen-project `test_cgu_incremental` (10k seed 1, 21 CGUs = 20 units + main;
  plan said "reused 19": count was 20 modules + main): cold 21; noop hit; body -> built {target}, reused 20; public
  / layout -> built == target + transitive importers (from `import` lines); each incremental exe == clean-build
  exe; revert -> 0 built, exe == base; exe deleted -> 0 built, 1 process (link).
- RED (Win): shallow hash (import `interface_text` only) -> public + layout fail (transitive importers not rebuilt;
  the generator's exes still matched clean builds, so the built-set check is the one that catches it, not the exe
  compare); size guard removed -> `store: appended bytes must be refused` + conformance append case hits; digest
  guard removed -> `store: changed content must be refused` + conformance flip case hits.
- Bench: `benchmark_builds.py` warm-up now `clean()`s each tool first: the store outlived runs in the same
  `--work`, so the timed gate's salted one-body hit an earlier run's objects (spin never ran). Scripts read objects
  via metadata `cgus[].key` -> `<root>/objects/<key>.o`; `benchmark.py` takes clang from `generated/config.hpp`.
- G7 re-record (Win): one-body cgus_built 21 -> 1, reused 0 -> 20, functions_lowered 362 -> 18, ir_instructions
  102266 -> 5151; bytes_hashed +356401 (cold / noop) / +356405 (one-body) = source bytes keyed into CGU keys.
- Gates: G1, G8, G2 28/28, G7 perf-gate 1/1 (Win + Linux re-recorded), G3 35/35 (after the test updates: the first
  run failed only on the old-layout consumers fixed here), G4 Linux 32/34 + perf-gate-timed skipped: project-tool
  `test_migrate_refuses_directories_it_cannot_inspect` = known drvfs issue (pre-existing), perf-gate before the
  Linux re-record.
- G9 re-check (Win Release, 100k cold O0 default -jN, 7 paired samples vs main 68d006a, uncontended, shared lease):
  wall 993 vs 955 ms medians, paired ratio 1.002, CPU ratio 0.95. Budget 1000 ms MET, margin 7 ms (14a: 26; the
  baseline median ran 17 ms faster than in 14a: host noise; keys now hash each source once more).

### 14c (branch `p1c-14c-security`)
- Audit: `docs/audits/2026-11-19-p1c-cache-security.md`, 18 rows (manifest bound / MAC / entries / grammar /
  failure mode / write, store names / dir / entry type / content / put, foreign cache, forged exe, interrupted
  write, link argv, key reuse, Win key publish, fuzz); each row's test shown failing with its check disabled
  (batches A-F Win, D62 modes on Linux). Not RED-able: byte bound (an over-bound manifest also fails MAC /
  grammar: resource-only, inspection), key owner checks (need root / elevation: tests run only then).
- Fixes: D61 manifest read bound per build (`manifest_read_entries`, `manifest_size_bound`), `format_manifest`
  -> nothing over 2^20 entries (driver removes the stale manifest + stderr note); D62 key / key-dir owner + mode
  checks (`check_key_directory`, `check_key_owner`), Win denied replace told apart from a lost race (denied
  on the last of 16 rounds -> "access denied"; earlier = retried).
- Review round (D63): wrong-size-key regenerate race may diverge (accepted, one rebuild); `read_key` -> `Busy`
  when an existing key cannot be opened (Win open during a concurrent `MoveFileExW` replace threw "cannot read
  cache key" in 8 of 20 runs of the new 8-thread test) -> retried, error only on the last round;
  `check_key_owner` (Win) takes the token user before `GetNamedSecurityInfoW` (a throw leaked the descriptor);
  euid-0 foreign-owner message -> own cache (`foreign_owner_fix`). `hash` ctest 60/60 runs after.
- Tests: `hash manifest` entry-bound cases + not-written case + store symlink-at-name; `hash secret` reuse
  checks; conformance `test_cache_security_audit` (foreign secret, forged exe, `CRUX_INTERNAL_CACHE_FAULT=
  before-manifest` -> rc 75, manifest unchanged, next build 1 built / 1 reused + correct exit, link.rsp inputs =
  cache root + 64-hex store names / staging) + `.crux/compiler/objects` case in `test_cache_links_are_refused`;
  `tests/fuzz/fuzz_manifest.cpp` (libFuzzer: raw + re-MAC'd, two bounds, canonical round trip, foreign secret
  refused) + ctest `fuzz-replay-manifest` (fast) over 19 seeds in `tests/fuzz/manifest/` (`-text`).
- Fuzz (WSL, 10 min): 3254802 runs, 5415/s, corpus 19 -> 145, 0 artifacts.
- Gates: G1, G3 36/36 (Win), G4 Linux 34/35 + perf-gate-timed skipped: project-tool
  `test_migrate_refuses_directories_it_cannot_inspect` = known drvfs issue (pre-existing). D62 Linux RED: key
  mode check off -> `key mode 420 must be refused`; dir mode check off -> `directory mode 504 must be refused`.
- G9 re-check (Win Release, 100k cold O0 default -jN, 7 paired samples vs main 663e09b, uncontended, shared lease):
  wall 976 vs 963 ms medians, paired ratio 1.014, CPU ratio 1.00. Budget 1000 ms MET, margin 24 ms (14b: 7; host
  noise; per build 14c adds a key owner query + key dir lstat only).

### 15 (branch `p1c-15-input-manifest`)
- 14c nits first (7a2feb2): `ObjectStore::put` rename retried 8 x 5 ms on Win (`hash` flake = on-access scanner
  holding the staged file -> MoveFileExW ERROR_ACCESS_DENIED, instrumented; 50/50 after); `check_key_owner` ->
  `OwnerCheck::Busy` on ACCESS_DENIED / SHARING_VIOLATION (not RED-able); always-true size check -> zero-digest
  check; D61 not-written branch tested via test-only `CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT`.
- Loader (modules.cpp): `note()` logs probes into `Program::inputs_log` (exists in `probe()`, regular + canonical in
  `load`, root canonical, entry counterpart exists, package entry regular / equivalent, weakly-canonical in
  `runtime_path`). Reads: implicit via units (D67).
- Format (build_cache.*, D64): `crux-input-manifest 1`, MAC line, context, output, cgus digest + count, exe, `file`
  records, `probe` records, `end`. `evaluate_probe` replays. Context fields in main.cpp `input_context_fields` (D66).
- Driver (main.cpp): plan read + toolchain identity moved before the entry read (D69); `slot_for` /
  `check_cache_links` lambdas; fast path in `timings.measure("input_manifest")` before the frontend; manifest
  written after the CGU manifest + exe, before staging cleanup (D68). Request slot per D65.
- Tests: `test_input_manifest_noop`; `test_cache_links_are_refused` no-op cases; `test_cache_invalidation`
  (no-op bytes_hashed = source bytes, `input-manifest` removed to reach a damaged store object, a no-op with a
  damaged object hits); `hash manifest` input format cases (19 grammar); fuzz harness drives
  `parse_input_manifest`, 19 `*-input-*` seeds (38 total). Audit rows 19-27, each RED shown (one guard off per
  build). RED probes unlogged -> E0115 case `0 != 1` (stale hit).
- perf (aa9c60c): 100k no-op profile (Release) secret 0.35, manifest 0.8, files 10, probes 39 (2396, 1387
  distinct), products 6.7 ms -> sources + probes on `run_pool` (-j, stop at first difference), probe records
  deduplicated at write: stage 78 -> ~17 ms (36 with `--timings`: `protects(timings_path)` = `same_path` per
  recorded file, ~20 ms at 100k; carry). bytes_hashed counted only on a hit (miss point thread-order dependent).
- perf-gate (Win) re-recorded twice, bytes_hashed only: cold +356401 (source digests for the manifest), noop
  732085 -> 356401 (sources only), one-body +589535 (manifest write 356401 + 233134 serial fast-path bytes before
  the edit), then -233130 after aa9c60c (a miss counts none). Linux record: see gates line.
- G9 (Win Release, O0 default -jN, 7 paired samples vs main 1b8e07b, uncontended, shared lease): noop 10k 23 vs
  85 ms (ratio 0.27), 100k 43 vs 651 ms (0.066); budgets 20 / 40 MISSED by 3 ms (D70: crux phase
  `compiler_build_and_link` 11 / 26 ms of it, the rest crux.exe start + graph check 0.5-1.7 ms). Cold 10k 181 vs
  177 (1.016), 100k 977 vs 987 ms (0.997): budget 1000 MET, margin 23 ms.
- Fuzz (WSL, 10 min, 38 seeds incl. 19 input): 1801007 runs, 2996/s, corpus 38 -> 170, 0 artifacts.
- Gates: G1, G8 (after 76bdd18: format drift + `evaluate_probe` exception returned `"!"` = a recordable error
  result -> `"#"`), G2 29/29, G7, G3 36/36 (Win); G4 Linux 33/35: perf-gate before its Linux record (862a7c5,
  then matches), project-tool = known drvfs issue, perf-gate-timed skipped.

### 15b (branch `p1c-15b-inproc-noop`, D70 option a, D71)
- `src/noop.*`, static lib `crux_noop` (no LLVM; with `codegen/pool.cpp`): `Counters`, `Timings` (json takes
  `llvm_loaded`), `llvm_library_mapped`, `noop_toolchain`, `cache_slot`, `check_cache_links`,
  `noop_context_fields` (`crux-input-2`), `noop_allowed`, `check_noop` (stage `input_manifest`, lock local),
  `noop_hit_report`. cruxc's fast path + manifest writer call them; `llvm_loaded()` = `llvm_library_mapped()`.
- crux (`project_main.cpp` `noop_in_process`): request as cruxc derives it (entry abs, module root = entry dir,
  `-o` abs, cache root, timings, target, -j, `noop_toolchain(<exe dir>/cruxc)`); plan = `cp::source_plan`
  text parsed by `read_source_plan(.., &text)` (temp plan file written only on a miss). Hit -> timings file,
  report = `noop_hit_report` (CRLF on Win = cruxc text-mode stdout), phase `input_manifest` (cache_hit true),
  then `run` / `test` execute. Any exception -> spawn. Test-only `CRUX_INTERNAL_NOOP=spawn`.
- Nits: `CRUX_INTERNAL_STACK_SIZE` / `_STACK_THREAD` in context (RED: `True is not false`); `run` case asserts
  stages == {input_manifest}; `CRUX_INTERNAL_MISSING_TOOL=llvm|linker` (can only fail a build) -> both E9000
  messages tested (`test_missing_toolchain_is_reported_after_the_frontend`); `--timings` protects: same_path
  only for recorded files whose size == timings file size (was per file).
- Parity: `test_project.py` `test_noop_build_runs_in_crux` (crux decision == cruxc decision per case, same
  report / stderr, LLVM not mapped, processes_spawned 0). RED probes skipped in shared check: `0 != 1` (E0115).
  Audit row 28.
- G9 (Win Release, O0 default -jN, 7 paired samples vs main a9355ab, lease, no contended): noop 10k 14 vs 23 ms
  (0.63), 100k 33 vs 42 ms (0.77): budgets 20 / 40 MET. Cold 10k 183 vs 182, 100k 985 vs 992 ms (0.989):
  budget 1000 MET, margin 15 ms. CPU medians (child tree, 15.6 ms ticks): noop 10k 16 vs 31, 100k 172 vs 47
  (3.67: pool threads now in crux; Win tick accounting noisy, direct probe 31-109 ms kernel; carry 16).
### 16 (branch `p1c-16-phase-end`, D72)
- `scripts/incremental_fuzz.py`: seeded sequences of 1-6 ops on a generated project (gen body / public / layout /
  leaf, revert, touch, mtime-kept same-size edit, add / drop import of a base leaf); after each op the incremental
  `crux build` is compared with a clean build (`.crux` moved aside): crux exit, program exit + stdout hash, exe
  sha256, metadata CGUs (name, key, digest); evaluator's expected exit checked; a touch must rebuild 0. A failing
  seed goes to `tests/fuzz/incremental/regressions.json` (replayed first); `--time-limit` + `--stop-file`; moves /
  deletes retry Windows ACCESS_DENIED for 10 s. ctest `incremental-fuzz-smoke` (fast): replay + 10 sequences
  (`--max-ops 4 --lines 1500 --modules 5`, ~19 s Debug).
- Run (Win Release, seed 1, 10k): 500 sequences, 1717 ops, 0 failed, 800 s; log
  `tests/fuzz/incremental/2026-11-19-windows-10k.log`; regressions.json stays `[]`.
- Carry-to-16 nits, one commit each: cgu.cpp plain ceil + one-pass empty-bucket drop; crash while reporting ends
  the process (fault `llvm-fatal-refault`, RED = 60 s hang); build-linux.sh fails when TSan `LastTest.log` is
  missing; `-j 0|x|-1|1.5|2x| 2` -> PKG0001 test; `available_cpus()` (process affinity, Win one group / Linux
  `sched_getaffinity`) drives the default pool (RED: pinned to 1 CPU, `default_workers(64) != 1`); dead
  `program_inputs` / `input_identity` removed; `-GateEnv` names appended to WSLENV (test_gates probe, RED shown);
  crux through a symlink finds cruxc beside the real file (canonical exe path; RED PKG0002). Not fixed -> ROADMAP
  P1 hardening debt: no-op CPU vs pool width (measured, cause = fan-out), `check_key_owner` other-owner case.
- Bench fix: a 0.3.12 baseline stamps its metadata 0.1 entry by `module.o` (was `cgu-*.o` only -> every baseline
  edit read as a stale hit, column skipped); unit test RED shown.
- G9 + timed gate: `docs/PERFORMANCE.md` "P1c phase end". D43 met (O0 cold Win 182 / 976, Linux 204 / 882 ms;
  no-op 14 / 34, 4 / 10 ms); one-body / public 100k miss = frontend -> D72. Timed gate Linux pass; Windows 5
  samples cold CPU 1.111 (15.6 ms ticks) fail, 9-sample rerun 1.00 pass; Windows serial cold ~1.06-1.09x wall.
- Gates: G3 Win Debug 37/37; Release suite (O0 + `--release` cases in the full ctest) Win 36/36 + perf-gate-timed
  skipped (needs a baseline), Linux ext4 35/35 + perf-gate-timed skipped; G4 Linux Debug 35/36, G10 TSan 35/36:
  only project-tool `test_migrate_refuses_directories_it_cannot_inspect` (known drvfs, passes on ext4), 0 TSan
  reports. libFuzzer manifest 10 min (Linux): 28.2 M runs, 0 findings (audit row 27). Security: no new untrusted
  input (audit "Phase end (16)").
