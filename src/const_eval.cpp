// L-7 slice 3: the `const fn` interpreter (const_eval.hpp).
#include "const_eval.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace crux::const_eval {

double float_value(Wide bits) {
    return std::bit_cast<double>(static_cast<uint64_t>(bits));
}

namespace {

Wide low_of(const Type& t) {
    if (t.name == "bool" || !t.signed_int()) {
        return 0;
    }
    return -(Wide{1} << (t.bits() - 1));
}
Wide high_of(const Type& t) {
    if (t.name == "bool") {
        return 1;
    }
    return t.signed_int() ? (Wide{1} << (t.bits() - 1)) - 1 : (Wide{1} << t.bits()) - 1;
}
// Two's complement truncation to t's width (wrapping operators, `<<`, `~`).
Wide wrap(Wide v, const Type& t) {
    using Bits = unsigned _BitInt(256);
    const Bits r = static_cast<Bits>(v) & ((Bits{1} << t.bits()) - 1);
    return t.signed_int() && r > static_cast<Bits>(high_of(t))
               ? static_cast<Wide>(r) - (Wide{1} << t.bits())
               : static_cast<Wide>(r);
}
bool scalar(const Type& t) {
    return t.form == Type::Named &&
           (t.integer() || t.floating() || t.name == "bool" || t.character());
}
bool floating(const Type& t) {
    return t.form == Type::Named && t.floating();
}
// L-7 slice 4b: what a Machine value may hold: scalars, `StringView` literals, sized arrays of them
// and named (struct) types. A struct's fields are not checked here: any value built in a body comes
// from the constructs the Subset admits, so a field the Machine cannot fill fails evaluation
// (E0835 at the constant), not the run-time fn.
bool runnable(const Type& t) {
    if (t.form == Type::Array) {
        return t.length != Type::unsized && t.element && runnable(*t.element);
    }
    if (t.form == Type::Optional) {
        return t.element && runnable(*t.element);
    }
    return t.form == Type::Named && t.name != "void" &&
           (scalar(t) || t.string_view() || (!t.integer() && !t.floating()));
}
bool is_std_meta_builtin(const Expr& e, const Program* program = nullptr) {
    if (e.kind != Expr::Call || !e.instance_call || !e.instance_call->generic ||
        !e.instance_call->generic->builtin) {
        return false;
    }
    const Function* g = e.instance_call->generic;
    if (g->link_name.starts_with("crux_fn_std.meta$")) {
        return true;
    }
    if (!program) {
        return false;
    }
    for (const auto& unit : program->units) {
        if (unit->shipped_std && unit->module.name == "std.meta") {
            const auto& fns = unit->module.functions;
            if (!fns.empty() && g >= fns.data() && g < fns.data() + fns.size()) {
                return true;
            }
        }
    }
    return false;
}
std::string short_type_name(const Program& program, const Type& t) {
    if (t.form == Type::Named) {
        if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
            return st->second->name;
        }
        if (const auto en = program.enumerations->find(t.name); en != program.enumerations->end()) {
            return en->second->name;
        }
    }
    return display_type(t);
}
// L-7 slice 4: a float travels as its f64 bit pattern; f32 results round through float
// after each operation (exact for + - * / from double, so it matches f32 hardware).
Wide encode(double v, const Type& t) {
    if (t.bits() == 32) {
        v = static_cast<double>(static_cast<float>(v));
    }
    return Wide(std::bit_cast<uint64_t>(v));
}

struct Failure : std::exception {
    std::string why;
    Span at;
    Failure(std::string reason, Span where) : why(std::move(reason)), at(where) {}
    const char* what() const noexcept override {
        return why.c_str();
    }
};
enum class Flow { Normal, Break, Continue, Return };

struct Machine {
    const Resolve& resolve;
    uint64_t steps = 0;
    int depth = 0;
    std::unordered_map<int, Value>* locals = nullptr;
    const Value* place_value = nullptr; // `x op= v`: x, read in place while v runs
    Value returned{};
    // L-7 slice 6: the generic const fn running now (nullptr = none) and its type arguments.
    const Generics* generics = nullptr;
    const Function* instance_of = nullptr;
    std::vector<Type> instance_args{};
    struct MetaScope {
        enum class Kind { StructField, Variant, VariantField, Method };
        Kind kind = Kind::StructField;
        int symbol = 0;
        std::string param_name;
        Type target_type;
        Type field_type;
        size_t index = 0;
        const Structure* structure = nullptr;
        const Enumeration* enumeration = nullptr;
        size_t variant_index = 0;
        const Function* method = nullptr;
        std::string method_short_name;
    };
    std::vector<MetaScope> meta_scopes{};

    const MetaScope* find_meta_scope(int sym) const {
        for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
            if (it->symbol == sym) {
                return &(*it);
            }
        }
        return nullptr;
    }
    Type substitute_meta(const Type& t) const {
        if (t.form == Type::Parameter) {
            for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
                if (!it->param_name.empty() && it->param_name == t.name) {
                    return it->field_type;
                }
            }
            return t;
        }
        if (t.form == Type::Array && t.element) {
            return Type::array(substitute_meta(*t.element), t.length, t.length_text);
        }
        if ((t.form == Type::Optional || t.form == Type::SharedReference ||
             t.form == Type::MutableReference || t.form == Type::Pointer ||
             t.form == Type::ConstPointer || t.form == Type::Owner) &&
            t.element) {
            return Type::compose(t.form, substitute_meta(*t.element));
        }
        if (t.form == Type::Result && t.element && t.error) {
            return Type::result(substitute_meta(*t.element), substitute_meta(*t.error));
        }
        return t;
    }
    Type concrete(const Type& t) const {
        const Type substituted =
            instance_of ? generics->substitute(*instance_of, instance_args, t) : t;
        return substitute_meta(substituted);
    }

    [[noreturn]] void fail(std::string why, Span at) {
        throw Failure{std::move(why), at};
    }
    // Charges `n` steps at once: an aggregate built or copied costs one step per scalar cell,
    // so the step budget bounds memory and per-step work too.
    void charge(uint64_t n, Span at) {
        if (n > step_budget - steps) {
            fail("const fn evaluation ran over its budget of " + std::to_string(step_budget) +
                     " steps (an endless loop?)",
                 at);
        }
        steps += n;
    }
    void tick(Span at) {
        charge(1, at);
    }
    static uint64_t cells(const Value& v) {
        if (v.text) {
            return std::max<uint64_t>(1, v.text->size());
        }
        if (v.parts.empty()) {
            return 1;
        }
        uint64_t n = 0;
        for (const Value& part : v.parts) {
            n += cells(part);
        }
        return n;
    }
    // A copy of a local / place: an aggregate is charged by its scalar cells (a scalar's copy
    // is in the read's own step).
    Value copied(const Value& v, Span at) {
        if (!v.parts.empty()) {
            charge(cells(v), at);
        }
        return v;
    }
    Wide checked(Wide v, const Type& t, const std::string& op, Span at) {
        if (v < low_of(t) || v > high_of(t)) {
            fail("'" + op + "' overflows " + t.name.str() + " in const fn evaluation", at);
        }
        return v;
    }
    Wide binary(const Expr& e) {
        const std::string& op = e.text;
        if (op == "&&" || op == "||") {
            const Wide a = value(*e.args[0]);
            if ((op == "&&") == (a == 0)) {
                return a != 0;
            }
            return value(*e.args[1]) != 0;
        }
        const Wide a = value(*e.args[0]), b = value(*e.args[1]);
        const Type& t = e.args[0]->type;
        if (floating(t)) {
            return float_binary(e, float_value(a), float_value(b));
        }
        if (op == "==") {
            return a == b;
        }
        if (op == "!=") {
            return a != b;
        }
        if (op == "<") {
            return a < b;
        }
        if (op == "<=") {
            return a <= b;
        }
        if (op == ">") {
            return a > b;
        }
        if (op == ">=") {
            return a >= b;
        }
        if (op == "+%" || op == "-%" || op == "*%") {
            return wrap(op == "+%" ? a + b : op == "-%" ? a - b : a * b, t);
        }
        if (op == "+") {
            return checked(a + b, t, op, e.span);
        }
        if (op == "-") {
            return checked(a - b, t, op, e.span);
        }
        if (op == "*") {
            // Operands fit 64 bits, so the 256-bit product is exact.
            return checked(a * b, t, op, e.span);
        }
        if (op == "/" || op == "%") {
            if (b == 0) {
                fail("division by zero in const fn evaluation", e.span);
            }
            return checked(op == "/" ? a / b : a % b, t, op, e.span);
        }
        if (op == "<<" || op == ">>") {
            if (b < 0 || b >= t.bits()) {
                fail("shift by " + std::to_string(static_cast<long long>(b)) +
                         " out of range for " + t.name.str(),
                     e.span);
            }
            return op == "<<" ? wrap(a << static_cast<int>(b), t) : a >> static_cast<int>(b);
        }
        if (op == "&") {
            return a & b;
        }
        if (op == "|") {
            return a | b;
        }
        if (op == "^") {
            return a ^ b;
        }
        fail("operator '" + op + "' is not supported in const fn evaluation", e.span);
    }
    Wide float_binary(const Expr& e, double a, double b) {
        const std::string& op = e.text;
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            return op == "=="   ? a == b
                   : op == "!=" ? a != b
                   : op == "<"  ? a < b
                   : op == "<=" ? a <= b
                   : op == ">"  ? a > b
                                : a >= b;
        }
        if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%") {
            const double r = op == "+"   ? a + b
                             : op == "-" ? a - b
                             : op == "*" ? a * b
                             : op == "/" ? a / b
                                         : std::fmod(a, b);
            return encode(r, e.type);
        }
        fail("operator '" + op + "' is not supported on floats in const fn evaluation", e.span);
    }
    Wide value(const Expr& e) {
        return eval(e).bits;
    }
    // L-7 slice 4b: the local a place chain (`x`, `x.f`, `x[i].g`) names, or nullptr when `e`
    // is no place rooted at a local. Index operands run (and are bounds-checked) here.
    Value* place(const Expr& e) {
        if (e.kind == Expr::Name) {
            if (locals) {
                if (const auto found = locals->find(e.symbol); found != locals->end()) {
                    return &found->second;
                }
            }
            return nullptr;
        }
        if ((e.kind == Expr::Member || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
            Value* base = place(*e.args[0]);
            return base ? &part(*base, e) : nullptr;
        }
        return nullptr;
    }
    // The field / element of aggregate `base` that Member / Index `e` selects.
    Value& part(Value& base, const Expr& e) {
        const Wide at = e.kind == Expr::Member
                            ? Wide(e.field_indices.empty() ? -1 : Wide(e.field_indices[0]))
                            : value(*e.args[1]);
        if (at < 0 || at >= Wide(base.parts.size())) {
            if (e.kind == Expr::Index) {
                fail("index " + std::to_string(static_cast<long long>(at)) +
                         " out of bounds for length " + std::to_string(base.parts.size()) +
                         " in const fn evaluation",
                     e.span);
            }
            fail("this field has no value in const fn evaluation", e.span);
        }
        return base.parts[static_cast<size_t>(at)];
    }
    Value aggregate(const Expr& e) {
        Value out;
        if (e.kind == Expr::ArrayRepeat) {
            const Value element = eval(*e.args[0]);
            // Every scalar cell of the result counts against the budget before anything is
            // allocated: nested repeats multiply, so `[[[0u8; 1000]; 1000]; 1000]` fails here
            // instead of allocating 1e9 cells.
            const uint64_t each = cells(element);
            if (e.type.length != 0 && each > step_budget / e.type.length) {
                charge(step_budget + 1, e.span); // the product alone is over the budget
            }
            charge(each * e.type.length, e.span);
            out.parts.assign(static_cast<size_t>(e.type.length), element);
            return out;
        }
        out.parts.resize(e.args.size());
        for (size_t i = 0; i < e.args.size(); ++i) {
            const size_t at = e.kind == Expr::Initializer ? e.field_indices[i] : i;
            if (at >= out.parts.size()) {
                fail("a `c union` value cannot run in const fn evaluation", e.span);
            }
            out.parts[at] = eval(*e.args[i]);
        }
        return out;
    }
    Value eval(const Expr& e) {
        tick(e.span);
        if (e.constant) {
            return *e.constant;
        }
        if (e.floating_constant) {
            return encode(*e.floating_constant, e.type);
        }
        switch (e.kind) {
        case Expr::Integer:
            if (e.literal == Expr::Literal::Text && e.type.string_view()) {
                charge(std::max<uint64_t>(1, e.text.size()), e.span);
                Value v;
                v.text = e.text;
                return v;
            }
            break;
        case Expr::Boolean:
            return e.text == "true";
        case Expr::Null:
            return Value{0};
        case Expr::OptionalTest:
            if (e.args.size() == 1 && e.args[0]) {
                const bool present = eval(*e.args[0]).bits != 0;
                return Value{Wide{(e.text == "!=" ? present : !present) ? 1 : 0}};
            }
            break;
        case Expr::Present:
            if (e.args.size() == 1 && e.args[0]) {
                Value v(1);
                v.parts.push_back(eval(*e.args[0]));
                return v;
            }
            break;
        case Expr::PlaceValue:
            if (e.args.empty() && place_value) {
                return copied(*place_value, e.span);
            }
            if (e.args.size() == 1) {
                return eval(*e.args[0]);
            }
            break;
        case Expr::Name:
            if (const Value* local = place(e)) {
                return copied(*local, e.span);
            }
            break;
        case Expr::Move:
        case Expr::Temporary: // the checker's slot for an rvalue base (`f().xs[i]`)
            if (e.args.size() == 1 && e.args[0]) {
                return eval(*e.args[0]);
            }
            break;
        case Expr::Member:
        case Expr::Index:
            if (e.args.empty() || !e.args[0]) {
                break;
            }
            // A local's field / element reads in place; any other base (a call result, a
            // literal) is evaluated first.
            if (const Value* at = place(e)) {
                return copied(*at, e.span);
            } else {
                Value base = eval(*e.args[0]);
                return std::move(part(base, e));
            }
        case Expr::Initializer:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            return aggregate(e);
        case Expr::Unary: {
            const Wide a = value(*e.args[0]);
            if (e.text == "!") {
                return a == 0;
            }
            if (e.text == "-") {
                return floating(e.type) ? encode(-float_value(a), e.type)
                                        : checked(-a, e.type, "-", e.span);
            }
            if (e.text == "~") {
                return wrap(~a, e.type);
            }
            break;
        }
        case Expr::Binary:
            return binary(e);
        case Expr::Cast:
            if (scalar(e.type) && scalar(e.args[0]->type)) {
                const Wide a = value(*e.args[0]);
                const bool from_float = floating(e.args[0]->type);
                if (floating(e.type)) {
                    // Integer operands fit 64 bits (no wider integer type).
                    const double as_float = from_float ? float_value(a)
                                            : a < 0 ? static_cast<double>(static_cast<int64_t>(a))
                                                    : static_cast<double>(static_cast<uint64_t>(a));
                    return encode(as_float, e.type);
                }
                if (from_float) {
                    // Spec section 5: float -> integer `as` truncates toward zero, then traps
                    // on NaN, infinities and out-of-range values.
                    const double f = std::trunc(float_value(a));
                    if (!std::isfinite(f) || f >= 0x1p64 || f < -0x1p63) {
                        fail("'as' of " + std::to_string(float_value(a)) + " overflows " +
                                 e.type.name.str() + " in const fn evaluation",
                             e.span);
                    }
                    const Wide whole =
                        f < 0 ? Wide(static_cast<int64_t>(f)) : Wide(static_cast<uint64_t>(f));
                    return checked(whole, e.type, "as", e.span);
                }
                // Spec section 5: integer `as` is a checked conversion (traps when out of range).
                return e.type.name == "bool" ? Wide(a != 0) : checked(a, e.type, "as", e.span);
            }
            break;
        case Expr::Call:
            if (is_std_meta_builtin(e, generics ? generics->program : nullptr)) {
                return meta_call(e);
            }
            if (const Function* f = resolve(e)) {
                std::vector<Value> args;
                args.reserve(e.args.size());
                for (const auto& arg : e.args) {
                    args.push_back(eval(*arg));
                }
                std::vector<Type> type_args;
                if (!f->generics.empty()) {
                    if (!generics || !e.instance_call) {
                        fail("a generic const fn call cannot run here at compile time", e.span);
                    }
                    for (const Type& t : e.instance_call->args) {
                        type_args.push_back(concrete(t));
                    }
                }
                return invoke(*f, std::move(args), e.span, std::move(type_args));
            }
            break;
        case Expr::PointerMethod:
            // L-7 slice 6: a layout query over a type parameter, answered per instance.
            if (e.layout_query && generics && (e.text == "size_of" || e.text == "align_of")) {
                if (const auto laid = generics->layout(e.text, concrete(e.cast_type))) {
                    return *laid;
                }
            }
            if (e.text == "type_id") {
                const Type target = generics ? concrete(e.cast_type) : e.cast_type.get();
                if (target.form == Type::Parameter) {
                    fail("type_id over an unresolved type parameter cannot run at compile time",
                         e.span);
                }
                const auto [hi, lo] = reflect_type_id(target);
                Value out;
                out.parts.emplace_back(Wide(hi));
                out.parts.emplace_back(Wide(lo));
                return out;
            }
            if (e.text == "meta_has_hidden") {
                if (!generics || !generics->program) {
                    fail("meta::has_hidden cannot run here at compile time", e.span);
                }
                return meta_has_hidden(*generics->program, concrete(e.cast_type),
                                       generics->site_module)
                           ? Wide{1}
                           : Wide{0};
            }
            if (e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation") {
                if (!generics || !generics->program) {
                    fail("meta::annotation cannot run here at compile time", e.span);
                }
                const Type ann = concrete(e.cast_type);
                const std::vector<UserAnnotation>* list = nullptr;
                for (const auto& unit : generics->program->units) {
                    for (const auto& fn_item : unit->module.functions) {
                        if (fn_item.link_name == e.link_name) {
                            list = &fn_item.user_annotations;
                            break;
                        }
                    }
                    if (list) {
                        break;
                    }
                }
                return annotation_lookup(list, ann, e.text == "meta_fn_has_annotation");
            }
            if (e.text == "distinct_repr" && e.args.size() == 1 && e.args[0]) {
                Value v = eval(*e.args[0]);
                const Type from = generics ? concrete(e.args[0]->type) : e.args[0]->type;
                if (generics && generics->program && generics->program->enumerations &&
                    from.form == Type::Named) {
                    if (const auto en = generics->program->enumerations->find(from.name);
                        en != generics->program->enumerations->end() &&
                        en->second->has_backing_int()) {
                        const auto idx = static_cast<size_t>(v.bits);
                        if (idx < en->second->variants.size()) {
                            return Value{en->second->variants[idx].discriminant_value};
                        }
                    }
                }
                return v;
            }
            if (e.text == "enum_from_raw" && e.args.size() == 1 && e.args[0]) {
                const Wide raw = value(*e.args[0]);
                if (!generics || !generics->program || !generics->program->enumerations) {
                    fail("enum from_raw cannot run here at compile time", e.span);
                }
                const Type target = generics ? concrete(e.cast_type) : e.cast_type.get();
                const auto en = generics->program->enumerations->find(target.name);
                if (en == generics->program->enumerations->end()) {
                    fail("enum from_raw target was not resolved at compile time", e.span);
                }
                for (size_t i = 0; i < en->second->variants.size(); ++i) {
                    const auto& var = en->second->variants[i];
                    if (!var.inactive && var.has_discriminant && var.discriminant_value == raw) {
                        Value out(1);
                        out.parts.emplace_back(Wide{i});
                        return out;
                    }
                }
                return Value{0};
            }
            break;
        case Expr::Variant: {
            // RF2.d.6 (D1098): an enum value = its tag in `bits`, payload fields in `parts`
            // (declared field order).
            if (e.symbol < 0) {
                break;
            }
            Value v(Wide{e.symbol});
            v.parts.resize(e.args.size());
            for (size_t i = 0; i < e.args.size() && i < e.field_indices.size(); ++i) {
                v.parts.at(e.field_indices[i]) = eval(*e.args[i]);
            }
            return v;
        }
        case Expr::Match:
            if (const MatchArm* arm = select(e); arm && arm->expr) {
                if (arm->body) { // D1107: an `if` arm's straight-line statements first
                    for (const auto& st : arm->body->statements) {
                        if (statement(*st) != Flow::Normal) {
                            fail("this `if` arm leaves in const fn evaluation", st->span);
                        }
                    }
                }
                return eval(*arm->expr);
            }
            fail("this match arm has no value in const fn evaluation", e.span);
        default:
            break;
        }
        fail("this expression is not a compile-time value", e.span);
    }
    Value annotation_lookup(const std::vector<UserAnnotation>* list, const Type& ann,
                            bool has_only) {
        const UserAnnotation* hit = nullptr;
        if (list) {
            for (const auto& ua : *list) {
                if (ua.resolved_struct == ann.name.str()) {
                    hit = &ua;
                    break;
                }
            }
        }
        if (has_only) {
            return Value{Wide{hit ? 1 : 0}};
        }
        if (hit && hit->evaluated) {
            Value out(1);
            out.parts.push_back(eval(*hit->evaluated));
            return out;
        }
        return Value{0};
    }
    Value meta_call(const Expr& e) {
        if (!generics || !generics->program) {
            fail("std::meta queries cannot run here at compile time", e.span);
        }
        const Program& prog = *generics->program;
        const std::string& method = e.instance_call->generic->name;
        if (method.starts_with("Field.")) {
            const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
            if (!scope || (scope->kind != MetaScope::Kind::StructField &&
                           scope->kind != MetaScope::Kind::VariantField)) {
                fail("`meta::Field` method has no enclosing `const for` iteration", e.span);
            }
            const Field& fld =
                scope->kind == MetaScope::Kind::VariantField
                    ? scope->enumeration->variants[scope->variant_index].fields[scope->index]
                    : scope->structure->fields[scope->index];
            if (method == "Field.name") {
                charge(std::max<uint64_t>(1, fld.name.size()), e.span);
                Value v;
                v.text = fld.name;
                return v;
            }
            if (method == "Field.index") {
                return Value{Wide(scope->index)};
            }
            if (method == "Field.offset") {
                if (scope->kind != MetaScope::Kind::StructField) {
                    fail("`meta::Field.offset` only applies to struct fields", e.span);
                }
                return Value{Wide(meta_field_offset(prog, scope->target_type, scope->index))};
            }
            if (method == "Field.is") {
                const Type want = concrete(e.instance_call->args[2]);
                return Value{Wide{scope->field_type == want ? 1 : 0}};
            }
            if (method == "Field.has" || method == "Field.annotation") {
                const Type ann = concrete(e.instance_call->args[2]);
                return annotation_lookup(&fld.user_annotations, ann, method == "Field.has");
            }
            fail("borrow method `" + method + "` cannot run inside a `const fn`", e.span);
        }
        if (method.starts_with("Variant.")) {
            const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
            if (!scope || scope->kind != MetaScope::Kind::Variant) {
                fail("`meta::Variant` method has no enclosing `const for` iteration", e.span);
            }
            const Variant& var = scope->enumeration->variants[scope->variant_index];
            if (method == "Variant.name") {
                charge(std::max<uint64_t>(1, var.name.size()), e.span);
                Value v;
                v.text = var.name;
                return v;
            }
            if (method == "Variant.tag") {
                return Value{Wide(scope->variant_index)};
            }
            if (method == "Variant.has" || method == "Variant.annotation") {
                const Type ann = concrete(e.instance_call->args[1]);
                return annotation_lookup(&var.user_annotations, ann, method == "Variant.has");
            }
            fail("borrow method `" + method + "` cannot run inside a `const fn`", e.span);
        }
        if (method.starts_with("Method.")) {
            const MetaScope* scope = e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
            if (!scope || scope->kind != MetaScope::Kind::Method || !scope->method) {
                fail("`meta::Method` method has no enclosing `const for` iteration", e.span);
            }
            if (method == "Method.name") {
                charge(std::max<uint64_t>(1, scope->method_short_name.size()), e.span);
                Value v;
                v.text = scope->method_short_name;
                return v;
            }
            if (method == "Method.index") {
                return Value{Wide(scope->index)};
            }
            if (method == "Method.arity") {
                return Value{Wide(scope->method->parameters.size())};
            }
            if (method == "Method.has_receiver") {
                return Value{Wide{scope->method->receiver ? 1 : 0}};
            }
            if (method == "Method.has" || method == "Method.annotation") {
                const Type ann = concrete(e.instance_call->args[1]);
                return annotation_lookup(&scope->method->user_annotations, ann,
                                         method == "Method.has");
            }
            fail("method `" + method + "` cannot run inside a `const fn`", e.span);
        }
        if (method.starts_with("Type.")) {
            Type target = concrete(e.args[0]->type);
            if (target.form == Type::Named && prog.structures) {
                if (const auto st = prog.structures->find(target.name);
                    st != prog.structures->end() && !st->second->instance_args.empty()) {
                    target = concrete(st->second->instance_args[0]);
                }
            }
            if (method == "Type.name") {
                const std::string s = short_type_name(prog, target);
                charge(std::max<uint64_t>(1, s.size()), e.span);
                Value v;
                v.text = s;
                return v;
            }
            const Type ann = concrete(e.instance_call->args[1]);
            const std::vector<UserAnnotation>* list = nullptr;
            if (target.form == Type::Named) {
                if (const auto st = prog.structures->find(target.name);
                    st != prog.structures->end()) {
                    list = &st->second->user_annotations;
                } else if (const auto en = prog.enumerations->find(target.name);
                           en != prog.enumerations->end()) {
                    list = &en->second->user_annotations;
                }
            }
            return annotation_lookup(list, ann, method == "Type.has");
        }
        fail("unsupported std::meta call '" + method + "' in const fn", e.span);
    }
    // RF2.d.6 (D1098): the arm a match over an enum / integer value takes, its bindings set
    // (payload fields copied into locals) and its guard true.
    const MatchArm* select(const Expr& e) {
        if (e.args.empty() || !e.args[0]) {
            fail("this match cannot run in const fn evaluation", e.span);
        }
        const Value scrutinee = eval(*e.args[0]);
        for (const auto& owned : e.arms) {
            const MatchArm& arm = *owned;
            bool hit = arm.wildcard;
            if (!hit && !arm.values.empty()) {
                for (const auto& pattern : arm.values) {
                    hit = hit || (pattern.low && pattern.low->constant &&
                                  scrutinee.bits >= Wide(*pattern.low->constant) &&
                                  scrutinee.bits <= pattern.last());
                }
            } else if (!hit) {
                hit = scrutinee.bits == static_cast<Wide>(arm.variant_index);
                for (size_t i = 0; hit && i < arm.symbols.size(); ++i) {
                    if (arm.symbols[i] < 0 || i >= arm.field_indices.size() ||
                        arm.field_indices[i] >= scrutinee.parts.size()) {
                        continue;
                    }
                    (*locals)[arm.symbols[i]] =
                        copied(scrutinee.parts[arm.field_indices[i]], arm.span);
                }
            }
            if (hit && (!arm.guard || value(*arm.guard) != 0)) {
                return &arm;
            }
        }
        fail("no match arm takes this value in const fn evaluation", e.span);
    }
    Value invoke(const Function& f, std::vector<Value> args, Span at,
                 std::vector<Type> type_args = {}) {
        if (++depth > depth_budget) {
            fail("const fn evaluation nested deeper than " + std::to_string(depth_budget) +
                     " calls (endless recursion?)",
                 at);
        }
        // A failure throws out of the whole evaluation, so only a normal return restores these.
        const Function* saved_instance =
            std::exchange(instance_of, f.generics.empty() ? nullptr : &f);
        std::vector<Type> saved_args = std::exchange(instance_args, std::move(type_args));
        std::unordered_map<int, Value> frame;
        for (size_t i = 0; i < f.parameters.size() && i < args.size(); ++i) {
            frame[f.parameters[i].symbol] = std::move(args[i]);
        }
        auto* saved = std::exchange(locals, &frame);
        const Flow flow = f.body ? statement(*f.body) : Flow::Normal;
        locals = saved;
        instance_of = saved_instance;
        instance_args = std::move(saved_args);
        --depth;
        if (flow != Flow::Return) {
            fail("const fn '" + f.name + "' ended without returning a value", f.span);
        }
        return std::move(returned);
    }
    Flow statements(const std::vector<std::unique_ptr<Stmt>>& list) {
        for (const auto& st : list) {
            if (const Flow flow = statement(*st); flow != Flow::Normal) {
                return flow;
            }
        }
        return Flow::Normal;
    }
    Flow statement(const Stmt& st) {
        tick(st.span);
        switch (st.kind) {
        case Stmt::Block:
            return statements(st.statements);
        case Stmt::Binding:
            (*locals)[st.symbol] = st.expr ? eval(*st.expr) : Value{};
            return Flow::Normal;
        case Stmt::Expression:
            if (st.expr) {
                value(*st.expr);
            }
            return Flow::Normal;
        case Stmt::Assign: {
            // A local or a field / element chain of one (slice 4b). The target is found
            // first; the value cannot move it (calls run in their own frames).
            Value* target = place(*st.place);
            if (!target) {
                fail("assignment target is not a local in const fn evaluation", st.place->span);
            }
            // `x op= v` checked into `x = PlaceValue op v` (the empty PlaceValue = x's value).
            const Value* saved = std::exchange(place_value, target);
            Value v = eval(*st.expr);
            place_value = saved;
            *target = std::move(v);
            return Flow::Normal;
        }
        case Stmt::If:
            if (value(*st.condition) != 0) {
                return st.body ? statement(*st.body) : Flow::Normal;
            }
            return st.otherwise ? statement(*st.otherwise) : Flow::Normal;
        case Stmt::IfLet: {
            Value opt = eval(*st.condition);
            if (opt.bits != 0 && !opt.parts.empty()) {
                (*locals)[st.symbol] = copied(opt.parts[0], st.span);
                return st.body ? statement(*st.body) : Flow::Normal;
            }
            return st.otherwise ? statement(*st.otherwise) : Flow::Normal;
        }
        case Stmt::ConstFor: {
            if (!st.const_for || !generics || !generics->program) {
                fail("`const for` requires a resolved compile-time program context", st.span);
            }
            const Program& prog = *generics->program;
            const auto run_body = [&](Flow& out_flow) -> bool {
                const Flow f = st.body ? statement(*st.body) : Flow::Normal;
                if (f == Flow::Return) {
                    out_flow = Flow::Return;
                    return false;
                }
                if (f == Flow::Break) {
                    return false;
                }
                return true;
            };
            if (st.const_for->kind == Stmt::ConstForInfo::Kind::Variants) {
                const Type target = concrete(st.const_for->target_type);
                const auto en = prog.enumerations ? prog.enumerations->find(target.name)
                                                  : prog.enumerations->end();
                if (!prog.enumerations || en == prog.enumerations->end()) {
                    fail("`const for` enum target was not resolved", st.span);
                }
                const Enumeration* en_ptr = en->second;
                Flow exit_flow = Flow::Normal;
                for (size_t vi = 0; vi < en_ptr->variants.size(); ++vi) {
                    if (en_ptr->variants[vi].inactive) {
                        continue;
                    }
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::Variant;
                    scope.symbol = st.symbol;
                    scope.target_type = target;
                    scope.index = vi;
                    scope.enumeration = en_ptr;
                    scope.variant_index = vi;
                    meta_scopes.push_back(std::move(scope));
                    const bool keep_going = run_body(exit_flow);
                    meta_scopes.pop_back();
                    if (exit_flow == Flow::Return) {
                        return Flow::Return;
                    }
                    if (!keep_going) {
                        break;
                    }
                }
                return Flow::Normal;
            }
            if (st.const_for->kind == Stmt::ConstForInfo::Kind::VariantFields) {
                const MetaScope* parent = find_meta_scope(st.const_for->parent_variant_symbol);
                if (!parent || parent->kind != MetaScope::Kind::Variant || !parent->enumeration) {
                    fail("`v.fields()` requires an enclosing `meta::variants` `const for` loop",
                         st.span);
                }
                // Copy parent values before pushing onto `meta_scopes` (push_back may reallocate).
                const Enumeration* parent_enum = parent->enumeration;
                const size_t parent_vi = parent->variant_index;
                const Type parent_target = parent->target_type;
                const auto& fields = parent_enum->variants[parent_vi].fields;
                Flow exit_flow = Flow::Normal;
                for (size_t fi = 0; fi < fields.size(); ++fi) {
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::VariantField;
                    scope.symbol = st.symbol;
                    scope.param_name = st.const_for->param_name;
                    scope.target_type = parent_target;
                    scope.field_type = fields[fi].type;
                    scope.index = fi;
                    scope.enumeration = parent_enum;
                    scope.variant_index = parent_vi;
                    meta_scopes.push_back(std::move(scope));
                    const bool keep_going = run_body(exit_flow);
                    meta_scopes.pop_back();
                    if (exit_flow == Flow::Return) {
                        return Flow::Return;
                    }
                    if (!keep_going) {
                        break;
                    }
                }
                return Flow::Normal;
            }
            if (st.const_for->kind == Stmt::ConstForInfo::Kind::MethodSig) {
                fail("`m.match_fn*()` cannot run inside a `const fn`", st.span);
            }
            const Type target = concrete(st.const_for->target_type);
            const auto found_st =
                prog.structures ? prog.structures->find(target.name) : prog.structures->end();
            if (!prog.structures || found_st == prog.structures->end()) {
                fail("`const for` record target was not resolved", st.span);
            }
            const Structure* st_ptr = found_st->second;
            if (st.const_for->kind == Stmt::ConstForInfo::Kind::Methods) {
                const auto methods = meta_collect_methods(prog, *st_ptr, generics->site_module);
                Flow exit_flow = Flow::Normal;
                for (size_t i = 0; i < methods.size(); ++i) {
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::Method;
                    scope.symbol = st.symbol;
                    scope.target_type = target;
                    scope.index = i;
                    scope.structure = st_ptr;
                    scope.method = methods[i].fn;
                    scope.method_short_name = methods[i].short_name;
                    meta_scopes.push_back(std::move(scope));
                    const bool keep_going = run_body(exit_flow);
                    meta_scopes.pop_back();
                    if (exit_flow == Flow::Return) {
                        return Flow::Return;
                    }
                    if (!keep_going) {
                        break;
                    }
                }
                return Flow::Normal;
            }
            Flow exit_flow = Flow::Normal;
            for (size_t i = 0; i < st_ptr->fields.size(); ++i) {
                if (!meta_field_visible(*st_ptr, st_ptr->fields[i], generics->site_module)) {
                    continue;
                }
                MetaScope scope;
                scope.kind = MetaScope::Kind::StructField;
                scope.symbol = st.symbol;
                scope.param_name = st.const_for->param_name;
                scope.target_type = target;
                scope.field_type = st_ptr->fields[i].type;
                scope.index = i;
                scope.structure = st_ptr;
                meta_scopes.push_back(std::move(scope));
                const bool keep_going = run_body(exit_flow);
                meta_scopes.pop_back();
                if (exit_flow == Flow::Return) {
                    return Flow::Return;
                }
                if (!keep_going) {
                    break;
                }
            }
            return Flow::Normal;
        }
        case Stmt::While:
            while (value(*st.condition) != 0) {
                const Flow flow = st.body ? statement(*st.body) : Flow::Normal;
                if (flow == Flow::Break) {
                    break;
                }
                if (flow == Flow::Return) {
                    return flow;
                }
            }
            return Flow::Normal;
        case Stmt::Break:
            return Flow::Break;
        case Stmt::Continue:
            return Flow::Continue;
        case Stmt::Return:
            returned = st.expr ? eval(*st.expr) : Value{};
            return Flow::Return;
        case Stmt::Match:
            if (st.expr && st.expr->kind == Expr::Match) {
                const MatchArm* arm = select(*st.expr);
                if (arm->body) {
                    return statement(*arm->body);
                }
                if (arm->expr) {
                    eval(*arm->expr);
                }
                return Flow::Normal;
            }
            break;
        default:
            break;
        }
        fail("this statement cannot run in const fn evaluation", st.span);
    }
};

// The v1 subset check over a checked body: same constructs the Machine runs.
struct Subset {
    const Resolve& resolve;
    const Program* program = nullptr;
    std::optional<std::pair<Span, std::string>> found = std::nullopt;
    // Parameter and `let` / `var` symbols seen so far (bindings precede their uses).
    std::unordered_set<int> locals = {};
    void refuse(Span at, std::string what) {
        if (!found) {
            found.emplace(at, std::move(what));
        }
    }
    void expression(const Expr& e) {
        // Folded scalar constants (integer / bool `constant`, float `floating_constant`) run as
        // values, whatever their spelling (a const item read in the body).
        if (found || e.constant || e.floating_constant) {
            return;
        }
        switch (e.kind) {
        case Expr::Integer:
        case Expr::Boolean:
        case Expr::Null:
        case Expr::OptionalTest:
        case Expr::Name:
            break;
        case Expr::Present:
            if (e.args.size() != 1 || !e.args[0] || !runnable(e.type)) {
                refuse(e.span, "this optional value");
                return;
            }
            break;
        case Expr::PlaceValue:
            if (e.args.size() > 1) {
                refuse(e.span, "this expression");
                return;
            }
            break;
        case Expr::Float:
            break;
        case Expr::Unary:
        case Expr::Binary:
        case Expr::Cast:
            if (!scalar(e.type) || (!e.args.empty() && e.args[0] && !scalar(e.args[0]->type))) {
                refuse(e.span, "a non-scalar operand (const fn v1 operators take integers, "
                               "floats and bools)");
                return;
            }
            break;
        case Expr::Move:
        case Expr::Temporary:
            break;
        case Expr::Member:
            if (e.field_indices.empty() || e.args.empty() || !e.args[0] ||
                !runnable(e.args[0]->type)) {
                refuse(e.span, "this field access");
                return;
            }
            break;
        case Expr::Index:
            if (e.args.size() != 2 || !e.args[0] || e.args[0]->type.form != Type::Array) {
                refuse(e.span, "an index of a non-array value");
                return;
            }
            break;
        case Expr::Call:
            if (is_std_meta_builtin(e, program)) {
                const std::string& method = e.instance_call->generic->name;
                if (method == "Field.name" || method == "Field.index" || method == "Field.offset" ||
                    method == "Field.annotation" || method == "Field.has" || method == "Field.is" ||
                    method == "Variant.name" || method == "Variant.tag" ||
                    method == "Variant.annotation" || method == "Variant.has" ||
                    method == "Method.name" || method == "Method.index" ||
                    method == "Method.arity" || method == "Method.has_receiver" ||
                    method == "Method.annotation" || method == "Method.has" ||
                    method == "Type.name" || method == "Type.annotation" || method == "Type.has") {
                    break;
                }
                refuse(e.span, "`meta::" + method + "` (borrows cannot run inside a `const fn`)");
                return;
            }
            if (!resolve(e)) {
                refuse(e.span, "a call to a function that is not a `const fn`");
                return;
            }
            break;
        case Expr::Initializer:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            if (!runnable(e.type)) {
                refuse(e.span, "a literal of a type const fn v1 cannot hold");
                return;
            }
            break;
        case Expr::PointerMethod:
            // L-7 slice 6: `memory::size_of<T>()` / `align_of<T>()` over a type parameter
            // (a concrete one folded above).
            if (e.text == "type_id" || e.text == "meta_has_hidden" ||
                e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation" ||
                e.text == "distinct_repr" || e.text == "enum_from_raw") {
                return;
            }
            if (e.layout_query && (e.text == "size_of" || e.text == "align_of")) {
                return;
            }
            refuse(e.span, e.layout_query ? "a layout query over a type parameter (const fn v1 "
                                            "answers size_of / align_of per instance)"
                                          : "a pointer operation");
            return;
        case Expr::RawAddress:
        case Expr::Dereference:
            refuse(e.span, "a pointer operation");
            return;
        case Expr::New:
            refuse(e.span, "a heap allocation");
            return;
        case Expr::Variant: // RF2.d.6 (D1098): payload fields walk below
            if (!runnable(e.type)) {
                refuse(e.span, "this enum value");
                return;
            }
            break;
        case Expr::Match:
            if (e.args.empty() || !e.args[0] || !runnable(e.args[0]->type)) {
                refuse(e.span, "a match over a value const fn v1 cannot hold (it matches enums "
                               "and integers)");
                return;
            }
            for (const auto& arm : e.arms) {
                if (arm->wildcard && std::any_of(arm->symbols.begin(), arm->symbols.end(),
                                                 [](int symbol) { return symbol >= 0; })) {
                    refuse(arm->span, "a binding of the whole match value");
                    return;
                }
                locals.insert(arm->symbols.begin(), arm->symbols.end());
                if (arm->guard) {
                    expression(*arm->guard);
                }
                if (arm->body) { // D1107: an `if` arm's statements come before its value
                    statement(*arm->body);
                }
                if (arm->expr) {
                    expression(*arm->expr);
                }
            }
            break;
        default:
            refuse(e.span, "this expression");
            return;
        }
        if (e.kind == Expr::Name && !runnable(e.type)) {
            refuse(e.span, "a value of a type const fn v1 cannot hold (it runs integers, floats, "
                           "bools and structs / arrays of them)");
            return;
        }
        // Folded constants returned above; any other name must be a parameter or local
        // (the Machine reads only those), not a `static` / global.
        if (e.kind == Expr::Name && !locals.contains(e.symbol)) {
            refuse(e.span, "a read of non-constant '" + e.text + "'");
            return;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                expression(*arg);
            }
        }
    }
    void statement(const Stmt& st) {
        if (found) {
            return;
        }
        switch (st.kind) {
        case Stmt::Block:
            if (st.unsafe_block) {
                refuse(st.span, "an `unsafe` block");
                return;
            }
            break;
        case Stmt::Binding:
            locals.insert(st.symbol);
            break;
        case Stmt::IfLet:
            if (!runnable(st.type) || !st.condition || st.condition->type.reference()) {
                refuse(st.span, "a borrowed or non-constant `if let`");
                return;
            }
            locals.insert(st.symbol);
            break;
        case Stmt::ConstFor:
            locals.insert(st.symbol);
            if (st.body) {
                statement(*st.body);
            }
            return;
        case Stmt::Expression:
        case Stmt::If:
        case Stmt::While:
        case Stmt::Return:
        case Stmt::Match: // RF2.d.6: its Expr::Match walks the arms
            break;
        case Stmt::Assign: {
            // A local or a field / element chain rooted at one (slice 4b).
            const Expr* root = st.place.get();
            while (root && (root->kind == Expr::Member || root->kind == Expr::Index) &&
                   !root->args.empty()) {
                root = root->args[0].get();
            }
            if (!root || root->kind != Expr::Name) {
                refuse(st.span, "an assignment through a non-local place (const fn v1 writes "
                                "locals and their fields / elements)");
                return;
            }
            break;
        }
        case Stmt::Break:
        case Stmt::Continue:
            if (!st.label.empty()) {
                refuse(st.span, "a labeled `break` / `continue`");
                return;
            }
            break;
        case Stmt::Defer:
            refuse(st.span, "a `defer`");
            return;
        default:
            refuse(st.span, "this statement");
            return;
        }
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                expression(**e);
            }
        }
        for (const auto& child : st.statements) {
            statement(*child);
        }
        for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
            if (*child) {
                statement(**child);
            }
        }
    }
};

} // namespace

Outcome expression(const Expr& e, const Resolve& resolve, const Generics* generics) {
    Machine machine{resolve};
    machine.generics = generics;
    try {
        Value v = machine.eval(e);
        return {v.bits, std::move(v), {}, {}};
    } catch (const Failure& failure) {
        return {std::nullopt, std::nullopt, failure.why, failure.at};
    }
}

Outcome expression_in(const Expr& e, const Resolve& resolve, const Generics& generics,
                      const Function& instance_of, std::vector<Type> type_args) {
    Machine machine{resolve};
    machine.generics = &generics;
    machine.instance_of = &instance_of;
    machine.instance_args = std::move(type_args);
    try {
        Value v = machine.eval(e);
        return {v.bits, std::move(v), {}, {}};
    } catch (const Failure& failure) {
        return {std::nullopt, std::nullopt, failure.why, failure.at};
    }
}

Outcome call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve,
             const Generics* generics, std::vector<Type> type_args) {
    Machine machine{resolve};
    machine.generics = generics;
    if (!f.generics.empty() && (!generics || type_args.size() != f.generics.size())) {
        return {std::nullopt, std::nullopt,
                "a generic const fn call cannot run here at compile time", f.span};
    }
    try {
        Value v = machine.invoke(f, {args.begin(), args.end()}, f.span, std::move(type_args));
        return {v.bits, std::move(v), {}, {}};
    } catch (const Failure& failure) {
        return {std::nullopt, std::nullopt, failure.why, failure.at};
    }
}

std::optional<std::pair<Span, std::string>>
refused_construct(const Function& f, const Resolve& resolve, const Program* program) {
    Subset subset{resolve, program};
    if (!runnable(f.result)) {
        subset.refuse(f.span, "a result type const fn v1 cannot hold (it returns integers, "
                              "floats, bools and structs / arrays of them)");
    }
    for (const auto& p : f.parameters) {
        if (!runnable(p.type)) {
            subset.refuse(f.span, "a parameter type const fn v1 cannot hold (it takes integers, "
                                  "floats, bools and structs / arrays of them)");
        }
        subset.locals.insert(p.symbol);
    }
    if (f.body) {
        subset.statement(*f.body);
    }
    return subset.found;
}

} // namespace crux::const_eval
