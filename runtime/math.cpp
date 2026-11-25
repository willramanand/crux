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
#else
#error "runtime/math.cpp: CRUX_MATH_KIND must name a signature"
#endif
