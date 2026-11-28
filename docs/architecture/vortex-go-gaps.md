# Vortex go gaps: clocks + bench, random, C/C++ sources, caller location, type ids (VG)

Input: lead gap audit 2026-11-27 (G1, G2, G3, G4, G11). Group approved by user 2026-11-27; runs right after P2.
Not covered here: ECS registration via annotations (user-annotations doc, UA step 6), wall clock + tz (R6b).

## Problem
- G1: std has only `Duration` (stdlib/std/time.cx:2 "Clocks come later"; duration.cx has no add / sub / nanos).
  Every Vortex V step is "us / tick vs C++" + perf parity = hard merge gate (vortex-rewrite.md:305). No `Instant`, no
  bench runner, no `black_box`. D877 (concurrency.md:229-231) leaves `wait_timeout_while` waiting on `Instant`.
- G2: no `std::random`. PV: own SplitMix64 (49 hits, WorldGenTypes.h:7), mt19937 (67, nearly all tests), random_device
  (35, allow-listed by PV tools/dev/determinism_lint.py:231-235). hash_map.cx:50 waits on "OS randomness".
- G3: PK.2 `[c-source]` open (ROADMAP.md:1581); packages.md:38 names "C++ libs need H9.5 shim + C++ compile" with no
  step. Tracy (D-V20, vortex-rewrite.md:510), FastNoise2 (`FastNoise_C.h`), HarfBuzz (Veyl) and VMA all have a C API
  over a C++ implementation.
- G4: no caller location. VE passes `std::source_location` defaults (VE Commands.hpp:58,64); Tracy needs a file / line /
  fn per zone. Std asserts blame std, not the caller (array_list.cx:215 `remove index out of range`).
- G11: VE `TypeId<T>()` = a lazy static local + global counter (VE World.hpp:76-80). Crux statics are module scope
  and never generic (memory-model.md:82). R4-12 TypeId = compile time only, `==` only (r4-rhift-spec-notes.md:391).
- Audit fixes: (1) the phrase "no G1 / Vortex need" sits on H9.3b (ROADMAP.md:1440), not H9.5; H9.5 C++ shim
  (1445) only says "backlog". (2) Two rows share the number H9.5 (1445 C++ shim, 1456 Blocks ABI). (3) POSIX
  entropy already uses `getentropy` (sys/posix.cx:26, 401-408), not getrandom.

## Approach

### G1 Instant + bench + black_box
- `std::time::instant` leaf, os layer (planned in std-organization.md:58,117). It stores u64 nanoseconds.
  - Windows: QPC (extern at sys/windows.cx:56) + QueryPerformanceFrequency cached in a module `static Atomic<u64>`.
    Ticks are converted with a u128 mul-div, so no overflow.
  - POSIX: `clock_gettime(CLOCK_MONOTONIC)` (const at posix.cx:1446, vDSO).
  - Docs state that suspend time is platform-defined.
- Duration grows: `as_nanos(): u128`, `as_secs_f64`, `checked_add/sub`, `saturating_sub`, plus `ops::Eq / Order / Add /
  Sub` (overflow = P0001, like integers).
- `std::process::cpu_time(): Duration` (GetProcessTimes / CLOCK_PROCESS_CPUTIME_ID). The bench runner uses it to
  report CPU time next to wall time (shared-bench-host rule).
- `std::hint::black_box<T>` = `@runtime::builtin` (memory/core.cx pattern). It lowers to: spill to an alloca, empty
  `asm sideeffect "" "r,~{memory}"(ptr)`, reload (Rust's form). Core layer, works freestanding.
- Bench mirrors L3 `test` (parser.cpp:3252, 4162; runtime/panic.c:597-640; project_main.cpp:441-610):
  - `bench "name" (b: &mut test::Bencher) { .. }` is lowered only under `cruxc --bench`.
  - Runtime `crux_bench_main` serves `--crux-bench-list` / `--crux-bench-run I`. Its lines: `crux-bench-begin I`,
    `crux-bench-sample I iters wall_ns`, `crux-bench-end I cpu_ns`.
  - `crux bench [filter]` builds release by default and runs one process per bench.
    - Warmup 300 ms; calibrate N so one sample takes at least 10 ms; 25 samples.
    - Reports median, p95, min and MAD of ns per iteration, throughput when `b.bytes` is set, and CPU / wall.
    - Warns when CPU / wall < 0.9 on a single-thread bench (contention).
  - `--json` adds `bench_cases` to the Report JSON (project_main.cpp:334-401); `--save FILE`.
  - `--ab OTHER_BIN`: K=10 alternating A/B rounds, then median and min / max of the paired ratios.
    `--max-ratio R` turns the result into an exit code (the Vortex parity gate).
- Loop form `while (b.next())` = Go 1.24 `b.Loop`: no closure call per iteration, so O0 timing stays honest.

### G2 std::random
- Concrete, named algorithms only. No `StdRng` alias that may change algorithm: determinism across Win / Linux / builds.
  - `SplitMix64`: Steele-Lea-Flood, Vigna reference `splitmix64.c`. Used for seeding, plus a stateless
    `SplitMix64.mix(x)` mixer for worldgen coordinate hashing.
  - `Xoshiro256StarStar`: Blackman-Vigna 2018, the default generator, 32 B state. Seeded with 4 SplitMix64 outputs
    (the authors' advice); `jump` (2^128) / `long_jump` (2^192) give per-thread / per-job streams.
- mt19937: not in std. PV calls go through `std::uniform_*_distribution` / `std::shuffle`, whose algorithms are
  implementation-defined (libstdc++ != MSVC STL), so there is no C++ bit-parity to keep. D-V4 rethinks worldgen and
  saves are not migrated. Cost: 2.5 KB state, and it fails BigCrush linear-complexity tests. A parity port can use a
  small package checked against the C++11 vector "10000th output = 4123659995".
- Distributions = free generic functions (precedent `hash::hash_one`, hash.cx:222). L7 default bodies are still open
  (ROADMAP.md:1071).
  - `below`: Lemire nearly-divisionless method (ACM TOMACS 2019), using a u128 product.
  - `range_*`: half-open, like range-for.
  - `unit_f64 = (x >> 11) * 2^-53`, `unit_f32 = (x >> 40) * 2^-24`.
  - Fisher-Yates shuffle spelled exactly: i from len-1 down to 1, `j = below(i + 1)`.
  - `fill_bytes` = little-endian `next_u64` chunks.
  - `normal_f64` = 256-layer Ziggurat with the rand_distr bit usage (rand_distr is the differential oracle). Tables
    come from a committed generator script. The rare paths use correctly rounded exp / log (D-H7.10), so results
    are identical on every platform.
  - Bad arguments (bound 0, lo >= hi, sd < 0 or NaN) panic P0011, reusing the clamp code (spec:1962).
- OS CSPRNG leaf `std::random::os` (os layer; the facade re-exports core leaves only):
  - Windows: `BCryptGenRandom(NULL, .., BCRYPT_USE_SYSTEM_PREFERRED_RNG)`, chunked at the u32 max.
  - POSIX: `getentropy` in 256-byte chunks.
  - `fails io::Error`, never returns zeros on failure.
  - bcrypt is linked via a `module_system_links` row (modules.cpp:989): import lib only, no DLL import unless called.

### G3 `[c-source]` C tier + C++ sources with a C API (PK.2 + PK.2b)
- Fetch: through PK.1 (git + content cache + lock hash).
- Compile: the `crux` driver compiles with CRUX_CLANG (external process, consistent with D984):
  - flags: `--target=<triple>`, profile `-O0 -g` / `-O2` (`-gcodeview` on Windows), `-ffunction-sections
    -fdata-sections -ffile-prefix-map=<root>=<name> -fno-common -w`, Windows `-fms-runtime-lib=static` (matches
    libcmt, types.cpp:432);
  - objects cached by BLAKE3 of source + depfile headers + flags + triple + clang version;
  - archived deterministically (llvm-ar / lld-link /lib, link.cpp:199).
- Headers feed `[c-import]` (R6a.9e, project.cpp:1890), so fetch + compile + bind is one step.
- Link: archives + typed `links` per OS (target.cpp:25) join the final link like vendor archives (link.cpp:276).
- Notices: `license` (SPDX) and a `notice` file are required and go into THIRD_PARTY_NOTICES (D-C8).
- Same name + same hash -> one archive. Same name + different hash -> PKG error (C has one namespace) unless
  `prefix = true` (two-pass rename, D-C4, vendor_c.py).
- `feature = "x"`: built and linked only when the package feature is on (lock format 2 features).
- C++ (`lang = "c++"`, `std = "c++17"`):
  - Allowed in user packages only; std stays C-only (vendored-c.md:13, std-standards.md:42).
  - `-fno-exceptions -fno-rtti` by default; `rtti = true` opt-in.
  - Libraries that need exceptions are refused in v1. They go to H9.5 (thunks catch -> `fails CppException`).
  - Exported surface = C headers only. No C++ types reach Crux.
  - Static C++ runtime: MSVC STL `libcpmt` (Apache-2.0 WITH LLVM-exception) on Windows; `libstdc++.a` (GPL-3 +
    GCC runtime exception, fine for static linking) on Linux. Linked only when a C++ c-source is in the link, so
    hello world is unchanged (pay-for-what-you-use).
- Reconcile: D-V20 Tracy needs PK.2b, not H9.5. H9.5 stays backlog (Jolt only, if rigid bodies come).
  - ROADMAP edits: H9.5 row gets "Vortex: Tracy / FastNoise2 / HarfBuzz via PK.2b"; renumber the duplicate H9.5;
    add PK.2b under PK; add PK.2 + PK.2b to `### Vortex go`.
- Tracy zones: kiln maps `Caller.id()` (G4) to a static `___tracy_source_location_data` in a per-thread pointer
  table. Strings point into the NUL-terminated Caller rodata, so no `___tracy_alloc_srcloc` per zone. Ship builds
  compile zones out.

### G4 caller location: typed trailing parameter, compiler-filled
- A last parameter of type `std::source::Caller` is filled with the call site when the call omits it. This holds for
  direct, method, interface, fn-pointer and `Fn` calls; the type is always known. Passing it explicitly forwards it.
- `Caller` = one pointer to a per-site rodata record: file, function (both NUL-terminated), line, column. The spelling
  matches panic lines (`crux_panic`, runtime/panic.c:271). The record lives in the caller's CGU, internal linkage.
- `source::here()` is a std one-liner (`fn here(at: Caller): Caller { return at; }`), so Zig-style `@src` costs
  nothing extra: one mechanism.
- Errors (one new E-code, lead assigns): `Caller` not last, two of them, or inside `extern` / `export C fn`.
- Rejected:
  - Rust `#[track_caller]`: the hidden ABI parameter hides from the signature (rule 5) and needs fn-pointer shims.
  - Explicit `@build::location()` at every call: correct, but VE-style APIs become noisy.
- Rule 11:
  - (a) rodata only; (b) core, freestanding; (c) = C's `f(x, &(static loc){__FILE__, __func__, __LINE__})`;
  - (d) partial: the signature shows the cost (one pointer argument), the call site does not -> LSP inlay
    `at: file:line`; (e) a constant, no evaluation; (f) one form; (g) small checker change + one lowering emit.
- Compile speed / early cutoff: the location never crosses an interface (it is an argument in the caller's own CGU).
  A generic body's sites are keyed through the provider unit input (build_cache.cpp:325-330). The P2 body-hash
  plan must hash call-site spans of Caller fills, the same constraint panic locations already carry.
- Instances are shared across call sites: the location is an argument, not part of the instance.

### G11 runtime type identity
- `reflect::TypeId { hi, lo }` = the first 128 bits of BLAKE3(`"crux-type-id-1\n"` + `canonical_type_text`)
  (checker.cpp:1907-1948, the D116 instance-mangling spelling). Aliases resolve first. Module identity is unique per
  program (E0112, modules.cpp:569).
- `impl ops::Eq, ops::Order, hash::Hash`. Order is by (hi, lo): deterministic, otherwise arbitrary.
- Stable: across builds, machines and targets for the same compiler type-id version. Not durable, not a wire or file
  format (spec:923).
- `type_id<T>()` / `type_name<T>()` are builtins like `reflect_descriptor` (checker.cpp:12211-12225, lowering
  expressions.cpp:1513). Answered per instance like `size_of` (expressions.cpp:1525-1531) and allowed in const fn
  (const_eval.cpp:566-572). `type_name` emits rodata only when called (rule 11 reflection clause).
- `reflect::TypeMap<V>`: open addressing on `TypeId.lo`, no SipHash, for ECS stores / asset registries / event buses.
- Generic statics ban (memory-model.md:82) stays:
  - a per-instance static needs COMDAT, which Mach-O lacks (target.cpp:248);
  - each DLL would get its own id (each DLL has its own std copy, G15);
  - kiln_ecs resolves ids once at query / system build (flecs model), so hot loops index dense arrays.
  - Narrow lift (a `static` inside a generic fn, Share + const init, linkonce / weak, per binary) only if a Vortex
    budget regresses because of type lookup.

## API sketch
```c
// std::time::instant (os layer)
pub struct Instant impl ops::Eq, ops::Order, hash::Hash { nanos: u64; }
pub fn Instant.now(): Instant;
pub fn Instant.elapsed(self: &Self): Duration;
pub fn Instant.duration_since(self: &Self, earlier: Instant): Duration;   // saturates at zero
pub fn Instant.checked_add(self: &Self, span: Duration): Instant?;
// std::hint (core)
@runtime::builtin
pub fn black_box<T>(value: T): T;
// std::test
pub fn Bencher.next(self: &mut Self): bool;          // true N times per sample; times whole batches
pub fn Bencher.bytes(self: &mut Self, per_iteration: u64);
bench "xoshiro next_u64" (b: &mut test::Bencher) {
    var rng = random::Xoshiro256StarStar.from_seed(7);
    while (b.next()) { hint::black_box(rng.next_u64()); }
}
// std::random (core leaves; os leaf separate)
pub interface Rng { fn next_u64(self: &mut Self): u64; }
pub struct SplitMix64 impl Rng { state: u64; }
pub fn SplitMix64.new(seed: u64): SplitMix64;
pub fn SplitMix64.mix(x: u64): u64;
pub struct Xoshiro256StarStar impl Rng { s: u64[4]; }
pub fn Xoshiro256StarStar.from_seed(seed: u64): Xoshiro256StarStar;
pub fn Xoshiro256StarStar.from_state(s: u64[4]): Xoshiro256StarStar?;   // null when all zero
pub fn Xoshiro256StarStar.jump(self: &mut Self);
pub fn below<R: Rng>(rng: &mut R, bound: u64): u64;
pub fn range_i64<R: Rng>(rng: &mut R, lo: i64, hi: i64): i64;           // [lo, hi)
pub fn unit_f64<R: Rng>(rng: &mut R): f64;                               // [0, 1)
pub fn normal_f64<R: Rng>(rng: &mut R, mean: f64, sd: f64): f64;
pub fn shuffle<R: Rng, T>(rng: &mut R, items: SliceMut<T>);
pub fn fill_bytes<R: Rng>(rng: &mut R, out: SliceMut<u8>);
// std::random::os (os layer)
pub fn fill(out: SliceMut<u8>) fails io::Error;
pub fn next_u64(): u64 fails io::Error;
// std::source (core)
pub struct Caller impl ops::Eq { record: const LocationRecord*; }
pub fn Caller.file(self: &Self): StringView;
pub fn Caller.line(self: &Self): u32;
pub fn Caller.column(self: &Self): u32;
pub fn Caller.function(self: &Self): StringView;
pub fn Caller.file_c(self: &Self): CStr;     // NUL-terminated, program lifetime (Tracy)
pub fn Caller.id(self: &Self): usize;        // unique per call site in one binary
pub fn here(at: Caller): Caller { return at; }
pub fn Commands.spawn(self: &mut Self, name: StringView, at: source::Caller): Entity;
cmds.spawn("door");                           // compiler passes this line
// std::reflect
pub struct TypeId impl ops::Eq, ops::Order, hash::Hash { hi: u64; lo: u64; }
@runtime::builtin
pub fn type_id<T>(): TypeId;                  // const-foldable
@runtime::builtin
pub fn type_name<T>(): StringView;            // `vortex::net::PlayerState`
const POSITION: TypeId = reflect::type_id<Position>();
```
```toml
[c-source.tracy]
git = "https://github.com/wolfpld/tracy"
rev = "<tag>"
lang = "c++"
std = "c++17"
files = ["public/TracyClient.cpp"]
defines = { TRACY_ENABLE = "1" }
headers = ["public/tracy/TracyC.h"]
module = "tracy"
license = "BSD-3-Clause"
notice = "LICENSE"
links = { windows = ["ws2_32", "dbghelp", "advapi32", "user32"], linux = ["pthread", "dl"] }
feature = "profile"
```

## File map
- G1: stdlib/std/time/instant.cx (new), time/duration.cx, time.cx:6 (facade), sys/windows.cx:56 + posix.cx:1446
  (externs), process.cx, hint.cx (new), test.cx (Bencher); src/checker.cpp:12211 (builtin bind);
  src/lowering/expressions.cpp:1513; sink.hpp:96/255 + codegen/llvm_sink.cpp + lowering/text_sink.cpp (barrier);
  src/parser.cpp:3252/4162; src/crux.hpp:1571/2496; lowering/abi.cpp:537 + builder.cpp:757; runtime/panic.c:597-640;
  src/main.cpp:478/661; src/project_main.cpp:334-610; scripts/schema_check.py.
- G2: stdlib/std/random.cx + random/{splitmix,xoshiro,dist,normal_tables,os}.cx; src/modules.cpp:989 (bcrypt);
  scripts/gen_ziggurat.py; tests/interop_twins (C reference twins); tests/std_os/fault_shim.c (failure injection).
- G4: stdlib/std/source.cx (new); src/checker.cpp (call fill + signature rule); src/crux.hpp (Expr kind);
  lowering/expressions.cpp (site record); src/lsp/features_hints.cpp; spec section 4 + section 8, diag index.
- G11: stdlib/std/reflect.cx (TypeId, builtins, TypeMap); checker.cpp:1907-1948 (reuse), 12211; const_eval.cpp:566.
- G3: src/c_source.{hpp,cpp} (new); src/project.cpp:32 (lock) + manifest; src/noop.cpp:248; src/main.cpp:998;
  src/codegen/link.cpp:276; scripts/vendor_c.py (`--check-symbols`, prefix); packages.md `## PK.2`; ROADMAP rows.
- All: tests/test_compiler.py, tests/test_project.py, docs/std-index.md, manual chapters. New std files carry the
  header + `Layer:` lines (std-organization.md:85-86).

## Steps (suggested execution order: G1a -> G1b -> G2a -> G2b -> G11 -> G4 -> G3a -> G3b)
1. [x] G1a `Instant`, Duration ops, `process::cpu_time`, `hint::black_box`.
2. [x] G1b `bench` declaration + runtime main + `crux bench` (`--json/--save/--ab/--max-ratio`).
3. [x] G2a SplitMix64 + Xoshiro256** (+ jump / long_jump) + below / range / unit / shuffle / fill_bytes.
4. [x] G2b `random::os` (plus default per-process `HashMap` key, `D-GX.9`), Ziggurat `normal_f64`, generator script.
5. [x] G11 `TypeId`, `type_id`, `type_name`, `TypeMap`.
6. [x] G4 `source::Caller` fill, forward and errors; LSP inlay; spec text.
7. [x] G3a PK.2 `[c-source]` C tier (fetch, compile, object cache, archive, `[c-import]` hookup, links, notices,
   dedup / clash, feature gate). **Security review here.**
8. [x] G3b C++ tier + phase end (ROADMAP reconcile edits, spec, manual, std-index).

## Verification (velocity mode: `C:\repos\tmp\lead\gemini-velocity.md`)
- Per step: `gates.ps1 -Gates G1,G7`, targeted tests (1 happy-path per feature, 1 regression per bug fix), plus
  security/trust-boundary bounds & tests on step 7/8 (`[c-source]` manifest + depfile).
- Std quality bar:
  - reference vectors: Vigna C references, rand_distr, C++11 mt19937 note, QPC math rows;
  - perf parity: `crux bench --ab` paired, CPU time, same box;
  - untrusted-input bounds at the trust boundaries (c-source manifest, depfile); distribution invalid-arg P0011.
- User-visible: the Vortex agent uses `crux bench --ab` for the V2-V6 parity logs.

## Format-bump plan
- Step 7: `crux.lock` format 2 -> 3 (project.cpp:32, c-source pins); `crux-input-4` -> `-5` (noop.cpp:248: C
  sources + depfile headers join the no-op inputs); `crux-link-3` -> `-4` (main.cpp:998: C archives + C++ runtime
  in the link identity); new object-cache tag `crux-cobj-1`, which carries `lang` from day one, so step 8 adds no
  bump.
- Steps 1-6: no bump.
  - Bench and runtime: the runtime fingerprint already covers runtime bytes (main.cpp:994).
  - Caller: the parameter is an ordinary type in signatures (iface / deep text already print it); locations stay
    in the caller's CGU.
  - type_id: a value domain `crux-type-id-1`, not a cache tag; `crux-instance-1` unchanged.
  - Report JSON `bench_cases` is additive; schema_version stays 1.0.

## Security review
Step 7 (persistence / untrusted input):
- typed manifest fields only, no raw cflags / `-fplugin` / `@rsp` / `-B`;
- paths confined to the dependency root (no `..`, no symlink escape);
- bounded string sizes;
- clang gets argv, never a shell;
- depfile paths parsed with bounds + confined;
- no fetched script ever runs.
Each mitigation gets a fixture.

## Open calls (`D-GX.*`, renumbered from `VG-1`..`VG-17`)
- `D-GX.1`: bench form `bench "n" (b: &mut test::Bencher)` + `while (b.next())`. Alt: `b.iter(closure)`. Why: no closure call per iteration, honest O0 timing.
- `D-GX.2`: `crux test` runs each bench body once (`N=1` smoke). Alt: compile-only under `--test`. Why: keeps benches from silently bit-rotting.
- `D-GX.3`: `crux bench`: release profile, one process per bench; C++-side protocol header for `--ab` deferred to follow-up.
- `D-GX.4`: no `mt19937` in std; parity port lives in an external package if needed.
- `D-GX.5`: std ships `SplitMix64` + `Xoshiro256StarStar` only (no PCG, no `StdRng` alias).
- `D-GX.6`: distributions = free generic functions until L7 default bodies land; then move to `Rng` with no compat shim.
- `D-GX.7`: normal = Ziggurat with the `rand_distr` bit layout over the polar method.
- `D-GX.8`: Windows CSPRNG = `BCryptGenRandom` (SDK import lib, `std-standards.md:34`), not `ProcessPrng` (raw dylib).
- `D-GX.9` (**approved by user 2026-11-27**, flipped from fixed): `HashMap` default key = random per process (HashDoS: open-source fixed key is public; Vortex servers hash client data). One `random::os` read at first default-keyed map, cached in an atomic static; OS RNG failure -> panic P-code (never silently fixed). `Map.with_seed(k)` (`hash_map.cx:184`) for tests / replays / digests. Iteration order documented as never guaranteed; pay-for-what-you-use (`hello world` + `with_seed` maps link no `bcrypt`/`getentropy`).
- `D-GX.10`: caller location = typed trailing `source::Caller` filled at the call; rule 11(d) partial, covered by LSP inlay. Alt: `#[track_caller]` or explicit-only.
- `D-GX.11`: std hot paths (`ArrayList` index asserts) do not take `Caller` this phase (cost of one arg); measure later.
- `D-GX.12`: `TypeId` = 128-bit BLAKE3 of canonical identity, stable per compiler type-id version, never durable.
- `D-GX.13`: `TypeId` lives in `std::reflect` (not `std::memory` as R4-12 had it, not UA's compile-time `std::meta`).
- `D-GX.14`: generic statics ban stays; narrow lift only on a measured Vortex budget regression.
- `D-GX.15`: C++ tier: no exceptions in v1 (those libs -> `H9.5`), `-fno-rtti` default; static MSVC STL / `libstdc++`.
- `D-GX.16`: user `c-source` symbol prefix off by default; same name with a different hash = error.
- `D-GX.17`: ROADMAP: fix the audit's `H9.5` attribution (phrase is on `H9.3b`), renumber the duplicate `H9.5`, add `PK.2` + `PK.2b` to `### Vortex go`.

## Implementation notes
- Landed in Steps 1–8 across `stdlib/std/{hint,time,process,test,random,source,reflect}`, compiler/checker/lowering/LSP, and project tool (`src/c_source.{hpp,cpp}`).
- Format bumps landed in Step 7: `crux.lock` `format_version` 2 -> 3 (`[[c_source]]`), `crux-input-4` -> `crux-input-5`, `crux-link-3` -> `crux-link-4`, object cache `crux-cobj-1`.
- Velocity mode deferred exhaustive edge matrices, C reference twins, full failure-injection shims, and full G8/G2/G3/Linux gates to milestone end (logged in status `## Debt`).
