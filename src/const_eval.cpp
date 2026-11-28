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
    return t.form == Type::Named && t.name != "void" &&
           (scalar(t) || t.string_view() || (!t.integer() && !t.floating()));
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

    Type concrete(const Type& t) const {
        return instance_of ? generics->substitute(*instance_of, instance_args, t) : t;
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
                const Type target = generics ? concrete(e.cast_type) : e.cast_type;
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
                return eval(*arm->expr);
            }
            fail("this match arm has no value in const fn evaluation", e.span);
        default:
            break;
        }
        fail("this expression is not a compile-time value", e.span);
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
        case Expr::Name:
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
            if (e.text == "type_id") {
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
                for (const E* part : {&arm->guard, &arm->expr}) {
                    if (*part) {
                        expression(**part);
                    }
                }
                if (arm->body) {
                    statement(*arm->body);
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

std::optional<std::pair<Span, std::string>> refused_construct(const Function& f,
                                                              const Resolve& resolve) {
    Subset subset{resolve};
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
