// H7.7 (simd.md D-H7.10, D920): one correctly-rounded math function per object, wrapping the
// vendored LLVM libc implementation (third_party/llvm-libc, Apache-2.0 WITH LLVM-exception).
// CMakeLists.txt compiles this file once per CRUX_MATH_FUNCTIONS entry with
//   -include shared/math/<name>.h -DCRUX_MATH_NAME=<name> -DCRUX_MATH_KIND=<kind>
// and archives the objects into builtins.a, so a program links only the functions it calls.
// Symbols are crux_math_<name>: LLVM never folds them with the host libm (no libcall names).
// Built freestanding: no errno, no fenv, no TLS, no C++ runtime (simd.md H7.7 stop rule).

#define CRUX_MATH_CAT2(a, b) a##b
#define CRUX_MATH_CAT(a, b) CRUX_MATH_CAT2(a, b)
#define CRUX_MATH_SYMBOL CRUX_MATH_CAT(crux_math_, CRUX_MATH_NAME)

#define CRUX_MATH_F32_1 1
#define CRUX_MATH_F32_2 2
#define CRUX_MATH_F64_1 3
#define CRUX_MATH_F64_2 4
#define CRUX_MATH_F32_SINCOS 5
#define CRUX_MATH_F64_SINCOS 6
#define CRUX_MATH_CORE_MATH 7
#define CRUX_MATH_F32_FMA 8
#define CRUX_MATH_F64_FMA 9

#if CRUX_MATH_KIND == CRUX_MATH_F32_1
extern "C" float CRUX_MATH_SYMBOL(float x) {
    return LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x);
}
#elif CRUX_MATH_KIND == CRUX_MATH_F32_2
extern "C" float CRUX_MATH_SYMBOL(float x, float y) {
    return LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x, y);
}
#elif CRUX_MATH_KIND == CRUX_MATH_F64_1
extern "C" double CRUX_MATH_SYMBOL(double x) {
    return LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x);
}
#elif CRUX_MATH_KIND == CRUX_MATH_F64_2
extern "C" double CRUX_MATH_SYMBOL(double x, double y) {
    return LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x, y);
}
#elif CRUX_MATH_KIND == CRUX_MATH_F32_SINCOS
extern "C" void CRUX_MATH_SYMBOL(float x, float* sin_out, float* cos_out) {
    LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x, sin_out, cos_out);
}
#elif CRUX_MATH_KIND == CRUX_MATH_F64_SINCOS
extern "C" void CRUX_MATH_SYMBOL(double x, double* sin_out, double* cos_out) {
    LIBC_NAMESPACE::shared::CRUX_MATH_NAME(x, sin_out, cos_out);
}
#elif CRUX_MATH_KIND == CRUX_MATH_CORE_MATH
// H7.7f (simd.md D923 overruled, D930): f64 sinh / cosh / tanh / asinh / acosh / atanh, which LLVM
// libc lacks, from the vendored CORE-MATH sources (third_party/core-math, MIT, correctly rounded).
// The C file compiles inside this C++ TU so that its `__builtin_fma` becomes LLVM libc's
// fputil::fma (the FMA instruction where the target has one, else the exact software fma): no `fma`
// libcall, no libm. CMake passes `-Dcr_<name>=crux_math_<name>`, so the entry point is the member
// symbol.
#include "src/__support/FPUtil/FMA.h"
#define __builtin_fma(x, y, z) LIBC_NAMESPACE::fputil::fma<double, double>(x, y, z)
#define CRUX_MATH_STR2(x) #x
#define CRUX_MATH_STR(x) CRUX_MATH_STR2(x)
extern "C" {
#include CRUX_MATH_STR(CRUX_MATH_NAME.c) // -I third_party/core-math/src/binary64/<name>
}
#elif CRUX_MATH_KIND == CRUX_MATH_F32_FMA || CRUX_MATH_KIND == CRUX_MATH_F64_FMA
// D931: `mul_add` on a target without the FMA instruction (x86-64 below v3) calls this exact
// software fma (LLVM libc fputil::fma) instead of the libm `fma` llvm.fma lowers to: Linux
// programs link no libm.
#include "src/__support/FPUtil/FMA.h"
#if CRUX_MATH_KIND == CRUX_MATH_F32_FMA
extern "C" float CRUX_MATH_SYMBOL(float x, float y, float z) {
    return LIBC_NAMESPACE::fputil::fma<float>(x, y, z);
}
#else
extern "C" double CRUX_MATH_SYMBOL(double x, double y, double z) {
    return LIBC_NAMESPACE::fputil::fma<double>(x, y, z);
}
#endif
#else
#error "runtime/math.cpp: CRUX_MATH_KIND must name a signature"
#endif
