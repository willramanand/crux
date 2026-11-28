# H7 SIMD + numeric hardware (+ math lib phase H7m)

Status: design done (H7.0, 2026-11-23; lanes / layout / ABI / f16 / GPU / arch inputs 2026-11-24). Spec: `docs/Crux_Language_Spec.md` "SIMD and numeric hardware" (:221-299;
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

## Lane semantics (H7.0 2026-11-24; H7.3 builds)
- Lane `i` = array element `i` = byte offset `i * size(T)` (little-endian targets only; big-endian = H8 concern).
  `to_array` / `from_array` / `load` / `store` keep lane order; `v[i]` checked (P0006 run time, E0501 constant).
- Every lane is computed, then one check: integer `+ - *` -> `llvm.{s,u}*.with.overflow` i1 lanes,
  `/ %` -> `icmp eq 0` (P0002) + signed `MIN / -1` (P0001), shifts `icmp uge width` (P0003). Masks OR-reduced
  (`llvm.vector.reduce.or`) -> one cold branch; cold block names the first bad lane (D896). No partial result is
  observable (trap before the value is used); wrapping `+% -% *%` = plain `add` / `sub` / `mul`.
- Float lanes: IEEE per lane, no `fast` / `contract` flags (only `reduce_add_unordered` = `reassoc`). `mul_add` =
  `llvm.fma` (libcall-free on targets without FMA via compiler-rt `fmaf` member, H7.7 archive).
- Masks (D897, D898): `lanes_eq/ne/lt/le/gt/ge` on `Simd<T, N>` return `Simd<iK, N>` (K = bits of T: f32 -> i32,
  f16 / bf16 -> i16, u64 -> i64): all-ones = true, zero = false. Truth of a lane = its sign bit, also for masks
  built by hand -> `select(m, a, b)` = `select (icmp slt m, 0)`, `m.any()` / `m.all()` = reduce of the same i1
  vector. Lowers to `blendvps` (SSE4.1) / `movmskps` + test (SSE2); NEON: `cmlt #0` folds away after a compare.
  Mask bit ops (`& | ^ ~`) = integer lane ops, no new type (spec T7).
- `shuffle(a, b, [i0, ..])`: index array length M (1..64) = result lanes, each index < 2N, constant (else E0852)
  -> `shufflevector`. Single-input form `a.shuffle([..])` passes `a` as both inputs (no undef / poison lanes).
- Conversions: `v as Simd<U, N>` lane-wise with scalar `as` rules (int narrowing / float -> int checked per lane,
  P0004 + lane); different N = type mismatch (plain `as` error). Bit reinterpretation = `memory::bitcast<U>(v)` (spec §15,
  equal size, Plain only, E0831 / E0832) -> vendor types (rule 9) reuse it, no new op.
- Reductions: int `reduce_add` checked = wrapping reduce in 2x-width lanes (exact for N <= 64) + one range check
  (i128 lanes: sequential checked adds); float ordered `reduce_add` = `llvm.vector.reduce.fadd` start `-0.0`, no
  `reassoc` -> sequential (asm row: no `haddps`).
  `reduce_min/max` floats follow D-H7.4.

## Layout (CPU side)
| type | size | align | Plain |
|---|---|---|---|
| `f16` / `bf16` | 2 | 2 | yes (D691) |
| `Simd<T, N>`, N * size(T) a power of two | N * size(T) | x86-64 / riscv64: size; aarch64: min(size, 16) (D903) | iff T Plain |
| `Simd<T, N>`, other N (`f32x3`, `<5 x f32>`) | next_pow2(N * size(T)) (`f32x3` 16, `<5 x f32>` 32) | as above | no (tail padding, D-H7.2) |
- Probe 2026-11-24 (clang 23 `_Alignof(vector_size)` vs LLVM datalayout global align): x86-64 Win / Linux and
  riscv64 = size (16 / 32 / 64 / 512); aarch64 clang caps at 16 while LLVM's default vector align is the size ->
  Crux layout (`src/layout.cpp`) uses the clang value and lowering stores > 16 B vectors on aarch64 with
  explicit `align 16` (no LLVM-struct-implied padding). Spec rule 1 "target data layout" -> "target C ABI layout
  of the vector type" (edit in H7.3).
- `Simd<f64, 64>` = 512 B, align 512 on x86 (huge, legal; D-H7.1 cap keeps it bounded). Stack slots over 16-byte
  alignment use LLVM dynamic realign (already the case for `@layout::align`).

## Vector ABI per target (C ABI = clang shape; probed clang 23 -O1, IR + asm)
| target | 16 B vector arg | 16 B return | 32 B vector | `f16` / `bf16` | `f32x3` |
|---|---|---|---|---|---|
| win64 | pointer to caller copy (`movaps (%rcx)`) | XMM0 | arg by pointer; return YMM0 needs AVX (D-H7.3 E0851 on extern) | XMM0 (half / bfloat) | as 16 B |
| win64 `vectorcall` | XMM0-5 by position, HVA <= 4 (codegen-control.md H6.3 owns cc) | XMM0 | YMM0-5 with AVX | XMM | as 16 B |
| sysv x86-64 | XMM (SSE class) | XMM0 | AVX: YMM; no AVX: memory `byval` align 32 -> extern needs AVX (E0851) | XMM | `<3 x float>` in XMM |
| aapcs64 (Linux / Win arm64) | V reg (`q`) | V0 | by reference + sret (no 256-bit regs) | H reg | coerced `<4 x i32>` (clang) |
- Crux ABI (D-H7.3): Simd <= 16 B in vector regs by value, larger by hidden pointer (args) / sret (returns) on
  every target -> callee and caller features never change the ABI; `f16` / `bf16` by value in FP regs.
- C ABI lowering: `src/lowering/c_abi.cpp` gains a vector class per row above; win64 by-pointer and aarch64 `f32x3`
  coercion are emitted explicitly (LLVM win64 CC does the pointer pass for `<4 x float>` IR, but Crux mirrors clang IR
  so G5 snapshots match the twin). Twins per row in `tests/interop_twins` (aarch64 = IR equality only, D-H7.7).

## f16 / bf16 (H7.2)
- IR `half` / `bfloat`; ops = `fpext` to f32, op, `fptrunc` per operation (no excess precision kept across ops);
  `sqrt`, `+ - * /` exact this way; `mul_add` via f64 (D-H7.5). Equality / ordering like f32 (NaN != NaN).
- Casts: f16 <-> f32 / f64 widening exact; narrowing RNE single rounding (`__truncdfhf2`, `__truncsfbf2`; f64 ->
  bf16 via round-to-odd f32, D900). Int -> f16 / bf16 single rounding (D900; probe: clang i64 -> `_Float16` =
  `cvtsi2ss` + `__truncsfhf2` on x86 and `scvtf s` + `fcvt h` on aarch64 = double rounding, so Crux does not copy
  clang here). f16 / bf16 -> int checked like f32 -> int.
- Targets: x86-64 baseline has no f16 ops -> compiler-rt helpers; `f16c` / `avx512fp16` features (H7.4) let LLVM
  use `vcvtph2ps` / native ops; aarch64 armv8.2 `fullfp16` native.

## GPU layout of `Simd` / `f16` / `bf16` (Rhift H3-2, G1 gate; step H7.3g)
- Rules = D-C60 table (layout-control.md); H7.3g turns them on in `src/layout.cpp` `gpu_check` /
  `gpu_field_check` (rows land as data in H3.4b if that step runs first; else H7.3g adds them).
- Accepted (CPU offset / size / align == GPU): `Simd<T, 2>` / `Simd<T, 4>` for T in {i32, u32, f32, f64, i64,
  u64, f16, i16, u16, bf16} -> vecN (`f16x4` 8 / 8 == f16vec4; `f64x4` 32 / 32 == dvec4); `f16` / `bf16` scalars 2 / 2.
- Rejected, E0841 naming field, CPU vs GPU numbers and the fix:
  - `Simd<T, 3>`: CPU 16 B vs vec3 12 B (next field packs at +12 on GPU) -> fix `@layout::vec T[3]`.
  - `Simd<T, 1>` or N > 4: no GPU vecN (D901) -> fix `T` or `T[N]`; T = i8 / u8 / i128 / u128 / bool -> no GPU scalar.
  - `bf16` (scalar or lanes) under `hlsl_cbuffer`: HLSL has no bfloat16 (D902) -> fix `u16` + manual unpack.
  - aarch64 vs x86 differ only for > 16 B vectors (D903), never GPU-legal (max dvec4 = 32 B: x86 align 32 ==
    GPU 32; aarch64 align 16 != 32 -> E0841 on aarch64 hosts for `f64x4`, fix `@layout::vec f64[4]`).
- Mismatch rejection = the measured layout check H3.4a already runs (offset, size, stride, straddle); H7.3g only
  adds the type rows + messages, no new checker pass.

## `std::arch` generator inputs (H7.5)
- Surface + feature tags: pinned clang `immintrin.h` / `arm_neon.h` AST JSON (approach 5) -> names, params,
  `__target__` features, constant-immediate params (`__builtin_constant_p` / `_Static_assert` ranges -> E0852).
- Cross-checks (dev time, D899): clang `arm_neon.td` from the pinned LLVM checkout (same Apache-2.0-LLVM license);
  Intel Intrinsics Guide `data-*.xml` and Arm ACLE intrinsics JSON only as optional local inputs (no redistribution
  terms checked -> never vendored, skip with reason when absent). Generator output + its input hashes committed.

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
- D-C377 (H7.9 slice 1, g2-c) Linear algebra types are `c struct` wrappers, not `distinct` (D-H7.12 text):
  `Vec2 { v: f32x2 }`, `Vec4 { v: f32x4 }`, `Quat { v: f32x4 }`, `Vec3 { x, y, z: f32 }`, `Mat4 { x_axis ..
  w_axis: Vec4 }`. `c struct` = fixed C layout -> std430 `@layout::gpu` blocks take them (a non-c struct is
  E0801), C headers / bind-c see plain records; operators via `ops::*` conformances (operator methods `pub`).
  std140 rejects `Vec2` members (nested struct rounds to 16, E0841): correct std140 rule, documented.
  Alt: `distinct` over Simd (parses, but no conformance / method story yet; revisit with H7.9 slice 2).
- D-C378 (H7.9 slice 1) Module `std::math::linalg` (leaf beside `std::math`; import per type). Fixed op order,
  no FMA, no fast-math -> bit-identical on every target; `normalize` of zero = NaN lanes (glam);
  `Mat4.inverse(): Mat4?` (null when det is 0 / not finite; adjugate / det, MESA order); `slerp` falls back to
  nlerp when dot > 0.9995. Projections = glam `*_rh` formulas (depth 0..1) + `perspective_infinite_reverse_rh`.
  Reference = float64 Python (Rodrigues, Hamilton, Gauss-Jordan) + projection properties, 2e-5 rel tol;
  glm C++ twin + bit-exact rows = slice 2.
- D-C396 (H7.9 slice 2) Twins generated, not hand-kept: `scripts/gen_linalg.py` rewrites
  linalg.cx below its marker from the f32 types above (f64 `D*` = every item; `IVec2-4` /
  `UVec2-4` = integer subset: construct / lanes / `+ - * /` / dot / cross / min / max, u32 no
  `Neg`; checked integer ops). `Vec3A` = `c struct { v: Simd<f32, 3> }` (16 B), `Mat3` = 3 x
  `Vec3A`, f32 only (no `DVec3A` / `DMat3` yet), glam `Mat3` inverse / determinant order.
  `@layout::vec` also takes a c struct of 2..4 fields of one GPU scalar (std `Vec3` -> vec3,
  CPU size must equal n x scalar); std `Vec3A` / `Mat3` in a GPU record = E0841 with fix text.
  Alt: one generic `Vec<T, N>` (needs const generic params, not in the language yet).
- D-H7.13 O0 game perf: measure math lib O0 vs C++ glm -O0 twin (H7.9); over band -> std math leaves `alwaysinline`
  at O0 (A/B compile time). Measure first.
- D896 Lane trap message names the first failing lane (`cttz` of the i1 mask bitcast to iN, cold block only -> no
  hot cost). Alt: no lane index.
- D897 Mask lane truth = sign bit (`select` / `any` / `all` on hand-built masks are defined, match `blendv` /
  `movmsk`). Alt: bitwise select (`(m & a) | (~m & b)`, differs on non-canonical masks).
- D898 Mask type = `Simd<iK, N>` signed, K = bits of T (f16 / bf16 -> i16). No `Mask` type (spec T7).
- D899 `std::arch` inputs: pinned clang headers + `arm_neon.td` only committed / hashed; Intel XML + ACLE JSON
  optional dev-time cross-checks, never vendored (redistribution terms unchecked).
- D900 Narrowing to `f16` / `bf16` = one rounding: ints <= 32 bits via exact f64 then `fptrunc`; 64 / 128-bit ints
  and f64 -> bf16 via round-to-odd to f32 then RNE (24 >= 11 + 2 bits, correct). Differs from clang 23 (double
  rounding, probe above); C twins for these casts compare to an mpmath oracle, not clang.
- D901 `@layout::gpu` `Simd<T, N>` with N = 1 or N > 4 -> E0841 (no GPU vecN). Alt: N = 1 as scalar.
- D902 `bf16` under `hlsl_cbuffer` -> E0841 (no HLSL type); GLSL rules accept it (SPV_KHR_bfloat16), f16 = `half`.
- D903 Simd align follows the target C ABI (clang): aarch64 caps at 16, x86-64 / riscv64 = size. Spec rule 1
  wording changes in H7.3. Alt: LLVM datalayout align (C struct mismatch on aarch64 for > 16 B vectors).
- D904 (H7.1) `from_be` / `from_le` / `from_*_bytes` are type-associated (`u32.from_be(v)`, like
  `char.from_u32`), not value methods; `is_power_of_two` / `next_power_of_two` unsigned only (E0102 on signed,
  Rust parity: no sign question). Count results (`count_ones` ..) are `u32`. Alt: methods on values, signed too.
- D905 (H7.2) A `c struct` / `c union` holding `f16` / `bf16` (any depth) by value in a C signature = E0609
  (pass a pointer) until `c_abi.cpp` classifies 16-bit FP parts (clang: SSE class, `<N x half>` coercions).
  Scalars `f16` / `bf16` cross as `_Float16` / `__bf16` (IR half / bfloat). Alt: guess the coercion now.
- D906 (H7.2) Narrowing to `f16` / `bf16` traps like `f64 -> f32` (P0004 run time, E0501 constant): a finite
  f32 / f64 past +-max, an integer that rounds to inf (f16: |v| >= 65520; bf16: u128 >= 2^128 - 2^119);
  +-inf / NaN pass; arithmetic overflow gives inf (IEEE). Alt: narrowing saturates to inf silently.
- D907 (H7.3) `Simd` / `TxN` need no import; `Simd<T, N>`, `simd.Simd` and `std::simd::Simd` all name the
  builtin (no stdlib/std/simd.cx yet); a `TxN` alias resolves before user types of that name. Alt: std module.
- D908 (H7.3) Method spellings: `mask.select(a, b)`, `a.shuffle([..])` / `a.shuffle(b, [..])`,
  `X.splat(x)` / `X.from_array(a)` / `X.load(xs, i)` on a `TxN` alias, `v.store(ys, i)` -> no free `select` /
  `shuffle` names in every scope (spec rules 3-4 reworded). Alt: free builtins (collide with user fns).
- D909 (H7.3) **Overruled (user 2026-11-25) -> scalar broadcast; implemented H7.7f (D928).** Operators take two values of one Simd type: no scalar broadcast (`v * 2.0` = E0102, write
  `splat`), shift counts are the same Simd type (per-lane counts). Alt: implicit splat (hidden cost / type).
- D919 (H7.0b) `cruxc build --emit-obj [-o DIR]`: one object per CGU, `DIR/cgu-<i>.o` (default
  `.crux/build/<module>-<profile>-obj`), any profile, no store / embedded runtime / link / no-op manifest;
  refused with `run` / `check` / `--emit-llvm` / `--sanitize` / `--test` (E0005). capabilities
  `code_generation` = `host_only` (host) / `codegen_only` (every other profile). Alt: one merged object
  (needs LLVMLinkModules2 + loses per-CGU parallel later) or `-o FILE` for single-CGU programs.
- D920 (H7.7) Math members live in the runtime `builtins.a` next to the int128 helpers (one -O2 object per
  function, `crux_math_<name>[f]`), not a separate `math.a`: one archive, members still lazy, no extra link arg.
  Runtime fingerprint `crux-runtime-8`. Vendored freestanding (`LIBC_FULL_BUILD`, errno mode undefined, OS
  macros undefined, `-fno-math-errno`): `llvm-nm -u` shows only `_fltused` (Windows). Alt: separate math.a.
- D921 (H7.7) **User 2026-11-25: switch to a tuple once L2 tuples land (ROADMAP L2 row) — Done in L2.2d: `sin_cos()` and `fast::sin_cos()` now return `(T, T)` (`(sin, cos)`).** Previously returned `T[2]` = `[sin, cos]` (no tuples yet). Alt: out pointers / named struct.
- D922 (H7.7) **Overruled (user 2026-11-25) -> trap on lo > hi / NaN bound; implemented H7.7f (D929).** `clamp(lo, hi)` = select chain `x < lo ? lo : x > hi ? hi : x`: NaN x stays NaN, `lo > hi` not
  checked (no panic, unlike Rust). Alt: P-code trap on lo > hi or NaN bounds.
- D923 (H7.7) **Overruled (user 2026-11-25) -> vendor CORE-MATH CR versions; implemented H7.7f (D930).** f64 `sinh cosh tanh asinh acosh atanh` are missing from LLVM libc -> derived in runtime/math.cpp
  with fdlibm formulas over the CR exp / expm1 / log / log1p: <= 1 ulp measured, same bits everywhere, not CR.
  Alt: vendor CORE-MATH now (CR; later, debt row).
- D924 (H7.7) Reference vectors = `tests/vectors/math.json` from scripts/gen_math_vectors.py (decimal oracle at
  80 digits, seed 7707, 160 cases per function incl. specials + hard-ish ranges; f32 RNE via Fraction). Test
  runs O0 + O2, 0 ulp (D923 rows 1). Exhaustive f32 / 10^7 f64 deferred (slow label, debt). Alt: mpmath dep.
- D925 (H7.7) `powi(n: i32)` = CR `pow(x, n as T)` (not `llvm.powi`, which is repeated multiply): exact
  for f64, f32 for |n| <= 2^24 (i32 -> f32 rounds beyond). Alt: int-exponent CR routine.
- D926 (H7.7) `std::math` constants are `f64` only (19: PI, TAU, E, SQRT_2, FRAC_1_SQRT_2, LN_2, LN_10, LOG2_E,
  LOG10_E, LOG2_10, LOG10_2, FRAC_PI_2/3/4/6/8, FRAC_1_PI, FRAC_2_PI, FRAC_2_SQRT_PI); `as f32` rounds once to
  the nearest f32. Alt: `f32::PI` associated consts (needs builtin assoc consts) or `_F32` twins.
- D927 (h7-3d) Debt routing after H7.7: f16 / bf16 math methods stay with H7.8 (widening to the f32 CR result
  rounds twice; each function needs an exhaustive 2^16 oracle first), math const-fold stays refused until cruxc
  links the vendored objects (HX), aarch64 Simd align cap 16 (D903) waits for the first aarch64 run (H9; needs
  packed records or datalayout vector entries). Win == Linux: per-function XOR of result bits pinned in
  `test_float_math_vectors` (reference XOR for CR, Windows-recorded for the D923 derived six). Alt: do the f16
  methods now via widen + round and document "<= 0.5 ulp + double rounding".
- D928 (H7.7f) Simd scalar broadcast (D909 overrule): the checker rewrites the scalar operand to
  `simd.splat(x)` (lowering sees two vectors: insertelement + shufflevector, O2 folds constants).
  Scalar = the lane type exactly, stricter than `let x: u32 = c` (no lossless widening either: `v << c`
  with `c: u8` on u32x4 = E0102); untyped literals take the lane type. Shift: scalar count only on the
  right. `==` / `<` with a scalar stay E0102 (no Simd == Simd). Alt: allow the scalar widening rules.
- D929 (H7.7f) clamp bound check (D922 overrule) = new panic code P0011 "invalid argument" (message
  `P0011: invalid argument: clamp needs lo <= hi, neither NaN`), one guard `!(lo <= hi)` before the
  select chain; constant bounds fold it away at O2. Simd has no clamp (nothing to extend). Alt: reuse
  P0009 assertion failed (Rust's clamp is an assert) or one code per method.
- D930 (H7.7f) CORE-MATH (MIT) at f83ac5e3 vendored by scripts/vendor_core_math.py: 6 binary64 .c files
  + LICENSE (git blobs, not the CRLF checkout), MANIFEST sha256 + `upstream` hash of patched files, ctest
  `core-math-vendor`. One patch: `~0ul` -> `~0ull` (upstream's `~0ul>>12` mantissa mask is 2^20 - 1 on
  LLP64 Windows). runtime/math.cpp kind 7 includes the .c inside the C++ TU with `__builtin_fma` ->
  LLVM libc `fputil::fma` (hardware FMA where the target has it, exact software fma at x86-64 v1): no
  `fma` libcall, `llvm-nm -u` = `_fltused` only; `-Dcr_<name>=crux_math_<name>`, one member per function.
  0 ulp on the 160-case vectors O0 + O2; MATH_DERIVED_XOR pins dropped (reference XOR). Alt: compile as C
  + a separate `crux_math_fma` member (one more member, an extra call per fma).
- D931 (so-0) no libm calls from rounding / fma: x86-64 below SSE4.1 lowers `llvm.floor / ceil / trunc /
  round` to `floor` / `round` / .. libcalls and below FMA `llvm.fma` to `fma` / `fmaf`; Linux links no libm
  (Debug `x.round()` failed `ld.lld: undefined symbol`). Lowering (`Backend::float_rounding` /
  `float_fma`, scalars + Simd lanes, f16 / bf16 lanes through f32 / f64): with the feature (aarch64 always)
  the intrinsic stays; else floor / ceil / trunc / round expand inline (|x| < 2^(p-1): fptosi + sitofp +
  copysign, floor / ceil step 1, round adds +-1 when the exact fraction >= 0.5; else x) and mul_add calls
  builtins.a `crux_math_fma{f}` (LLVM libc `fputil::fma`, kinds 8 / 9, lane by lane for Simd). Hello
  world unchanged (lazy members). Test `test_float_rounding_links_without_libm` (O0, O2, x86-64-v2 run;
  v3 build). Alt: `floor` / `fma` named members in builtins.a (clash with libm / ucrt when C code links
  it) or always the intrinsic + `-lm` (pulls libm, D920 stop rule).
- D932 (so-0) constant `clamp` bounds that always panic (lo > hi or a NaN bound, both folded constants) =
  E0501, the constant form of P0011 like constant slice bounds / `next_power_of_two`. Alt: warning only.
  Same step: `vendor_core_math.py --check` also compares the MANIFEST with FUNCTIONS + LICENSE (a .c deleted
  with its line fails; ctest `core-math-vendor-check`); a shifted Simd operand keeps the Simd target again.- D-C384 (H7.4) A `@codegen::target_feature` fn taking or returning a Simd over 16 bytes by value = E0901
  until the D-H7.3 hidden-pointer ABI lands: LLVM passes `<8 x float>` in YMM only with AVX, so a caller
  without the feature passes it differently (measured: segfault at O0). Alt: implement D-H7.3 now (abi.cpp,
  parallel lane) or pass by pointer only for feature fns (two ABIs).
- D-C391 (H7.5) A vendor call lowers to an internal `alwaysinline` thunk `@crux.arch.<name>` per CGU carrying the
  row's `target-features`; vectors over 16 bytes cross it by pointer (params = ptr + pointee slot, result = sret),
  so a caller without AVX never passes YMM / ZMM in registers. LLVM inlines it only where the caller has the
  features; elsewhere (under `unsafe`) it stays a real call = still correct. Alt: inline body in caller (wrong
  ISA selection without caller features) or by-value thunk (ABI mismatch across feature sets).
- D-C392 (H7.5) Bodies come from one `-O1 -S -emit-llvm` compile of every intrinsic's address with all features
  on (`-mavx512f` + `-target-feature +f` each); rows outside the replayable IR subset (multi-block, freeze, gep,
  masked memory, other fcmp predicates) are skipped with a counted reason, not hand-written. Alt: clang AST
  builtin lowering table (re-implements clang CodeGen).
- D-C393 (H7.5) Integer vendor types keep clang's `i64` lanes (`M128i: i64x2`); the intrinsic picks the lane
  width. Alt: per-width `M128i8..` types (not Intel's surface, rule 9 exact names).
- D-C394 (H7.5 slice 3) NEON vector types are the plain `Simd` spellings (`int8x16_t` = `i8x16`,
  `float64x1_t` = `f64x1`), no `distinct` types: the lane type is in the C name, so a distinct
  wrapper adds only `from_repr` / `repr` noise (rule 11). Rows whose tags are not all run-time
  detectable (`runtime_feature_bit` aarch64 list) are skipped, not generated unguardable. Alt:
  `distinct Int8x16: i8x16` per C type (Rust `core::arch` shape).
- D-C397 (H7.8) `std::math::fast` = compiler builtin (checker `fast.<op>` PointerMethod, one IR
  sequence in src/lowering/math_fast.cpp over a scalar or `<N x float>`), not a std `.cx` body:
  generic over f32 / `Simd<f32, N>` without a `Float` trait, and Simd lane i == scalar bit for
  bit by construction. Cephes f32 polynomials + Cody-Waite (sin / cos / tan reduce by pi/2 in
  three parts, documented domain abs(x) <= 8192, tan 3 ulp only to 100), plain fadd / fmul, no
  FMA, no table, fixed Estrin order for the >= 6-term polynomials (Horner made scalar ln
  latency bound). `pow` = exp2(y log2 x) in f32: 8 ulp for results in [2^-8, 2^8], worse at the
  range ends (documented, no double-f32 log). NaN sign / payload unspecified (O2 folds to
  +qNaN). Simd CR methods = scalar `crux_math_*` per lane (f32 + f64 lanes, not f16).
  Alt: vector libm (SLEEF, more ulp classes, big vendored dep) or a std `.cx` body per width.
- D-C395 (H7.5 slice 4) An immediate operand is an ordinary argument that must be a constant
  expression (E0852 otherwise, message lists the accepted values); lowering emits one thunk per
  (row, value). Clang is the oracle for which argument is the immediate ("must be a constant
  integer"), its range, each value (Sema + backend isel) and the result type; the table stores
  token-shape templates + per-value holes. Domain = one 256-value window bounded by the Crux param
  type (i8 -> -128..127, else 0..255) intersected with clang's range. Alt: Rust
  `#[rustc_legacy_const_generics]` const-generic form (needs const generics on fns; same oracle).
- D-C385 (H7.4) `arch::has_feature` takes a text literal only (E0102 otherwise) and the guard recognises
  only an `&&` chain of such calls as the whole `if` condition (no `let` flags, no `!`, no early-return form).
  Detection word lives in the panic runtime object (runtime/cpu.c `crux_cpu_features`, bit 63 = filled,
  `crux_cpu_detect` on a 0 word): a profile feature folds to `true`, a known but undetected one (aarch64
  until slice 2) folds to `false`. Alt: a std `.cx` body + `std::atomic` static (needs cpuid asm in Crux).
- D910 (H7.3) `v as Simd<U, N>` lowers lane by lane through the scalar cast (each lane its P0004 check, first
  failing lane traps); O2 re-vectorizes the plain cases. Alt: vector cast + OR-reduced range masks (later perf).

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

## Steps phase H7 (8)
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
  trap per lane position; E0850 / E0852 / E0832 (`Simd<f32, 3>` bytes); asm rows SSE2 + NEON; C ABI twins per
  "Vector ABI per target" row (win64 by pointer, sysv XMM, aarch64 IR only); D896-D898, D903 layout; spec rule 1 wording "target data layout" -> "target C ABI layout of the vector type" (D903, h7-0 review).
- H7.3g [O] GPU layout rows (Rhift H3-2, G1 gate): `Simd` / `f16` / `bf16` rows of D-C60 in `src/layout.cpp`
  (section "GPU layout of `Simd` / `f16` / `bf16`", D901-D903); needs H7.2 + H7.3 (+ H3.4b `hlsl_cbuffer`, else
  its bf16 row waits). Check: std140 / std430 / scalar / hlsl fixtures accept `f32x2` / `f32x4` / `f16x4` / `f64x4`
  / `f16` / `bf16` at GPU offsets; E0841 + fix text for `f32x3`, `f32x8`, `Simd<f32, 1>`, `u8x4`, hlsl `bf16`;
  ROADMAP H3-2 row ticked.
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
- H7.8 [O] [x] (`h7-8`, D-C397) Fast tier + Simd lane math (D-H7.11): `std::math::fast` (sin, cos, sin_cos, tan, atan, atan2, exp, exp2,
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
- ABI: one C twin per "Vector ABI per target" row (args + returns, 16 / 32 B, `f32x3`, f16 / bf16), Win + Linux
  run, aarch64 IR equality vs clang; casts to f16 / bf16 vs mpmath oracle (D900), not clang.
- GPU (H7.3g): committed slangc / spirv-reflect / dxc fixtures (D-C61) gain Simd / f16 / bf16 structs.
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
- H7.6 review (2026-11-27): generator = no network, refuses any clang but the PINNED commit, records header sha256;
  values written digits only, names through `c_string` escape. Compiler: user immediate bounded ±2^40 then table
  lookup (out of range / negative -> E0852), value enters IR via `std::to_string` only (no text splice); table is
  trusted build input (`holes.at` throws on corrupt row). H7.2 compiler-rt helpers pinned by
  `third_party/compiler-rt/MANIFEST` sha256 (tests). No finding.
- H7.10 review (2026-11-27, vendored math): `third_party/llvm-libc` (pinned source, MANIFEST sha256 per
  file, ctest `llvm-libc-vendor` --check) and `third_party/core-math` (MANIFEST sha256 + upstream hash per
  file, ctest `core-math-vendor`) build into builtins.a; `llvm-nm -u builtins.a` = `__clzti2`,
  `__udivmodti4`, `_fltused` only (no libc, no errno / TLS). Inputs are plain floats (no pointers but
  sincos outputs the compiler passes). `std::math::fast` vendors no code: Cephes coefficients are
  constants emitted through `floating_bits` (no text splice); no table reads -> no index from input.
  No finding.

## Dependencies
- Done: R4c const generics + `std::ops` (c7). Start now: H7.0b-H7.3, H7.7. H7.4 waits H4.2 / H4.3 / H5.2 / H6.3;
  H7.5 after H7.4; H7.8-H7.9 after H7.3 (+ H3.4b rows). H8.3 reruns H7 vectors on aarch64. ROADMAP.md:1393
  "Math lib" row -> H7m.

## Notes (filled per step)
- H7.0b (`h7-0b`): llvm_api.def binds AArch64 + RISCV TargetInfo / Target / TargetMC / AsmPrinter
  (LLVM-C.dll + libLLVM-23.so export them, probed); emit.cpp initialize_target picks by the triple's arch
  component (x86_64 / aarch64 / arm64 / riscv64 / riscv32), once each. TM CPU per arch already from H5.2
  (`llvm_target_cpu`: aarch64 "generic"). Driver (src/main.cpp): `--emit-obj` (D919) skips the embedded
  runtime lookup + E0901, lowers each CGU, verifies, emit_object, writes `cgu-<i>.o`. Triple parsing for
  object format + COMDATs = one function (`object_format`, src/target.cpp). Tests: llvm-smoke emits COFF
  arm64 / ELF aarch64 / Mach-O arm64 / ELF riscv64 modules; test_cross_object_emission (6 profiles x O0 / O2:
  objdump format, symbols, aarch64 `adds` + undefined `crux_panic`; host object == linking build's stored
  object). Debt: hardening-debt.md `H7.0b` rows.
- H7.7 (`h7-0b`): third_party/llvm-libc = 245 LLVM libc files at 6dfe1677 (MANIFEST, `-text`), copied by
  `vendor_llvm_headers.py copy-libc-math` (compiles each wrapper for all 7 triples first). runtime/math.cpp =
  one wrapper per object by KIND (1-6 libc shapes, 7-12 D923 derived); CMake CRUX_MATH_FUNCTIONS -> builtins.a
  (D920); ctest `math-archive` (llvm-nm, no undefined but `_fltused`) + `llvm-libc-vendor`. Checker
  `float_method` (src/checker.cpp) rewrites to Expr::PointerMethod `float.<op>` (cast_type T; E0102 on operand
  type); `Backend::float_method` / `float_sin_cos` (src/lowering/expressions.cpp): sqrt / floor / ceil / round
  / trunc / abs / copysign / mul_add = intrinsics; round_ties_even inline `(|x| + 2^p) - 2^p` + copysign (x86-64
  v1 `llvm.roundeven` = `roundeven` libcall, absent in UCRT); fract = x - trunc; signum = select(uno, x,
  copysign(1, x)); to_radians / to_degrees = one multiply; rest = `crux_math_*` declared on first use
  (src/lowering/module.cpp resolve). Measured 0 ulp on every CR function f32 + f64 at O0 / O2, incl. f64 pow /
  atan / atan2 (LLVM's table says 1 ulp; the 160-case set found none). Hello world --release 158720 B = main (h7-3d: another
  hello source; the `discard io::println("hello, world")` hello is 156672 B at 5d9b1be5, 47a93e83, 4cfa4338,
  5032bf0d, 718b3ed3 and c59b537e = no growth; ctest `link-size` io rows pin that no CR math member links).
  Perf vs UCRT (clang -O2 C loop, 10^7 calls, x86-64 v1 objects, ns/call crux / ucrt): sinf 5.4 / 4.2, expf
  3.7 / 2.3, logf 2.8 / 2.4, sin 11.7 / 4.0, exp 5.9 / 3.1, log 4.3 / 3.5, pow 13.0 / 7.2 -> CR costs 1.2-2.9x,
  mostly no FMA at v1 (fast tier H7.8 + FMA multiversion = debt). Debt: hardening-debt.md `H7.7` rows.
- H7.1 (`h7-0`): checker `int_method` / `int_static` / `int_constant_call` (src/checker.cpp) rewrite to
  Expr::PointerMethod `int.<op>` (cast_type T) and fold constant operands (`fold_int_method`, 256-bit host
  bits; const items too). Lowering `Backend::int_method` (src/lowering/expressions.cpp): ctpop / ctlz / cttz
  (zero not poison) / fshl / fshr (count trunc / zext to T, modulo width) / bswap (u8 = identity) / bitreverse;
  `*_bytes` via a scratch slot + align-1 load; `next_power_of_two` = select(x <= 1, 1, 1 << (w - ctlz(x - 1)))
  + P0001 guard. Tests: test_integer_bit_methods (examples, P0001, E0102, E0501), _exhaustive (all u8 / u16,
  3000 xorshift u32 / u64 / u128 shifted for zero runs, O0 + O2, hash vs Python reference). Little-endian
  only (`ne` = `le`). Not done: C-builtin twin, asm rows, signed exhaustive, LSP completion (hardening-debt.md).
  h7-2 nit: `T.from_le_bytes([..])` with constant bytes folds in const items (`fold_int_bytes`; the byte
  array no longer counts as a composite constant).
- H7.2 (`h7-2`): `f16` / `bf16` = builtin names (Type::bits 16, `half()`), layout 2 / 2 + Plain via bits, IR
  kinds Half / BFloat (`IrTypes::f16 / bf16`, LLVMHalf / BFloatTypeInContext). Literals: f64 parse, then
  `round_floating` (RNE by power-of-two quantum, past max = inf); a double on a format midpoint compares
  the decimal exactly (`compare_decimal`, to_chars 800 digits) and steps toward it. Integer constants: round
  to odd at 53 bits, then RNE (D900, exact for i128). Lowering: ops fpext f32 / op / fptrunc; compares in f32;
  casts from half widen to f32 first; int -> half via f64; float -> half fptrunc + D906 guard. Runtime:
  compiler-rt `__extendhfsf2 __truncsfhf2 __truncdfhf2 __truncsfbf2 __truncdfbf2` (probe: the only half
  libcalls clang 23 -O2 emits on x86-64 Win / Linux; aarch64 none) built with `_Float16` / `__bf16` (XMM,
  the ABI LLVM calls them with) into `builtins.a` (was int128.a), runtime fingerprint crux-runtime-7.
  Tests: test_half_floats (examples O0 + O2, midpoints, P0004, E0501, E0609), _exhaustive (all 2^16 f16 /
  bf16 widen, 4000 xorshift pairs x + - * / per type + f32 narrowing vs Python RNE, hash), c-scalar-twins f16 /
  bf16 rows (both directions, Win + Linux), manual 03-types. Debt: hardening-debt.md `H7.2` rows.
- H7.3g part 1 (`h7-2`, scalars only): `gpu_scalar` (src/layout.cpp) maps `f16` / `bf16` to 2-byte GPU
  scalars (float16_t / bfloat16_t), so fields, `T[N]` and `@layout::vec f16[2..4]` pass the measured check.
  Fixtures (glslang 16.2 + spirv-reflect, GL_EXT_shader_explicit_arithmetic_types_float16 / 16bit_storage /
  bfloat16): f16_std430, f16_scalar, bf16_scalar ok; f16_std140 array stride 16 = E0841. Left: `Simd` rows
  (after H7.3), hlsl `bf16` E0841 (D902; hlsl_cbuffer check skipped until H3.4b).
- H7.3 + H7.3g (`h7-3`): Type::simd_of interns `Simd<T, N>` (Named, element = lane, length = N;
  src/source.cpp), simd_alias / simd_type (E0850) in resolve_type_shape (src/checker.cpp); layout
  next_pow2(N * size) aligned to it (x86 rule; IrTypes alignment of `<N x T>` = bit_ceil), Plain iff no tail
  padding (E0832), `c struct` fields OK. GPU rows: GpuChecker::describe_simd (src/layout.cpp) -> vec2 / vec4
  (f16 / f64 lanes too), E0841 + fix for N = 3 / 1 / > 4 / no GPU scalar; fixtures simd_* (22 cases).
  Ops: checker simd_method / simd_static / simd_binary -> Expr::PointerMethod `simd.<op>`; lowering
  src/lowering/simd.cpp (vector with.overflow + reduce.or guard, sdiv MIN/-1, shift `uge bits`, masks = sext
  of icmp / fcmp, select / any / all on `icmp slt 0`, reduce_add widened 2x + range check (i128 in order),
  float reduce_add = reduce.fadd from -0.0, min / max = minimumnum, f16 lanes via f32, mul_add f16 via f64),
  sinks gain extractelement / insertelement / shufflevector, FunctionBuilder lane-aware icmp / select /
  overflow / cast. Lane places = `T` GEP from the vector start. Tests: test_simd_type_layout,
  _gpu_layout_rows, _ops (O0 + O2), _traps_and_rejections, _ir; manual 24-simd. Debt: hardening-debt.md
  `H7.3` rows (ABI > 16 B by pointer, C twins, aarch64 cap, debug info, D896 lane names, asm rows, op matrix).
- H7.9 slice 1 (`g2-c`, D-C377 / D-C378): stdlib/std/math/linalg.cx (Vec2 / Vec3 / Vec4 / Quat / Mat4, f32).
  Tests: test_h7m_linalg_vectors (55 lines of f32 bits vs float64 reference: cross / dot / normalize / lerp /
  min / max, axis-angle, Hamilton product, quat -> mat, slerp, TRS, determinant, inverse, singular -> null,
  transpose, perspective near -> 0 / far -> 1, reverse Z, ortho box -> NDC, look_at; shown failing on a sign
  flip in `Quat * Vec3`), test_h7m_linalg_gpu_layout (std430 block 96 B; std140 Vec2 E0841); manual 24
  "Linear algebra". Left (slice 2+): f64 / int twins, Mat3 / Vec3A, glm C++ twin (bit-exact rows), O0 / O2
  perf vs glm (D-H7.13), std rule 9 common tasks, `@layout::vec Vec3`.
- H7.9 slice 2 (`h7-9b`, D-C396): Vec3A / Mat3 + generated f64 / int twins (scripts/gen_linalg.py, `--check`
  in test), `@layout::vec` on a 2..4-field c struct (src/layout.cpp vec_lanes), Vec3A / Mat3 GPU field E0841.
  glm 1.0 twin test_h7m_linalg_vs_glm (C++ built per run, skip if glm / clang++ absent; 7 bit-exact rows, 10
  within 1e-5, debug + release; shown failing on a 1-ulp change). Perf (PERFORMANCE.md `## H7.9`): O0 0.28x
  glm time, O2 0.88x -> D-H7.13 no `alwaysinline`. Manual 24 "Common tasks" (Crux / glam / mathgl).
  Debt `## H7.9 slice 2`.
- H7.4 slice 1 (`h7-4`, D-C384 / D-C385): `@codegen::target_feature` row (Argument::FeatureList, names vs
  src/target.cpp feature table -> E0802), `Function::target_features` -> fn attribute
  `"target-features"` = profile string + `+name` (src/lowering/abi.cpp; builder.cpp lets the fn's own key
  win over `every_function`). Checker `target_feature_use` (E0851) on direct calls + `function_pointer_of`;
  contexts = `unsafe`, caller closure (target_feature_closure), `feature_guards` stack pushed for an
  `if` then-block, profile static set. stdlib/std/arch.cx `has_feature` = `@runtime::builtin` ->
  PointerMethod `arch.has_feature` -> acquire load + `crux_cpu_detect` slow edge; runtime/cpu.c cpuid +
  xgetbv (OS AVX / AVX-512 state), `CRUX_CPU_FEATURES=-x` removes (D-H7.6). Tests:
  test_target_feature_dispatch (fast on host, fallback under override, debug + release),
  _contexts (4 accepts + profile, E0851 x5, E0802 x3, E0102, E0901), _ir (attribute, 2 loads for 2
  non-profile checks, no global_ctors); manual 24 "CPU features and dispatch". Left (slice 2): aarch64
  detection (getauxval / IsProcessorFeaturePresent / sysctl), freestanding E0813, method calls + closures
  inside feature fns, guard forms beyond `&&`, D-H7.8 generated name list (`llc -mattr=help`).
- H7.4 slice 2 (`h7-4b`): review shoulds: an interface-requirement method with target_feature =
  E0851 at its declaration (dyn / bound calls name the requirement; Rust parity), has_feature of a
  name neither in the profile nor runtime-detectable = E0802 (was folded false). aarch64 detection:
  runtime/cpu.c Linux `getauxval(AT_HWCAP)`, macOS `sysctlbyname("hw.optional.arm.FEAT_*")`,
  Windows `IsProcessorFeaturePresent(PF_ARM_*)` (no PF_ for rdm / fullfp16 -> undetected = false);
  `runtime_feature_bit` aarch64 list (same order). Dependents cleared to a fixed point
  (`crux_cpu_requires`, mirrors feature_rows implies) after the override. Closures:
  `Function::inherited_target_features` = the literal's enabled set (closures check after their
  enclosing fn, parser literal order). Guards: early exit `if (!chain || !x) { <exits> }` with no
  else pushes the names for the rest of the block (Stmt::Block, `exit_guard`). Left: freestanding
  E0813 (no freestanding target in the table yet), D-H7.8 generated list (pinned `llc`), aarch64
  run-time tests (no host; 5 triples syntax-checked), `let ok = has_feature(..)` bindings.
- H7.5 slice 1 (`h7-5`, fast mode): `scripts/gen_arch_intrinsics.py` (pinned clang check, text `-ast-dump`
  of `immintrin.h` -> names, C signatures, `TargetAttr` features; all-features `-O1` IR -> bodies, normalized;
  `--check` regenerates + diffs) -> `src/codegen/arch_intrinsics.inc` (3449 rows; skipped 1489: C type outside
  slice 1149, call form 74, call operand 64, line form 121, memory intrinsic 36, freeze 9, gep 4, fcmp 10, cast 9,
  select 4, no signature 9; macro / immediate intrinsics absent). Table `src/arch_intrinsics.*` (lazy map).
  `stdlib/std/arch/x86_64.cx` = `distinct` M128..M512i. Checker `vendor_intrinsic`: arch E0802, arity E0102,
  pointer args outside `unsafe` E0830, features via `target_feature_need` E0851 (same guards as H7.4).
  Lowering `src/lowering/arch.cpp` replays row IR (new `CastOp::Bitcast`, `Attribute::AlwaysInline`), D-C391.
  Tests `test_vendor_intrinsics_{run,contexts,every_row}` (every row builds `--emit-obj` debug + release,
  ~2.5 s each; generator `--check` when the pinned clang is present). Left: aarch64 NEON, immediate intrinsics,
  skipped row classes, differential vs clang twins (debt `## H7.5 slice 1`).
- H7.5 slice 2 (`h7-5b`, fast mode): review BUG fixed: every generated row tag (crc32, avx10.1/10.2,
  avx512ifma/vbmi/vbmi2/bitalg/fp16/bmm, avxvnni, avxifma, avxneconvert, sha512, sm3, sm4, movrs) is a
  `feature_rows` entry (implies per LLVM X86.td; sse4.2 -> crc32, avx10.2 -> avx10.1 -> the AVX-512 set) and a
  run-time bit (runtime/cpu.c: leaf 7.0 EBX/ECX/EDX, 7.1 EAX/EDX, 0x24 AVX10 version, 0x80000021 BMM; per LLVM
  Host.cpp). Rule: a new clang tag needs both (test_vendor_intrinsics_tags_guardable, whole table). Differential:
  test_vendor_intrinsics_differential runs 579 host rows (SSE..AVX2 + FMA + crc32, pointer-free, int / vector
  result) on seeded inputs vs a clang -O0 C twin calling the same `<immintrin.h>` intrinsic, result bits equal,
  debug + release (C twin gets INCLUDE / LIB from the CMake cache). Left: aarch64 NEON, immediate / macro
  intrinsics (E0852), skipped row classes, H7.6 (debt `## H7.5 slice 2`).
- H7.5 slice 3 (`h7-5c`, fast mode): review nits (differential skips without FMA via a CPUID probe;
  test_cpu_feature_bit_order: target.cpp / cpu.c names / enum agree). Generator `ARCHES` runs the same
  pipeline over `arm_neon.h` (aarch64-unknown-linux-gnu) -> `src/codegen/arch_intrinsics_aarch64.inc`
  (1817 rows; skipped 944: C type outside slice 818, feature not detectable 86, IR call form 16, cast
  form 24); x86_64 table byte-identical. `stdlib/std/arch/aarch64.cx` (doc only), D-C394 plain Simd
  types. Checker `vendor_row` by module, E0802 names the module's arch; lowering looks rows up by
  target arch. Tests `test_vendor_intrinsics_aarch64_{contexts,every_row}` (linux-arm64 objects,
  debug + release, one guarded call per tag set). Left: immediate / macro intrinsics (E0852; NEON
  `vld1q_*` / lane forms are macros too), skipped row classes, per-row IR diff vs clang, H7.6
  (debt `## H7.5 slice 3`).
- H7.5 slice 4 (`h7-5d`, fast mode): nits (whole-flag FMA check, per-table `arch` field, manual NEON
  section). Macro intrinsics (D-C395): `clang -E -dD` surface, types from casts / NEON `__sN` /
  `__ret` / ACLE vld1-vst1 / callee propagation; clang names the immediate, its range, each value
  (Sema, then an object compile per value: `Cannot select` refusals dropped) and the result type
  (`_Static_assert` typeof). Bodies per value -> token-shape templates + holes; features = the
  tags codegen names with base flags off (header text only as fallback). Tables: x86 4809 rows
  (macro 1360, immediate 1011), aarch64 2531 (macro 714, immediate 644). Checker E0852 lists the
  accepted values; lowering emits `crux.arch.NAME.V` per value. Tests
  `test_vendor_intrinsics_immediates_{run,contexts}`, every_row covers each immediate row at both
  ends of its range. Left: two-immediate macros, NEON poly / f16 / bf16 / tuple rows, per-row IR
  diff (debt `## H7.5 slice 4`).
- H7.6 (`h7-5d`): kernels dot / saxpy / utf8 / 4x4 matmul vs C intrinsics twin (`benchmark_runtime.py
  --workload simd`): Crux 0.72-1.02x of C; O0 thunk calls inlined (0 `crux.arch.*` left). Compile A/B vs main:
  hello + 100k O0 flat, cruxc.exe +2 MB (tables). `PERFORMANCE.md` `## H7`; phase record 2026-11-27. Left:
  AVX kernels, Linux run, quiet-host rerun (debt `## H7.6`).
- H7.8 (`h7-8`, D-C397): `std::math::fast` 13 functions over f32 / `Simd<f32, N>` (src/lowering/
  math_fast.cpp, stdlib/std/math/fast.cx error table) + per-lane CR Simd methods. Max ulp vs CR f32
  (every 61st f32 in domain): sin / cos / sin_cos 2, tan 3 (abs(x) <= 100), atan / atan2 3, exp 1,
  exp2 2, ln / log2 1, pow 8 (result in [2^-8, 2^8]), rsqrt 1, recip 0. Tests test_fast_math_values
  (bounds + IEEE specials, O0 == O2 bits), test_fast_math_simd_lanes (lane == scalar, CR lanes,
  E0102). Speed: PERFORMANCE.md `## H7.8`. Manual 03 "Floating point". Debt `## H7.8`.
- H7.10 phase end H7m (`h7-8`): review fixes first (sse4.2 -> crc32 / popcnt, avx -> xsave, vaes -> avx2,
  avx10.1 -> bf16 / vpopcntdq in target.cpp + runtime/cpu.c; test_cpu_feature_closure_vs_clang diffs every
  closure vs `clang -m<f>` macros + the runtime requires table, red on the old rows; macOS lazy AVX-512
  state; arch_immediate_body every value; C twin locals + size_t). Bands: PERFORMANCE.md `## H7m`.
  Rhift G2 readiness: vec / mat / quat (`std::math::linalg`, glm-checked, std430 rows), f32 SIMD
  (`Simd`, `std::arch` both arches, target_feature + has_feature), fast transcendentals (`std::math::fast`),
  deterministic mode (CR methods + fast tier same bits on every target, no FMA contraction) all on the
  branch -> H7m needs met once `h7-5d` .. `h7-8` merge. Open for G2: no f64 fast tier, no Simd CR
  `sin_cos` / `powi`, SSE-only kernel benches (debt `## H7.8`, `## H7.10`).
