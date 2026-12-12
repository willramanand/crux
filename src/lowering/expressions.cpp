#include "lowering/backend.hpp"

#include <cmath>
#include <limits>

namespace crux::lowering {
namespace {
// A runtime allocation (crux_allocate / crux_try_allocate) is untyped memory that now holds
// the payload: the one escape both `new` paths share.
Addr allocation(const Value& pointer, IrType payload) {
    return Addr::assume(pointer, payload);
}
} // namespace
Addr Backend::referent(const Expr& reference, const Type& type) {
    // A reference erases its referent's type in the IR.
    return Addr::assume(expression(reference), ir(type));
}
Addr Backend::address(const Expr& e) {
    switch (e.kind) {
    case Expr::Name:
        return e.link_name.empty() ? place(e.symbol) : constant(e.link_name);
    case Expr::PlaceValue:
        if (!compound_place && compound_late) {
            compound_place = address(*std::exchange(compound_late, nullptr));
        }
        if (!compound_place) {
            throw std::logic_error("internal error: compound operand outside its assignment");
        }
        return *compound_place;
    case Expr::Dereference: {
        // The pointer operand is a value (loads in it are accesses, checked: expression()
        // clears raw_place).
        const bool skip = raw_place;
        auto target = referent(*e.args[0], e.type);
        if (e.args[0]->type.pointer() && !skip) {
            aligned(target.value(types), e.type, e.span); // H2.4a: `*p` accesses the pointee
        }
        return target;
    }
    case Expr::Member: {
        auto base = address(*e.args[0]);
        return fn.field(base, e.field_indices[0]);
    }
    case Expr::Index: {
        // PF1.c inlines a composite `const` as its literal: a constant literal base indexes its
        // shared read-only global in place, no per-use copy of the whole array (a 16 KiB QPACK
        // Huffman table was copied per decode).
        const Expr* base = e.args[0].get();
        if (base->kind == Expr::Temporary && !base->type.needs_cleanup()) {
            base = base->args[0].get();
        }
        if (auto global = array_constant(*base)) {
            const auto index = expression(*e.args[1]);
            const auto length = fn.integer(types.i64(), std::to_string(base->type.length));
            guard(fn.icmp(Pred::Uge, index, length), "P0006", e.span);
            return fn.element(*global, index, true);
        }
        auto [pointer, length] = array_storage(*e.args[0]);
        const auto index = expression(*e.args[1]); // a value: raw_place cleared
        auto outside = fn.icmp(Pred::Uge, index, length);
        guard(outside, "P0006", e.span);
        if (e.args[0]->type.length == Type::unsized) {
            return fn.offset(pointer, index);
        }
        return fn.element(pointer, index, true);
    }
    case Expr::Temporary: {
        // A checker temporary (rvalue receiver, array base, owner dereference) lives until its
        // statement ends, where pending temporaries are dropped: a statement slot when in memory.
        statement_local(e.symbol, e.type);
        const auto& local = locals.at(e.symbol);
        if (memory(e.type)) {
            into(*e.args[0], local.slot);
        } else {
            fn.store(expression(*e.args[0]), local.slot);
        }
        consume(*e.args[0]);
        if (e.type.needs_cleanup()) {
            fn.store(fn.boolean(true), local.live);
            pending_temporaries.push_back(local_resource(e.symbol, e.type));
        }
        return local.slot;
    }
    default:
        throw std::logic_error("internal error: non-place address requested");
    }
}
// Base pointer and element count of an array place or of a slice's referent: the array itself
// when sized, else its first element.
std::pair<Addr, Value> Backend::array_storage(const Expr& base) {
    if (base.type.length == Type::unsized) {
        if (base.kind != Expr::Dereference) {
            throw std::logic_error("internal error: unsized array without a slice view");
        }
        const auto view = expression(*base.args[0]);
        // Slice data erases its element type in the IR.
        auto data = Addr::assume(fn.extract(view, 0), ir(*base.type.element));
        return {data, fn.extract(view, 1)};
    }
    auto pointer = address(base);
    return {pointer, fn.integer(types.i64(), std::to_string(base.type.length))};
}
Value Backend::interface_reference(const Expr& coercion) {
    const auto data = expression(*coercion.args[0]);
    std::string table_name = coercion.link_name;
    std::vector<std::string> slot_names = coercion.field_names;
    if (table_name == fn_pointer_vtable) {
        // d3 slice 6 (D754): `&p` of a `fn(A): R` -> one thunk slot per IR signature.
        slot_names = {fn_pointer_thunk(*coercion.args[0]->type.element)};
        table_name = "crux_vt$" + slot_names[0];
    }
    if (coercion.type.owned_closure() && coercion.type.element->fn_interface_once() &&
        slot_names.size() == 1 && !slot_names[0].empty()) {
        // d4 slice 4 (D756): an `own FnOnce` call consumes the env through slot 0.
        slot_names = {once_thunk(*coercion.args[0]->type.element, slot_names[0])};
    }
    auto found = vtables.find(table_name);
    if (found == vtables.end()) {
        std::vector<Callee> slots;
        slots.reserve(slot_names.size() + 1);
        for (const auto& slot : slot_names) {
            slots.push_back(slot.empty() ? Callee{} : module.callee(slot));
        }
        // d1b (D828): trailing release slots after the requirements: T's drop glue (null when
        // T needs no cleanup), then T's size and align, so an erased owner can release T.
        const Type& concrete = *coercion.args[0]->type.element;
        slots.push_back(concrete.needs_cleanup() ? module.callee(drop_name(concrete)) : Callee{});
        const auto held = ir(concrete);
        const std::vector<uint64_t> words{types.alloc_size(held), types.alignment(held)};
        found =
            vtables.emplace(table_name, module.vtable(table_name, !cgu.whole_program, slots, words))
                .first;
    }
    const auto table = found->second.value(types);
    consume(*coercion.args[0]); // d4 slice 3: an `own Env` moves into the `own Fn(..)`
    auto fat = fn.insert(fn.poison(ir(coercion.type)), data, 0);
    return fn.insert(fat, table, 1);
}
void Backend::release_owned_closure(const Value& fat, bool drop) {
    const auto data = fn.extract(fat, 0);
    const auto table = fn.extract(fat, 1);
    // A closure vtable: [call, drop, size, align] (one call slot, D748 + D828).
    auto slot = [&](std::size_t i) { return vtable_slot(table, 4, i); };
    if (drop) {
        const auto glue_slot = slot(1);
        auto yes = label(), end = label();
        fn.br(fn.icmp(Pred::Ne, glue_slot, fn.null_pointer()), yes, end);
        begin(yes);
        const Callee glue{"crux_drop", types.void_type(), {types.ptr()}, {IrType{}}, {}};
        fn.call_indirect(glue, glue_slot, {Arg(data)});
        jump(end);
        begin(end);
    }
    const auto size = fn.cast(CastOp::PtrToInt, slot(2), types.i64());
    const auto align = fn.cast(CastOp::PtrToInt, slot(3), types.i64());
    fn.call(module.callee("crux_deallocate"),
            {data, size, align, type_label(Type{"closure"}).value(types)});
}
Addr Backend::box_label(const Type& payload) {
    if (payload.form == Type::Named) {
        const auto found = program.structures->find(payload.name.str());
        if (found != program.structures->end() && found->second->closure) {
            return type_label(Type{"closure"});
        }
    }
    return type_label(payload);
}
// RF2.d.6 (F-043): a range [0, bound] an integer operand cannot leave, from its shape:
// `x & C` (C >= 0: the result keeps only C's bits), `x % C` (unsigned, C > 0) and `x >> k`
// (unsigned, constant k). nullopt = unknown. Lets `((raw >> 60) & 0xF) as u8` drop its P0004
// check, so --deny-panic-from sees no panic there.
static std::optional<Wide> known_bound(const Expr& e) {
    if (e.constant) {
        return *e.constant >= 0 ? std::optional<Wide>(*e.constant) : std::nullopt;
    }
    if (e.kind != Expr::Binary || e.args.size() != 2 || !e.type.integer()) {
        return std::nullopt;
    }
    const auto& left = *e.args[0];
    const auto& right = *e.args[1];
    if (e.text == "&") {
        const auto a = known_bound(left), b = known_bound(right);
        if (a && b) {
            return std::min(*a, *b);
        }
        return a ? a : b;
    }
    if (e.text == "%" && !e.type.signed_int() && right.constant && *right.constant > 0) {
        return *right.constant - 1;
    }
    if (e.text == ">>" && !e.type.signed_int() && right.constant && *right.constant >= 0 &&
        *right.constant < e.type.bits()) {
        return known_bound(left).value_or(maximum(left.type)) >> static_cast<int>(*right.constant);
    }
    return std::nullopt;
}
Value Backend::cast(const Value& v, const Type& from, const Type& to, Span span,
                    std::optional<Wide> bound) {
    if (from == to) {
        return v;
    }
    if (from.simd()) {
        // H7.3 (spec SIMD rule 4): lane by lane with the scalar `as` rules, so each lane keeps
        // its check (P0004); O2 merges the lanes back into vector code.
        auto out = fn.poison(ir(to));
        for (uint64_t i = 0; i < from.length; ++i) {
            const auto index = fn.integer(types.i64(), std::to_string(i));
            const auto lane = cast(fn.extract_element(v, index), *from.element, *to.element, span);
            out = fn.insert_element(out, lane, index);
        }
        return out;
    }
    if (from.character()) {
        // A char is its u32 scalar: `as u32` is no instruction, other widths cast from u32.
        return cast(v, Type{"u32"}, to, span);
    }
    const auto target = ir(to);
    auto bits = [&](IrType type, double x) { return fn.floating_constant(type, floating_bits(x)); };
    // A finite value past +-max of a narrower float traps (P0004), +-inf and NaN pass.
    auto guard_finite_range = [&](double max) {
        auto lower = fn.fcmp(FPred::Olt, v, bits(v.type, -max));
        auto upper = fn.fcmp(FPred::Ogt, v, bits(v.type, max));
        auto beyond = fn.binary(BinOp::Or, lower, upper);
        auto pos_inf =
            fn.fcmp(FPred::Oeq, v, bits(v.type, std::numeric_limits<double>::infinity()));
        auto neg_inf =
            fn.fcmp(FPred::Oeq, v, bits(v.type, -std::numeric_limits<double>::infinity()));
        auto infinite = fn.binary(BinOp::Or, pos_inf, neg_inf);
        auto finite = fn.binary(BinOp::Xor, infinite, fn.boolean(true));
        guard(fn.binary(BinOp::And, beyond, finite), "P0004", span);
    };
    if (from.half()) {
        // H7.2: f16 / bf16 widen exactly; every other target converts from that f32.
        if (to.name == "f64") {
            return fn.cast(CastOp::FPExt, v, target);
        }
        auto wide = fn.cast(CastOp::FPExt, v, types.f32());
        return to.name == "f32" ? wide : cast(wide, Type{"f32"}, to, span);
    }
    if (to.half()) {
        // H7.2 (D900): one rounding. Integers go through f64 (exact up to 2^53; past that f16
        // is inf anyway, bf16 may round twice: hardening-debt.md), floats fptrunc directly.
        if (from.integer()) {
            const Wide overflow =
                to.name == "f16" ? Wide{65520} : (Wide{1} << 128) - (Wide{1} << 119);
            if (maximum(from) >= overflow) {
                auto high = fn.icmp(from.signed_int() ? Pred::Sge : Pred::Uge, v,
                                    fn.integer(v.type, number(overflow)));
                if (from.signed_int() && minimum(from) <= -overflow) {
                    auto low = fn.icmp(Pred::Sle, v, fn.integer(v.type, number(-overflow)));
                    high = fn.binary(BinOp::Or, high, low);
                }
                guard(high, "P0004", span);
            }
            auto wide =
                fn.cast(from.signed_int() ? CastOp::SIToFP : CastOp::UIToFP, v, types.f64());
            return fn.cast(CastOp::FPTrunc, wide, target);
        }
        guard_finite_range(*half_max(to));
        return fn.cast(CastOp::FPTrunc, v, target);
    }
    if (from.integer() && to.floating()) {
        // D51: values that round to +inf as f32 (only u128 reaches 2^128 - 2^103) trap.
        if (to.name == "f32" && maximum(from) >= f32_overflow_integer()) {
            auto inf = fn.icmp(from.signed_int() ? Pred::Sge : Pred::Uge, v,
                               fn.integer(v.type, number(f32_overflow_integer())));
            guard(inf, "P0004", span);
        }
        return fn.cast(from.signed_int() ? CastOp::SIToFP : CastOp::UIToFP, v, target);
    }
    if (from.floating() && to.integer()) {
        // Truncate, then check (floating_in_integer_range): valid iff min - 1 < v < 2^value_bits.
        // When min - 1 is not exact in the source type, no value lies between it and min, so
        // `v < min` is the same test.
        const Wide below = minimum(to) - 1;
        const double below_value = from.name == "f32"
                                       ? static_cast<double>(static_cast<float>(below))
                                       : static_cast<double>(below);
        const bool exact = static_cast<Wide>(below_value) == below;
        auto low = exact ? fn.fcmp(FPred::Ole, v, bits(v.type, below_value))
                         : fn.fcmp(FPred::Olt, v, bits(v.type, static_cast<double>(minimum(to))));
        const int value_bits = to.bits() - (to.signed_int() ? 1 : 0);
        // D51: 2^128 is no f32; every finite f32 lies below it, so the bound is +inf.
        const double top = std::ldexp(1.0, value_bits);
        const bool beyond_f32 =
            from.name == "f32" && top > static_cast<double>(std::numeric_limits<float>::max());
        auto high =
            fn.fcmp(FPred::Oge, v,
                    bits(v.type, beyond_f32 ? std::numeric_limits<double>::infinity() : top));
        auto nan = fn.fcmp(FPred::Uno, v, v);
        auto range = fn.binary(BinOp::Or, low, high);
        auto invalid = fn.binary(BinOp::Or, nan, range);
        guard(invalid, "P0004", span);
        return fn.cast(to.signed_int() ? CastOp::FPToSI : CastOp::FPToUI, v, target);
    }
    if (from.floating() && to.floating()) {
        if (to.name == "f32") {
            guard_finite_range(static_cast<double>(std::numeric_limits<float>::max()));
        }
        return fn.cast(from.bits() > to.bits() ? CastOp::FPTrunc : CastOp::FPExt, v, target);
    }
    // Check in the source type before truncation or sign change. A bound is only checked when it
    // lies inside the source range, so it is representable there (no i128: FastISel misses it).
    const bool contained = bound && *bound <= maximum(to); // [0, bound] fits `to`
    const bool check_low = !contained && minimum(to) > minimum(from);
    const bool check_high = !contained && maximum(to) < maximum(from);
    if (check_low || check_high) {
        const auto& source_type = v.type;
        const bool sign = from.signed_int();
        std::optional<Value> invalid;
        if (check_low) {
            invalid = fn.icmp(Pred::Slt, v, fn.integer(source_type, number(minimum(to))));
        }
        if (check_high) {
            auto high = fn.icmp(sign ? Pred::Sgt : Pred::Ugt, v,
                                fn.integer(source_type, number(maximum(to))));
            invalid = invalid ? fn.binary(BinOp::Or, *invalid, high) : high;
        }
        guard(*invalid, "P0004", span);
    }
    if (from.bits() == to.bits()) {
        // Same width: signedness is not part of the IR type.
        return v;
    }
    return fn.cast(from.bits() > to.bits() ? CastOp::Trunc
                   : from.signed_int()     ? CastOp::Sext
                                           : CastOp::Zext,
                   v, target);
}
Value Backend::arithmetic(const Expr& e, const Value& x, const Value& y) {
    const auto& t = e.args[0]->type;
    if (t.simd()) {
        return simd_arithmetic(e, x, y);
    }
    const auto& op = e.text;
    if (t.floating()) {
        // H7.2: each f16 / bf16 operation runs in f32 and rounds back once (exact for
        // + - * /: 24 >= 2 * 11 + 2); compares are exact in f32.
        const bool half = t.half();
        const auto left = half ? fn.cast(CastOp::FPExt, x, types.f32()) : x;
        const auto right = half ? fn.cast(CastOp::FPExt, y, types.f32()) : y;
        if (op == "+" || op == "-" || op == "*" || op == "/") {
            auto out = fn.binary(op == "+"   ? BinOp::FAdd
                                 : op == "-" ? BinOp::FSub
                                 : op == "*" ? BinOp::FMul
                                             : BinOp::FDiv,
                                 left, right);
            return half ? fn.cast(CastOp::FPTrunc, out, x.type) : out;
        }
        auto predicate = op == "=="   ? FPred::Oeq
                         : op == "!=" ? FPred::Une
                         : op == "<"  ? FPred::Olt
                         : op == "<=" ? FPred::Ole
                         : op == ">"  ? FPred::Ogt
                                      : FPred::Oge;
        return fn.fcmp(predicate, left, right);
    }
    const bool is_signed = t.signed_int();
    if (op == "+%" || op == "-%" || op == "*%") {
        // D49: two's-complement wrap = the plain instruction, no overflow check.
        return fn.binary(op == "+%" ? BinOp::Add : op == "-%" ? BinOp::Sub : BinOp::Mul, x, y);
    }
    if (!is_signed && op == "+") {
        // Expose plain `add` + `icmp ult` so early GVN/SCEV see loop-index arithmetic
        // before overflow checks fold (LLVM SelectionDAG still lowers to `add` + `jc`).
        auto value = fn.binary(BinOp::Add, x, y);
        guard(fn.icmp(Pred::Ult, value, x), "P0001", e.span);
        return value;
    }
    if (!is_signed && op == "-") {
        // Unsigned `x - y` borrows iff `x < y`; exposing plain `sub` after the guard
        // lets GVN/LoopLoadElimination forward `dst[i - 1]` in a register.
        guard(fn.icmp(Pred::Ult, x, y), "P0001", e.span);
        return fn.binary(BinOp::Sub, x, y);
    }
    if (op == "+" || op == "-" || op == "*") {
        auto kind = op == "+"   ? (is_signed ? Overflow::SAdd : Overflow::UAdd)
                    : op == "-" ? (is_signed ? Overflow::SSub : Overflow::USub)
                                : (is_signed ? Overflow::SMul : Overflow::UMul);
        auto pair = fn.overflow(kind, x, y);
        auto value = fn.extract(pair, 0);
        auto overflow = fn.extract(pair, 1);
        guard(overflow, "P0001", e.span);
        return value;
    }
    if (op == "/" || op == "%") {
        auto zero = fn.icmp(Pred::Eq, y, fn.integer(x.type, "0"));
        guard(zero, "P0002", e.span);
        if (is_signed) {
            auto low = fn.icmp(Pred::Eq, x, fn.integer(x.type, number(minimum(t))));
            auto neg = fn.icmp(Pred::Eq, y, fn.integer(x.type, "-1"));
            auto invalid = fn.binary(BinOp::And, low, neg);
            guard(invalid, "P0001", e.span);
        }
        auto kind = op == "/" ? (is_signed ? BinOp::SDiv : BinOp::UDiv)
                              : (is_signed ? BinOp::SRem : BinOp::URem);
        return fn.binary(kind, x, y);
    }
    if (op == "<<" || op == ">>") {
        // D48: guard in the count's own width (no i128 widening). When the operand width fits
        // the count type, one unsigned `count >= bits` also rejects negative signed counts;
        // otherwise every non-negative count is in range and only `count < 0` traps. That
        // second case is signed only: the smallest unsigned count (u8, max 255) holds 128.
        // Invariant: operand width <= 128 and every unsigned count type holds >= 128, so the
        // `else` below is reached for signed counts only (`Slt count, 0` is the right test).
        const auto& count = e.args[1]->type;
        const Wide width = t.bits();
        // RF2.d.5 (F-040): a constant count in [0, bits) cannot trap: no guard, so
        // `raw >> 60` on a u64 reaches no crux_panic (--deny-panic-from stays quiet).
        const auto& folded = e.args[1]->constant;
        const bool in_range = folded && *folded >= 0 && *folded < width;
        Value invalid;
        if (in_range) {
            // nothing to check
        } else if (width <= maximum(count)) {
            invalid = fn.icmp(Pred::Uge, y, fn.integer(y.type, std::to_string(t.bits())));
        } else {
            if (!count.signed_int()) {
                throw std::logic_error(
                    "internal error: unsigned shift count narrower than operand");
            }
            invalid = fn.icmp(Pred::Slt, y, fn.integer(y.type, "0"));
        }
        if (!in_range) {
            guard(invalid, "P0003", e.span);
        }
        auto narrowed = count.bits() == t.bits()  ? y
                        : count.bits() > t.bits() ? fn.cast(CastOp::Trunc, y, x.type)
                                                  : fn.cast(CastOp::Zext, y, x.type);
        auto kind = op == "<<" ? BinOp::Shl : is_signed ? BinOp::AShr : BinOp::LShr;
        return fn.binary(kind, x, narrowed);
    }
    if (op == "&" || op == "|" || op == "^") {
        return fn.binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y);
    }
    auto pred = op == "=="   ? Pred::Eq
                : op == "!=" ? Pred::Ne
                : op == "<"  ? (is_signed ? Pred::Slt : Pred::Ult)
                : op == "<=" ? (is_signed ? Pred::Sle : Pred::Ule)
                : op == ">"  ? (is_signed ? Pred::Sgt : Pred::Ugt)
                             : (is_signed ? Pred::Sge : Pred::Uge);
    return fn.icmp(pred, x, y);
}
bool Backend::memory(const Type& type) const {
    if (type.form == Type::Array) {
        return type.length != Type::unsized;
    }
    if (type.null_niche()) {
        return false; // H4.2c (D889): one pointer word, an SSA value like `T*`
    }
    if (type.form == Type::Optional || type.form == Type::Result) {
        return true;
    }
    return type.form == Type::Named && memory_names.contains(type.name.str());
}
// A pointer to `e`'s value, readable until other user code runs. Places are not copied.
Addr Backend::view(const Expr& e) {
    if (e.is_place) {
        return address(e);
    }
    if (e.type.needs_cleanup()) {
        // The owned temporary stays authoritative until a consumer clears its flag.
        const auto& resource = owned_temporary(e);
        construct(e, resource.pointer);
        fn.store(fn.boolean(true), resource.flag);
        pending_temporaries.push_back(resource);
        return resource.pointer;
    }
    if (e.kind == Expr::Member) {
        return field(e);
    }
    auto dest = scratch(e.type);
    if (!memory(e.type)) {
        // H4.2c: a scalar rvalue (a niche `T*?` call result) is spilled, not constructed.
        fn.store(expression(e), dest);
        return dest;
    }
    construct(e, dest);
    return dest;
}
// The field of an rvalue struct, read in place from its materialised base.
Addr Backend::field(const Expr& e) {
    auto base = view(*e.args[0]);
    return fn.field(base, e.field_indices[0]);
}
// Writes `e`'s value into `dest`, which nothing else can reach until the consumer marks it live.
void Backend::into(const Expr& e, const Addr& dest) {
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.span.start);
    if (!memory(e.type)) {
        auto value = expression(e);
        bit_range(value, dest, e.span);
        fn.store(value, dest);
    } else if (e.is_place || e.type.needs_cleanup()) {
        copy(dest, view(e));
    } else {
        construct(e, dest);
    }
}
// Whether `init` is all-zero bits. +0.0 is; -0.0 (0x8000...) is not and keeps its global.
static bool zero_bits(const Init& init) {
    static const auto positive_zero = floating_bits(0.0);
    switch (init.kind) {
    case Init::Kind::Zero:
        return true;
    case Init::Kind::Integer:
        return init.text == "0";
    case Init::Kind::Floating:
        return init.text == positive_zero;
    case Init::Kind::Bytes:
    case Init::Kind::Array:
    case Init::Kind::Address:
    case Init::Kind::Struct:
        return false;
    }
    return false;
}
// The global initializer of a literal built only from compile-time scalars.
std::optional<Init> Backend::constant_init(const Expr& e) {
    if (e.constant) {
        return Init::integer(number(*e.constant));
    }
    if (e.floating_constant) {
        return Init::floating(floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::ArrayRepeat) {
        // Only an all-zero repeat is constant: spelling out N elements would make the IR
        // grow with N.
        auto element = constant_init(*e.args[0]);
        if (element && zero_bits(*element)) {
            return Init::zero();
        }
        return std::nullopt;
    }
    if (e.kind != Expr::ArrayLiteral) {
        return std::nullopt;
    }
    if (e.args.empty()) {
        return Init::zero();
    }
    std::vector<Init> elements;
    elements.reserve(e.args.size());
    bool all_zero = true;
    for (const auto& arg : e.args) {
        auto element = constant_init(*arg);
        if (!element) {
            return std::nullopt;
        }
        all_zero = all_zero && zero_bits(*element);
        elements.push_back(std::move(*element));
    }
    // An all-zero literal is a memset, not a global as large as the value.
    return all_zero ? Init::zero() : Init::array(ir(*e.type.element), std::move(elements));
}
// UA-11: constant initializer for evaluated annotation values placed in static .rodata tables.
std::optional<Init> Backend::const_annotation_init(const Expr& e) {
    if (e.type.string_view() && e.kind == Expr::Integer) {
        const auto sv_ir = ir(e.type);
        const auto slice_ir = types.fields(sv_ir)->at(0);
        const auto sym = text_global_name(e.text);
        return Init::record(
            sv_ir, {Init::record(slice_ir, {Init::address(sym),
                                            Init::integer(std::to_string(e.text.size()))})});
    }
    if (e.constant) {
        return Init::integer(number(*e.constant));
    }
    if (e.floating_constant) {
        return Init::floating(floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::Variant) {
        if (e.symbol < 0) {
            return std::nullopt;
        }
        if (e.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return Init::integer(number(var.discriminant_value));
            }
        }
        const auto enum_ir = ir(e.type);
        const auto* ir_fields = types.fields(enum_ir);
        if (!ir_fields || ir_fields->empty()) {
            return std::nullopt;
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        parts[0] = Init::integer(std::to_string(e.symbol));
        return Init::record(enum_ir, std::move(parts));
    }
    if (e.kind == Expr::ArrayLiteral) {
        if (e.args.empty()) {
            return Init::zero();
        }
        std::vector<Init> elements;
        elements.reserve(e.args.size());
        for (const auto& arg : e.args) {
            auto el = const_annotation_init(*arg);
            if (!el) {
                return std::nullopt;
            }
            elements.push_back(std::move(*el));
        }
        return Init::array(ir(*e.type.element), std::move(elements));
    }
    if (e.kind == Expr::Initializer) {
        const auto st_ir = ir(e.type);
        const auto* ir_fields = types.fields(st_ir);
        if (!ir_fields) {
            return std::nullopt;
        }
        if (ir_fields->empty()) {
            return Init::zero();
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        for (size_t i = 0; i < e.args.size(); ++i) {
            auto val = const_annotation_init(*e.args[i]);
            if (!val) {
                return std::nullopt;
            }
            const size_t logical = i < e.field_indices.size() ? e.field_indices[i] : i;
            parts[types.physical(st_ir, logical)] = std::move(*val);
        }
        return Init::record(st_ir, std::move(parts));
    }
    return std::nullopt;
}
std::optional<Addr> Backend::array_constant(const Expr& e) {
    if (e.kind != Expr::ArrayLiteral || e.args.empty()) {
        return std::nullopt;
    }
    auto constant = constant_init(e);
    if (!constant || constant->kind == Init::Kind::Zero) {
        return std::nullopt;
    }
    auto text = ty(e.type) + ' ' + init_text(types, ir(e.type), *constant);
    auto found = array_constants.find(text);
    if (found == array_constants.end()) {
        auto name = "@.array." + std::to_string(array_constants.size());
        auto global = module.global(name, "private unnamed_addr constant", ir(e.type), *constant);
        found = array_constants.emplace(text, global).first;
    }
    return found->second;
}
// Builds the memory-typed rvalue `e` in the fresh slot `dest`.
void Backend::construct(const Expr& e, const Addr& dest) {
    if (e.type.string_view() && e.kind == Expr::Integer) {
        // D780: a text literal's StringView holds the static text's {ptr, len} as field 0.
        fn.store(text_view(e.text), fn.field(dest, 0));
        return;
    }
    if (e.type.c_string() && e.kind == Expr::Integer) {
        // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr holds the NUL-terminated global's
        // {ptr, len without the NUL} as field 0.
        fn.store(e.literal == Expr::Literal::WText ? wide_text_view(e.text) : text_view(e.text),
                 fn.field(dest, 0));
        return;
    }
    if (e.type.string_view() && e.kind == Expr::Cast && e.args[0]->type.slice()) {
        // D556 `StringView.from_utf8_unchecked` / a text slice: the bytes become field 0.
        fn.store(expression(*e.args[0]), fn.field(dest, 0));
        return;
    }
    switch (e.kind) {
    case Expr::PlaceValue: // c7: `a op= b`'s old value (a copyable type)
        copy(dest, address(e));
        return;
    case Expr::Initializer:
        if (e.args.empty()) {
            zero(dest);
            return;
        }
        if (!dest.pointee->bit_members.empty()) {
            // H3.3a: bitfield writes read-modify-write their bytes: start from zero bytes
            // (padding bits too).
            zero(dest);
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], fn.field(dest, e.field_indices[i]));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    case Expr::ArrayLiteral: {
        if (e.args.empty()) {
            zero(dest);
            return;
        }
        // A constant literal is one shared global copied in: no per-element stores.
        if (auto global = array_constant(e)) {
            copy(dest, *global);
            return;
        }
        if (auto constant = constant_init(e); constant && constant->kind == Init::Kind::Zero) {
            zero(dest);
            return;
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            auto index = fn.integer(types.i64(), std::to_string(i));
            into(*e.args[i], fn.element(dest, index, true));
        }
        // DF.1a: built elements stay droppable owned temporaries until the whole literal is
        // built, so a `try` exit midway drops them in reverse (as a struct initializer does).
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    }
    case Expr::ArrayRepeat:
        repeat(e, dest);
        return;
    case Expr::Move:
        into(*e.args[0], dest);
        moved_out(*e.args[0]);
        return;
    case Expr::Member:
        copy(dest, e.is_place ? address(e) : field(e));
        return;
    case Expr::Variant:
        // Inactive payload bytes stay uninitialised: drops and matches switch on the tag first.
        if (e.symbol < 0) { // RF2.d.1 (F-034): never store an unresolved tag as -1
            throw std::logic_error("internal error: variant '" + e.text + "' has no resolved tag");
        }
        fn.store(fn.integer(types.i32(), std::to_string(e.symbol)), fn.field(dest, 0));
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], fn.field(dest, static_cast<size_t>(e.symbol) + 1, e.field_indices[i]));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    case Expr::Present:
        if (const auto& inner = *e.args[0];
            inner.kind == Expr::PointerMethod &&
            (inner.text == "with_exposed_provenance" || inner.text == "without_provenance")) {
            // A14 / D588: a pointer maker into `T*?` is None at address 0 (no P0008 check).
            Value present;
            auto pointer = pointer_method(inner, &present);
            optional_pointer(dest, e.type, present, pointer);
            return;
        }
        if (!e.type.null_niche()) {
            fn.store(fn.boolean(true), fn.field(dest, 0));
        }
        into(*e.args[0], optional_payload(dest, e.type));
        consume(*e.args[0]);
        return;
    case Expr::Cast: {
        // `char.from_u32(x)`: present iff x < 0xD800 or 0xE000 <= x <= 0x10FFFF (D535).
        auto value = expression(*e.args[0]);
        auto low = fn.icmp(Pred::Ult, value, fn.integer(value.type, "55296"));
        auto high =
            fn.binary(BinOp::And, fn.icmp(Pred::Uge, value, fn.integer(value.type, "57344")),
                      fn.icmp(Pred::Ule, value, fn.integer(value.type, "1114111")));
        fn.store(fn.binary(BinOp::Or, low, high), fn.field(dest, 0));
        fn.store(value, fn.field(dest, 1));
        return;
    }
    case Expr::Null:
        optional_none(dest, e.type);
        return;
    case Expr::PointerMethod: {
        if (e.text == "distinct_repr") {
            into(*e.args[0], dest); // H3.1c: D and T share one IR type
            return;
        }
        if (e.text == "enum_from_raw") {
            auto raw = expression(*e.args[0]);
            const auto& en = *program.enumerations->at(e.cast_type->name);
            std::vector<Wide> vals;
            for (const auto& v : en.variants) {
                if (!v.inactive && v.has_discriminant) {
                    vals.push_back(v.discriminant_value);
                }
            }
            std::sort(vals.begin(), vals.end());
            const bool contiguous = !vals.empty() && (vals.back() - vals.front() + Wide{1}) ==
                                                         static_cast<Wide>(vals.size());
            if (contiguous) {
                const Wide lo = vals.front(), span = vals.back() - lo;
                const Wide full_span = (Wide{1} << en.repr_type->bits()) - Wide{1};
                Value valid;
                if (span == full_span) {
                    valid = fn.boolean(true);
                } else {
                    const Value off =
                        lo == 0 ? raw
                                : fn.binary(BinOp::Sub, raw, fn.integer(raw.type, number(lo)));
                    valid = fn.icmp(Pred::Ule, off, fn.integer(raw.type, number(span)));
                }
                fn.store(valid, fn.field(dest, 0));
                fn.store(raw, fn.field(dest, 1));
                return;
            }
            auto hit = label(), miss = label(), done = label();
            std::vector<std::pair<Value, std::string>> cases;
            cases.reserve(vals.size());
            for (const Wide& val : vals) {
                cases.emplace_back(fn.integer(raw.type, number(val)), hit);
            }
            fn.switch_(raw, miss, cases);
            begin(hit);
            fn.store(fn.boolean(true), fn.field(dest, 0));
            fn.store(raw, fn.field(dest, 1));
            jump(done);
            begin(miss);
            optional_none(dest, e.type);
            jump(done);
            begin(done);
            return;
        }
        if (e.text == "uninit_value") {
            return; // H2.3c: Uninit.new leaves the slot unwritten (no store at all)
        }
        if (e.text == "black_box") {
            into(*e.args[0], dest);
            consume(*e.args[0]);
            fn.black_box_barrier(dest.value(types));
            return;
        }
        if (e.text == "reflect_descriptor" || e.text == "type_name") {
            // H9.2b / VG G11: the StringView holds the static text's {ptr, len} as field 0 (D780).
            fn.store(pointer_method(e, nullptr), fn.field(dest, 0));
            return;
        }
        if (e.text == "type_id" || e.text == "layout_id") {
            const auto [hi, lo] = e.text == "layout_id" ? reflect_layout_id(program, e.cast_type)
                                                        : reflect_type_id(e.cast_type);
            fn.store(fn.integer(types.i64(), std::to_string(hi)), fn.field(dest, 0));
            fn.store(fn.integer(types.i64(), std::to_string(lo)), fn.field(dest, 1));
            return;
        }
        if (e.text == "caller_location") {
            fn.store(caller_location(e).value(types), fn.field(dest, 0));
            return;
        }
        if (e.text.starts_with("int.")) {
            fn.store(int_method(e), dest); // H7.1 `to_*_bytes(): u8[N]`
            return;
        }
        if (e.text == "float.sin_cos") {
            float_sin_cos(e, dest); // H7.7 `[sin, cos]`
            return;
        }
        if (e.text == "fast.sin_cos") {
            fast_sin_cos(e, dest); // H7.8 `[sin, cos]`, one reduction
            return;
        }
        if (e.text == "simd.to_array") {
            simd_to_array(e, dest);
            return;
        }
        if (auto bytes = byte_operation(e)) {
            fn.store(*bytes, dest); // an aggregate target (Plain array / struct)
            return;
        }
        if (e.text.starts_with("atomic.")) {
            // H4.2 compare_exchange*: `T fails T` is the only memory-valued atomic (a niche
            // `T*?` load / swap is an SSA word, H4.2c), written straight into `dest`.
            atomic_operation(e, &dest);
            return;
        }
        if (e.text == "meta_fn_annotation") {
            const Type& ann = *e.type.element;
            const UserAnnotation* hit = nullptr;
            for (const auto& u : program.units) {
                for (const auto& fn_item : u->module.functions) {
                    if (fn_item.link_name == e.link_name) {
                        for (const auto& ua : fn_item.user_annotations) {
                            if (ua.resolved_struct == ann.name.str()) {
                                hit = &ua;
                                break;
                            }
                        }
                        break;
                    }
                }
                if (hit) {
                    break;
                }
            }
            if (hit && hit->evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->evaluated, optional_payload(dest, e.type));
            } else {
                optional_none(dest, e.type);
            }
            return;
        }
        if (e.text == "reflect_type_annotation") {
            const Type& ann = *e.type.element;
            const std::vector<UserAnnotation>* list = nullptr;
            if (e.cast_type->form == Type::Named) {
                if (const auto st = program.structures->find(e.cast_type->name);
                    st != program.structures->end()) {
                    list = &st->second->user_annotations;
                } else if (const auto en = program.enumerations->find(e.cast_type->name);
                           en != program.enumerations->end()) {
                    list = &en->second->user_annotations;
                }
            }
            const UserAnnotation* hit = nullptr;
            if (list) {
                for (const auto& ua : *list) {
                    if (ua.resolved_struct == ann.name.str()) {
                        hit = &ua;
                        break;
                    }
                }
            }
            if (hit && hit->evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->evaluated, optional_payload(dest, e.type));
            } else {
                optional_none(dest, e.type);
            }
            return;
        }
        if (e.text == "reflect_field_annotation" || e.text == "reflect_variant_annotation") {
            const Type& ann = *e.type.element;
            const auto opt_ir = ir(e.type);
            const auto idx = expression(*e.args[0]);
            std::vector<Init> entries;
            bool any_present = false;
            const auto append_ua = [&](const std::vector<UserAnnotation>& list) {
                for (const auto& ua : list) {
                    if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
                        if (auto val = const_annotation_init(*ua.evaluated)) {
                            entries.push_back(
                                Init::record(opt_ir, {Init::integer("1"), std::move(*val)}));
                            any_present = true;
                            return;
                        }
                    }
                }
                entries.push_back(Init::zero());
            };
            if (e.text == "reflect_field_annotation") {
                std::string why;
                if (!reflect_descriptor(program, e.cast_type, why)) {
                    source->fail("E0102", why, e.span);
                }
                const auto& st = *program.structures->at(e.cast_type->name);
                for (const auto& f : st.fields) {
                    if (f.public_symbol) {
                        append_ua(f.user_annotations);
                    }
                }
            } else {
                if (!is_meta_enum(program, e.cast_type)) {
                    source->fail("E0102", "type " + display_type(e.cast_type) + " is not an enum",
                                 e.span);
                }
                const auto& en = *program.enumerations->at(e.cast_type->name);
                for (const auto& v : en.variants) {
                    append_ua(v.user_annotations);
                }
            }
            if (!any_present || entries.empty()) {
                optional_none(dest, e.type);
                return;
            }
            const size_t entry_count = entries.size();
            const auto arr_ir = types.array(entry_count, opt_ir);
            const auto table = module.global(
                "@.reflect.ann." + std::to_string(reflect_ann_counter++),
                "private unnamed_addr constant", arr_ir, Init::array(opt_ir, std::move(entries)));
            const auto in_bounds =
                fn.icmp(Pred::Ult, idx, fn.integer(idx.type, std::to_string(entry_count)));
            auto hit = label(), miss = label(), done = label();
            fn.br(in_bounds, hit, miss);
            begin(hit);
            copy(dest, fn.element(table, idx, true));
            jump(done);
            begin(miss);
            optional_none(dest, e.type);
            jump(done);
            begin(done);
            return;
        }
        if (e.text == "meta_variant_field" || e.text == "meta_variant_field_mut") {
            const auto target = referent(*e.args[0], e.cast_type);
            const auto tag = fn.load(fn.field(target, 0));
            const auto present =
                fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), std::to_string(e.symbol)));
            const auto payload =
                fn.field(target, static_cast<size_t>(e.symbol) + 1, e.field_indices[0]);
            optional_pointer(dest, e.type, present, payload.value(types));
            return;
        }
        if (e.text.starts_with("read")) {
            // H2.2b slice 2 (D663, A15): a bitwise copy out of `*p`; the pointee keeps its
            // bytes, so the caller owns the only live copy by contract.
            // The pointer erases its pointee like a reference: the same referent Addr.
            const auto pointee = referent(*e.args[0], e.type);
            if (e.text != "read_unaligned") {
                aligned(pointee.value(types), e.type, e.span);
            }
            if (e.text == "read") {
                copy(dest, pointee);
            } else {
                const unsigned align = e.text == "read_unaligned" ? 1 : 0;
                fn.store(
                    fn.raw_load(ir(e.type), pointee.value(types), align, e.text == "read_volatile"),
                    dest);
            }
            return;
        }
        // `T*?` from wrapping_* / with_addr (D588): None when the address is 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        optional_pointer(dest, e.type, present, pointer);
        return;
    }
    case Expr::Match:
        match_expression(e, dest);
        return;
    case Expr::Await:
        throw std::logic_error("internal error: await outside its suspension statement");
    case Expr::Try:
        attempt(e, dest);
        return;
    case Expr::Binary:
        coalesce(e, dest);
        return;
    case Expr::Call: {
        // An Indirect result is built by the callee straight into `dest` (sret).
        auto value = call_value(e, dest);
        if (const auto* c = c_callee(e)) {
            if (c->c_result.kind == CPass::Kind::Coerce) {
                c_store_result(c->c_result, value, dest);
            }
        } else if (returning(e.type) == Passing::Direct) {
            fn.store_leaves(value, dest);
        }
        return;
    }
    default:
        throw std::logic_error("internal error: memory value without a constructor");
    }
}
// `[v; N]`: `v` is evaluated once, also when N is 0, then copied N times by a counted loop, so
// the IR does not grow with N. An all-zero repeat is one memset.
void Backend::repeat(const Expr& e, const Addr& dest) {
    const auto& value = *e.args[0];
    const auto& element = *e.type.element;
    const uint64_t count = e.type.length;
    if (constant_init(e)) {
        zero(dest);
        return;
    }
    if (count == 0) {
        // No element to write into: evaluate `v` into a scratch slot (or as a value) instead.
        if (memory(element)) {
            into(value, scratch(element));
        } else {
            expression(value);
        }
        return;
    }
    const auto i64 = types.i64();
    if (!memory(element)) {
        const auto scalar = expression(value);
        consume(value); // DF.1a: `[null; N]` of a cleanup type
        if (count == 1) {
            fn.store(scalar, fn.element(dest, fn.integer(i64, "0"), true));
            return;
        }
        fn.counter_loop(fn.integer(i64, std::to_string(count)), [&](const Value& index) {
            fn.store(scalar, fn.element(dest, index, true));
        });
        return;
    }
    const auto first = fn.element(dest, fn.integer(i64, "0"), true);
    into(value, first);
    consume(value);
    if (count == 1) {
        return;
    }
    fn.counter_loop(fn.integer(i64, std::to_string(count - 1)), [&](const Value& index) {
        const auto next = fn.binary(BinOp::Add, index, fn.integer(i64, "1"));
        copy(fn.element(dest, next, true), first);
    });
}
Value Backend::expression(const Expr& e) {
    if (memory(e.type)) {
        throw std::logic_error("internal error: memory value lowered as an SSA value");
    }
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.span.start);
    // Claim the owned slot before the operands so slot numbering stays pre-order.
    const bool owned = e.kind != Expr::Temporary && e.type.needs_cleanup() && !e.is_place;
    const ResourceSlot* resource = owned ? &owned_temporary(e) : nullptr;
    // A scalar result never points into scratch (borrows reach places or Temporary slots), so
    // the copies built for it, such as `make().tag`'s struct, are dead once it is computed.
    const auto mark = taken_scratch.size();
    auto value = expression_value(e);
    release_scratch(mark);
    // The producer's own result type against the Crux type: a producer that emitted the wrong
    // width is a lowering bug, caught here rather than by every consumer.
    if (e.type.name == "void") {
        if (value || value.ref) {
            type_mismatch("expression", "no value",
                          value.type ? value.type.text() : std::string("untyped value"),
                          fn.function());
        }
    } else if (value.type != ir(e.type)) {
        type_mismatch("expression", ir(e.type).text(),
                      value.type ? value.type.text() : std::string("no value"), fn.function());
    }
    if (resource) {
        fn.store(value, resource->pointer);
        fn.store(fn.boolean(true), resource->flag);
        pending_temporaries.push_back(*resource);
    }
    return value;
}
Value Backend::expression_value(const Expr& e) {
    if (e.constant) {
        // Fault injection (ir-width): the constant at the wrong width.
        return fn.integer(options.width_fault ? types.i64() : ir(e.type), number(*e.constant));
    }
    if (e.floating_constant) {
        return fn.floating_constant(ir(e.type), floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::Integer &&
        (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::Bytes)) {
        // L4: `@build::embed` bytes share the static text constant ({ptr, len} like StringView).
        return text_view(e.text);
    }
    if (e.kind == Expr::Integer && e.literal == Expr::Literal::DirEntries) {
        return embed_dir_view(e);
    }
    switch (e.kind) {
    case Expr::Await:
        throw std::logic_error("internal error: await outside its suspension statement");
    case Expr::Try:
        return attempt(e);
    case Expr::Match:
        return match_expression(e);
    case Expr::New: {
        // The payload is fully built before allocation, so nested `new` allocates first.
        const auto& payload = *e.type.element;
        const bool in_memory = memory(payload);
        Addr built;
        Value value;
        if (in_memory) {
            built = view(*e.args[0]);
        } else {
            value = expression(*e.args[0]);
        }
        auto [ln, col] = source->position(e.span.start);
        const auto label = box_label(payload).value(types);
        // R5.1a: the payload's own alignment (`@layout::align(64)` gets a 64-aligned block).
        const auto held = ir(payload);
        auto allocated = fn.call(
            module.callee("crux_allocate"),
            {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
             label, source_global.value(types), fn.integer(types.i32(), std::to_string(ln)),
             fn.integer(types.i32(), std::to_string(col))});
        auto pointer = allocation(*allocated, ir(payload));
        if (in_memory) {
            copy(pointer, built);
        } else {
            fn.store(value, pointer);
        }
        consume(*e.args[0]);
        return pointer.value(types);
    }
    case Expr::Borrow:
        if (e.params_pack && e.args[0]->args[0]->args.empty()) {
            // R5.8a (D617): `f()` on a `params` fn = an empty view, no array: a dangling
            // pointer aligned for the element (never null: `Slice<T>?` may use the niche).
            const auto align = types.alignment(ir(*e.type.element->element));
            const auto i64 = types.i64();
            auto pointer = fn.pointer_offset(
                fn.null_pointer(), types.i8(),
                fn.integer(i64, std::to_string(std::max<uint64_t>(align, 1))), false);
            auto view = fn.insert(fn.poison(ir(e.type)), pointer, 0);
            return fn.insert(view, fn.integer(i64, "0"), 1);
        }
        if (e.type.slice()) {
            auto [pointer, length] = array_storage(*e.args[0]);
            auto empty = fn.poison(ir(e.type));
            auto view = fn.insert(empty, pointer.value(types), 0);
            return fn.insert(view, length, 1);
        }
        return address(*e.args[0]).value(types);
    case Expr::RawAddress: {
        // The place's address, no load (raw-memory.md Provenance lowering); no access, so no
        // alignment check on a `*p` inside it (H2.4a). Index bounds checks still run.
        const bool outer = raw_place;
        raw_place = true;
        auto place = address(*e.args[0]).value(types);
        raw_place = outer;
        return place;
    }
    case Expr::Index:
        return fn.load(address(e));
    case Expr::Length:
        return array_storage(*e.args[0]).second;
    case Expr::Subslice:
        return subslice(e);
    case Expr::PointerMethod: {
        if (!e.type.null_niche()) {
            return pointer_method(e, nullptr);
        }
        // H4.2c: a `T*?` result (wrapping_* / with_addr, D588) is None exactly at address 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        return present ? fn.select(present, pointer, fn.null_pointer()) : pointer;
    }
    case Expr::Null:
        if (e.type.null_niche()) {
            return fn.null_pointer();
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Present:
        if (e.type.null_niche()) {
            // `some(p)` of a never-null `T*` / code pointer is the word itself.
            if (const auto& inner = *e.args[0];
                inner.kind == Expr::PointerMethod &&
                (inner.text == "with_exposed_provenance" || inner.text == "without_provenance")) {
                Value present;
                auto pointer = pointer_method(inner, &present);
                return fn.select(present, pointer, fn.null_pointer());
            }
            auto value = expression(*e.args[0]);
            consume(*e.args[0]);
            return value;
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::ArrayLiteral:
        if (e.type.simd()) {
            return simd_literal(e);
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Initializer:
    case Expr::ArrayRepeat:
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Variant: {
        if (e.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                if (e.symbol < 0) {
                    throw std::logic_error("internal error: variant '" + e.text +
                                           "' has no resolved tag");
                }
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return fn.integer(ir(e.type), number(var.discriminant_value));
            }
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    }
    case Expr::Dereference:
        return fn.load(address(e));
    case Expr::Move: {
        auto value = expression(*e.args[0]);
        moved_out(*e.args[0]);
        return value;
    }
    case Expr::Temporary:
    case Expr::PlaceValue: // c7: `a op= b`'s old value
        return fn.load(address(e));
    case Expr::OptionalTest: {
        auto optional = view(*e.args[0]);
        auto present = optional_present(optional, e.args[0]->type);
        return e.text == "!=" ? present : fn.binary(BinOp::Xor, present, fn.boolean(true));
    }
    case Expr::Name:
        if (e.dyn_slot == Expr::fn_pointer_slot) {
            return function_pointer(e.link_name); // R4d d2
        }
        if (e.type.name == "void") {
            return {}; // a generic R = void local (statements.cpp Binding stores nothing)
        }
        return fn.load(address(e));
    case Expr::Member:
        return fn.load(e.is_place ? address(e) : field(e));
    case Expr::Call:
        return call_value(e, {});
    case Expr::Cast:
        if (e.type.interface_reference() && e.args[0]->type.reference() &&
            e.args[0]->type.element->owned_closure()) {
            // d4 slice 3 (D753): `&f` of an `own Fn(..)` viewed as `&Fn(..)`: the same fat pair.
            return fn.load(referent(*e.args[0], *e.args[0]->type.element));
        }
        if (e.type.interface_reference() || e.type.owned_closure()) {
            return interface_reference(e);
        }
        if (e.args[0]->type.string_view()) {
            // D780: a StringView (lang item struct, in memory) -> its field 0 `Slice<u8>`
            // (text slicing reads the bytes this way).
            return fn.load(fn.field(view(*e.args[0]), 0));
        }
        return cast(expression(*e.args[0]), e.args[0]->type, e.type, e.span,
                    e.args[0]->type.integer() ? known_bound(*e.args[0]) : std::nullopt);
    case Expr::Unary: {
        auto a = expression(*e.args[0]);
        if (e.text == "+") {
            return a;
        }
        if (e.type.simd()) {
            return simd_unary(e, a);
        }
        if (e.text == "!") {
            return fn.binary(BinOp::Xor, a, fn.boolean(true));
        }
        if (e.text == "~") {
            return fn.binary(BinOp::Xor, a, fn.integer(a.type, "-1"));
        }
        if (e.text == "-%") {
            return fn.binary(BinOp::Sub, fn.integer(a.type, "0"), a);
        }
        if (e.type.floating()) {
            return fn.fneg(a);
        }
        Expr subtract;
        subtract.text = "-";
        subtract.span = e.span;
        auto dummy = make_expr();
        dummy->type = e.type;
        subtract.args.push_back(std::move(dummy));
        return arithmetic(subtract, fn.integer(a.type, "0"), a);
    }
    case Expr::Binary: {
        if (e.text == "??") {
            return coalesce(e);
        }
        auto a = expression(*e.args[0]);
        if (e.text == "&&" || e.text == "||") {
            auto origin = fn.current(), rhs = label(), end = label();
            bool conjunction = e.text == "&&";
            fn.br(a, conjunction ? rhs : end, conjunction ? end : rhs);
            begin(rhs);
            auto b = expression(*e.args[1]);
            auto right_origin = fn.current();
            jump(end);
            begin(end);
            return fn.phi(types.i1(), {{fn.boolean(!conjunction), origin}, {b, right_origin}});
        }
        auto b = expression(*e.args[1]);
        return arithmetic(e, a, b);
    }
    default:
        throw std::runtime_error("internal error: unchecked literal reached LLVM lowering");
    }
}
// `x.slice(start, end)`: base storage, then start, then end; `start > end` or `end > len`
// (unsigned, compared before subtracting) panics P0006. The view is `{ data + start, end -
// start }`, the representation shared by Slice and SliceMut.
// raw-memory.md Provenance lowering: `inbounds` GEP only for add / sub / offset; `addr` /
// `with_addr` / `diff` read the address with `ptrtoaddr` (no expose, D580); `ptrtoint` only for
// `expose_provenance`; casts are no-ops on the opaque `ptr`.
std::optional<Value> Backend::byte_operation(const Expr& e) {
    const auto& op = e.text;
    if (op == "bytes_of" || op == "bytes_of_mut") {
        // The view covers the referent's bytes: {&v, size_of(T)}.
        auto data = expression(*e.args[0]);
        auto view = fn.insert(fn.poison(ir(e.type)), data, 0);
        return fn.insert(view, fn.size_of(ir(e.cast_type)), 1);
    }
    if (op == "uninit_value") {
        return fn.poison(ir(e.cast_type)); // H2.3c: an SSA Uninit<T> starts as poison
    }
    if (op != "read_from" && op != "zeroed" && op != "c_zeroed" && op != "bitcast" &&
        op != "transmute") {
        return std::nullopt; // not a byte op: no cast_type to lower
    }
    const auto target = ir(e.cast_type);
    if (op == "read_from") {
        // Bounds-checked unaligned copy (P0006): offset > len || len - offset < size_of(T),
        // compared before subtracting.
        const auto bytes = expression(*e.args[0]);
        const auto at = expression(*e.args[1]);
        const auto length = fn.extract(bytes, 1);
        const auto beyond = fn.icmp(Pred::Ugt, at, length);
        const auto rest = fn.binary(BinOp::Sub, length, at);
        const auto short_tail = fn.icmp(Pred::Ult, rest, fn.size_of(target));
        guard(fn.binary(BinOp::Or, beyond, short_tail), "P0006", e.span);
        const auto start = fn.pointer_offset(fn.extract(bytes, 0), types.i8(), at, true);
        return fn.raw_load(target, start, 1, false);
    }
    if (op == "zeroed" || op == "c_zeroed") {
        auto slot = scratch(e.cast_type);
        fn.raw_memory("llvm.memset.p0.i64", slot.value(types), fn.integer(types.i8(), "0"),
                      fn.size_of(target));
        return fn.raw_load(target, slot.value(types), 0, false);
    }
    if (op == "bitcast" || op == "transmute") {
        // Through memory: the source's bytes reread as the (equal-sized) target type; align 1
        // because the target may need more alignment than the source slot has.
        const auto& value = *e.args[0];
        auto slot = scratch(value.type);
        if (memory(value.type)) {
            into(value, slot);
        } else {
            fn.store(expression(value), slot);
        }
        consume(value);
        auto result = fn.raw_load(target, slot.value(types), 1, false);
        if (op == "transmute" && e.cast_type->pointer()) {
            nonzero(result, e.span); // H2.4a (D587): a direct `T*` target only
        }
        return result;
    }
    return std::nullopt;
}
namespace {
AtomicOrder atomic_order(std::string_view name) {
    if (name == "relaxed") {
        return AtomicOrder::Monotonic;
    }
    if (name == "acquire") {
        return AtomicOrder::Acquire;
    }
    if (name == "release") {
        return AtomicOrder::Release;
    }
    if (name == "acq_rel") {
        return AtomicOrder::AcqRel;
    }
    return AtomicOrder::SeqCst;
}
} // namespace
// D931: whether the target computes `feature`'s instructions itself. Only x86-64 lacks any of
// them at its baseline (aarch64 has frintm / frintp / frintz / frinta and fmadd).
bool Backend::target_native(std::string_view feature) {
    const auto* target = program.build.target;
    if (target && std::string_view(target->arch) != "x86_64") {
        return true;
    }
    auto found = native_features.find(feature);
    if (found == native_features.end()) {
        found = native_features
                    .emplace(std::string(feature), target && program.build.target_feature(feature))
                    .first;
    }
    return found->second;
}
// D931: `llvm.floor` / `ceil` / `trunc` / `round` without SSE4.1 become libm calls, which Linux
// programs do not link. Inline instead: |x| < 2^(p-1) converts to an integer exactly
// (cvttsd2si), sign restored (-0.4 -> -0.0); floor / ceil step one from that, round adds +-1
// when the exact fraction |x| - |t| >= 0.5 (half away from zero); larger, inf and NaN stay.
Value Backend::float_rounding(std::string_view op, const Value& x) {
    const IrType type = x.type;
    const bool vector = type->kind == IrTypeNode::Vector;
    const IrType scalar = vector ? type->element : type;
    const bool f32 = scalar->kind == IrTypeNode::Float;
    const auto call = [&](std::string_view name, const std::vector<Value>& args) {
        return fn.intrinsic_call("llvm." + std::string(name) + "." + intrinsic_suffix(type), type,
                                 args);
    };
    if (target_native("sse4.1")) {
        return call(op, {x});
    }
    const auto constant = [&](double value) {
        const auto c = fn.floating_constant(scalar, floating_bits(value));
        return vector ? fn.splat(c, type->length) : c;
    };
    const IrType whole = f32 ? types.i32() : types.i64();
    const auto a = call("fabs", {x});
    const auto t = call(
        "copysign",
        {fn.cast(CastOp::SIToFP,
                 fn.cast(CastOp::FPToSI, x, vector ? types.vector(type->length, whole) : whole),
                 type),
         x});
    Value r = t;
    if (op == "floor") {
        r = fn.select(fn.fcmp(FPred::Ogt, t, x), fn.binary(BinOp::FSub, t, constant(1.0)), t);
    } else if (op == "ceil") {
        r = fn.select(fn.fcmp(FPred::Olt, t, x), fn.binary(BinOp::FAdd, t, constant(1.0)), t);
    } else if (op == "round") {
        const auto fraction = fn.binary(BinOp::FSub, a, call("fabs", {t}));
        r = fn.select(fn.fcmp(FPred::Oge, fraction, constant(0.5)),
                      fn.binary(BinOp::FAdd, t, call("copysign", {constant(1.0), x})), t);
    }
    return fn.select(fn.fcmp(FPred::Olt, a, constant(f32 ? 0x1p23 : 0x1p52)), r, x);
}
// D931: `llvm.fma` without the FMA feature becomes a libm `fma` call: call the exact software
// fma member of builtins.a instead (crux_math_fma{f}, runtime/math.cpp), lane by lane.
Value Backend::float_fma(const Value& a, const Value& b, const Value& c) {
    const IrType type = a.type;
    if (target_native("fma")) {
        return fn.intrinsic_call("llvm.fma." + intrinsic_suffix(type), type, {a, b, c});
    }
    const bool vector = type->kind == IrTypeNode::Vector;
    const IrType scalar = vector ? type->element : type;
    const auto& callee =
        module.callee(scalar->kind == IrTypeNode::Float ? "crux_math_fmaf" : "crux_math_fma");
    if (!vector) {
        return *fn.call(callee, {a, b, c});
    }
    Value r = fn.poison(type);
    for (uint64_t i = 0; i < type->length; ++i) {
        const auto at = fn.integer(types.i64(), std::to_string(i));
        const auto lane = *fn.call(callee, {fn.extract_element(a, at), fn.extract_element(b, at),
                                            fn.extract_element(c, at)});
        r = fn.insert_element(r, lane, at);
    }
    return r;
}
Value Backend::float_method(const Expr& e) {
    // H7.7 (simd.md D-H7.10, D920-D923): `float.<op>` on an f32 / f64 receiver.
    const std::string_view op = std::string_view(e.text).substr(std::string_view("float.").size());
    const Type& t = e.cast_type;
    const IrType it = ir(t);
    const bool f32 = t.name == "f32";
    const std::string suffix = f32 ? "f32" : "f64";
    const auto x = expression(*e.args[0]);
    const auto operand = [&](size_t i) { return expression(*e.args[i]); };
    const auto constant = [&](double value) {
        return fn.floating_constant(
            it, floating_bits(f32 ? static_cast<double>(static_cast<float>(value)) : value));
    };
    const auto intrinsic = [&](const std::string& name, const std::vector<Value>& args) {
        return fn.intrinsic_call("llvm." + name + "." + suffix, it, args);
    };
    // The vendored LLVM libc symbol (runtime/math.cpp): libm name, `f` suffix for f32.
    const auto runtime = [&](std::string_view name, const std::vector<Value>& args) {
        const auto& callee = module.callee("crux_math_" + std::string(name) + (f32 ? "f" : ""));
        std::vector<Arg> passed(args.begin(), args.end());
        return *fn.call(callee, passed);
    };
    if (op == "floor" || op == "ceil" || op == "round" || op == "trunc") {
        return float_rounding(op, x);
    }
    if (op == "sqrt" || op == "abs") {
        return intrinsic(op == "abs" ? "fabs" : "sqrt", {x});
    }
    if (op == "copysign") {
        return intrinsic("copysign", {x, operand(1)});
    }
    if (op == "round_ties_even") {
        // Inline, no `roundeven` libcall (UCRT lacks it; x86-64 v1 has no roundsd):
        // |x| < 2^p-1 -> (|x| + 2^p-1) - 2^p-1 rounds ties to even exactly; sign restored (-0.4 ->
        // -0.0); larger, inf and NaN are already integral.
        const auto a = intrinsic("fabs", {x});
        const auto big = constant(f32 ? 0x1p23 : 0x1p52);
        const auto rounded = fn.binary(BinOp::FSub, fn.binary(BinOp::FAdd, a, big), big);
        return fn.select(fn.fcmp(FPred::Olt, a, big), intrinsic("copysign", {rounded, x}), x);
    }
    if (op == "mul_add") {
        const auto b = operand(1);
        return float_fma(x, b, operand(2));
    }
    if (op == "fract") {
        return fn.binary(BinOp::FSub, x, float_rounding("trunc", x)); // exact (Rust fract)
    }
    if (op == "signum") {
        // NaN stays NaN, else +-1 by the sign bit (Rust signum: -0.0 -> -1.0).
        return fn.select(fn.fcmp(FPred::Uno, x, x), x, intrinsic("copysign", {constant(1.0), x}));
    }
    if (op == "clamp") {
        // D922 overruled (H7.7f, Rust f64::clamp): `!(lo <= hi)` (lo > hi or a NaN bound)
        // panics P0011; then `x < lo ? lo : x > hi ? hi : x`, NaN x stays NaN.
        const auto lo = operand(1);
        const auto hi = operand(2);
        guard(fn.binary(BinOp::Xor, fn.fcmp(FPred::Ole, lo, hi), fn.boolean(true)), "P0011.clamp",
              e.span);
        const auto upper = fn.select(fn.fcmp(FPred::Ogt, x, hi), hi, x);
        return fn.select(fn.fcmp(FPred::Olt, x, lo), lo, upper);
    }
    if (op == "to_radians" || op == "to_degrees") {
        // One rounding of the exact product by the CR constant (Rust: x * (PI / 180)).
        constexpr double pi_over_180 = 0.017453292519943295;
        constexpr double d180_over_pi = 57.29577951308232;
        return fn.binary(BinOp::FMul, x, constant(op == "to_radians" ? pi_over_180 : d180_over_pi));
    }
    static const std::map<std::string, std::string, std::less<>> libm{
        {"cbrt", "cbrt"},   {"exp", "exp"},     {"exp2", "exp2"},   {"exp_m1", "expm1"},
        {"ln", "log"},      {"log2", "log2"},   {"log10", "log10"}, {"ln_1p", "log1p"},
        {"sin", "sin"},     {"cos", "cos"},     {"tan", "tan"},     {"asin", "asin"},
        {"acos", "acos"},   {"atan", "atan"},   {"sinh", "sinh"},   {"cosh", "cosh"},
        {"tanh", "tanh"},   {"asinh", "asinh"}, {"acosh", "acosh"}, {"atanh", "atanh"},
        {"hypot", "hypot"}, {"powf", "pow"},    {"atan2", "atan2"},
    };
    if (const auto found = libm.find(op); found != libm.end()) {
        if (e.args.size() == 2) {
            return runtime(found->second, {x, operand(1)});
        }
        return runtime(found->second, {x});
    }
    if (op == "powi") {
        // `powi` = CR pow (not llvm.powi): n -> T (exact for f64; f32 exact for |n| <= 2^24).
        return runtime("pow", {x, fn.cast(CastOp::SIToFP, operand(1), it)});
    }
    throw std::logic_error("internal error: unknown float method " + std::string(op));
}
// `x.sin_cos()`: crux_math_sincos{f}(x, &out.0, &out.1) straight into the destination tuple.
void Backend::float_sin_cos(const Expr& e, const Addr& dest) {
    const bool f32 = e.cast_type->name == "f32";
    const auto x = expression(*e.args[0]);
    const auto& callee = module.callee(f32 ? "crux_math_sincosf" : "crux_math_sincos");
    const auto sin_out = fn.field(dest, 0).value(types);
    const auto cos_out = fn.field(dest, 1).value(types);
    fn.call(callee, {x, sin_out, cos_out});
}
Value Backend::int_method(const Expr& e) {
    const std::string_view op = std::string_view(e.text).substr(std::string_view("int.").size());
    const Type& t = e.cast_type;
    const IrType it = ir(t);
    const unsigned width = static_cast<unsigned>(t.bits());
    const auto unary = [&](const char* name, const Value& x) {
        const auto& callee =
            module.intrinsic({std::string("llvm.") + name + "." + it.text(), it, {it}, {{}}, {}});
        return *fn.call(callee, {x});
    };
    const auto zeros = [&](const char* name, const Value& x) {
        // `is_zero_poison` false: the bit width for zero (spec rule 6).
        const auto& callee = module.intrinsic(
            {std::string("llvm.") + name + "." + it.text(), it, {it, types.i1()}, {{}, {}}, {}});
        return *fn.call(callee, {x, fn.boolean(false)});
    };
    // bswap needs whole 16-bit multiples: one byte swaps to itself.
    const auto swap = [&](const Value& x) { return width == 8 ? x : unary("bswap", x); };
    const auto to_u32 = [&](const Value& x) {
        return width == 32  ? x
               : width < 32 ? fn.cast(CastOp::Zext, x, types.i32())
                            : fn.cast(CastOp::Trunc, x, types.i32());
    };
    if (op.starts_with("from_") && op.ends_with("_bytes")) {
        // The array's bytes reread as T (little-endian targets: ne = le).
        const auto& bytes = *e.args[0];
        auto slot = scratch(bytes.type);
        if (memory(bytes.type)) {
            into(bytes, slot);
        } else {
            fn.store(expression(bytes), slot);
        }
        consume(bytes);
        const auto value = fn.raw_load(it, slot.value(types), 1, false);
        return op == "from_be_bytes" ? swap(value) : value;
    }
    const auto x = expression(*e.args[0]);
    if (op.starts_with("to_") && op.ends_with("_bytes")) {
        auto slot = scratch(t);
        fn.store(op == "to_be_bytes" ? swap(x) : x, slot);
        return fn.raw_load(ir(e.type), slot.value(types), 1, false);
    }
    if (op == "count_ones" || op == "count_zeros") {
        const auto ones = unary("ctpop", x);
        return to_u32(op == "count_ones"
                          ? ones
                          : fn.binary(BinOp::Sub, fn.integer(it, std::to_string(width)), ones));
    }
    if (op == "leading_zeros" || op == "trailing_zeros") {
        return to_u32(zeros(op == "leading_zeros" ? "ctlz" : "cttz", x));
    }
    if (op == "rotate_left" || op == "rotate_right") {
        // fshl / fshr take the count modulo the width (n is u32, the width a power of two).
        auto n = expression(*e.args[1]);
        n = width == 32  ? n
            : width < 32 ? fn.cast(CastOp::Trunc, n, it)
                         : fn.cast(CastOp::Zext, n, it);
        const auto& callee = module.intrinsic(
            {std::string(op == "rotate_left" ? "llvm.fshl." : "llvm.fshr.") + it.text(),
             it,
             {it, it, it},
             {{}, {}, {}},
             {}});
        return *fn.call(callee, {x, x, n});
    }
    if (op == "swap_bytes" || op == "to_be" || op == "from_be") {
        return swap(x);
    }
    if (op == "to_le" || op == "from_le") {
        return x;
    }
    if (op == "reverse_bits") {
        return unary("bitreverse", x);
    }
    if (op == "is_power_of_two") {
        return fn.icmp(Pred::Eq, unary("ctpop", x), fn.integer(it, "1"));
    }
    // next_power_of_two: 1 for x <= 1, else 1 << (width - ctlz(x - 1)); P0001 when that
    // shift is the full width (the power does not fit). The unselected shl may be poison.
    const auto one = fn.integer(it, "1");
    const auto small = fn.icmp(Pred::Ule, x, one);
    const auto lz = zeros("ctlz", fn.binary(BinOp::Sub, x, one));
    const auto zero = fn.integer(it, "0");
    guard(fn.binary(BinOp::And, fn.icmp(Pred::Eq, lz, zero),
                    fn.icmp(Pred::Ne, small, fn.boolean(true))),
          "P0001", e.span);
    const auto shift = fn.binary(BinOp::Sub, fn.integer(it, std::to_string(width)), lz);
    return fn.select(small, one, fn.binary(BinOp::Shl, one, shift));
}
Value Backend::atomic_operation(const Expr& e, const Addr* dest) {
    const std::string_view op = std::string_view(e.text).substr(std::string_view("atomic.").size());
    const std::string_view orders = e.link_name;
    const auto comma = orders.find(',');
    const AtomicOrder order = atomic_order(orders.substr(0, comma));
    if (op == "fence" || op == "compiler_fence") {
        fn.fence(order, op == "compiler_fence");
        return {};
    }
    const auto pointer = expression(*e.args[0]);
    const IrType value_type = ir(e.cast_type);
    // bool (i1 in SSA) is one byte in memory: the atomic works on the i8.
    const bool flag = value_type == types.i1();
    const IrType cell = flag ? types.i8() : value_type;
    const auto align = static_cast<unsigned>(types.alloc_size(cell));
    const auto widen = [&](const Value& v) { return flag ? fn.cast(CastOp::Zext, v, cell) : v; };
    const auto narrow = [&](const Value& v) {
        return flag ? fn.cast(CastOp::Trunc, v, value_type) : v;
    };
    // H4.2c: a `T*?` operand (`null`, `some(p)`) is a memory value: built, then read as its word.
    const auto operand = [&](const Expr& arg) {
        return widen(memory(arg.type) ? fn.load(view(arg)) : expression(arg));
    };
    if (op == "load") {
        return narrow(fn.atomic_load(cell, pointer, align, order));
    }
    if (op == "store") {
        fn.atomic_store(operand(*e.args[1]), pointer, align, order);
        return {};
    }
    if (op.starts_with("compare_exchange")) {
        if (!dest) {
            // `T fails T` is a memory value: only `into` lowers it (expression() refuses).
            throw std::logic_error("internal error: compare_exchange lowered as an SSA value");
        }
        const auto expected = operand(*e.args[1]);
        const auto desired = operand(*e.args[2]);
        const AtomicOrder failure =
            comma == std::string_view::npos ? order : atomic_order(orders.substr(comma + 1));
        const auto pair = fn.cmpxchg(pointer, expected, desired, align, order, failure,
                                     op == "compare_exchange_weak");
        const auto old = narrow(fn.extract(pair, 0));
        const auto success = fn.extract(pair, 1);
        // `T fails T`: tag 0 = ok (the swap happened), 1 = err; both payloads get the old value.
        const auto i32 = types.i32();
        fn.store(fn.select(success, fn.integer(i32, "0"), fn.integer(i32, "1")),
                 fn.field(*dest, 0));
        fn.store(old, fn.field(*dest, 1, 0));
        fn.store(old, fn.field(*dest, 2, 0));
        return {};
    }
    const bool is_signed = e.cast_type->signed_int();
    AtomicRmw rmw = AtomicRmw::Xchg;
    if (op == "fetch_add_wrapping") {
        rmw = AtomicRmw::Add;
    } else if (op == "fetch_sub_wrapping") {
        rmw = AtomicRmw::Sub;
    } else if (op == "fetch_and") {
        rmw = AtomicRmw::And;
    } else if (op == "fetch_or") {
        rmw = AtomicRmw::Or;
    } else if (op == "fetch_xor") {
        rmw = AtomicRmw::Xor;
    } else if (op == "fetch_nand") {
        rmw = AtomicRmw::Nand;
    } else if (op == "fetch_min") {
        rmw = is_signed ? AtomicRmw::Min : AtomicRmw::UMin;
    } else if (op == "fetch_max") {
        rmw = is_signed ? AtomicRmw::Max : AtomicRmw::UMax;
    }
    // bool: and / or / xor / swap keep the byte 0 / 1 (the checker refuses nand and arithmetic).
    return narrow(fn.atomic_rmw(rmw, pointer, operand(*e.args[1]), align, order));
}
Addr Backend::caller_location(const Expr& e) {
    const auto& unit = *program.units[current_unit];
    const auto path =
        remap_path(unit.runtime_path.empty() ? source->path : unit.runtime_path, options.remap);
    const auto& fn_name = e.link_name;
    const auto [line, column] = source->position(e.span.start);
    const auto file_sym = text_global_name(path);
    const auto fn_sym = text_global_name(fn_name);
    const auto i32 = types.i32();
    const auto i64 = types.i64();
    const auto record_type = types.literal({types.ptr(), i64, types.ptr(), i64, i32, i32}, true);
    auto init = Init::record(
        record_type, {Init::address(file_sym), Init::integer(std::to_string(path.size())),
                      Init::address(fn_sym), Init::integer(std::to_string(fn_name.size())),
                      Init::integer(std::to_string(line)), Init::integer(std::to_string(column))});
    // Distinct call sites must keep distinct static record addresses for Caller.id() (VG G4),
    // so emit `private constant` without `unnamed_addr`.
    return module.global("@.caller." + std::to_string(caller_counter++), "private constant",
                         record_type, init);
}
Value Backend::pointer_method(const Expr& e, Value* present) {
    const auto& op = e.text;
    if (op.starts_with("atomic.")) {
        return atomic_operation(e, nullptr);
    }
    if (op.starts_with("int.")) {
        return int_method(e);
    }
    if (op.starts_with("float.")) {
        return float_method(e);
    }
    if (op.starts_with("simd.")) {
        return simd_method(e);
    }
    if (op.starts_with("fast.")) {
        return fast_math(e);
    }
    if (op == "distinct_repr") {
        return expression(*e.args[0]); // H3.1c: D and T share one IR type
    }
    if (op.starts_with("arch.vendor.")) {
        return vendor_call(e);
    }
    if (op == "arch.has_feature") {
        // H7.4 (spec 15 SIMD rule 8): a profile feature folds to true; a detected one reads the
        // lazily filled word (runtime/cpu.c): one atomic load, crux_cpu_detect on first use
        // (bit 63 marks it filled, so a filled word is never 0). No constructor runs.
        const auto& name = e.args[0]->text;
        if (program.build.target_feature(name)) {
            return fn.boolean(true);
        }
        const int bit = program.target ? runtime_feature_bit(*program.target, name) : -1;
        if (bit < 0) {
            return fn.boolean(false);
        }
        const auto i64 = types.i64();
        auto& word_place = constants["crux_cpu_features"]; // declared once per CGU
        if (!word_place) {
            word_place = module.external_global("@crux_cpu_features", i64, false);
        }
        const auto loaded = fn.atomic_load(i64, word_place.value(types), 8, AtomicOrder::Acquire);
        const auto from = fn.current();
        const auto detect = label(), done = label();
        const auto zero = fn.integer(i64, "0");
        fn.br(fn.icmp(Pred::Eq, loaded, zero), detect, done);
        begin(detect);
        const auto filled = *fn.call(module.callee("crux_cpu_detect"), {});
        const auto detected = fn.current();
        jump(done);
        begin(done);
        const auto word = fn.phi(i64, {{loaded, from}, {filled, detected}});
        const auto mask = fn.integer(i64, std::to_string(std::uint64_t{1} << bit));
        return fn.icmp(Pred::Ne, fn.binary(BinOp::And, word, mask), zero);
    }
    if (op == "assert") {
        // L3 (D638): one message global per site (the checker's text in link_name).
        const auto condition = expression(*e.args[0]);
        const auto message = module.global(
            "@.assert." + std::to_string(assert_messages++), "private unnamed_addr constant",
            types.array(e.link_name.size() + 1, types.i8()), Init::bytes(e.link_name));
        auto [ln, col] = source->position(e.span.start);
        const DebugRestore at(*this, e.span.start);
        fn.guard(fn.icmp(Pred::Eq, condition, fn.boolean(false)), message, source_global, ln, col);
        return {};
    }
    if (auto bytes = byte_operation(e)) {
        return *bytes;
    }
    if (op == "drop_in_place") {
        // A raw pointer erases its pointee like a reference: the same referent Addr.
        const auto& pointee = *e.args[0]->type.element;
        const auto target = referent(*e.args[0], pointee);
        aligned(target.value(types), pointee, e.span);
        drop_at(pointee, target);
        return {};
    }
    if (op.starts_with("write") && memory(e.args[1]->type)) {
        // H2.2b slice 2 (D663, A16): an aggregate write. The value is built in scratch first,
        // so a value that reads `*p` sees the old bytes; the old value is never dropped.
        const auto& value = *e.args[1];
        const auto target = referent(*e.args[0], value.type);
        auto staged = scratch(value.type);
        into(value, staged);
        if (op != "write_unaligned") {
            aligned(target.value(types), value.type, e.span);
        }
        if (op == "write") {
            copy(target, staged);
        } else {
            fn.raw_store(fn.load(staged), target.value(types), op == "write_unaligned" ? 1 : 0,
                         op == "write_volatile");
        }
        consume(value);
        return {};
    }
    // L-7 slice 1: std::reflect's descriptor text / FieldKind code of this instance's type.
    if (op == "reflect_descriptor") {
        std::string why;
        const auto text = reflect_descriptor(program, e.cast_type, why);
        if (!text) {
            source->fail("E0102", why, e.span);
        }
        return text_view(*text);
    }
    if (op == "reflect_kind") {
        return fn.integer(ir(e.type), std::to_string(reflect_kind(program, e.cast_type)));
    }
    if (op == "type_name") {
        return text_view(reflect_type_name(e.cast_type));
    }
    if (op == "meta_fn_has_annotation") {
        bool found_ann = false;
        for (const auto& u : program.units) {
            for (const auto& fn_item : u->module.functions) {
                if (fn_item.link_name == e.link_name) {
                    for (const auto& ua : fn_item.user_annotations) {
                        if (ua.resolved_struct == e.cast_type->name.str()) {
                            found_ann = true;
                            break;
                        }
                    }
                    break;
                }
            }
            if (found_ann) {
                break;
            }
        }
        return fn.boolean(found_ann);
    }
    if (op == "type_id" || op == "layout_id") {
        const auto [hi, lo] = op == "layout_id" ? reflect_layout_id(program, e.cast_type)
                                                : reflect_type_id(e.cast_type);
        const auto i64 = types.i64();
        auto val = fn.poison(ir(e.type));
        val = fn.insert(val, fn.integer(i64, std::to_string(hi)), 0);
        val = fn.insert(val, fn.integer(i64, std::to_string(lo)), 1);
        return val;
    }
    if (op == "caller_location") {
        return fn.insert(fn.poison(ir(e.type)), caller_location(e).value(types), 0);
    }
    // H2.3a: a layout query the checker could not fold (`T` a generic parameter, substituted
    // per instance into cast_type).
    if (op == "size_of" || op == "align_of") {
        const auto laid = ir(e.cast_type);
        return fn.integer(ir(e.type), std::to_string(op == "size_of" ? types.alloc_size(laid)
                                                                     : types.alignment(laid)));
    }
    // H2.2c (D573): a view's data pointer, and a view built from (pointer, length); the
    // anchor (D574) is evaluated for its effects only.
    if (op == "as_ptr" || op == "as_mut_ptr") {
        return array_storage(*e.args[0]).first.value(types);
    }
    if (op == "from_raw_parts" || op == "from_raw_parts_mut" || op == "from_raw_parts_split") {
        const size_t first = e.args.size() == 3 ? 1 : 0;
        if (first) {
            expression(*e.args[0]);
        }
        auto data = expression(*e.args[first]);
        auto length = expression(*e.args[first + 1]);
        // H2.4a alignment; H2.4b (A24, D685): a null data pointer and a length past isize::MAX
        // bytes are UB too.
        const auto& element = *e.args[first]->type.element;
        nonzero(data, e.span);
        aligned(data, element, e.span);
        byte_span_checked(length, ir(element), "P0008.slice", e.span);
        auto view = fn.insert(fn.poison(ir(e.type)), data, 0);
        return fn.insert(view, length, 1);
    }
    if (op == "alloc" || op == "free" || op == "realloc") {
        // R5.1b: runtime crux_rt_* (NULL = None). A non-constant align is checked here (P0010,
        // always on: alloc is safe); a constant one was checked by the checker (E0844).
        std::vector<Arg> args;
        args.reserve(e.args.size());
        for (const auto& arg : e.args) {
            args.emplace_back(expression(*arg));
        }
        const size_t align_at = op == "alloc" ? 1 : 2;
        if (!e.args[align_at]->constant) {
            const auto i64 = types.i64();
            const auto align = args[align_at].value;
            const auto low =
                fn.binary(BinOp::And, align, fn.binary(BinOp::Sub, align, fn.integer(i64, "1")));
            const auto zero = fn.integer(i64, "0");
            guard(
                fn.binary(BinOp::Or, fn.icmp(Pred::Eq, align, zero), fn.icmp(Pred::Ne, low, zero)),
                "P0010", e.span);
        }
        // realloc(p, old, align, new) -> crux_rt_reallocate(p, old, align, new): same order.
        // Runtime symbols keep their long names (internal; D823).
        const char* runtime = op == "alloc"  ? "crux_rt_allocate"
                              : op == "free" ? "crux_rt_deallocate"
                                             : "crux_rt_reallocate";
        auto result = fn.call(module.callee(runtime), args);
        if (op == "free") {
            return {};
        }
        if (present) {
            *present = fn.icmp(Pred::Ne, fn.cast(CastOp::PtrToAddr, *result, types.i64()),
                               fn.integer(types.i64(), "0"));
        }
        return *result;
    }
    if (op == "forget") {
        // The operand's owned temporary is never dropped; an aggregate is built in scratch
        // (H2.2b slice 2: `forget(move h)` of a struct is a memory value, never SSA).
        const auto& value = *e.args[0];
        if (memory(value.type)) {
            into(value, scratch(value.type));
        } else {
            expression(value);
        }
        consume(value);
        return {};
    }
    if (op == "black_box") {
        const auto& arg = *e.args[0];
        auto slot = statement_slot(e.type);
        auto value = expression(arg);
        consume(arg);
        fn.store(value, slot);
        fn.black_box_barrier(slot.value(types));
        return fn.load(slot);
    }
    if (op == "meta_variant_is") {
        const auto target = referent(*e.args[0], e.cast_type);
        if (e.cast_type->form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.cast_type->name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                const auto tag = fn.load(target);
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return fn.icmp(Pred::Eq, tag, fn.integer(tag.type, number(var.discriminant_value)));
            }
        }
        const auto tag = fn.load(fn.field(target, 0));
        return fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), std::to_string(e.symbol)));
    }
    auto base = expression(*e.args[0]);
    if (op == "cast" || op == "cast_mut" || op == "cast_const") {
        return base;
    }
    const auto i64 = types.i64();
    // `std::memory` (H2.2a slice 2): `inttoptr` only here; without_provenance is a byte GEP
    // from null (no provenance, no inttoptr).
    if (op == "with_exposed_provenance" || op == "without_provenance") {
        auto made = op == "with_exposed_provenance"
                        ? fn.cast(CastOp::IntToPtr, base, types.ptr())
                        : fn.pointer_offset(fn.null_pointer(), types.i8(), base, false);
        if (present) {
            // Into `T*?` (A14): address 0 = None, no check.
            *present = fn.icmp(Pred::Ne, base, fn.integer(i64, "0"));
        } else {
            nonzero(made, e.span); // H2.4a: a `T*` is never null (D588)
        }
        return made;
    }
    if (op == "copy" || op == "copy_nonoverlapping" || op == "set_bytes") {
        const bool fill = op == "set_bytes";
        auto second = expression(*e.args[1]);
        auto count = expression(*e.args[2]);
        const auto element = ir(fill ? *e.args[0]->type.element : *e.args[1]->type.element);
        auto bytes = fn.binary(BinOp::Mul, count, fn.size_of(element));
        const auto& pointee = fill ? *e.args[0]->type.element : *e.args[1]->type.element;
        aligned(base, pointee, e.span);
        if (!fill) {
            aligned(second, pointee, e.span);
        }
        // H2.6 (D688): before the overlap test
        byte_span_checked(count, element, "P0008.overflow", e.span);
        if (op == "copy_nonoverlapping") {
            disjoint(base, second, bytes, e.span); // H2.4b (A13)
        }
        if (fill) {
            fn.raw_memory("llvm.memset.p0.i64", base, second, bytes);
        } else {
            // memory::copy(src, dst, count): the intrinsic takes (dest, source).
            fn.raw_memory(op == "copy" ? "llvm.memmove.p0.p0.i64" : "llvm.memcpy.p0.p0.i64", second,
                          base, bytes);
        }
        return {};
    }
    if (op.starts_with("read") || op.starts_with("write")) {
        const auto pointee = ir(*e.args[0]->type.element);
        const unsigned align = op.ends_with("_unaligned") ? 1 : 0;
        const bool is_volatile = op.ends_with("_volatile");
        if (!align) {
            aligned(base, *e.args[0]->type.element, e.span); // H2.4a (A1)
        }
        if (op.starts_with("read")) {
            return fn.raw_load(pointee, base, align, is_volatile); // memory reads: construct()
        }
        // H2.2b slice 2 (D663, A16): the old value is overwritten, never dropped (memory
        // values: lowered before `base`, above).
        const auto& value = *e.args[1];
        fn.raw_store(expression(value), base, align, is_volatile);
        consume(value); // the pointee owns a written resource now
        return {};
    }
    if (op == "drop_in_place") {
        return {}; // lowered before `base` (needs the pointer as a referent Addr)
    }
    const auto address_of = [&](const Value& pointer) {
        return fn.cast(CastOp::PtrToAddr, pointer, i64);
    };
    if (op == "addr") {
        return address_of(base);
    }
    if (op == "expose_provenance") {
        return fn.cast(CastOp::PtrToInt, base, i64);
    }
    if (op == "with_addr") {
        // A byte GEP from p (keeps p's provenance), never inbounds: the target may lie outside.
        auto target = expression(*e.args[1]);
        auto delta = fn.binary(BinOp::Sub, target, address_of(base));
        auto result = fn.pointer_offset(base, types.i8(), delta, false);
        if (present) {
            *present = fn.icmp(Pred::Ne, target, fn.integer(i64, "0"));
        }
        return result;
    }
    const auto element = ir(*e.args[0]->type.element);
    if (op == "diff") {
        auto origin = expression(*e.args[1]);
        if (types.alloc_size(element) == 0) {
            return fn.integer(i64, "0"); // D590: ZST pointee, no division by 0
        }
        auto bytes = fn.binary(BinOp::Sub, address_of(base), address_of(origin));
        return fn.binary(BinOp::ExactSDiv, bytes, fn.size_of(element));
    }
    auto count = expression(*e.args[1]);
    if (op == "add" || op == "sub" || op == "offset") {
        offset_checked(base, element, count, op, e.span); // H2.4b (A2); wrapping_* never
    }
    if (op == "sub" || op == "wrapping_sub") {
        count = fn.binary(BinOp::Sub, fn.integer(i64, "0"), count);
    }
    const bool inbounds = !op.starts_with("wrapping_");
    auto result = fn.pointer_offset(base, element, count, inbounds);
    if (present) {
        *present = fn.icmp(Pred::Ne, address_of(result), fn.integer(i64, "0"));
    }
    return result;
}
Value Backend::optional_present(const Addr& optional, const Type& type) {
    if (type.null_niche()) {
        return fn.icmp(Pred::Ne, fn.load(optional), fn.null_pointer());
    }
    return fn.load(fn.field(optional, 0));
}
Addr Backend::optional_payload(const Addr& optional, const Type& type) {
    return type.null_niche() ? optional : fn.field(optional, 1);
}
void Backend::optional_none(const Addr& dest, const Type& type) {
    if (type.null_niche()) {
        fn.store(fn.null_pointer(), dest);
        return;
    }
    fn.store(fn.boolean(false), fn.field(dest, 0));
}
void Backend::optional_pointer(const Addr& dest, const Type& type, const Value& present,
                               const Value& pointer) {
    if (type.null_niche()) {
        // The address-0 result of a maker / wrapping_* may keep provenance: None is plain null.
        fn.store(fn.select(present, pointer, fn.null_pointer()), dest);
        return;
    }
    fn.store(present, fn.field(dest, 0));
    fn.store(pointer, fn.field(dest, 1));
}
Value Backend::subslice(const Expr& e) {
    const auto& base = *e.args[0];
    auto [pointer, length] = array_storage(base);
    const auto start = expression(*e.args[1]);
    const auto end = e.args.size() > 2 ? expression(*e.args[2]) : length; // `xs[a..]`
    const bool whole = e.args.size() == 2 && e.args[1]->constant && *e.args[1]->constant == 0;
    if (!whole) { // `xs[..]` (range `for`) is always in bounds: no guard
        const auto reversed = fn.icmp(Pred::Ugt, start, end);
        const auto beyond = fn.icmp(Pred::Ugt, end, length);
        const auto outside = fn.binary(BinOp::Or, reversed, beyond);
        guard(outside, "P0006", e.span);
    }
    if (e.text == "utf8" && !whole) {
        // L1 slice 4 (D-C267): `s[a..b]` on text; each end below the length must not land on
        // a UTF-8 continuation byte (0b10xxxxxx), else P0006 like an out-of-range bound.
        const auto mid_scalar = [&](const Value& at) {
            auto check = label(), done = label();
            const auto entry = fn.current();
            fn.br(fn.icmp(Pred::Ult, at, length), check, done);
            begin(check);
            const auto byte = fn.load(fn.offset(pointer, at));
            const auto top = fn.binary(BinOp::And, byte, fn.integer(types.i8(), "192"));
            const auto inner = fn.icmp(Pred::Eq, top, fn.integer(types.i8(), "128"));
            const auto checked = fn.current();
            jump(done);
            begin(done);
            return fn.phi(types.i1(), {{fn.boolean(false), entry}, {inner, checked}});
        };
        const auto first = mid_scalar(start);
        const auto last = mid_scalar(end);
        guard(fn.binary(BinOp::Or, first, last), "P0006", e.span);
    }
    const auto count = fn.binary(BinOp::Sub, end, start);
    const auto data = base.type.length == Type::unsized ? fn.offset(pointer, start)
                                                        : fn.element(pointer, start, true);
    const auto empty = fn.poison(ir(e.type));
    const auto view = fn.insert(empty, data.value(types), 0);
    return fn.insert(view, count, 1);
}
// `a ?? b`: the payload is copied on the present edge, the fallback built on the other.
Value Backend::coalesce(const Expr& e, const Addr& dest) {
    auto optional = view(*e.args[0]);
    const auto& optional_type = e.args[0]->type;
    auto present = optional_present(optional, optional_type);
    consume(*e.args[0]);
    auto yes = label(), no = label(), end = label();
    fn.br(present, yes, no);
    begin(yes);
    auto payload = optional_payload(optional, optional_type);
    Value value;
    if (!dest) {
        value = fn.load(payload);
    } else {
        copy(dest, payload);
    }
    auto yes_origin = fn.current();
    jump(end);
    begin(no);
    Value fallback;
    if (!dest) {
        fallback = expression(*e.args[1]);
    } else {
        into(*e.args[1], dest);
    }
    consume(*e.args[1]);
    auto no_origin = fn.current();
    jump(end);
    begin(end);
    if (dest) {
        return {};
    }
    return fn.phi(ir(e.type), {{value, yes_origin}, {fallback, no_origin}});
}
// `try r`: the error edge builds the function's error result before any cleanup runs.
Value Backend::attempt_new(const Expr& e, const Addr& dest) {
    const auto& made = *e.args[0];
    const auto& payload = *made.type.element->element;
    // As `new`: the payload is fully built before allocation (nested `new` allocates first).
    // A register payload that needs cleanup is spilled, so the failure path can drop it.
    Addr built;
    if (memory(payload)) {
        built = view(*made.args[0]);
    } else {
        auto value = expression(*made.args[0]);
        built = scratch(payload);
        fn.store(value, built);
    }
    consume(*made.args[0]);
    const auto held = ir(payload);
    auto allocated =
        *fn.call(module.callee("crux_try_allocate"),
                 {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
                  box_label(payload).value(types)});
    auto failed = fn.icmp(Pred::Eq, fn.cast(CastOp::PtrToAddr, allocated, types.i64()),
                          fn.integer(types.i64(), "0"));
    auto error = label(), success = label();
    fn.br(failed, error, success);
    begin(error);
    if (payload.needs_cleanup()) {
        drop_at(payload, built);
    }
    fn.store(fn.integer(types.i32(), "1"), fn.field(result_slot, 0));
    auto error_slot = fn.field(result_slot, 2, 0);
    if (e.wrap >= 0) {
        // The AllocError becomes `cause` of the wrapping variant (as attempt()).
        fn.store(fn.integer(types.i32(), std::to_string(e.wrap)), fn.field(error_slot, 0));
        into(*made.args[1], fn.field(error_slot, static_cast<size_t>(e.wrap) + 1, 0));
    } else {
        into(*made.args[1], error_slot);
    }
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    auto pointer = allocation(allocated, held);
    copy(pointer, built);
    auto owner = pointer.value(types);
    if (dest) {
        fn.store(owner, dest);
        return {};
    }
    return owner;
}
Value Backend::attempt(const Expr& e, const Addr& dest) {
    if (e.args[0]->kind == Expr::New && e.args[0]->text == "try") {
        return attempt_new(e, dest);
    }
    const auto& from = e.args[0]->type;
    auto result = view(*e.args[0]);
    consume(*e.args[0]);
    auto tag = fn.load(fn.field(result, 0));
    auto failed = fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), "1"));
    auto error = label(), success = label();
    fn.br(failed, error, success);
    begin(error);
    fn.store(fn.integer(types.i32(), "1"), fn.field(result_slot, 0));
    // One emitting call per statement: argument evaluation order differs between hosts (the
    // Microsoft C++ ABI evaluates right to left). This is the order Windows builds emitted.
    auto error_value = fn.field(result, 2, 0);
    auto error_slot = fn.field(result_slot, 2, 0);
    if (e.wrap >= 0) {
        // R4b b3: the error becomes `cause` of the wrapping variant (tag, then payload field 0).
        fn.store(fn.integer(types.i32(), std::to_string(e.wrap)), fn.field(error_slot, 0));
        auto cause = fn.field(error_slot, static_cast<size_t>(e.wrap) + 1, 0);
        transfer(cause, error_value, *from.error);
    } else {
        transfer(error_slot, error_value, *from.error);
    }
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    if (e.type.name == "void") {
        return {};
    }
    auto payload = fn.field(result, 1, 0);
    if (dest) {
        copy(dest, payload);
        return {};
    }
    return fn.load(payload);
}
// Spill slot and drop flags for an owned scrutinee, one set per match expression. The spill slot
// is a pooled statement slot: arms copy bindings out of it, and every drop that reads it (the
// wildcard's whole value, unbound fields) runs on the arm's exits, inside the statement.
const Backend::MatchSlot& Backend::match_slot(const Expr& e, const Enumeration& enumeration) {
    // Each match is lowered once; a second lowering could find its pooled slot handed back.
    if (matches.count(&e) != 0) {
        throw std::logic_error("internal error: match lowered twice");
    }
    auto name = "%match" + std::to_string(matches.size());
    MatchSlot storage{statement_slot(enumeration.type), fn.flag(name + ".live"), {}};
    for (size_t v = 0; v < enumeration.variants.size(); ++v) {
        std::vector<Addr> flags;
        for (size_t f = 0; f < enumeration.variants[v].fields.size(); ++f) {
            // Only a field that needs cleanup gets a flag; the others are never read.
            if (enumeration.variants[v].fields[f].type.needs_cleanup()) {
                flags.push_back(
                    fn.flag(name + ".field" + std::to_string(v) + "." + std::to_string(f)));
            } else {
                flags.emplace_back();
            }
        }
        storage.fields.push_back(std::move(flags));
    }
    return matches.emplace(&e, std::move(storage)).first->second;
}
// Integer / char match (R2.2): literals -> one `switch`, ranges -> `v - low <=u high - low`
// tests on the default edge. The checker rejects overlaps, so test order is free.
// D1107: an `if` expression arm `{ statements.. value }` runs its statements in the arm's
// scope (the caller's scopes.back()), so the value sees their bindings and they drop with the
// arm after the value is taken; a body without a value is a leaving block arm (D1068).
void Backend::arm_statements(const MatchArm& arm) {
    if (!arm.expr) {
        statement(*arm.body);
        return;
    }
    for (const auto& inner : arm.body->statements) {
        if (fn.ended()) {
            break;
        }
        statement(*inner);
    }
}
// D1107: a value arm that calls a `never` fn (a panic) leaves like the `never` call statement.
void Backend::never_arm(const Expr& value) {
    discard(value);
    pending_temporaries.clear();
    fn.unreachable();
    fn.set_ended(true);
}
Value Backend::matching_values(const Expr& e, const Addr& dest) {
    const auto& type = e.args[0]->type;
    auto value = expression(*e.args[0]);
    consume(*e.args[0]);
    const auto width = ir(type);
    auto end = label(), invalid = label();
    std::vector<std::string> arms;
    auto fallback = invalid;
    for (const auto& arm : e.arms) {
        arms.push_back(label());
        if (arm->wildcard) {
            fallback = arms.back();
        }
    }
    const bool guarded =
        std::any_of(e.arms.begin(), e.arms.end(), [](const auto& arm) { return !!arm->guard; });
    auto inside = [&](const MatchArm::ValuePattern& pattern) {
        const Wide low = *pattern.low->constant;
        if (pattern.last() == low) {
            return fn.icmp(Pred::Eq, value, fn.integer(width, number(low)));
        }
        auto offset = fn.binary(BinOp::Sub, value, fn.integer(width, number(low)));
        return fn.icmp(Pred::Ule, offset, fn.integer(width, number(pattern.last() - low)));
    };
    // L8 (D649): with a guard, arms test in source order from `from` (a false guard of arm i
    // re-dispatches from i + 1); guard-free matches keep the one switch + range tests.
    auto ordered = [&](size_t from) {
        for (size_t j = from; j < e.arms.size(); ++j) {
            if (e.arms[j]->wildcard) {
                jump(arms[j]);
                return;
            }
            for (const auto& pattern : e.arms[j]->values) {
                auto next = label();
                fn.br(inside(pattern), arms[j], next);
                begin(next);
            }
        }
        jump(invalid);
    };
    if (guarded) {
        ordered(0);
    } else {
        std::vector<std::pair<Value, std::string>> cases;
        std::vector<std::pair<const MatchArm::ValuePattern*, size_t>> ranges;
        for (size_t i = 0; i < e.arms.size(); ++i) {
            for (const auto& pattern : e.arms[i]->values) {
                if (pattern.last() != *pattern.low->constant) {
                    ranges.emplace_back(&pattern, i);
                } else {
                    cases.emplace_back(fn.integer(width, number(*pattern.low->constant)), arms[i]);
                }
            }
        }
        auto otherwise = ranges.empty() ? fallback : label();
        fn.switch_(value, otherwise, cases);
        for (size_t r = 0; r < ranges.size(); ++r) {
            begin(otherwise);
            const auto& [pattern, arm] = ranges[r];
            otherwise = r + 1 < ranges.size() ? label() : fallback;
            fn.br(inside(*pattern), arms[arm], otherwise);
        }
    }
    std::map<size_t, std::string> retries;
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        ordered(from);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Addr Backend::match_field_path(Addr base, const std::vector<size_t>& path, size_t from) {
    for (size_t i = from; i < path.size(); ++i) {
        if ((path[i] & MatchArm::match_variant_step) != 0 && i + 1 < path.size()) {
            // A nested variant pattern: payload field path[i + 1] of variant v.
            const size_t variant = path[i] & ~MatchArm::match_variant_step;
            base = fn.field(base, variant + 1, path[i + 1]);
            ++i;
        } else {
            base = fn.field(base, path[i]);
        }
    }
    return base;
}
void Backend::test_match_fields(const MatchArm& arm, const Addr& base, bool variant_payload,
                                const std::string& pass_label, const std::string& fail_label) {
    if (arm.field_tests.empty()) {
        jump(pass_label);
        return;
    }
    for (size_t t = 0; t < arm.field_tests.size(); ++t) {
        const auto& ft = arm.field_tests[t];
        const Addr field_addr =
            variant_payload
                ? match_field_path(fn.field(base, arm.variant_index + 1, ft.path[0]), ft.path, 1)
                : match_field_path(base, ft.path, 0);
        const Enumeration* tag_enum = nullptr;
        if (ft.is_tag && ft.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(ft.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                tag_enum = en->second;
            }
        }
        const Value val = fn.load((ft.is_tag && !tag_enum) ? fn.field(field_addr, 0) : field_addr);
        const std::string next_test = t + 1 < arm.field_tests.size() ? label() : pass_label;
        if (ft.is_tag) {
            const std::string tag_str =
                tag_enum ? number(tag_enum->variants.at(ft.tag).discriminant_value)
                         : std::to_string(ft.tag);
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, tag_str));
            fn.br(eq, next_test, fail_label);
        } else if (ft.is_bool) {
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, ft.bool_val ? "1" : "0"));
            fn.br(eq, next_test, fail_label);
        } else {
            const auto width = val.type;
            for (size_t v = 0; v < ft.ranges.size(); ++v) {
                const auto& r = ft.ranges[v];
                Value cond;
                if (r.high == r.low) {
                    cond = fn.icmp(Pred::Eq, val, fn.integer(width, number(r.low)));
                } else {
                    const Value off = fn.binary(BinOp::Sub, val, fn.integer(width, number(r.low)));
                    cond = fn.icmp(Pred::Ule, off, fn.integer(width, number(r.high - r.low)));
                }
                const std::string alt_fail = v + 1 < ft.ranges.size() ? label() : fail_label;
                fn.br(cond, next_test, alt_fail);
                if (v + 1 < ft.ranges.size()) {
                    begin(alt_fail);
                }
            }
        }
        if (t + 1 < arm.field_tests.size()) {
            begin(next_test);
        }
    }
}
Value Backend::matching_struct(const Expr& e, const Addr& dest) {
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    Addr scrutinee;
    if (borrowed) {
        scrutinee = referent(*e.args[0], type);
    } else {
        scrutinee = statement_slot(type);
        into(*e.args[0], scrutinee);
        consume(*e.args[0]);
    }
    auto end = label(), invalid = label();
    // Nested struct matches need distinct drop flags. Only enum matches allocate a MatchSlot.
    const std::string match_id = "%sm." + end;
    std::vector<std::string> arms(e.arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    jump(e.arms.empty() ? invalid : arms[0]);
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::map<size_t, std::string> retries;
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.field_tests.empty()) {
            auto [retry, fresh] = retries.try_emplace(arm_index + 1);
            if (fresh) {
                retry->second = label();
            }
            const auto pass = label();
            test_match_fields(arm, scrutinee, false, pass, retry->second);
            begin(pass);
        }
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        for (size_t i = 0; i < arm.symbols.size(); ++i) {
            if (arm.symbols[i] >= 0) {
                statement_local(arm.symbols[i], arm.types[i]);
                if (debug() && i < arm.bindings.size()) {
                    debug_variable(arm.bindings[i], arm.span.start, arm.types[i],
                                   locals.at(arm.symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.wildcard) {
            if (!borrowed && type.needs_cleanup()) {
                auto wf = fn.flag(match_id + ".w" + std::to_string(arm_index));
                fn.store(fn.boolean(true), wf);
                scopes.back().push_back(ResourceSlot{scrutinee, wf, type});
            }
        } else {
            for (size_t i = 0; i < arm.symbols.size(); ++i) {
                const int symbol = arm.symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const Addr ptr = match_field_path(scrutinee, arm.field_paths[i]);
                if (borrowed) {
                    fn.store(ptr.value(types), place(symbol));
                } else {
                    transfer(place(symbol), ptr, arm.types[i]);
                    if (arm.types[i].needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.drop_paths.size(); ++d) {
                    const auto& [dpath, dty] = arm.drop_paths[d];
                    if (!dty.needs_cleanup()) {
                        continue; // generic path; this instance's type needs no drop
                    }
                    auto df = fn.flag(match_id + ".d" + std::to_string(arm_index) + "." +
                                      std::to_string(d));
                    fn.store(fn.boolean(true), df);
                    const Addr ptr = match_field_path(scrutinee, dpath);
                    scopes.back().push_back(ResourceSlot{ptr, df, dty});
                }
            }
        }
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        jump(from < arms.size() ? arms[from] : invalid);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Value Backend::match_expression(const Expr& e, const Addr& dest) {
    const auto result = matching(e, dest);
    if (e.statement_match || !e.terminates) {
        return result;
    }
    if (!fn.ended()) {
        throw std::logic_error("internal error: terminating match expression fell through");
    }
    // All arms left. Lower the rest of the enclosing expression in a block
    // with no incoming edges. Only this dead path sees the placeholder value.
    // Other paths (e.g. a short-circuit edge) can still reach their own join.
    begin(label());
    if (!dest && e.type.name != "void") {
        return fn.poison(ir(e.type));
    }
    return {};
}
Value Backend::matching(const Expr& e, const Addr& dest) {
    // D1107: an `if` expression is a value match on its bool condition.
    if (e.args[0]->type.integer() || e.args[0]->type.character() ||
        e.args[0]->type == Type{"bool"}) {
        return matching_values(e, dest);
    }
    if (!e.arms.empty() && std::any_of(e.arms.begin(), e.arms.end(),
                                       [](const auto& a) { return a->is_struct_pattern; })) {
        return matching_struct(e, dest);
    }
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    const auto& enumeration = *program.enumerations->at(type.name);
    const auto* storage = borrowed ? nullptr : &match_slot(e, enumeration);
    // An owned scrutinee is snapshotted into its match slot; bindings copy out of that slot.
    Addr scrutinee;
    if (borrowed) {
        // A reference erases its referent's type in the IR.
        scrutinee = referent(*e.args[0], enumeration.type);
    } else {
        scrutinee = storage->pointer;
        into(*e.args[0], scrutinee);
        consume(*e.args[0]);
    }
    const bool backed = enumeration.has_backing_int();
    auto tag = backed ? fn.load(scrutinee) : fn.load(fn.field(scrutinee, 0));
    auto end = label(), invalid = label();
    std::vector<std::string> arms(e.arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    // Each variant goes to the first arm from `from` on that names it or catches all; the guard
    // of arm i failing re-dispatches from i + 1 (L8, D649). Without guards = one switch.
    auto dispatch = [&](size_t from) {
        auto otherwise = invalid;
        size_t wild = e.arms.size();
        for (size_t j = from; j < e.arms.size(); ++j) {
            if (e.arms[j]->wildcard) {
                otherwise = arms[j];
                wild = j;
                break;
            }
        }
        std::vector<std::pair<Value, std::string>> cases;
        std::set<size_t> seen;
        const auto tag_ir = tag.type;
        for (size_t j = from; j < wild; ++j) {
            if (seen.insert(e.arms[j]->variant_index).second) {
                auto variant =
                    backed
                        ? number(
                              enumeration.variants.at(e.arms[j]->variant_index).discriminant_value)
                        : std::to_string(e.arms[j]->variant_index);
                cases.emplace_back(fn.integer(tag_ir, variant), arms[j]);
            }
        }
        fn.switch_(tag, otherwise, cases);
    };
    dispatch(0);
    std::map<size_t, std::string> retries;
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.field_tests.empty()) {
            auto [retry, fresh] = retries.try_emplace(arm_index + 1);
            if (fresh) {
                retry->second = label();
            }
            const auto pass = label();
            test_match_fields(arm, scrutinee, true, pass, retry->second);
            begin(pass);
        }
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        for (size_t i = 0; i < arm.symbols.size(); ++i) {
            if (arm.symbols[i] >= 0) {
                statement_local(arm.symbols[i], arm.types[i]);
                if (debug() && i < arm.bindings.size()) {
                    debug_variable(arm.bindings[i], arm.span.start, arm.types[i],
                                   locals.at(arm.symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.wildcard) {
            if (!borrowed && enumeration.type.needs_cleanup()) {
                fn.store(fn.boolean(true), storage->flag);
                scopes.back().push_back(
                    ResourceSlot{storage->pointer, storage->flag, enumeration.type});
            }
        } else if (!arm.payload_patterns.empty()) {
            for (size_t i = 0; i < arm.symbols.size(); ++i) {
                const int symbol = arm.symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const auto& p = arm.field_paths[i];
                const Addr pointer =
                    match_field_path(fn.field(scrutinee, arm.variant_index + 1, p[0]), p, 1);
                if (borrowed) {
                    fn.store(pointer.value(types), place(symbol));
                } else {
                    transfer(place(symbol), pointer, arm.types[i]);
                    if (arm.types[i].needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.drop_paths.size(); ++d) {
                    const auto& [dpath, dty] = arm.drop_paths[d];
                    if (!dty.needs_cleanup()) {
                        continue; // generic path; this instance's type needs no drop
                    }
                    auto df = fn.flag("%md" + std::to_string(arm_index) + "." + std::to_string(d));
                    fn.store(fn.boolean(true), df);
                    const Addr ptr = match_field_path(
                        fn.field(storage->pointer, arm.variant_index + 1, dpath[0]), dpath, 1);
                    scopes.back().push_back(ResourceSlot{ptr, df, dty});
                }
            }
        } else {
            const auto& fields = enumeration.variants[arm.variant_index].fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                auto found = std::find(arm.field_indices.begin(), arm.field_indices.end(), i);
                auto binding = static_cast<size_t>(found - arm.field_indices.begin());
                if (found != arm.field_indices.end() && arm.symbols[binding] >= 0) {
                    auto pointer = fn.field(scrutinee, arm.variant_index + 1, i);
                    auto symbol = arm.symbols[binding];
                    if (borrowed) {
                        fn.store(pointer.value(types), place(symbol));
                    } else {
                        transfer(place(symbol), pointer, arm.types[binding]);
                    }
                    if (!borrowed && fields[i].type.needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, fields[i].type));
                    }
                } else if (!borrowed && fields[i].type.needs_cleanup()) {
                    auto pointer = fn.field(storage->pointer, arm.variant_index + 1, i);
                    const auto& flag = storage->fields[arm.variant_index][i];
                    fn.store(fn.boolean(true), flag);
                    scopes.back().push_back(ResourceSlot{pointer, flag, fields[i].type});
                }
            }
        }
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        // A guard may have run code that changed the scrutinee: dispatch on the tag it holds now.
        tag = backed ? fn.load(scrutinee) : fn.load(fn.field(scrutinee, 0));
        dispatch(from);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
// L8 (D649): the arm's bindings are set up; a false guard un-owns them (their flags drop to
// false, the scrutinee slot still holds the bits: the guard cannot move, E0313) and
// re-dispatches from the next arm.
void Backend::match_guard(const MatchArm& arm, size_t arm_index,
                          const std::vector<ResourceSlot>& outer_temporaries,
                          std::map<size_t, std::string>& retries) {
    auto passed = expression(*arm.guard);
    while (pending_temporaries.size() > outer_temporaries.size()) {
        guarded_drop(pending_temporaries.back());
        pending_temporaries.pop_back();
    }
    auto pass = label(), reject = label();
    fn.br(passed, pass, reject);
    begin(reject);
    for (const auto& action : scopes.back()) {
        if (!action.deferred) {
            fn.store(fn.boolean(false), action.resource.flag);
        }
    }
    auto [retry, fresh] = retries.try_emplace(arm_index + 1);
    if (fresh) {
        retry->second = label();
    }
    jump(retry->second);
    begin(pass);
}
} // namespace crux::lowering
