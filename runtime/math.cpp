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
#elif CRUX_MATH_KIND >= 7 && CRUX_MATH_KIND <= 12
// D923: LLVM libc has no f64 sinh / cosh / tanh / asinh / acosh / atanh. Derived here from its
// correctly-rounded exp / expm1 / log / log1p (fdlibm formulas): faithful, not correctly rounded;
// the measured ulp bound is in tests/vectors/math (documented in the manual).
#include "shared/math/exp.h"
#include "shared/math/expm1.h"
#include "shared/math/log.h"
#include "shared/math/log1p.h"
namespace {
using LIBC_NAMESPACE::shared::exp;
using LIBC_NAMESPACE::shared::expm1;
using LIBC_NAMESPACE::shared::log;
using LIBC_NAMESPACE::shared::log1p;
constexpr double ln2 = 0x1.62e42fefa39efp-1;
constexpr double exp_overflow = 0x1.62e42fefa39efp+9; // exp(x) finite below ~709.78
// 0.5 * exp(a) without overflowing early: exp(a / 2) * 0.5 * exp(a / 2).
double half_exp(double a) {
    if (a < exp_overflow) {
        return 0.5 * exp(a);
    }
    const double w = exp(0.5 * a);
    return (0.5 * w) * w;
}
} // namespace
#if CRUX_MATH_KIND == 7
extern "C" double crux_math_sinh(double x) {
    const double a = __builtin_fabs(x);
    const double h = __builtin_copysign(0.5, x);
    if (a < 0x1p-28) {
        return x;
    }
    if (a < 22) {
        const double t = expm1(a);
        if (a < 1) {
            return h * (2.0 * t - t * t / (t + 1.0));
        }
        return h * (t + t / (t + 1.0));
    }
    return __builtin_copysign(half_exp(a), x);
}
#elif CRUX_MATH_KIND == 8
extern "C" double crux_math_cosh(double x) {
    const double a = __builtin_fabs(x);
    if (a < 0.5 * ln2) {
        const double t = expm1(a);
        const double w = 1.0 + t;
        if (a < 0x1p-55) {
            return w;
        }
        return 1.0 + (t * t) / (w + w);
    }
    if (a < 22) {
        const double t = exp(a);
        return 0.5 * t + 0.5 / t;
    }
    return half_exp(a);
}
#elif CRUX_MATH_KIND == 9
extern "C" double crux_math_tanh(double x) {
    if (x != x) {
        return x + x;
    }
    const double a = __builtin_fabs(x);
    double z;
    if (a < 0x1p-55) {
        return x;
    }
    if (a < 22) {
        if (a >= 1) {
            const double t = expm1(2.0 * a);
            z = 1.0 - 2.0 / (t + 2.0);
        } else {
            const double t = expm1(-2.0 * a);
            z = -t / (t + 2.0);
        }
    } else {
        z = 1.0;
    }
    return __builtin_copysign(z, x);
}
#elif CRUX_MATH_KIND == 10
extern "C" double crux_math_asinh(double x) {
    const double a = __builtin_fabs(x);
    if (x != x || a == __builtin_inf()) {
        return x + x;
    }
    if (a < 0x1p-28) {
        return x;
    }
    double w;
    if (a > 0x1p28) {
        w = log(a) + ln2;
    } else if (a > 2) {
        w = log(2.0 * a + 1.0 / (__builtin_sqrt(x * x + 1.0) + a));
    } else {
        const double t = x * x;
        w = log1p(a + t / (1.0 + __builtin_sqrt(1.0 + t)));
    }
    return __builtin_copysign(w, x);
}
#elif CRUX_MATH_KIND == 11
extern "C" double crux_math_acosh(double x) {
    if (x < 1) {
        return __builtin_nan("");
    }
    if (x >= 0x1p28) {
        if (x == __builtin_inf()) {
            return x;
        }
        return log(x) + ln2;
    }
    if (x == 1) {
        return 0.0;
    }
    if (x > 2) {
        const double t = x * x;
        return log(2.0 * x - 1.0 / (x + __builtin_sqrt(t - 1.0)));
    }
    const double t = x - 1.0;
    return log1p(t + __builtin_sqrt(2.0 * t + t * t));
}
#elif CRUX_MATH_KIND == 12
extern "C" double crux_math_atanh(double x) {
    const double a = __builtin_fabs(x);
    if (a > 1) {
        return __builtin_nan("");
    }
    if (a == 1) {
        return x / 0.0;
    }
    if (a < 0x1p-28) {
        return x;
    }
    double t;
    if (a < 0.5) {
        t = a + a;
        t = 0.5 * log1p(t + t * a / (1.0 - a));
    } else {
        t = 0.5 * log1p((a + a) / (1.0 - a));
    }
    return __builtin_copysign(t, x);
}
#endif
#else
#error "runtime/math.cpp: CRUX_MATH_KIND must name a signature"
#endif
