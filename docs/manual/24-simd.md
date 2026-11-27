# SIMD: `Simd<T, N>`

`Simd<T, N>` is a fixed-lane vector of `N` lanes of `T` (an integer, float, `f16` or `bf16`
type; `1 <= N <= 64`, else E0850). It needs no import, like `Slice<T>`; `std::simd::Simd<T, N>`
names the same type. Every `TxN` whose lanes fill 64, 128, 256 or 512 bits is an alias:
`f32x4`, `u8x16`, `i64x8`, `f16x4`, ...

```crux run expect-exit=0
module simd::tour;

fn main(): i32 {
    let a: f32x4 = [1.0, 2.0, 3.0, 4.0];
    let b = f32x4.splat(0.5);
    let c = a * b + a; // lane-wise, IEEE, no fast-math
    if (c[3] != 6.0) {
        return 1;
    }
    let e = 2.0 * a - 1.0; // a lane-type scalar broadcasts like f32x4.splat(x)
    if (e[3] != 7.0) {
        return 4;
    }
    let m = c.lanes_gt(f32x4.splat(2.0)); // i32x4 mask: all ones or zero per lane
    let d = m.select(c, b);
    if (d.reduce_add() != 0.5 + 3.0 + 4.5 + 6.0) {
        return 2;
    }
    if (!m.any() || m.all()) {
        return 3;
    }
    return 0;
}
```

## Operations

- Construction: an array literal with an expected `Simd` type, `f32x4.splat(x)`,
  `f32x4.from_array(a)`, `v.to_array()`.
- Memory: `f32x4.load(xs, i)` reads lanes `xs[i .. i + N]` of a `Slice<f32>` and
  `v.store(ys, i)` writes them to a `SliceMut<f32>` (unaligned; out of range traps P0006).
- Lanes: `v[i]` reads and `v[i] = x` writes one lane; a constant index out of range is E0501,
  a run-time one traps P0006.
- Operators work per lane on two values of one `Simd` type, with scalar rules: integer
  `+ - *` and negation trap P0001 on any lane, `/ %` trap P0002 on a zero lane, shifts trap
  P0003 on a count `>= bits`; `+% -% *%` wrap. Floats are IEEE (`f16` / `bf16` lanes compute
  in f32 and round per lane). One operand may be a scalar of the lane type: `v * 2.0`,
  `1.0 - v`, `v << 3` and `v *= 2.0` broadcast it (same as `f32x4.splat(x)`). The scalar must
  be the lane type exactly (`v * x` with `x: f64` on `f32x4` is E0102, no implicit widening);
  an untyped literal takes the lane type. A shift count may be a scalar, a shifted value may not.
- Comparisons are methods: `lanes_eq / ne / lt / le / gt / ge` return a mask `Simd<iK, N>`
  (K = lane bits) with all ones for true; `==` and `<` on vectors are E0102. A lane counts
  as true when its sign bit is set, so `mask.select(a, b)`, `mask.any()` and `mask.all()`
  also take masks built by hand.
- Reductions: `reduce_add` (integers checked; floats ordered, lane 0 first),
  `reduce_min / max`, `reduce_and / or / xor` (integers).
- Math: `min`, `max` (NaN ignored, `-0 < +0`), `abs` (signed integers trap on `MIN`), and for
  floats `sqrt`, `floor`, `ceil`, `round` (half away from zero), `trunc`, `mul_add` (fused).
- `a.shuffle([i0, ..])` picks lanes of `a`; `a.shuffle(b, [i0, ..])` picks lanes of `a`
  (0..N-1) and `b` (N..2N-1). The index array is a constant (E0852 otherwise); the result
  has one lane per index.
- `v as Simd<U, N>` converts every lane with the scalar `as` rules (checked, P0004); another
  lane count is E0102 (`memory::bitcast` reinterprets bits).

## Layout

| type | size | align | Plain |
|---|---|---|---|
| `Simd<T, N>`, `N * size(T)` a power of two | `N * size(T)` | the size | when `T` is |
| other `N` (`Simd<f32, 3>`, `Simd<f32, 5>`) | next power of two (16, 32) | the size | no (tail padding) |

The layout is the target C ABI layout of the vector type (clang `vector_size`), so a `c struct`
field of type `f32x4` matches a C `__m128` field. A padded vector is not `Plain`:
`memory::bitcast` on `Simd<f32, 3>` is E0832.

```crux
module simd::layout;
import std::memory;

c struct Particle {
    position: Simd<f32, 3>; // 16 bytes: one padding lane
    velocity: f32x4;
}
static_assert(memory::size_of<Particle>() == 32, "two vectors");
static_assert(memory::align_of<f64x4>() == 32, "aligned to its size");

fn main() {}
```

## GPU-shared records

Under `@layout::gpu(..)` a `Simd<T, 2>` / `Simd<T, 4>` field is a GLSL / HLSL `vec2` / `vec4`
(`f16x4` = `f16vec4`, `f64x4` = `dvec4`): CPU size and alignment equal the GPU ones. Other lane
counts are E0841 with the fix: `Simd<T, 3>` is 16 bytes on the CPU but a `vec3` is 12 (write
`@layout::vec T[3]`), `Simd<T, 1>` and `N > 4` have no GPU vector, and `i8` / `u8` / `i128`
lanes have no GPU scalar.

## CPU features and dispatch

`@codegen::target_feature("avx2", "fma")` compiles one function with extra LLVM features of the
target (unknown names are E0802). `std::arch::has_feature("avx2")` asks the running CPU: a
feature the build profile already has (`--cpu`, `features`) is a constant `true`, any other is
detected on first use (x86-64 `cpuid` + `xgetbv`; aarch64 `getauxval` on Linux, `sysctlbyname`
on macOS, `IsProcessorFeaturePresent` on Windows) and read with one atomic load after that. A
name that is neither in the profile nor detectable on the target is E0802.
A call to (or the address of) such a function compiles only where its features are known: in
the then-block of an `if (arch::has_feature(..) && ..)` naming all of them, after an early exit
`if (!arch::has_feature("a") || !arch::has_feature("b")) { return ..; }` in the same block, in a
function with a superset of them, in a closure written in one of those places, under a profile
that has them, or in `unsafe { }` (you assert CPU support); anywhere else it is E0851. A method
that meets an interface requirement cannot carry `@codegen::target_feature` (E0851): `&dyn` and
generic calls could not be guarded, so keep it plain and dispatch inside it. The environment
variable `CRUX_CPU_FEATURES=-avx2,-fma` removes detected features (and every feature that needs
them), so tests can force the fallback path. Pass vectors wider than 16 bytes by slice or
reference: a target-feature function taking one by value is E0901 for now.

```crux run expect-exit=0
module main;
import std::arch;

@codegen::target_feature("avx2", "fma")
fn dot_avx2(a: Slice<f32>, b: Slice<f32>): f32 {
    return (f32x8.load(a, 0) * f32x8.load(b, 0)).reduce_add();
}

fn dot_plain(a: Slice<f32>, b: Slice<f32>): f32 {
    return (f32x8.load(a, 0) * f32x8.load(b, 0)).reduce_add();
}

fn main(): i32 {
    let a: f32[8] = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0];
    var sum: f32 = 0.0;
    if (arch::has_feature("avx2") && arch::has_feature("fma")) {
        sum = dot_avx2(&a, &a);
    } else {
        sum = dot_plain(&a, &a);
    }
    if (sum != 204.0) {
        return 1;
    }
    return 0;
}
```

## Vendor intrinsics

`std::arch::x86_64` has Intel's intrinsics under their exact names (`_mm_add_ps`,
`_mm256_fmadd_ps`, `_mm_crc32_u32`), SSE through AVX-512, lowered to the same IR clang's
headers produce. The table is generated from the pinned clang, so a program naming none pays
nothing. The vector types are `distinct` over `Simd`: `M128.from_repr(v)` wraps a `f32x4`,
`m.repr()` unwraps, and integer vectors (`M128i`, `M256i`, `M512i`) keep clang's `i64` lanes
while the intrinsic picks the lane width. Each intrinsic carries its features, checked the same
way as a `@codegen::target_feature` call (E0851 outside a guard, a matching function, the
profile or `unsafe`). Pointer-taking intrinsics (`_mm_loadu_ps`) need `unsafe` (E0830), and
naming one on another target is E0802. An intrinsic that takes an immediate (`_mm_shuffle_ps`,
`_mm_slli_si128`, NEON `vgetq_lane_s32`) takes it as an ordinary argument that must be a
constant expression (a literal or a `const`) of a value clang accepts; anything else is E0852,
and the message lists the accepted values (`0..255`, `0..3`).

```crux run expect-exit=0
module main;
import std::arch;
import std::arch::x86_64;
import std::arch::x86_64::M128;

fn main(): i32 {
    let a = M128.from_repr(f32x4.splat(1.5));
    let sum = x86_64::_mm_add_ps(a, a).repr();
    if (sum.reduce_add() != 12.0) {
        return 1;
    }
    if (arch::has_feature("avx")) {
        let two = x86_64::_mm256_set1_ps(2.0);
        if (x86_64::_mm256_mul_ps(two, two).repr().reduce_add() != 32.0) {
            return 2;
        }
    }
    let b = M128.from_repr(f32x4.from_array([1.0, 2.0, 3.0, 4.0]));
    if (x86_64::_mm_shuffle_ps(b, b, 0x1B).repr()[0] != 4.0) {
        return 3;
    }
    return 0;
}
```

```crux expect-error=E0852
module main;
import std::arch::x86_64;
import std::arch::x86_64::M128;

fn main(): i32 {
    var pick: i32 = 0x1B;
    let a = M128.from_repr(f32x4.splat(1.0));
    let r = x86_64::_mm_shuffle_ps(a, a, pick);
    return pick;
}
```

### NEON: `std::arch::aarch64`

`std::arch::aarch64` has Arm's NEON intrinsics under their ACLE names (`vaddq_f32`,
`vmulq_s32`, `vaeseq_u8`), generated the same way from clang's `arm_neon.h`. NEON vector types
are the plain `Simd` spellings, since the lane type is already in the C name: `float32x4_t` is
`f32x4`, `int8x16_t` is `i8x16`, `float64x1_t` is `f64x1` (D-C394). The module has no types of
its own. Feature tags (`neon`, `aes`, `sha2`, `crc`, `rdm`, `dotprod`, ..) follow the same
guard rules as x86; an intrinsic whose tags cannot be detected at run time is not generated.
Naming one on an x86-64 target is E0802:

```crux expect-error=E0802
module main;
import std::arch::aarch64;

fn main(): i32 {
    let sum = aarch64::vaddq_f32(f32x4.splat(1.0), f32x4.splat(2.0));
    return sum.reduce_add() as i32;
}
```

## Linear algebra

`std::math::linalg` holds the graphics types built on these vectors: `Vec2` / `Vec4` / `Quat`
wrap `f32x2` / `f32x4`, `Vec3` is three plain `f32` (12 bytes, a C `float[3]`) and `Mat4` is four
`Vec4` columns. Matrices are column-major and multiply column vectors (`m * v`), the space is
right-handed, and `perspective_rh` / `orthographic_rh` map depth to 0..1 (D3D12 / Vulkan /
Metal); `perspective_infinite_reverse_rh` gives reverse Z. Every operation is plain `f32`
arithmetic in a fixed order (no fused multiply-add), so the bits match on every target.
`Mat4.inverse` returns `Mat4?` (null when the matrix is singular). The types are `c struct`s, so
a std430 `@layout::gpu` block takes `Vec2` / `Vec4` / `Mat4` members as is; std140 rounds a
nested struct up to 16 bytes, so an 8-byte `Vec2` member there is E0841.

```crux run expect-exit=0
module main;

import std::math::linalg::Mat4;
import std::math::linalg::Quat;
import std::math::linalg::Vec3;

fn main(): i32 {
    let turn = Quat.from_rotation_y(1.5707964); // 90 degrees around +y
    let model = Mat4.from_scale_rotation_translation(Vec3.splat(2.0), turn,
                                                     Vec3.new(0.0, 0.0, -5.0));
    let p = model.transform_point3(Vec3.unit_x()); // x -> -z, scaled, moved
    if (!p.abs_diff_eq(Vec3.new(0.0, 0.0, -7.0), 0.0001)) {
        return 1;
    }
    let view = Mat4.look_at_rh(Vec3.new(0.0, 0.0, 3.0), Vec3.zero(), Vec3.unit_y());
    let proj = Mat4.perspective_rh(1.0, 16.0 / 9.0, 0.1, 100.0);
    let clip = proj * view * p.extend(1.0);
    if (!(clip.z() / clip.w() > 0.0 && clip.z() / clip.w() < 1.0)) {
        return 2;
    }
    if let inverse = model.inverse() {
        if ((model * inverse).abs_diff_eq(Mat4.identity(), 0.0001)) {
            return 0;
        }
    }
    return 3;
}
```

`Vec3A` is the SIMD 3-vector (`Simd<f32, 3>`, 16 bytes) and `Mat3` is three `Vec3A` columns;
both are CPU-only, so a `@layout::gpu` field of either is E0841 with the fix. A GPU `vec3` member
is a plain `Vec3` marked `@layout::vec` (align 16, 12 bytes: the next scalar packs into the 4
bytes after it). The f64 twins `DVec2` / `DVec3` / `DVec4` / `DQuat` / `DMat4` have every f32
operation; `IVec2..4` (i32) and `UVec2..4` (u32, no negation) have the integer subset
(construction, lanes, `+ - * /`, `dot`, `cross`, `min` / `max`) with checked arithmetic.

```crux run expect-exit=0
module main;

import std::math::linalg::IVec2;
import std::math::linalg::Mat3;
import std::math::linalg::Vec3;
import std::math::linalg::Vec3A;

@layout::gpu("std430")
c struct Light {
    @layout::vec
    position: Vec3;
    radius: f32; // packs at offset 12
}

fn main(): i32 {
    let basis = Mat3.from_scale(Vec3.new(2.0, 2.0, 2.0));
    let v = basis * Vec3A.new(1.0, 2.0, 3.0);
    if (v != Vec3A.new(2.0, 4.0, 6.0)) {
        return 1;
    }
    let light = Light { position: v.to_vec3(), radius: 1.0 };
    let cell = IVec2.new(3, 4) * 2;
    if (cell != IVec2.new(6, 8) || light.radius != 1.0) {
        return 2;
    }
    return 0;
}
```

### Common tasks

The same jobs in Crux, Rust [glam](https://docs.rs/glam) and Go
[mathgl](https://pkg.go.dev/github.com/go-gl/mathgl/mgl32) (Go has no standard vector type):

| task | Crux | Rust glam | Go mgl32 |
|---|---|---|---|
| model matrix | `Mat4.from_scale_rotation_translation(s, r, t)` | `Mat4::from_scale_rotation_translation(s, r, t)` | `mgl32.Translate3D(..).Mul4(r.Mat4()).Mul4(mgl32.Scale3D(..))` |
| camera | `Mat4.look_at_rh(eye, target, Vec3.unit_y())` | `Mat4::look_at_rh(eye, target, Vec3::Y)` | `mgl32.LookAtV(eye, target, up)` |
| projection (depth 0..1) | `Mat4.perspective_rh(fov, aspect, near, far)` | `Mat4::perspective_rh(fov, aspect, near, far)` | none (`Perspective` is GL -1..1) |
| transform a point | `m.transform_point3(p)` | `m.transform_point3(p)` | `mgl32.TransformCoordinate(p, m)` |
| rotate by a quaternion | `q * v` | `q * v` | `q.Rotate(v)` |
| blend rotations | `a.slerp(b, t)` | `a.slerp(b, t)` | `mgl32.QuatSlerp(a, b, t)` |
| invert (may fail) | `if let inv = m.inverse() { .. }` | `m.inverse()` (no check: NaN / inf) | `m.Inv()` (zero matrix on failure) |
| compare floats | `a.abs_diff_eq(b, 1e-6)` | `a.abs_diff_eq(b, 1e-6)` | `a.ApproxEqualThreshold(b, 1e-6)` |
| GPU vec3 member | `@layout::vec` `Vec3` field | `Vec3A` or manual padding (crevice / encase) | manual padding |
| double precision | `DVec3` / `DMat4` | `DVec3` / `DMat4` | `mgl64` package |
