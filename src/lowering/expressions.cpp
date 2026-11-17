#include "lowering/backend.hpp"

#include <cmath>
#include <limits>

namespace coval::lowering {
std::string Backend::address(const Expr& e) {
    switch (e.kind) {
    case Expr::Name:
        return e.link_name.empty() ? place(e.symbol).ptr : '@' + e.link_name;
    case Expr::Dereference:
        return expression(*e.args[0]);
    case Expr::Member: {
        auto base = address(*e.args[0]);
        return instruction("getelementptr " + ty(e.args[0]->type) + ", ptr " + base +
                           ", i32 0, i32 " + std::to_string(e.field_indices[0]));
    }
    case Expr::Index: {
        auto [pointer, length] = array_storage(*e.args[0]);
        auto index = expression(*e.args[1]);
        auto outside = instruction("icmp uge i64 " + index + ", " + length);
        guard(outside, "P0006", e.span);
        if (e.args[0]->type.length == Type::unsized) {
            return instruction("getelementptr inbounds " + ty(e.type) + ", ptr " + pointer +
                               ", i64 " + index);
        }
        return instruction("getelementptr inbounds " + ty(e.args[0]->type) + ", ptr " + pointer +
                           ", i64 0, i64 " + index);
    }
    case Expr::Temporary: {
        // A checker temporary (rvalue receiver, array base, owner dereference) lives until its
        // statement ends, where pending temporaries are dropped: a statement slot when in memory.
        statement_local(e.symbol, e.type);
        if (memory(e.type)) {
            into(*e.args[0], place(e.symbol).ptr);
        } else {
            auto value = expression(*e.args[0]);
            line("store " + ty(e.type) + " " + value + ", ptr " + place(e.symbol).ptr);
        }
        consume(*e.args[0]);
        if (e.type.needs_cleanup()) {
            line("store i1 true, ptr " + live(e.symbol));
            pending_temporaries.push_back(local_resource(e.symbol, e.type));
        }
        return place(e.symbol).ptr;
    }
    default:
        throw std::logic_error("internal error: non-place address requested");
    }
}
// Base pointer and element count of an array place or of a slice's referent.
std::pair<std::string, std::string> Backend::array_storage(const Expr& base) {
    if (base.type.length == Type::unsized) {
        if (base.kind != Expr::Dereference) {
            throw std::logic_error("internal error: unsized array without a slice view");
        }
        auto view = expression(*base.args[0]);
        return {instruction("extractvalue { ptr, i64 } " + view + ", 0"),
                instruction("extractvalue { ptr, i64 } " + view + ", 1")};
    }
    return {address(base), std::to_string(base.type.length)};
}
std::string Backend::cast(const std::string& value, const Type& from, const Type& to, Span span) {
    if (from == to) {
        return value;
    }
    const Value v{ir(from), value};
    const auto target = ir(to);
    auto bits = [&](IrType type, double x) { return fn.constant(type, floating_bits(x)); };
    if (from.integer() && to.floating()) {
        return fn.cast(from.signed_int() ? CastOp::SIToFP : CastOp::UIToFP, v, target).text;
    }
    if (from.floating() && to.integer()) {
        auto low = fn.fcmp(FPred::Olt, v, bits(v.type, static_cast<double>(minimum(to))));
        int precision = from.name == "f32" ? 24 : 53,
            value_bits = to.bits() - (to.signed_int() ? 1 : 0);
        bool exclusive = value_bits > precision;
        double upper = exclusive ? std::ldexp(1.0, value_bits) : static_cast<double>(maximum(to));
        auto high = fn.fcmp(exclusive ? FPred::Oge : FPred::Ogt, v, bits(v.type, upper));
        auto nan = fn.fcmp(FPred::Uno, v, v);
        auto range = fn.binary(BinOp::Or, low, high);
        auto invalid = fn.binary(BinOp::Or, nan, range);
        guard(invalid.text, "P0004", span);
        return fn.cast(to.signed_int() ? CastOp::FPToSI : CastOp::FPToUI, v, target).text;
    }
    if (from.floating() && to.floating()) {
        if (to.name == "f32") {
            auto lower = fn.fcmp(FPred::Olt, v, bits(v.type, -std::numeric_limits<float>::max()));
            auto upper = fn.fcmp(FPred::Ogt, v, bits(v.type, std::numeric_limits<float>::max()));
            auto beyond = fn.binary(BinOp::Or, lower, upper);
            auto pos_inf =
                fn.fcmp(FPred::Oeq, v, bits(v.type, std::numeric_limits<double>::infinity()));
            auto neg_inf =
                fn.fcmp(FPred::Oeq, v, bits(v.type, -std::numeric_limits<double>::infinity()));
            auto infinite = fn.binary(BinOp::Or, pos_inf, neg_inf);
            auto finite = fn.binary(BinOp::Xor, infinite, fn.boolean(true));
            auto invalid = fn.binary(BinOp::And, beyond, finite);
            guard(invalid.text, "P0004", span);
        }
        return fn.cast(from.bits() > to.bits() ? CastOp::FPTrunc : CastOp::FPExt, v, target).text;
    }
    // Compare in i128 before truncation or sign change, so checks cannot themselves overflow.
    if (minimum(to) > minimum(from) || maximum(to) < maximum(from)) {
        auto i128 = types.integer(128);
        auto wide = fn.cast(from.signed_int() ? CastOp::Sext : CastOp::Zext, v, i128);
        auto low = fn.icmp(Pred::Slt, wide, fn.integer(i128, number(minimum(to))));
        auto high = fn.icmp(Pred::Sgt, wide, fn.integer(i128, number(maximum(to))));
        auto invalid = fn.binary(BinOp::Or, low, high);
        guard(invalid.text, "P0004", span);
    }
    if (from.bits() == to.bits()) {
        return value;
    }
    return fn
        .cast(from.bits() > to.bits() ? CastOp::Trunc
              : from.signed_int()     ? CastOp::Sext
                                      : CastOp::Zext,
              v, target)
        .text;
}
std::string Backend::arithmetic(const Expr& e, const std::string& a, const std::string& b) {
    const auto& t = e.args[0]->type;
    const Value x{ir(t), a};
    const auto& op = e.text;
    if (t.floating()) {
        const Value y{x.type, b};
        if (op == "+" || op == "-" || op == "*" || op == "/") {
            return fn
                .binary(op == "+"   ? BinOp::FAdd
                        : op == "-" ? BinOp::FSub
                        : op == "*" ? BinOp::FMul
                                    : BinOp::FDiv,
                        x, y)
                .text;
        }
        auto predicate = op == "=="   ? FPred::Oeq
                         : op == "!=" ? FPred::Une
                         : op == "<"  ? FPred::Olt
                         : op == "<=" ? FPred::Ole
                         : op == ">"  ? FPred::Ogt
                                      : FPred::Oge;
        return fn.fcmp(predicate, x, y).text;
    }
    const bool is_signed = t.signed_int();
    if (op == "+" || op == "-" || op == "*") {
        auto kind = op == "+"   ? (is_signed ? Overflow::SAdd : Overflow::UAdd)
                    : op == "-" ? (is_signed ? Overflow::SSub : Overflow::USub)
                                : (is_signed ? Overflow::SMul : Overflow::UMul);
        auto pair = fn.overflow(kind, x, {x.type, b});
        auto value = fn.extract(pair, 0);
        auto overflow = fn.extract(pair, 1);
        guard(overflow.text, "P0001", e.span);
        return value.text;
    }
    if (op == "/" || op == "%") {
        const Value y{x.type, b};
        auto zero = fn.icmp(Pred::Eq, y, fn.integer(x.type, "0"));
        guard(zero.text, "P0002", e.span);
        if (is_signed) {
            auto low = fn.icmp(Pred::Eq, x, fn.integer(x.type, number(minimum(t))));
            auto neg = fn.icmp(Pred::Eq, y, fn.integer(x.type, "-1"));
            auto invalid = fn.binary(BinOp::And, low, neg);
            guard(invalid.text, "P0001", e.span);
        }
        auto kind = op == "/" ? (is_signed ? BinOp::SDiv : BinOp::UDiv)
                              : (is_signed ? BinOp::SRem : BinOp::URem);
        return fn.binary(kind, x, y).text;
    }
    if (op == "<<" || op == ">>") {
        const auto& count = e.args[1]->type;
        auto i128 = types.integer(128);
        auto wide = fn.cast(count.signed_int() ? CastOp::Sext : CastOp::Zext, {ir(count), b}, i128);
        // Unsigned compare rejects negative sign-extended counts as well.
        auto invalid = fn.icmp(Pred::Uge, wide, fn.integer(i128, std::to_string(t.bits())));
        guard(invalid.text, "P0003", e.span);
        auto narrowed = fn.cast(CastOp::Trunc, wide, x.type);
        auto kind = op == "<<" ? BinOp::Shl : is_signed ? BinOp::AShr : BinOp::LShr;
        return fn.binary(kind, x, narrowed).text;
    }
    const Value y{x.type, b};
    if (op == "&" || op == "|" || op == "^") {
        return fn.binary(op == "&" ? BinOp::And : op == "|" ? BinOp::Or : BinOp::Xor, x, y).text;
    }
    auto pred = op == "=="   ? Pred::Eq
                : op == "!=" ? Pred::Ne
                : op == "<"  ? (is_signed ? Pred::Slt : Pred::Ult)
                : op == "<=" ? (is_signed ? Pred::Sle : Pred::Ule)
                : op == ">"  ? (is_signed ? Pred::Sgt : Pred::Ugt)
                             : (is_signed ? Pred::Sge : Pred::Uge);
    return fn.icmp(pred, x, y).text;
}
bool Backend::memory(const Type& type) const {
    if (type.form == Type::Array) {
        return type.length != Type::unsized;
    }
    if (type.form == Type::Optional || type.form == Type::Result) {
        return true;
    }
    return type.form == Type::Named && (program.structures->count(type.name) != 0 ||
                                        program.enumerations->count(type.name) != 0);
}
// A pointer to `e`'s value, readable until other user code runs. Places are not copied.
std::string Backend::view(const Expr& e) {
    if (e.is_place) {
        return address(e);
    }
    if (e.type.needs_cleanup()) {
        // The owned temporary stays authoritative until a consumer clears its flag.
        const auto& resource = owned_temporary(e);
        construct(e, resource.pointer.ptr);
        fn.store(fn.boolean(true), resource.flag);
        pending_temporaries.push_back(resource);
        return resource.pointer.ptr;
    }
    if (e.kind == Expr::Member) {
        return field(e);
    }
    auto dest = scratch(e.type);
    construct(e, dest);
    return dest;
}
// The field of an rvalue struct, read in place from its materialised base.
std::string Backend::field(const Expr& e) {
    auto base = view(*e.args[0]);
    return instruction("getelementptr " + ty(e.args[0]->type) + ", ptr " + base + ", i32 0, i32 " +
                       std::to_string(e.field_indices[0]));
}
// Writes `e`'s value into `dest`, which nothing else can reach until the consumer marks it live.
void Backend::into(const Expr& e, const std::string& dest) {
    if (!memory(e.type)) {
        line("store " + ty(e.type) + " " + expression(e) + ", ptr " + dest);
    } else if (e.is_place || e.type.needs_cleanup()) {
        copy(dest, view(e), e.type);
    } else {
        construct(e, dest);
    }
}
// LLVM constant text for a literal built only from compile-time scalars.
std::optional<std::string> Backend::constant_text(const Expr& e) {
    if (e.constant) {
        return number(*e.constant);
    }
    if (e.floating_constant) {
        return floating_bits(*e.floating_constant);
    }
    if (e.kind != Expr::ArrayLiteral) {
        return std::nullopt;
    }
    if (e.args.empty()) {
        return "zeroinitializer";
    }
    const auto element_type = ty(*e.type.element);
    // +0.0 is all-zero bits; -0.0 (0x8000...) is not and keeps its global.
    static const auto positive_zero = floating_bits(0.0);
    std::string aggregate = "[";
    bool all_zero = true;
    for (size_t i = 0; i < e.args.size(); ++i) {
        auto element = constant_text(*e.args[i]);
        if (!element) {
            return std::nullopt;
        }
        const bool zero =
            *element == "0" || *element == "zeroinitializer" || *element == positive_zero;
        all_zero = all_zero && zero;
        aggregate.append(i ? ", " : "").append(element_type).append(" ").append(*element);
    }
    // An all-zero literal is a memset, not a global as large as the value.
    return all_zero ? "zeroinitializer" : aggregate + "]";
}
// Builds the memory-typed rvalue `e` in the fresh slot `dest`.
void Backend::construct(const Expr& e, const std::string& dest) {
    switch (e.kind) {
    case Expr::Initializer:
        if (e.args.empty()) {
            zero(dest, e.type);
            return;
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], instruction("getelementptr " + ty(e.type) + ", ptr " + dest +
                                         ", i32 0, i32 " + std::to_string(e.field_indices[i])));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    case Expr::ArrayLiteral: {
        if (e.args.empty()) {
            zero(dest, e.type);
            return;
        }
        // A constant literal is one shared global copied in: no per-element stores.
        if (auto constant = constant_text(e)) {
            if (*constant == "zeroinitializer") {
                zero(dest, e.type);
                return;
            }
            auto text = ty(e.type) + ' ' + *constant;
            auto [found, added] = array_constants.try_emplace(
                text, "@.array." + std::to_string(array_constants.size()));
            if (added) {
                globals << found->second << " = private unnamed_addr constant " << text << '\n';
            }
            copy(dest, found->second, e.type);
            return;
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], instruction("getelementptr inbounds " + ty(e.type) + ", ptr " + dest +
                                         ", i64 0, i64 " + std::to_string(i)));
        }
        return;
    }
    case Expr::Move:
        into(*e.args[0], dest);
        if (e.type.needs_cleanup()) {
            line("store i1 false, ptr " + live(e.args[0]->symbol));
        }
        return;
    case Expr::Member:
        copy(dest, e.is_place ? address(e) : field(e), e.type);
        return;
    case Expr::Variant:
        // Inactive payload bytes stay uninitialised: drops and matches switch on the tag first.
        line("store i32 " + std::to_string(e.symbol) + ", ptr " + member(e.type, dest, 0));
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i],
                 member(e.type, dest, static_cast<size_t>(e.symbol) + 1, e.field_indices[i]));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    case Expr::Present:
        line("store i1 true, ptr " + member(e.type, dest, 0));
        into(*e.args[0], member(e.type, dest, 1));
        consume(*e.args[0]);
        return;
    case Expr::Null:
        line("store i1 false, ptr " + member(e.type, dest, 0));
        return;
    case Expr::Match:
        matching(e, dest);
        return;
    case Expr::Try:
        attempt(e, dest);
        return;
    case Expr::Binary:
        coalesce(e, dest);
        return;
    case Expr::Call: {
        // An Indirect result is built by the callee straight into `dest` (sret).
        auto value = call_value(e, dest);
        if (passing(e.type) == Passing::Direct) {
            line("store " + ty(e.type) + " " + value + ", ptr " + dest);
        }
        return;
    }
    default:
        throw std::logic_error("internal error: memory value without a constructor");
    }
}
std::string Backend::expression(const Expr& e) {
    if (memory(e.type)) {
        throw std::logic_error("internal error: memory value lowered as an SSA value");
    }
    // Claim the owned slot before the operands so slot numbering stays pre-order.
    const bool owned = e.kind != Expr::Temporary && e.type.needs_cleanup() && !e.is_place;
    const ResourceSlot* resource = owned ? &owned_temporary(e) : nullptr;
    // A scalar result never points into scratch (borrows reach places or Temporary slots), so
    // the copies built for it, such as `make().tag`'s struct, are dead once it is computed.
    const auto mark = taken_scratch.size();
    auto value = expression_value(e);
    release_scratch(mark);
    if (resource) {
        fn.store({ir(e.type), value}, resource->pointer);
        fn.store(fn.boolean(true), resource->flag);
        pending_temporaries.push_back(*resource);
    }
    return value;
}
std::string Backend::expression_value(const Expr& e) {
    if (e.constant) {
        return number(*e.constant);
    }
    if (e.floating_constant) {
        return floating_bits(*e.floating_constant);
    }
    switch (e.kind) {
    case Expr::Try:
        return attempt(e);
    case Expr::Match:
        return matching(e);
    case Expr::New: {
        // The payload is fully built before allocation, so nested `new` allocates first.
        const auto& payload = *e.type.element;
        const bool in_memory = memory(payload);
        auto value = in_memory ? view(*e.args[0]) : expression(*e.args[0]);
        auto [ln, col] = source->position(e.span.start);
        auto pointer = instruction("call ptr @coval_allocate(i64 " + size_of(payload) + ", ptr " +
                                   type_label(payload) + ", ptr " + source_global.ptr + ", i32 " +
                                   std::to_string(ln) + ", i32 " + std::to_string(col) + ")");
        if (in_memory) {
            copy(pointer, value, payload);
        } else {
            line("store " + ty(payload) + " " + value + ", ptr " + pointer);
        }
        consume(*e.args[0]);
        return pointer;
    }
    case Expr::Borrow:
        if (e.type.slice()) {
            auto [pointer, length] = array_storage(*e.args[0]);
            auto view = instruction("insertvalue { ptr, i64 } poison, ptr " + pointer + ", 0");
            return instruction("insertvalue { ptr, i64 } " + view + ", i64 " + length + ", 1");
        }
        return address(*e.args[0]);
    case Expr::Index:
        return instruction("load " + ty(e.type) + ", ptr " + address(e));
    case Expr::Length:
        return array_storage(*e.args[0]).second;
    case Expr::Initializer:
    case Expr::ArrayLiteral:
    case Expr::Variant:
    case Expr::Present:
    case Expr::Null:
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Dereference:
        return instruction("load " + ty(e.type) + ", ptr " + address(e));
    case Expr::Move: {
        auto value = expression(*e.args[0]);
        if (e.type.needs_cleanup()) {
            fn.store(fn.boolean(false), locals.at(e.args[0]->symbol).live);
        }
        return value;
    }
    case Expr::Temporary:
        return instruction("load " + ty(e.type) + ", ptr " + address(e));
    case Expr::OptionalTest: {
        auto optional = bridge(view(*e.args[0]), e.args[0]->type);
        auto present = fn.load(fn.field(optional, 0));
        return e.text == "!=" ? present.text
                              : fn.binary(BinOp::Xor, present, fn.boolean(true)).text;
    }
    case Expr::Name:
        return instruction("load " + ty(e.type) + ", ptr " + address(e));
    case Expr::Member:
        return instruction("load " + ty(e.type) + ", ptr " + (e.is_place ? address(e) : field(e)));
    case Expr::Call:
        return call_value(e, {});
    case Expr::Cast:
        return cast(expression(*e.args[0]), e.args[0]->type, e.type, e.span);
    case Expr::Unary: {
        auto a = expression(*e.args[0]);
        if (e.text == "+") {
            return a;
        }
        const Value operand{ir(e.type), a};
        if (e.text == "!") {
            return fn.binary(BinOp::Xor, operand, fn.boolean(true)).text;
        }
        if (e.text == "~") {
            return fn.binary(BinOp::Xor, operand, fn.integer(operand.type, "-1")).text;
        }
        if (e.type.floating()) {
            return fn.fneg(operand).text;
        }
        Expr subtract;
        subtract.text = "-";
        subtract.span = e.span;
        auto dummy = std::make_unique<Expr>();
        dummy->type = e.type;
        subtract.args.push_back(std::move(dummy));
        return arithmetic(subtract, "0", a);
    }
    case Expr::Binary: {
        if (e.text == "??") {
            return coalesce(e);
        }
        auto a = expression(*e.args[0]);
        if (e.text == "&&" || e.text == "||") {
            auto origin = fn.current(), rhs = label(), end = label();
            bool conjunction = e.text == "&&";
            fn.br({types.i1(), a}, conjunction ? rhs : end, conjunction ? end : rhs);
            begin(rhs);
            auto b = expression(*e.args[1]);
            auto right_origin = fn.current();
            jump(end);
            begin(end);
            return fn
                .phi(types.i1(),
                     {{fn.boolean(!conjunction), origin}, {{types.i1(), b}, right_origin}})
                .text;
        }
        auto b = expression(*e.args[1]);
        return arithmetic(e, a, b);
    }
    default:
        throw std::runtime_error("internal error: unchecked literal reached LLVM lowering");
    }
}
// `a ?? b`: the payload is copied on the present edge, the fallback built on the other.
std::string Backend::coalesce(const Expr& e, const std::string& dest) {
    const auto& optional_type = e.args[0]->type;
    auto optional = view(*e.args[0]);
    auto present = instruction("load i1, ptr " + member(optional_type, optional, 0));
    consume(*e.args[0]);
    auto yes = label(), no = label(), end = label();
    line("br i1 " + present + ", label %" + yes + ", label %" + no);
    begin(yes);
    auto payload = member(optional_type, optional, 1);
    if (dest.empty()) {
        payload = instruction("load " + ty(e.type) + ", ptr " + payload);
    } else {
        copy(dest, payload, e.type);
    }
    auto yes_origin = fn.current();
    jump(end);
    begin(no);
    std::string fallback;
    if (dest.empty()) {
        fallback = expression(*e.args[1]);
    } else {
        into(*e.args[1], dest);
    }
    consume(*e.args[1]);
    auto no_origin = fn.current();
    jump(end);
    begin(end);
    if (!dest.empty()) {
        return {};
    }
    return instruction("phi " + ty(e.type) + " [ " + payload + ", %" + yes_origin + " ], [ " +
                       fallback + ", %" + no_origin + " ]");
}
// `try r`: the error edge builds the function's error result before any cleanup runs.
std::string Backend::attempt(const Expr& e, const std::string& dest) {
    const auto& from = e.args[0]->type;
    auto result = view(*e.args[0]);
    consume(*e.args[0]);
    auto tag = instruction("load i32, ptr " + member(from, result, 0));
    auto failed = instruction("icmp eq i32 " + tag + ", 1");
    auto error = label(), success = label();
    line("br i1 " + failed + ", label %" + error + ", label %" + success);
    begin(error);
    line("store i32 1, ptr " + member(current_result, result_slot, 0));
    // One emitting call per statement: argument evaluation order differs between hosts (the
    // Microsoft C++ ABI evaluates right to left). This is the order Windows builds emitted.
    auto error_value = member(from, result, 2, 0);
    auto error_slot = member(current_result, result_slot, 2, 0);
    transfer(error_slot, error_value, *from.error);
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    if (e.type.name == "void") {
        return {};
    }
    auto payload = member(from, result, 1, 0);
    if (!dest.empty()) {
        copy(dest, payload, e.type);
        return {};
    }
    return instruction("load " + ty(e.type) + ", ptr " + payload);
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
std::string Backend::matching(const Expr& e, const std::string& dest) {
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    const auto& enumeration = *program.enumerations->at(type.name);
    const auto* storage = borrowed ? nullptr : &match_slot(e, enumeration);
    // An owned scrutinee is snapshotted into its match slot; bindings copy out of that slot.
    std::string scrutinee;
    if (borrowed) {
        scrutinee = expression(*e.args[0]);
    } else {
        scrutinee = storage->pointer.ptr;
        into(*e.args[0], scrutinee);
        consume(*e.args[0]);
    }
    auto tag = instruction("load i32, ptr " + member(enumeration.type, scrutinee, 0));
    auto end = label(), invalid = label();
    std::vector<std::string> arms;
    auto fallback = invalid;
    for (const auto& arm : e.arms) {
        arms.push_back(label());
        if (arm->wildcard) {
            fallback = arms.back();
        }
    }
    std::string dispatch = "switch i32 " + tag + ", label %" + fallback + " [";
    for (size_t i = 0; i < e.arms.size(); ++i) {
        if (!e.arms[i]->wildcard) {
            dispatch += " i32 " + std::to_string(e.arms[i]->variant_index) + ", label %" + arms[i];
        }
    }
    dispatch += " ]";
    line(dispatch);
    begin(invalid);
    line("unreachable");
    auto outer_temporaries = pending_temporaries;
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<std::string, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        for (size_t i = 0; i < arm.symbols.size(); ++i) {
            if (arm.symbols[i] >= 0) {
                statement_local(arm.symbols[i], arm.types[i]);
            }
        }
        if (arm.wildcard) {
            if (!borrowed && enumeration.type.needs_cleanup()) {
                fn.store(fn.boolean(true), storage->flag);
                scopes.back().push_back(
                    ResourceSlot{storage->pointer, storage->flag, enumeration.type});
            }
        } else {
            const auto& fields = enumeration.variants[arm.variant_index].fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                auto found = std::find(arm.field_indices.begin(), arm.field_indices.end(), i);
                auto binding = static_cast<size_t>(found - arm.field_indices.begin());
                if (found != arm.field_indices.end() && arm.symbols[binding] >= 0) {
                    auto pointer = member(enumeration.type, scrutinee, arm.variant_index + 1, i);
                    auto symbol = arm.symbols[binding];
                    if (borrowed) {
                        line("store ptr " + pointer + ", ptr " + place(symbol).ptr);
                    } else {
                        transfer(place(symbol).ptr, pointer, arm.types[binding]);
                    }
                    if (!borrowed && fields[i].type.needs_cleanup()) {
                        line("store i1 true, ptr " + live(symbol));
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
        std::string result;
        if (arm.body) {
            statement(*arm.body);
        } else if (!dest.empty()) {
            into(*arm.expr, dest);
            consume(*arm.expr);
        } else {
            result = expression(*arm.expr);
            consume(*arm.expr);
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
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    std::string result;
    if (dest.empty() && e.type.name != "void") {
        std::string phi = "phi " + ty(e.type);
        for (size_t i = 0; i < incoming.size(); ++i) {
            phi += i ? ", [ " : " [ ";
            phi += incoming[i].first;
            phi += ", %";
            phi += incoming[i].second;
            phi += " ]";
        }
        result = instruction(phi);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
} // namespace coval::lowering
