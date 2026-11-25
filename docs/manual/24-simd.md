# SIMD: `Simd<T, N>`

`Simd<T, N>` is a fixed-lane vector of `N` lanes of `T` (an integer, float, `f16` or `bf16`
type; `1 <= N <= 64`, else E0850). It needs no import, like `Slice<T>`; `std::simd::Simd<T, N>`
names the same type. Every `TxN` whose lanes fill 64, 128, 256 or 512 bits is an alias:
`f32x4`, `u8x16`, `i64x8`, `f16x4`, ...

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
