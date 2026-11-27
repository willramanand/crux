// H7.8 (simd.md D-H7.11): `std::math::fast` and the per-lane correctly-rounded Simd methods.
//
// Fast functions are compiler builtins over `f32` / `Simd<f32, N>`: one inline sequence of IEEE
// `fadd` / `fmul` / `fdiv`, compares, selects and integer bit tricks, written once over a
// scalar-or-vector Value. No FMA, no contraction, no table lookups, no libm: the same bits on
// every target, and a lane of a Simd result equals the scalar result on that lane. Polynomials
// are the Cephes single-precision ones (Moshier, public domain via netlib), with Cody-Waite
// reductions; the documented error bounds live in stdlib/std/math/fast.cx.
#include "lowering/backend.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <vector>

namespace crux::lowering {
namespace {
// Scalar-or-vector f32 helpers over one Value shape (`<N x float>` or `float`).
struct Lanes {
    FunctionBuilder& fn;
    IrTypes& types;
    IrType f;                                 // float / <N x float>
    IrType i;                                 // i32 / <N x i32>
    uint64_t lanes = 0;                       // 0 = scalar
    std::function<Value(const Value&)> trunc; // Backend::float_rounding("trunc", x)

    Value c(double value) const {
        const auto k = fn.floating_constant(
            types.f32(), floating_bits(static_cast<double>(static_cast<float>(value))));
        return lanes ? fn.splat(k, lanes) : k;
    }
    Value ci(long long value) const {
        const auto k = fn.integer(types.i32(), std::to_string(value));
        return lanes ? fn.splat(k, lanes) : k;
    }
    Value add(const Value& a, const Value& b) const {
        return fn.binary(BinOp::FAdd, a, b);
    }
    Value sub(const Value& a, const Value& b) const {
        return fn.binary(BinOp::FSub, a, b);
    }
    Value mul(const Value& a, const Value& b) const {
        return fn.binary(BinOp::FMul, a, b);
    }
    Value div(const Value& a, const Value& b) const {
        return fn.binary(BinOp::FDiv, a, b);
    }
    Value bits(const Value& x) const {
        return fn.cast(CastOp::Bitcast, x, i);
    }
    Value from_bits(const Value& x) const {
        return fn.cast(CastOp::Bitcast, x, f);
    }
    Value intrinsic(const std::string& name, const std::vector<Value>& args) const {
        return fn.intrinsic_call("llvm." + name + "." + intrinsic_suffix(f), f, args);
    }
    Value abs(const Value& x) const {
        return intrinsic("fabs", {x});
    }
    Value copysign(const Value& x, const Value& sign) const {
        return intrinsic("copysign", {x, sign});
    }
    // Horner, highest coefficient first: ((c0 x + c1) x + c2) ..
    Value horner(const Value& x, std::initializer_list<double> coefficients) const {
        auto it = coefficients.begin();
        Value r = c(*it);
        for (++it; it != coefficients.end(); ++it) {
            r = add(mul(r, x), c(*it));
        }
        return r;
    }
    // Estrin, highest coefficient first: pairs (c[k-1] x + c[k]) then x^2, x^4 .. combine them,
    // so the long log / exp / tan polynomials are a short dependency chain (latency bound
    // loops), not a degree-long Horner chain. Fixed evaluation order: same bits everywhere.
    Value estrin(const Value& x, std::initializer_list<double> coefficients) const {
        std::vector<Value> terms; // lowest degree first
        const std::vector<double> c_high(coefficients);
        std::vector<double> low(c_high.rbegin(), c_high.rend());
        for (size_t k = 0; k < low.size(); k += 2) {
            terms.push_back(k + 1 < low.size() ? add(c(low[k]), mul(c(low[k + 1]), x)) : c(low[k]));
        }
        Value power = mul(x, x);
        while (terms.size() > 1) {
            std::vector<Value> next;
            for (size_t k = 0; k < terms.size(); k += 2) {
                next.push_back(k + 1 < terms.size() ? add(terms[k], mul(terms[k + 1], power))
                                                    : terms[k]);
            }
            terms = std::move(next);
            if (terms.size() > 1) {
                power = mul(power, power);
            }
        }
        return terms[0];
    }
    // Round to nearest integer through the 1.5 * 2^23 shifter (|x| < 2^22): the float and,
    // in the shifted value's low mantissa bits, the two's complement integer.
    std::pair<Value, Value> round_int(const Value& x) const {
        constexpr double shifter = 12582912.0; // 0x1.8p23
        const auto t = add(x, c(shifter));
        return {sub(t, c(shifter)), fn.binary(BinOp::Sub, bits(t), ci(0x4B400000))};
    }
    // 2^n for n in [-151, 129] as two normal factors: (y * 2^(n >> 1)) * 2^(n - (n >> 1)) has
    // one rounding (the first product is exact), so subnormal results round once.
    Value scale(const Value& y, const Value& n) const {
        const auto half = fn.binary(BinOp::AShr, n, ci(1));
        const auto rest = fn.binary(BinOp::Sub, n, half);
        const auto power = [&](const Value& k) {
            return from_bits(fn.binary(BinOp::Shl, fn.binary(BinOp::Add, k, ci(127)), ci(23)));
        };
        return mul(mul(y, power(half)), power(rest));
    }
    // `x` clamped to [lo, hi]; NaN stays NaN.
    Value clamp(const Value& x, double lo, double hi) const {
        const auto upper = fn.select(fn.fcmp(FPred::Ogt, x, c(hi)), c(hi), x);
        return fn.select(fn.fcmp(FPred::Olt, upper, c(lo)), c(lo), upper);
    }
    Value flip(const Value& x, const Value& sign_bits) const {
        return from_bits(fn.binary(BinOp::Xor, bits(x), sign_bits));
    }

    // sin / cos: k = round(x * 2/pi), y = x - k pi/2 in three parts (k * P1 exact for |k| <
    // 2^16), quadrant q = k & 3.
    struct Reduced {
        Value y, z, q;
    };
    Reduced reduce_half_pi(const Value& x) const {
        const auto [k, q] = round_int(mul(x, c(0.636619772367581343)));
        auto y = sub(x, mul(k, c(1.5703125)));
        y = sub(y, mul(k, c(4.837512969970703125e-4)));
        y = sub(y, mul(k, c(7.54978995489188216e-8)));
        return {y, mul(y, y), q};
    }
    Value sin_poly(const Reduced& r) const {
        const auto p = horner(r.z, {-1.9515295891e-4, 8.3321608736e-3, -1.6666654611e-1});
        return keep_zero(r.y, add(mul(mul(p, r.z), r.y), r.y));
    }
    // y + y^3 P rounds -0 to +0: keep a zero y (and its sign) as is.
    Value keep_zero(const Value& y, const Value& odd) const {
        return fn.select(fn.fcmp(FPred::Oeq, y, c(0.0)), y, odd);
    }
    Value cos_poly(const Reduced& r) const {
        const auto p =
            horner(r.z, {2.443315711809948e-5, -1.388731625493765e-3, 4.166664568298827e-2});
        return add(sub(mul(mul(p, r.z), r.z), mul(c(0.5), r.z)), c(1.0));
    }
    // q = 0..3: sin = s, c, -s, -c; cos = c, -s, -c, s.
    Value quadrant(const Reduced& r, const Value& s, const Value& co, bool cosine) const {
        const auto odd = fn.icmp(Pred::Ne, fn.binary(BinOp::And, r.q, ci(1)), ci(0));
        const auto v = cosine ? fn.select(odd, s, co) : fn.select(odd, co, s);
        const auto q = cosine ? fn.binary(BinOp::Add, r.q, ci(1)) : r.q;
        return flip(v, fn.binary(BinOp::Shl, fn.binary(BinOp::And, q, ci(2)), ci(30)));
    }
    Value sin(const Value& x) const {
        const auto r = reduce_half_pi(x);
        return quadrant(r, sin_poly(r), cos_poly(r), false);
    }
    Value cos(const Value& x) const {
        const auto r = reduce_half_pi(x);
        return quadrant(r, sin_poly(r), cos_poly(r), true);
    }
    Value tan(const Value& x) const {
        const auto r = reduce_half_pi(x);
        const auto p = estrin(r.z, {9.38540185543e-3, 3.11992232697e-3, 2.44301354525e-2,
                                    5.34112807005e-2, 1.33387994085e-1, 3.33331568548e-1});
        const auto t = keep_zero(r.y, add(mul(mul(p, r.z), r.y), r.y));
        const auto odd = fn.icmp(Pred::Ne, fn.binary(BinOp::And, r.q, ci(1)), ci(0));
        return fn.select(odd, div(c(-1.0), t), t);
    }
    // atan of a >= 0 (or NaN): reduce by tan(3pi/8) / tan(pi/8), then the odd polynomial.
    Value atan_positive(const Value& a) const {
        const auto big = fn.fcmp(FPred::Ogt, a, c(2.414213562373095));
        const auto mid = fn.fcmp(FPred::Ogt, a, c(0.4142135623730950));
        const auto xr =
            fn.select(big, div(c(-1.0), a), fn.select(mid, div(sub(a, c(1.0)), add(a, c(1.0))), a));
        const auto base =
            fn.select(big, c(1.5707963267948966), fn.select(mid, c(0.7853981633974483), c(0.0)));
        const auto z = mul(xr, xr);
        const auto p =
            horner(z, {8.05374449538e-2, -1.38776856032e-1, 1.99777106478e-1, -3.33329491539e-1});
        return add(base, add(mul(mul(p, z), xr), xr));
    }
    Value atan(const Value& x) const {
        return copysign(atan_positive(abs(x)), x);
    }
    Value atan2(const Value& y, const Value& x) const {
        const auto ax = abs(x);
        const auto ay = abs(y);
        const auto steep = fn.fcmp(FPred::Ogt, ay, ax);
        auto t = div(fn.select(steep, ax, ay), fn.select(steep, ay, ax));
        // 0 / 0 -> 0 (+-0 or +-pi by the signs), inf / inf -> 1 (pi/4 multiples).
        const auto zero =
            fn.binary(BinOp::And, fn.fcmp(FPred::Oeq, ax, c(0.0)), fn.fcmp(FPred::Oeq, ay, c(0.0)));
        const auto inf = c(std::numeric_limits<double>::infinity());
        const auto both_inf =
            fn.binary(BinOp::And, fn.fcmp(FPred::Oeq, ax, inf), fn.fcmp(FPred::Oeq, ay, inf));
        t = fn.select(zero, c(0.0), fn.select(both_inf, c(1.0), t));
        auto a = atan_positive(t);
        a = fn.select(steep, sub(c(1.5707963267948966), a), a);
        const auto negative_x = fn.icmp(Pred::Slt, bits(x), ci(0));
        a = fn.select(negative_x, sub(c(3.14159265358979323846), a), a);
        return copysign(a, y);
    }
    Value exp(const Value& x) const {
        const auto xc = clamp(x, -104.0, 89.0);
        const auto [k, n] = round_int(mul(xc, c(1.44269504088896341)));
        auto g = sub(xc, mul(k, c(0.693359375)));
        g = sub(g, mul(k, c(-2.12194440e-4)));
        const auto p = estrin(g, {1.9875691500e-4, 1.3981999507e-3, 8.3334519073e-3,
                                  4.1665795894e-2, 1.6666665459e-1, 5.0000001201e-1});
        const auto y = add(add(mul(p, mul(g, g)), g), c(1.0));
        return scale(y, n);
    }
    Value exp2(const Value& x) const {
        const auto xc = clamp(x, -151.0, 129.0);
        const auto [k, n] = round_int(xc);
        const auto g = sub(xc, k); // exact
        const auto p =
            estrin(g, {1.535336188319500e-4, 1.339887440266574e-3, 9.618437357674640e-3,
                       5.550332471162809e-2, 2.402264791363012e-1, 6.931472028550421e-1});
        return scale(add(mul(p, g), c(1.0)), n);
    }
    // x = 2^e * (1 + m), m in [sqrt(1/2) - 1, sqrt(2) - 1): the shared log reduction (subnormal
    // x scaled by 2^23 first) and the Cephes logf polynomial term y = m^3 P(m).
    struct Log {
        Value m, z, e, y;
    };
    Log log_reduce(const Value& x) const {
        const auto tiny = fn.fcmp(FPred::Olt, x, c(1.1754943508222875e-38));
        const auto xs = fn.select(tiny, mul(x, c(8388608.0)), x);
        const auto b = bits(xs);
        auto e = fn.binary(
            BinOp::Sub, fn.binary(BinOp::And, fn.binary(BinOp::LShr, b, ci(23)), ci(255)), ci(126));
        e = fn.binary(BinOp::Sub, e, fn.select(tiny, ci(23), ci(0)));
        auto m = from_bits(
            fn.binary(BinOp::Or, fn.binary(BinOp::And, b, ci(0x007FFFFF)), ci(0x3F000000)));
        const auto small = fn.fcmp(FPred::Olt, m, c(0.707106781186547524));
        e = fn.binary(BinOp::Sub, e, fn.select(small, ci(1), ci(0)));
        m = sub(fn.select(small, add(m, m), m), c(1.0));
        const auto z = mul(m, m);
        const auto p = estrin(m, {7.0376836292e-2, -1.1514610310e-1, 1.1676998740e-1,
                                  -1.2420140846e-1, 1.4249322787e-1, -1.6668057665e-1,
                                  2.0000714765e-1, -2.4999993993e-1, 3.3333331174e-1});
        return {m, z, fn.cast(CastOp::SIToFP, e, f), mul(mul(p, m), z)};
    }
    // ln / log2 edge values: x < 0 -> NaN, 0 -> -inf, +inf -> +inf, NaN -> x.
    Value log_edges(const Value& x, Value r) const {
        const auto inf = c(std::numeric_limits<double>::infinity());
        r = fn.select(fn.fcmp(FPred::Oeq, x, inf), inf, r);
        r = fn.select(fn.fcmp(FPred::Oeq, x, c(0.0)), c(-std::numeric_limits<double>::infinity()),
                      r);
        r = fn.select(fn.fcmp(FPred::Olt, x, c(0.0)), c(std::numeric_limits<double>::quiet_NaN()),
                      r);
        return fn.select(fn.fcmp(FPred::Uno, x, x), x, r);
    }
    Value ln(const Value& x) const {
        const auto l = log_reduce(x);
        auto y = add(l.y, mul(c(-2.12194440e-4), l.e));
        y = sub(y, mul(c(0.5), l.z));
        return log_edges(x, add(add(l.m, y), mul(c(0.693359375), l.e)));
    }
    Value log2(const Value& x) const {
        const auto l = log_reduce(x);
        const auto y = sub(l.y, mul(c(0.5), l.z));
        constexpr double log2ea = 0.44269504088896340736; // log2(e) - 1
        auto r = mul(l.m, c(log2ea));
        r = add(r, mul(y, c(log2ea)));
        r = add(add(add(r, y), l.m), l.e);
        return log_edges(x, r);
    }
    // pow = exp2(y log2 |x|); x < 0 needs an integer y (odd y negates), else NaN; y = 0 or
    // x = 1 -> 1; |x| = 1 with y = +-inf -> 1 (IEEE 754 pow).
    Value pow(const Value& x, const Value& y) const {
        const auto ax = abs(x);
        auto r = exp2(mul(y, log2(ax)));
        const auto integral = fn.fcmp(FPred::Oeq, trunc(y), y);
        const auto half = mul(y, c(0.5));
        const auto odd = fn.binary(BinOp::And, integral, fn.fcmp(FPred::Une, trunc(half), half));
        const auto negative = fn.icmp(Pred::Slt, bits(x), ci(0));
        r = fn.select(fn.binary(BinOp::And, negative, odd), flip(r, ci(INT32_MIN)), r);
        const auto lt0 = fn.fcmp(FPred::Olt, x, c(0.0));
        const auto fractional = fn.fcmp(FPred::Une, trunc(y), y);
        // -inf with a non-integer y is not NaN: +inf for y > 0, +0 for y < 0, which
        // exp2(y log2 inf) already gives.
        const auto inf = c(std::numeric_limits<double>::infinity());
        const auto finite_lt0 = fn.binary(
            BinOp::And, lt0, fn.fcmp(FPred::Ogt, x, c(-std::numeric_limits<double>::infinity())));
        r = fn.select(fn.binary(BinOp::And, finite_lt0, fractional),
                      c(std::numeric_limits<double>::quiet_NaN()), r);
        const auto one =
            fn.binary(BinOp::Or, fn.fcmp(FPred::Oeq, y, c(0.0)), fn.fcmp(FPred::Oeq, x, c(1.0)));
        const auto unit_inf = fn.binary(BinOp::And, fn.fcmp(FPred::Oeq, ax, c(1.0)),
                                        fn.fcmp(FPred::Oeq, abs(y), inf));
        return fn.select(fn.binary(BinOp::Or, one, unit_inf), c(1.0), r);
    }
};
} // namespace

Value Backend::fast_math(const Expr& e, Value* cosine) {
    const std::string_view op = std::string_view(e.text).substr(std::string_view("fast.").size());
    const auto& t = e.cast_type;
    const uint64_t n = t.simd() ? t.length : 0;
    const Lanes l{fn,    types,
                  ir(t), n ? types.vector(n, types.i32()) : types.i32(),
                  n,     [this](const Value& v) { return float_rounding("trunc", v); }};
    const auto x = expression(*e.args[0]);
    if (op == "sin_cos") {
        const auto r = l.reduce_half_pi(x);
        const auto s = l.sin_poly(r);
        const auto co = l.cos_poly(r);
        *cosine = l.quadrant(r, s, co, true);
        return l.quadrant(r, s, co, false);
    }
    if (op == "sin") {
        return l.sin(x);
    }
    if (op == "cos") {
        return l.cos(x);
    }
    if (op == "tan") {
        return l.tan(x);
    }
    if (op == "atan") {
        return l.atan(x);
    }
    if (op == "exp") {
        return l.exp(x);
    }
    if (op == "exp2") {
        return l.exp2(x);
    }
    if (op == "ln") {
        return l.ln(x);
    }
    if (op == "log2") {
        return l.log2(x);
    }
    if (op == "rsqrt") {
        return l.div(l.c(1.0), l.intrinsic("sqrt", {x})); // two IEEE roundings, < 1 ulp
    }
    if (op == "recip") {
        return l.div(l.c(1.0), x); // one rounding: correctly rounded
    }
    const auto y = expression(*e.args[1]);
    if (op == "atan2") {
        return l.atan2(x, y);
    }
    if (op == "pow") {
        return l.pow(x, y);
    }
    throw std::logic_error("internal error: unknown fast math function " + std::string(op));
}
// `fast::sin_cos(x)`: [sin, cos] from one reduction, stored into the destination array.
void Backend::fast_sin_cos(const Expr& e, const Addr& dest) {
    Value cosine;
    const auto sine = fast_math(e, &cosine);
    const auto at = [&](int i) {
        return fn.element(dest, fn.integer(types.i64(), std::to_string(i)), true);
    };
    fn.store(sine, at(0));
    fn.store(cosine, at(1));
}
namespace {
// Simd lane method -> libm base name (the `f` suffix added for f32 lanes).
const std::map<std::string, std::string, std::less<>>& lane_libm() {
    static const std::map<std::string, std::string, std::less<>> libm{
        {"cbrt", "cbrt"},   {"exp", "exp"},     {"exp2", "exp2"},   {"exp_m1", "expm1"},
        {"ln", "log"},      {"log2", "log2"},   {"log10", "log10"}, {"ln_1p", "log1p"},
        {"sin", "sin"},     {"cos", "cos"},     {"tan", "tan"},     {"asin", "asin"},
        {"acos", "acos"},   {"atan", "atan"},   {"sinh", "sinh"},   {"cosh", "cosh"},
        {"tanh", "tanh"},   {"asinh", "asinh"}, {"acosh", "acosh"}, {"atanh", "atanh"},
        {"hypot", "hypot"}, {"powf", "pow"},    {"atan2", "atan2"},
    };
    return libm;
}
} // namespace
bool Backend::simd_lane_math_op(std::string_view op) {
    return lane_libm().contains(op);
}
// H7.8: `v.sin()` .. on a float Simd = the scalar crux_math_* call per lane (D-H7.10 CR).
Value Backend::simd_lane_math(const Expr& e, std::string_view op, const Value& v) {
    const auto found = lane_libm().find(op);
    if (found == lane_libm().end()) {
        throw std::logic_error("internal error: unknown Simd lane math " + std::string(op));
    }
    const auto& t = e.cast_type;
    const bool f32 = *t.element == Type{"f32"};
    const auto& callee = module.callee("crux_math_" + found->second + (f32 ? "f" : ""));
    const std::optional<Value> other =
        e.args.size() == 2 ? std::optional<Value>(expression(*e.args[1])) : std::nullopt;
    auto out = fn.poison(ir(t));
    for (uint64_t i = 0; i < t.length; ++i) {
        const auto index = fn.integer(types.i64(), std::to_string(i));
        std::vector<Arg> args{fn.extract_element(v, index)};
        if (other) {
            args.emplace_back(fn.extract_element(*other, index));
        }
        out = fn.insert_element(out, *fn.call(callee, args), index);
    }
    return out;
}
} // namespace crux::lowering
