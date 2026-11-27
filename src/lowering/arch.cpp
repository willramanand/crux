// H7.5 vendor intrinsics (spec 15 SIMD rule 9, simd.md D-H7.7): `x86_64::_mm_add_ps(a, b)` calls
// an internal `alwaysinline` thunk `@crux.arch._mm_add_ps` carrying the row's target features,
// whose body replays the clang -O1 IR the generator recorded (arch_intrinsics.inc). The thunk
// is clang's own shape: a caller with the features inlines it (LLVM rule), one without them
// keeps a real call (correct under `unsafe` / a has_feature guard). Vectors over 16 bytes cross
// by pointer (pointee + sret) so a caller without AVX never passes YMM / ZMM registers.
#include "arch_intrinsics.hpp"
#include "lowering/backend.hpp"
#include "lowering/ir.hpp"
#include "target.hpp"

#include <charconv>
#include <stdexcept>
#include <unordered_map>

namespace crux::lowering {
namespace {

[[noreturn]] void recipe_error(std::string_view row, std::string_view what) {
    throw std::logic_error("internal error: vendor intrinsic " + std::string(row) + ": " +
                           std::string(what));
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && s.front() == ' ') {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}

uint64_t number(std::string_view text, std::string_view row) {
    uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size()) {
        recipe_error(row, "number '" + std::string(text) + "'");
    }
    return value;
}

// Wider than an XMM register: crosses the thunk boundary by pointer.
bool wide(IrType t) {
    if (t->kind != IrTypeNode::Vector) {
        return false;
    }
    const auto lane = t->element;
    const uint64_t bits = lane->kind == IrTypeNode::Int      ? lane->bits
                          : lane->kind == IrTypeNode::Double ? 64
                          : lane->kind == IrTypeNode::Float  ? 32
                                                             : 16;
    return bits * t->length > 128;
}

struct Replay {
    IrTypes& types;
    FunctionBuilder& fn;
    std::string_view row;
    std::unordered_map<std::string, Value> values;

    IrType type(std::string_view text) {
        text = trim(text);
        if (text == "void") {
            return types.void_type();
        }
        if (text == "ptr") {
            return types.ptr();
        }
        if (text == "float") {
            return types.f32();
        }
        if (text == "double") {
            return types.f64();
        }
        if (text.size() > 1 && text[0] == 'i') {
            return types.integer(static_cast<unsigned>(number(text.substr(1), row)));
        }
        if (text.size() > 2 && text.front() == '<' && text.back() == '>') {
            const auto x = text.find(" x ");
            if (x == std::string_view::npos) {
                recipe_error(row, "vector type '" + std::string(text) + "'");
            }
            return types.vector(number(text.substr(1, x - 1), row),
                                type(text.substr(x + 3, text.size() - x - 4)));
        }
        recipe_error(row, "type '" + std::string(text) + "'");
    }
    // `T operand` -> its type and operand text (the type is one token or one `<..>` group).
    std::pair<IrType, std::string_view> typed(std::string_view text) {
        text = trim(text);
        size_t end = 0;
        if (!text.empty() && text[0] == '<') {
            end = text.find('>') + 1;
        } else {
            end = text.find(' ');
        }
        if (end == 0 || end == std::string_view::npos || end >= text.size()) {
            recipe_error(row, "operand '" + std::string(text) + "'");
        }
        return {type(text.substr(0, end)), trim(text.substr(end))};
    }
    Value zero(IrType t) {
        if (t->kind == IrTypeNode::Vector) {
            return fn.splat(zero(t->element), t->length);
        }
        if (t->kind == IrTypeNode::Int) {
            return fn.integer(t, "0");
        }
        return fn.floating_constant(t, "0x0000000000000000");
    }
    Value operand(IrType t, std::string_view text) {
        text = trim(text);
        if (text.starts_with('%')) {
            const auto found = values.find(std::string(text));
            if (found == values.end()) {
                recipe_error(row, "unknown value " + std::string(text));
            }
            return found->second;
        }
        if (text == "poison") {
            return fn.poison(t);
        }
        if (text == "zeroinitializer") {
            return zero(t);
        }
        if (text == "true" || text == "false") {
            return fn.boolean(text == "true");
        }
        if (text.starts_with("0x")) {
            return fn.floating_constant(t, std::string(text));
        }
        if (text.starts_with("splat (")) {
            const auto [lane, value] = typed(text.substr(7, text.size() - 8));
            return fn.splat(operand(lane, value), t->length);
        }
        if (text.starts_with('<')) {
            Value built = fn.poison(t);
            uint64_t index = 0;
            for (const auto element : split_arch_list(text.substr(1, text.size() - 2))) {
                const auto [lane, value] = typed(element);
                built = fn.insert_element(built, operand(lane, value),
                                          fn.integer(types.i64(), std::to_string(index++)));
            }
            return built;
        }
        return fn.integer(t, std::string(text));
    }
    Value typed_operand(std::string_view text) {
        const auto [t, value] = typed(text);
        return operand(t, value);
    }
    std::vector<uint32_t> mask(std::string_view text) {
        const auto [t, value] = typed(text);
        if (value == "zeroinitializer") {
            return std::vector<uint32_t>(t->length, 0);
        }
        if (value.starts_with("splat (")) {
            const auto [lane, lane_value] = typed(value.substr(7, value.size() - 8));
            return std::vector<uint32_t>(t->length, static_cast<uint32_t>(number(lane_value, row)));
        }
        std::vector<uint32_t> lanes;
        for (const auto element : split_arch_list(value.substr(1, value.size() - 2))) {
            const auto lane = typed(element).second;
            // A poison lane picks lane 0: defined where clang's is undefined, never less correct.
            // The mask text then differs from clang's (`i32 0` for `i32 poison`), so an IR diff
            // vs clang (H7.5 check, debt `## H7.5 slice 1`) must normalize poison mask lanes.
            lanes.push_back(lane == "poison" ? 0 : static_cast<uint32_t>(number(lane, row)));
        }
        return lanes;
    }
    // `binop T a, b` / `icmp pred T a, b`: the two operands of type T.
    std::pair<Value, Value> pair(std::string_view rest) {
        const auto [t, ops] = typed(rest);
        const auto parts = split_arch_list(ops);
        if (parts.size() != 2) {
            recipe_error(row, "operands '" + std::string(rest) + "'");
        }
        return {operand(t, parts[0]), operand(t, parts[1])};
    }
    static std::optional<BinOp> binop(std::string_view op) {
        static const std::unordered_map<std::string_view, BinOp> ops{
            {"add", BinOp::Add},   {"sub", BinOp::Sub},   {"mul", BinOp::Mul},
            {"and", BinOp::And},   {"or", BinOp::Or},     {"xor", BinOp::Xor},
            {"shl", BinOp::Shl},   {"lshr", BinOp::LShr}, {"ashr", BinOp::AShr},
            {"fadd", BinOp::FAdd}, {"fsub", BinOp::FSub}, {"fmul", BinOp::FMul},
            {"fdiv", BinOp::FDiv}, {"udiv", BinOp::UDiv}, {"sdiv", BinOp::SDiv},
            {"urem", BinOp::URem}, {"srem", BinOp::SRem}};
        const auto found = ops.find(op);
        return found == ops.end() ? std::nullopt : std::optional<BinOp>{found->second};
    }
    static std::optional<CastOp> castop(std::string_view op) {
        static const std::unordered_map<std::string_view, CastOp> ops{
            {"bitcast", CastOp::Bitcast}, {"sext", CastOp::Sext},     {"zext", CastOp::Zext},
            {"trunc", CastOp::Trunc},     {"sitofp", CastOp::SIToFP}, {"uitofp", CastOp::UIToFP},
            {"fptosi", CastOp::FPToSI},   {"fptoui", CastOp::FPToUI}, {"fptrunc", CastOp::FPTrunc},
            {"fpext", CastOp::FPExt}};
        const auto found = ops.find(op);
        return found == ops.end() ? std::nullopt : std::optional<CastOp>{found->second};
    }
    Pred ipred(std::string_view p) {
        static const std::unordered_map<std::string_view, Pred> preds{
            {"eq", Pred::Eq},   {"ne", Pred::Ne},   {"slt", Pred::Slt}, {"sle", Pred::Sle},
            {"sgt", Pred::Sgt}, {"sge", Pred::Sge}, {"ult", Pred::Ult}, {"ule", Pred::Ule},
            {"ugt", Pred::Ugt}, {"uge", Pred::Uge}};
        const auto found = preds.find(p);
        if (found == preds.end()) {
            recipe_error(row, "icmp " + std::string(p));
        }
        return found->second;
    }
    FPred fpred(std::string_view p) {
        static const std::unordered_map<std::string_view, FPred> preds{
            {"oeq", FPred::Oeq}, {"une", FPred::Une}, {"olt", FPred::Olt}, {"ole", FPred::Ole},
            {"ogt", FPred::Ogt}, {"oge", FPred::Oge}, {"uno", FPred::Uno}};
        const auto found = preds.find(p);
        if (found == preds.end()) {
            recipe_error(row, "fcmp " + std::string(p));
        }
        return found->second;
    }
    // `ptr %p, align A` -> the pointer and A.
    std::pair<Value, unsigned> place(std::string_view text) {
        const auto parts = split_arch_list(text);
        if (parts.size() != 2 || !parts[1].starts_with("align ")) {
            recipe_error(row, "place '" + std::string(text) + "'");
        }
        return {typed_operand(parts[0]),
                static_cast<unsigned>(number(trim(parts[1].substr(6)), row))};
    }
    // One body line; returns the `ret` value line's value (nullopt otherwise / `ret void`).
    bool replay_line(std::string_view text, std::optional<Value>& returned) {
        if (text == "ret void") {
            return true;
        }
        if (text.starts_with("ret ")) {
            returned = typed_operand(text.substr(4));
            return true;
        }
        if (text.starts_with("store ")) {
            const auto comma = split_arch_list(text.substr(6));
            if (comma.size() != 3) {
                recipe_error(row, "store");
            }
            const auto value = typed_operand(comma[0]);
            const auto [pointer, align] =
                place(std::string(comma[1]) + ", " + std::string(comma[2]));
            fn.raw_store(value, pointer, align, false);
            return false;
        }
        const auto eq = text.find(" = ");
        if (eq == std::string_view::npos) {
            recipe_error(row, "line '" + std::string(text) + "'");
        }
        const std::string dest(text.substr(0, eq));
        auto rest = text.substr(eq + 3);
        const auto space = rest.find(' ');
        const auto op = rest.substr(0, space);
        rest = rest.substr(space + 1);
        Value result;
        if (const auto b = binop(op)) {
            const auto [a, c] = pair(rest);
            result = fn.binary(*b, a, c);
        } else if (op == "fneg") {
            result = fn.fneg(typed_operand(rest));
        } else if (const auto cast = castop(op)) {
            const auto to = rest.rfind(" to ");
            result = fn.cast(*cast, typed_operand(rest.substr(0, to)), type(rest.substr(to + 4)));
        } else if (op == "icmp" || op == "fcmp") {
            const auto pred_end = rest.find(' ');
            const auto pred = rest.substr(0, pred_end);
            const auto [a, c] = pair(rest.substr(pred_end + 1));
            result = op == "icmp" ? fn.icmp(ipred(pred), a, c) : fn.fcmp(fpred(pred), a, c);
        } else if (op == "select") {
            const auto parts = split_arch_list(rest);
            result = fn.select(typed_operand(parts.at(0)), typed_operand(parts.at(1)),
                               typed_operand(parts.at(2)));
        } else if (op == "insertelement") {
            const auto parts = split_arch_list(rest);
            result = fn.insert_element(typed_operand(parts.at(0)), typed_operand(parts.at(1)),
                                       typed_operand(parts.at(2)));
        } else if (op == "extractelement") {
            const auto parts = split_arch_list(rest);
            result = fn.extract_element(typed_operand(parts.at(0)), typed_operand(parts.at(1)));
        } else if (op == "shufflevector") {
            const auto parts = split_arch_list(rest);
            result = fn.shuffle(typed_operand(parts.at(0)), typed_operand(parts.at(1)),
                                mask(parts.at(2)));
        } else if (op == "load") {
            const auto comma = rest.find(", ");
            const auto [pointer, align] = place(rest.substr(comma + 2));
            result = fn.raw_load(type(rest.substr(0, comma)), pointer, align, false);
        } else if (op == "call") {
            const auto at = rest.find(" @");
            const auto open = rest.find('(', at);
            const auto returns = type(rest.substr(0, at));
            const std::string callee(rest.substr(at + 2, open - at - 2));
            std::vector<Value> arguments;
            for (const auto arg : split_arch_list(rest.substr(open + 1, rest.size() - open - 2))) {
                arguments.push_back(typed_operand(arg));
            }
            result = fn.intrinsic_call(callee, returns, arguments);
        } else {
            recipe_error(row, "opcode '" + std::string(op) + "'");
        }
        values[dest] = result;
        return false;
    }
};

// `crux.arch._mm_add_ps`; an immediate row gets one thunk per value (`.._mm_shuffle_ps.27`,
// negative `.m3`), since the value changes the IR (D-C395).
std::string thunk_name(const ArchIntrinsic& row, long long immediate) {
    std::string name = "crux.arch." + std::string(row.name);
    if (row.imm >= 0) {
        name += immediate < 0 ? ".m" + std::to_string(-immediate) : "." + std::to_string(immediate);
    }
    return name;
}

} // namespace

const Callee& Backend::vendor_thunk(const ArchIntrinsic& row, long long immediate) {
    const std::string name = thunk_name(row, immediate);
    if (vendor_thunks.insert(name).second) {
        Replay parse{types, fn, row.name, {}};
        Callee thunk{name, parse.type(row.ir_result), {}, {}, {}};
        if (wide(thunk.result)) {
            thunk.sret = thunk.result;
            thunk.result = types.void_type();
        }
        for (const auto param : split_arch_list(row.ir_params)) {
            const auto t = parse.type(param);
            thunk.params.push_back(wide(t) ? types.ptr() : t);
            thunk.pointees.push_back(wide(t) ? t : IrType());
        }
        module.declare(thunk);
        vendor_queue.emplace_back(&row, immediate);
    }
    return module.callee(name);
}

void Backend::emit_vendor_thunk(const ArchIntrinsic& row, long long immediate) {
    const auto& callee = module.callee(thunk_name(row, immediate));
    std::vector<Parameter> parameters;
    parameters.reserve(callee.params.size());
    for (size_t i = 0; i < callee.params.size(); ++i) {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    Attributes attributes;
    attributes.kinds.push_back(Attribute::AlwaysInline);
    std::vector<std::string> features;
    for (const auto feature : split_arch_list(row.features)) {
        features.emplace_back(feature);
    }
    attributes.strings.emplace_back("target-features",
                                    llvm_function_features(program.build, features));
    fn.define("internal", callee, parameters, attributes);
    if (debug()) {
        sink.debug_artificial(callee.name);
    }
    Replay replay{types, fn, row.name, {}};
    for (size_t i = 0; i < callee.params.size(); ++i) {
        const auto arg = "%a" + std::to_string(i);
        replay.values["%" + std::to_string(i)] =
            callee.pointees[i] ? fn.load(fn.parameter(arg, callee.pointees[i])) : fn.argument(arg);
    }
    std::optional<Value> returned;
    const auto text_body = arch_immediate_body(row, immediate);
    if (!text_body) {
        recipe_error(row.name, "immediate " + std::to_string(immediate) + " refused"); // E0852
    }
    std::string_view body = *text_body;
    while (!body.empty()) {
        const auto end = body.find('\n');
        const auto text = body.substr(0, end);
        body = end == std::string_view::npos ? std::string_view{} : body.substr(end + 1);
        if (replay.replay_line(text, returned)) {
            break;
        }
    }
    if (callee.sret) {
        fn.store(*returned, fn.parameter("%ret", callee.sret));
        fn.ret();
    } else if (returned) {
        fn.ret(*returned);
    } else {
        fn.ret();
    }
    close_function();
}

Value Backend::vendor_call(const Expr& e) {
    // The checker refused (E0802) a row of another arch's module, so the target's table has it.
    const auto* row =
        find_arch_intrinsic(program.target->arch, std::string_view(e.text).substr(12));
    if (!row) {
        recipe_error(e.text, "no table row");
    }
    long long immediate = 0;
    if (row->imm >= 0) { // checked constant (E0852); the thunk bakes it in, no argument
        immediate = static_cast<long long>(*e.args.at(static_cast<size_t>(row->imm))->constant);
    }
    const auto& callee = vendor_thunk(*row, immediate);
    std::vector<Arg> arguments;
    for (size_t i = 0, slot_index = 0; i < e.args.size(); ++i) {
        if (static_cast<int>(i) == row->imm) {
            continue;
        }
        const auto value = expression(*e.args[i]);
        const size_t param = slot_index++;
        if (callee.pointees[param]) {
            auto slot = scratch(e.args[i]->type);
            fn.store(value, slot);
            arguments.emplace_back(slot, types);
        } else {
            arguments.emplace_back(value);
        }
    }
    if (callee.sret) {
        auto dest = scratch(e.type);
        fn.call(callee, arguments, &dest);
        return fn.load(dest);
    }
    if (const auto result = fn.call(callee, arguments)) {
        return *result;
    }
    return {};
}

} // namespace crux::lowering
