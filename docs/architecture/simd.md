# H7 SIMD + numeric hardware (+ math lib phase H7m)

Status: design (H7.0, 2026-11-23). Spec: `docs/Crux_Language_Spec.md` "SIMD and numeric hardware" (:221-299;
amendment §5; calls SH20-SH22). Rhift inputs (rhift-design.md §7, rhift branch g0-crux-layout): H7-1 `f16`, H7-2 math
lib + GPU stance, H3-2 rows (`docs/architecture/layout-control.md` D-C60 / D-C62). Hard rule: H7 + H7m before G2.

## Problem
- No numerics past scalar ops: no `Simd`, `f16` / `bf16`, bit intrinsics, `std::arch`, math. `stdlib/std` has zero
  float functions. Rhift G2 needs vec / mat / quat, f32 SIMD, fast transcendentals, deterministic mode; std kernels
  (utf8, JSON, hash) need SIMD for perf parity (`docs/architecture/std-standards.md` rule 5).
- Backend x86 only: `src/codegen/emit.cpp:42-45` inits X86 (`src/codegen/llvm_api.def:11-14`); TM CPU fixed
  "x86-64", features "" (`emit.cpp:212-219`); non-host build refused (`src/main.cpp:668`) -> no aarch64 asm check
  today. Installed LLVM 23.1.1 (`LLVM-C.dll`) ships aarch64 + riscv64 (`clang --print-targets`).
- IR: `IrTypeNode` Void/Int/Float/Double/Ptr/Struct/Array/Vector (`src/lowering/builder.hpp:76`); Vector only for C
  ABI coerce (`src/lowering/c_abi.cpp:88,248`); no `half` / `bfloat` (sink knows `half` size only,
  `src/codegen/sink_check.cpp:82-84`).
- LLVM float IR on SSE2 baseline emits libcalls (`floorf`, `truncf`, `fmaf`, `fmodf`, `__extendhfsf2`) -> resolved
  by UCRT / glibc today -> CRT-bound (breaks H8) + platform-dependent bits.

## Approach
1. Compiler-known types + ops, no Crux bodies for primitives (fast compile, O0 speed): `Simd<T, N>` -> `<N x T>`,
   `f16` -> `half`, `bf16` -> `bfloat`; lane ops = direct IR via `ModuleBuilder::intrinsic`
   (`src/lowering/builder.cpp:689`), also at O0. Aliases `f32x4` .. no import (spec rule 1).
2. Checked integer lanes: `llvm.{s,u}{add,sub,mul}.with.overflow.vN` + `llvm.vector.reduce.or` of the i1 mask -> one
   branch to P0001; `+%` = plain op. Floats IEEE; no fast-math flag ever, except `reduce_add_unordered` (`reassoc`).
3. Determinism contract: float results bit-identical on x86-64 / aarch64 / riscv64 for `+ - * /`, `sqrt`, casts,
   `mul_add`, CR math (D-H7.10), fast tier (D-H7.11). Holds because there's no contraction, no x87, no FTZ / DAZ,
   and math is correctly rounded. Documented exceptions: NaN payload / sign, `reduce_add_unordered`, vendor approximation intrinsics
   (`_mm_rcp_ps` differs Intel vs AMD), user MXCSR / FPCR writes.
4. Per-function features: `@codegen::target_feature` -> LLVM `target-features` fn attr (seam
   `src/lowering/abi.cpp:119-132`); safety per spec rule 7 (E0851). `arch::has_feature` = Crux code (x86 `cpuid` +
   `xgetbv` via H6.3 asm; `getauxval`, `IsProcessorFeaturePresent`, `sysctlbyname`), lazy atomic static (H4.2-H4.3).
5. Vendor intrinsics generated from the pinned clang: surface = `clang -Xclang -ast-dump=json` over `immintrin.h` /
   `arm_neon.h` (names, types, `target(...)` attrs); lowering recipe = clang `-O1` IR of a one-call wrapper per
   intrinsic -> compiler table (generated `.inc`), no per-build parse.
6. Math (phase H7m): scalar CR functions vendored from LLVM libc (pinned checkout `C:\repos\llvm-cairn-23` @6dfe1677,
   same license + pipeline as `third_party/compiler-rt`) -> lazy archive; fast tier + linear algebra in Crux.

## Decisions (default taken; user may overrule)
- D-H7.1 Lanes `1 <= N <= 64`, E0850 above (Rust parity; LLVM legalization of huge vectors = representation limit,
  fits no-arbitrary-limits). `T` includes `i128` / `u128` (scalarized helpers).
- D-H7.2 Non-power-of-two N padded = LLVM layout (`Simd<f32, 3>` size 16 align 16) -> not Plain (spec §15 rule 7
  already says so; H7.3 confirms, `to_array()` = byte path). Alt: unpadded (fights `<3 x T>` codegen).
- D-H7.3 Crux ABI: `Simd` <= 16 bytes by value in registers, larger by hidden pointer -> ABI independent of the
  caller / callee features (Rust lesson: AVX vs non-AVX mismatch). C ABI / `vectorcall` = clang shape; an extern fn
  with a 256 / 512-bit vector param needs that feature in its own set (E0851). Alt: always by value (miscompile risk).
- D-H7.4 `min` / `max` = IEEE 754-2019 minimumNumber / maximumNumber (`llvm.minimumnum`): NaN ignored, -0 < +0 ->
  deterministic (`llvm.minnum` leaves +-0 open). Alt: minnum (Rust today).
- D-H7.5 `f16` / `bf16` literals exact: f64 `from_chars`, exact decimal compare when it lands on a midpoint (no double
  rounding; model = f32 path `src/checker.cpp:7420-7437`). Ops via f32 (exact for `+ - * /` `sqrt`); `mul_add` via
  f64 (exact product, 53 >= 2p + 2).
- D-H7.6 Dispatch test override: env `CRUX_CPU_FEATURES=-avx2,-fma`, read once at first detection, hosted only,
  can only remove features (never unsafe). Alt: std testing API.
- D-H7.7 Vendor intrinsics live in a compiler table, not generated `.cx` (programs not importing them pay zero parse);
  `crux doc` + LSP render from it. Immediate operands must be constant (E0852 text widened). Rows not runnable on
  the host CPU (AVX-512, NEON) = IR equality vs clang only.
- D-H7.8 Feature names = LLVM names, list generated per arch (pinned `llc -mattr=help`) -> E0802 unknown.
- D-H7.9 Hosted default CPU stays baseline (x86-64 v1, armv8-a); profiles raise via H5.2 `cpu`. Rhift picks its
  release CPU in its own doc (hint: x86-64-v3 + dispatch only where measured).
- D-H7.10 Math source = LLVM libc math (CR all f32; f64 per its table), one -O2 object per function -> `math.a`
  (lazy). Gaps -> CORE-MATH (MIT) per function, else documented ulp. Symbols `crux_math_*` so LLVM never folds them
  with host libm; frontend `const` eval links the same sources into cruxc (CR = same bits). Archive also defines the
  libcall names LLVM emits (`floorf`, `fmaf`, `fmodf` ..), linked before the CRT (int128 D531 order).
  Alt: platform libm (not CR, differs Win / Linux, CRT-bound).
- D-H7.11 No fast-math scopes (closes spec "Deferred: fast-math scopes"): explicit `std::math::fast` (documented max
  ulp, plain mul / add -> deterministic, vectorizable, generic over `f32` / `Simd<f32, N>`) + `mul_add` +
  `reduce_add_unordered`.
- D-H7.12 Linear algebra = glam model. `Vec2` / `Vec4` / `Quat` = `distinct` over `f32x2` / `f32x4` (GPU rows = Simd
  rows, D-C60); `Vec3` = `distinct` over `f32[3]` (12 B, Plain, GPU field `@layout::vec Vec3`); `Vec3A` = `distinct`
  over `f32x3` (16 B SIMD); `Mat3` = 3 x `Vec3A` (not GPU-safe); `Mat4` = 4 x `Vec4` columns (GPU-safe). Column-major,
  column vectors, right-handed, depth 0..1 + reverse-Z helpers; f64 twins `DVec2-4` / `DMat4` / `DQuat`; `IVec2-4` /
  `UVec2-4`. Answers Rhift H7-2: GPU-safe = Vec2, Vec4, Quat, Mat4, IVec / UVec 2 + 4; Vec3 via `@layout::vec`.
- D-H7.13 O0 game perf: measure math lib O0 vs C++ glm -O0 twin (H7.9); over band -> std math leaves `alwaysinline`
  at O0 (A/B compile time). Measure first.

## File map
- Backend: `src/codegen/emit.cpp`, `src/codegen/emit.hpp`, `src/codegen/llvm_api.def`, `src/codegen/llvm_sink.cpp`
  (type switch :230-250 gains half / bfloat), `src/codegen/sink_check.cpp`.
- Lowering: `src/lowering/builder.hpp`, `src/lowering/builder.cpp`, `src/lowering/expressions.cpp`,
  `src/lowering/abi.cpp`, `src/lowering/c_abi.cpp`, `src/lowering/types.cpp`, `src/lowering/debug_types.cpp`.
- Frontend: `src/checker.cpp`, `src/parser.cpp`, `src/source.cpp` (`round_floating` :1158), `src/annotations.cpp`
  (`codegen` namespace :8-9), `src/crux.hpp`, `src/diagnostic_index.inc`, `src/target.cpp`, `src/main.cpp`.
- Runtime / vendor: `CMakeLists.txt:209-244` (helper archive), `third_party/compiler-rt/MANIFEST`,
  `scripts/vendor_llvm_headers.py`, `runtime/debug/crux.natvis`, `runtime/debug/crux_gdb.py`,
  `runtime/debug/crux_lldb.py`.
- Tests / docs: `tests/test_compiler.py`, `tests/llvm_smoke.cpp`, `tests/interop_twins/`, `tests/vectors/`,
  `scripts/benchmark_runtime.py`, `docs/PERFORMANCE.md`, `docs/TARGETS.md`, spec, layout-control.md, `docs/manual/`.
- New: stdlib/std/simd.cx, stdlib/std/arch.cx, stdlib/std/math.cx, stdlib/std/math/fast.cx,
  stdlib/std/math/linear.cx, third_party/llvm-libc/ (math closure + MANIFEST), scripts/gen_arch_intrinsics.py,
  src/codegen/arch_intrinsics.inc (generated), tests/vectors/f16.json, tests/interop_twins/test_c_simd.py,
  docs/manual/21-simd-numerics.md, docs/manual/22-math.md.

## Steps phase H7 (7)
- H7.0b [O] Cross object emission: bind AArch64 (+ RISCV for H8) `LLVMInitialize*` (verify `LLVM-C.dll` +
  `libLLVM-23.so` export them), TM CPU per arch ("generic" until H5.2), `--emit-obj` for non-host profiles, no link.
  Check: linux-arm64 / windows-arm64 objects disassemble as aarch64 (`llvm-objdump`); x86 IR + objects byte-identical
  (G5); capabilities `codegen_only`. Whichever of H5.2 / H7.0b lands first owns `emit.cpp:212-219`.
- H7.1 [O] Bit intrinsics + endian / byte methods (rule 6) -> `ctpop` / `ctlz` / `cttz` / `fshl` / `fshr` / `bswap` /
  `bitreverse`; checker constant fold. Check: exhaustive u8 / u16, 10^6 random u32-u128 vs C twin builtins, O0 + O2;
  fold == run time; `next_power_of_two` P0001; asm table rows.
- H7.2 [O] `f16` / `bf16`: literals (D-H7.5), ops, casts, C ABI `_Float16` / `__bf16` (else E0609), debug info,
  compiler-rt helpers (`__extendhfsf2`, `__truncsfhf2`, `__truncdfhf2`, `__truncsfbf2` ..) into the archive (renamed
  builtins.a). Check: all 2^16 values convert = tests/vectors/f16.json; 10^6 random pairs per op = f32-then-round oracle
  (f64 for `mul_add`); C twin ABI Win + Linux; Plain (D691); debugger script prints a value; D-C62 f16 rows on.
- H7.3 [O] `Simd<T, N>` (rules 1-4, 10; D-H7.1-D-H7.4): build, lanes, checked / wrapping ops, `lanes_*` masks,
  `select`, `any` / `all`, `shuffle` (E0852), reductions, checked `as`, `load` / `store`, math methods; debug info
  (vector DWARF, natvis); manual chapter 21. Check: each op x T x N in {1,2,3,4,8,16,64} vs scalar loop, O0 + O2;
  trap per lane position; E0850 / E0852 / E0832 (`Simd<f32, 3>` bytes); asm rows SSE2 + NEON; D-C62 Simd rows on.
- H7.4 [O] `@codegen::target_feature`, `arch::has_feature` guard (E0851), detection (D-H7.6, D-H7.8). Needs H4.2,
  H4.3, H5.2, H6.3 (if H6.3 is late: cpuid via a runtime C archive member, swapped later). Check: dispatch fast on host,
  fallback under override; each safe context accepted, rest E0851; E0802; one atomic load per check (IR scan); no
  `.init_array` / `.CRT$XC*`.
- H7.5 [O] Generated `std::arch::x86_64` (SSE..AVX-512, vendor types `distinct` over Simd + `bitcast`) + `aarch64`
  NEON (D-H7.7). Check: every entry IR == clang -O1 IR (normalized), both arches; execution differential vs clang
  twins on random inputs for host features; pointer intrinsics need `unsafe`; hello world build time + size unchanged.
- H7.6 [O] Phase end: kernels dot, saxpy, utf8 validate, 4x4 matmul vs C intrinsics twin (`scripts/benchmark_runtime.py`),
  band in `docs/PERFORMANCE.md` new "H7" section; rule 11 inlining cost measured; compile A/B (100k project, hello);
  security review (H7.2 helpers, H7.5 generator inputs); reviewer high; gates; `scripts/phase_bench.py`.

## Steps phase H7m math (follow-up, step cap; before G2)
- H7.7 [O] Scalar math f32 / f64 (D-H7.10): vendor + archive + compiler-known methods (`sqrt cbrt hypot exp exp2
  exp_m1 ln log2 log10 ln_1p powf powi sin cos tan sin_cos asin acos atan atan2 sinh cosh tanh asinh acosh atanh floor
  ceil round round_ties_even trunc fract abs copysign signum clamp mul_add to_radians to_degrees`), `std::math`
  constants, determinism contract in spec + manual. `powi` = CR pow (not `llvm.powi`). Check: exhaustive f32 per
  function (slow label) 0 ulp; f64 hard cases + 10^7 random; special values; Win == Linux output hash; hello world links
  no math member; `llvm-nm -u` on math.a: no libc. Stop if a function needs errno / TLS / libc++ runtime.
- H7.8 [O] Fast tier + Simd lane math (D-H7.11): `std::math::fast` (sin, cos, sin_cos, tan, atan, atan2, exp, exp2,
  ln, log2, pow, rsqrt, recip) generic over `f32` / `Simd<f32, N>`; Simd CR methods = per-lane CR. Check: exhaustive
  f32 max ulp <= documented; Simd fast == scalar fast bit-exact per lane; speed vs CR + vs C twin of same polynomial.
- H7.9 [O] `std::math` linear algebra (D-H7.12, D-H7.13). Check: identities + random vs C++ glm twin (bit-exact where
  same op order, else documented tolerance); `@layout::gpu` accepts Vec2 / Vec4 / Quat / Mat4 / `@layout::vec Vec3`,
  rejects Mat3 / Vec3A (E0841 + fix text); O0 + O2 perf vs glm; std rule 9 common tasks (Crux / Rust glam / Go).
- H7.10 [O] Phase end H7m: perf bands vs glibc / UCRT libm + glm; security review (vendored math); reviewer high;
  gates; Rhift G2 readiness ping.

## Verification plan
- Asm spot checks (`llvm-objdump -d`, matcher script), per row SSE2 / AVX2 (`target_feature`) / NEON (H7.0b objects):
  f32x4 add `addps` / `vaddps` / `fadd v.4s`; `mul_add` `vfmadd231ps` / `fmla`; shuffle `shufps` / `zip1`;
  ordered `reduce_add` = sequential `addss` (no `haddps`); checked i32x4 add = `paddd` + mask + one branch;
  `count_ones` popcount bit trick on SSE2, `popcnt` with feature, `cnt` NEON; f16 convert `vcvtph2ps` (f16c) / `fcvt`.
- Ulp: f32 exhaustive vs f64-CR reference, mpmath re-check within 1 f64 ulp of an f32 midpoint; f64 random + CORE-MATH
  worst-case lists vs mpmath (test-only, skip with reason if missing); special-value tables per function.
- Determinism: fixed-input output hash Win == Linux; aarch64 rerun after H8.3 (none-arm64 under QEMU).
- Every step: O0 + O2, G1 G2 G7 G8; tip G3; codegen steps + G4 G5; phase ends all gates. Debug-info rule: H7.2 / H7.3
  scripted debugger tests (gdb, lldb, cdb).

## Format bumps
- Runtime fingerprint `crux-runtime-6` (`src/main.cpp:806`) -> 7 at H7.2 (builtins.a), -> 8 at H7.7 (math.a).
- capabilities JSON: `simd`, `f16`, `codegen::target_feature`, per-target feature list (H7.3-H7.4).
- Module interface text: Simd / f16 spellings, target_feature attr (H7.3-H7.4); no cache-key format bump (H5 owns
  cpu / features). Spec §5 edits: N cap, min / max, ABI, determinism, fast-math closed.

## Security review points
- H7.6 + H7.10: third-party code in every program that uses it (compiler-rt f16, LLVM libc math): pin + sha256 + source
  closure (int128 step 2 model); generator reads pinned clang output only, no network. Env override can only disable.

## Dependencies
- Done: R4c const generics + `std::ops` (c7). Start now: H7.0b-H7.3, H7.7. H7.4 waits H4.2 / H4.3 / H5.2 / H6.3;
  H7.5 after H7.4; H7.8-H7.9 after H7.3 (+ H3.4b rows). H8.3 reruns H7 vectors on aarch64. ROADMAP.md:1393
  "Math lib" row -> H7m.

## Notes (filled per step)
