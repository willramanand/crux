#include "cairn.hpp"

#include <charconv>
#include <cmath>
#include <limits>

namespace cairn {
namespace {
Type resolve_type(Program& program, Unit& unit, const Type& type, Span span) {
    if (type.form == Type::Optional) {
        auto element = resolve_type(program, unit, *type.element, span);
        if (element.name == "void") {
            unit.source->fail("E0102", "optional payload must be a value type", span);
        }
        return Type::compose(Type::Optional, std::move(element));
    }
    if (type.form != Type::Named) {
        unit.source->fail("E0901", "ownership and reference types are not implemented", span);
    }
    if (type.bits() || type.name == "void") {
        return type;
    }
    Module* target = &unit.module;
    std::string member = type.name;
    auto dot = member.find('.');
    if (dot != std::string::npos) {
        auto alias = member.substr(0, dot);
        auto imported = unit.imports.find(alias);
        if (imported == unit.imports.end()) {
            unit.source->fail("E0110", "unknown module alias '" + alias + "'", span);
        }
        target = &program.units[imported->second]->module;
        member = member.substr(dot + 1);
    }
    auto found = program.structures->find(target->name + "." + member);
    if (found == program.structures->end()) {
        unit.source->fail("E0100", "unknown type '" + type.name + "'", span);
    }
    if (target != &unit.module && !found->second->public_symbol) {
        unit.source->fail("E0111", "type '" + type.name + "' is private to module " + target->name,
                          span);
    }
    return found->second->type;
}

struct Binding {
    Type type;
    int id;
    bool mut;
    std::optional<Wide> constant;
    std::optional<double> floating_constant = {};
};
class Checker {
    Source& s;
    Module& module;
    Unit& unit;
    Program& program;
    std::map<std::string, Function*> functions;
    std::vector<std::map<std::string, Binding>> scopes{1};
    int next_id = 0, loops = 0;
    Type result;
    std::pair<const Field*, size_t> field(const Type& type, const std::string& name, Span span) {
        auto found = program.structures->find(type.name);
        if (found == program.structures->end()) {
            s.fail("E0102", "type '" + type.name + "' has no fields", span);
        }
        const auto& structure = *found->second;
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            const auto& f = structure.fields[i];
            if (f.name == name) {
                if (!f.public_symbol && structure.module_name != module.name) {
                    s.fail("E0111",
                           "field '" + name + "' is private to module " + structure.module_name,
                           span);
                }
                return {&f, i};
            }
        }
        s.fail("E0100", "unknown field '" + name + "' on " + type.name, span);
    }
    std::pair<Module*, std::string> qualified(const std::string& name, Span span) {
        auto dot = name.find('.');
        auto alias = name.substr(0, dot), member = name.substr(dot + 1);
        for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
            if (i->contains(alias)) {
                s.fail("E0102", "binding '" + alias + "' is not a module", span);
            }
        }
        auto import = unit.imports.find(alias);
        if (import == unit.imports.end()) {
            s.fail("E0110", "unknown module alias '" + alias + "'", span);
        }
        if (member.find('.') != std::string::npos) {
            s.fail("E0110", "module access requires alias.symbol", span);
        }
        return {&program.units[import->second]->module, member};
    }
    Function* find_function(const std::string& name, Span span) {
        if (name.find('.') == std::string::npos) {
            auto it = functions.find(name);
            return it == functions.end() ? nullptr : it->second;
        }
        auto [target, member] = qualified(name, span);
        for (auto& f : target->functions) {
            if (f.name == member) {
                if (!f.public_symbol) {
                    s.fail("E0111", "function '" + name + "' is private to module " + target->name,
                           span);
                }
                return &f;
            }
        }
        return nullptr;
    }
    Binding lookup(const std::string& name, Span span,
                   std::vector<std::pair<Type, size_t>>* projection = nullptr) {
        if (name.find('.') != std::string::npos) {
            auto dot = name.find('.');
            auto root = name.substr(0, dot);
            for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
                auto found = scope->find(root);
                if (found == scope->end()) {
                    continue;
                }
                auto b = found->second;
                while (dot != std::string::npos) {
                    auto begin = dot + 1;
                    dot = name.find('.', begin);
                    auto [f, index] = field(b.type, name.substr(begin, dot - begin), span);
                    if (projection) {
                        projection->emplace_back(b.type, index);
                    }
                    b.type = f->type;
                    b.constant.reset();
                    b.floating_constant.reset();
                }
                return b;
            }
            auto [target, member] = qualified(name, span);
            for (const auto& c : target->constants) {
                if (c.name == member) {
                    if (!c.public_symbol) {
                        s.fail("E0111",
                               "constant '" + name + "' is private to module " + target->name,
                               span);
                    }
                    return {c.type, c.symbol, false, c.expr->constant, c.expr->floating_constant};
                }
            }
            s.fail("E0100", "unknown constant '" + name + "'", span);
        }
        for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
            if (i->contains(name)) {
                return i->at(name);
            }
        }
        s.fail("E0100", "unknown binding '" + name + "'", span);
    }
    int bind(const std::string& name, const Type& type, bool mut, Span span,
             std::optional<Wide> constant = {}, std::optional<double> floating_constant = {}) {
        if (type.name == "void") {
            s.fail("E0102", "void cannot be used as a value type", span);
        }
        if (scopes.back().contains(name)) {
            s.fail("E0101", "duplicate name in the same block: '" + name + "'", span);
        }
        int id = next_id++;
        scopes.back()[name] = {type, id, mut, constant, floating_constant};
        return id;
    }
    void coerce(E& e, const Type& target) {
        if (e->type == target) {
            return;
        }
        if (e->type.integer() && target.integer() && e->type.signed_int() == target.signed_int() &&
            e->type.bits() < target.bits()) {
            auto cast = std::make_unique<Expr>();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->constant = e->constant;
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        s.fail("E0102",
               "expected " + target.name + ", found " + e->type.name +
                   "; use an explicit checked 'as' conversion",
               e->span);
    }
    Wide integer(const Expr& e, const Type& t, bool negative = false) {
        std::string digits = e.text;
        unsigned base = 10;
        size_t i = 0;
        if (digits.starts_with("0x")) {
            base = 16;
            i = 2;
        } else if (digits.starts_with("0b")) {
            base = 2;
            i = 2;
        }
        if (i == digits.size()) {
            s.fail("E0003", "integer literal requires digits", e.span);
        }
        Wide limit = negative ? -minimum(t) : maximum(t), value = 0;
        bool previous_digit = false;
        for (; i < digits.size(); ++i) {
            char c = digits[i];
            if (c == '_') {
                if (!previous_digit || i + 1 == digits.size()) {
                    s.fail("E0003", "numeric separators must occur between digits", e.span);
                }
                previous_digit = false;
                continue;
            }
            unsigned d = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                         : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                         : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                                : 99;
            if (d >= base) {
                s.fail("E0003", "invalid digit in integer literal", e.span);
            }
            if (value > (limit - static_cast<Wide>(d)) / base || static_cast<Wide>(d) > limit) {
                s.fail("E0501", "integer literal is outside the range of " + t.name, e.span);
            }
            value = value * base + d;
            previous_digit = true;
        }
        return negative ? -value : value;
    }
    bool floating_literal(const E& e) {
        return e->kind == Expr::Float || (e->kind == Expr::Unary && floating_literal(e->args[0]));
    }
    double floating(const Expr& e, const Type& target) {
        if (e.text.starts_with("0x") || e.text.starts_with("0b")) {
            bool binary = e.text.starts_with("0b");
            std::string digits;
            bool previous = false;
            for (size_t i = 2; i < e.text.size(); ++i) {
                char c = e.text[i];
                if (c == '_') {
                    if (!previous || i + 1 == e.text.size()) {
                        s.fail("E0003", "numeric separators must occur between digits", e.span);
                    }
                    previous = false;
                    continue;
                }
                bool valid = binary ? (c == '0' || c == '1')
                                    : ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                       (c >= 'A' && c <= 'F'));
                if (!valid) {
                    s.fail("E0003", "invalid integer literal digit", e.span);
                }
                digits += c;
                previous = true;
            }
            if (digits.empty()) {
                s.fail("E0003", "integer literal requires digits", e.span);
            }
            if (binary) {
                std::string hex;
                for (size_t end = digits.size(); end > 0;) {
                    size_t begin = end > 4 ? end - 4 : 0;
                    unsigned value = 0;
                    for (size_t i = begin; i < end; ++i) {
                        value = value * 2 + static_cast<unsigned>(digits[i] - '0');
                    }
                    hex += "0123456789abcdef"[value];
                    end = begin;
                }
                std::reverse(hex.begin(), hex.end());
                digits = std::move(hex);
            }
            double value = 0;
            if (target.name == "f32") {
                float rounded = 0;
                auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                                              std::chars_format::hex);
                if (parsed.ec != std::errc{}) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
                value = rounded;
            } else {
                auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value,
                                              std::chars_format::hex);
                if (parsed.ec != std::errc{}) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
            }
            return value;
        }
        std::string digits;
        for (size_t i = 0; i < e.text.size(); ++i) {
            if (e.text[i] == '_') {
                if (i == 0 || i + 1 == e.text.size() || e.text[i - 1] < '0' ||
                    e.text[i - 1] > '9' || e.text[i + 1] < '0' || e.text[i + 1] > '9') {
                    s.fail("E0003", "numeric separators must occur between digits", e.span);
                }
            } else {
                digits += e.text[i];
            }
        }
        double value = 0;
        auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value,
                                      std::chars_format::general);
        if (parsed.ptr != digits.data() + digits.size() ||
            parsed.ec == std::errc::invalid_argument) {
            s.fail("E0003", "invalid floating literal", e.span);
        }
        if (parsed.ec == std::errc::result_out_of_range) {
            // from_chars reports both underflow and overflow. IEEE underflow rounds to zero.
            auto exponent_at = digits.find_first_of("eE");
            auto mantissa = digits.substr(0, exponent_at);
            auto dot = mantissa.find('.');
            int64_t before = static_cast<int64_t>(dot == std::string::npos ? mantissa.size() : dot),
                    leading = 0, exponent = 0;
            for (char c : mantissa) {
                if (c == '.') {
                    continue;
                }
                if (c != '0') {
                    break;
                }
                ++leading;
            }
            if (exponent_at != std::string::npos) {
                size_t i = exponent_at + 1;
                bool negative = digits[i] == '-';
                if (digits[i] == '-' || digits[i] == '+') {
                    ++i;
                }
                for (; i < digits.size(); ++i) {
                    exponent = std::min<int64_t>(int64_t{16} * 1024 * 1024,
                                                 exponent * 10 + digits[i] - '0');
                }
                if (negative) {
                    exponent = -exponent;
                }
            }
            if (before - leading - 1 + exponent >= 0) {
                s.fail("E0501", "floating literal is out of range", e.span);
            }
            value = 0.0;
        }
        if (target.name == "f32") {
            float rounded = 0;
            auto conversion = std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                                              std::chars_format::general);
            if (conversion.ec == std::errc::result_out_of_range) {
                if (std::abs(value) > std::numeric_limits<float>::max()) {
                    s.fail("E0501", "floating literal is out of range for f32", e.span);
                }
                value = round_floating(value, target);
            } else {
                value = rounded;
            }
        }
        return value;
    }
    std::optional<Type> hint(const E& e) {
        if (e->kind == Expr::Boolean) {
            return Type{"bool"};
        }
        if (e->kind == Expr::Name) {
            return lookup(e->text, e->span).type;
        }
        if (e->kind == Expr::Call) {
            auto f = find_function(e->text, e->span);
            if (f) {
                return f->result;
            }
        }
        if (e->kind == Expr::Cast) {
            return resolve_type(program, unit, e->cast_type, e->span);
        }
        if (e->kind == Expr::Initializer && !e->text.empty()) {
            return resolve_type(program, unit, Type{e->text}, e->span);
        }
        if (e->kind == Expr::Member) {
            auto base = hint(e->args[0]);
            if (base) {
                return field(*base, e->text, e->span).first->type;
            }
        }
        if (e->kind == Expr::Unary) {
            return e->text == "!" ? std::optional<Type>{Type{"bool"}} : hint(e->args[0]);
        }
        if (e->kind == Expr::Binary) {
            auto op = e->text;
            if (op == "??") {
                auto left = hint(e->args[0]);
                return left && left->form == Type::Optional ? std::optional<Type>{*left->element}
                                                            : hint(e->args[1]);
            }
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
                op == "&&" || op == "||") {
                return Type{"bool"};
            }
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            if (a && b && a->integer() && b->integer() && a->signed_int() == b->signed_int()) {
                return a->bits() > b->bits() ? a : b;
            }
            return a ? a : b;
        }
        return {};
    }
    Wide fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
        Wide v = 0, low = minimum(t), high = maximum(t);
        auto invalid = [&] {
            s.fail("E0501", "invalid constant arithmetic: '" + op + "' for " + t.name, span);
        };
        if (op == "+") {
            v = a + b;
        } else if (op == "-") {
            v = a - b;
        } else if (op == "*") {
            // Bound magnitudes before multiplication: even u64*u64 never overflows the host Wide.
            Wide aa = a < 0 ? -a : a, bb = b < 0 ? -b : b, limit = (a < 0) != (b < 0) ? -low : high;
            if (bb && aa > limit / bb) {
                invalid();
            }
            v = a * b;
        } else if (op == "/" || op == "%") {
            if (b == 0 || (a == low && b == -1 && t.signed_int())) {
                invalid();
            }
            v = op == "/" ? a / b : a % b;
        } else if (op == "<<" || op == ">>") {
            if (b < 0 || b >= t.bits()) {
                invalid();
            }
            Wide mask = (Wide{1} << t.bits()) - 1;
            if (op == "<<") {
                v = ((a & mask) << static_cast<int>(b)) & mask;
                if (t.signed_int() && v > high) {
                    v -= Wide{1} << t.bits();
                }
            } else {
                v = a >> static_cast<int>(b);
            }
        } else if (op == "&") {
            v = a & b;
        } else if (op == "|") {
            v = a | b;
        } else if (op == "^") {
            v = a ^ b;
        } else if (op == "==") {
            return a == b;
        } else if (op == "!=") {
            return a != b;
        } else if (op == "<") {
            return a < b;
        } else if (op == "<=") {
            return a <= b;
        } else if (op == ">") {
            return a > b;
        } else if (op == ">=") {
            return a >= b;
        } else if (op == "&&") {
            return a && b;
        } else if (op == "||") {
            return a || b;
        }
        if (v < low || v > high) {
            invalid();
        }
        return v;
    }
    void expression(E& e, std::optional<Type> expected = {}) {
        // Presence is contextual: a fresh/copyable payload can initialize its optional type.
        // Existing optionals retain their identity rather than being silently unwrapped or widened.
        if (expected && expected->form == Type::Optional && e->kind != Expr::Null) {
            auto natural = hint(e);
            if (!natural || natural->form != Type::Optional || *natural == *expected->element) {
                expression(e, *expected->element);
                auto present = std::make_unique<Expr>();
                present->kind = Expr::Present;
                present->span = e->span;
                present->type = *expected;
                present->args.push_back(std::move(e));
                e = std::move(present);
                return;
            }
        }
        switch (e->kind) {
        case Expr::Null:
            if (!expected || expected->form != Type::Optional) {
                s.fail("E0102", "null requires an expected optional type", e->span);
            }
            e->type = *expected;
            break;
        case Expr::Present:
        case Expr::OptionalTest:
            throw std::logic_error("internal error: expression checked twice");
        case Expr::Integer:
            if (expected && expected->floating()) {
                e->type = *expected;
                e->floating_constant = floating(*e, e->type);
            } else {
                e->type = expected && expected->integer() ? *expected : Type{"i32"};
                e->constant = integer(*e, e->type);
            }
            break;
        case Expr::Float:
            e->type = expected && expected->floating() ? *expected : Type{"f64"};
            e->floating_constant = floating(*e, e->type);
            break;
        case Expr::Boolean:
            e->type = Type{"bool"};
            e->constant = e->text == "true";
            break;
        case Expr::Name: {
            const auto& b = lookup(e->text, e->span, &e->projection);
            e->type = b.type;
            e->symbol = b.id;
            e->constant = b.constant;
            e->floating_constant = b.floating_constant;
            break;
        }
        case Expr::Initializer: {
            if (!e->text.empty()) {
                e->type = resolve_type(program, unit, Type{e->text}, e->span);
            } else if (expected) {
                e->type = *expected;
            } else {
                s.fail("E0102", "unnamed initializer requires an expected nominal struct type",
                       e->span);
            }
            auto found = program.structures->find(e->type.name);
            if (found == program.structures->end()) {
                s.fail("E0102", "initializer requires a nominal struct type", e->span);
            }
            const auto& structure = *found->second;
            std::set<size_t> seen;
            for (size_t i = 0; i < e->args.size(); ++i) {
                auto [f, index] = field(e->type, e->field_names[i], e->args[i]->span);
                if (!seen.insert(index).second) {
                    s.fail("E0101", "duplicate initializer field '" + f->name + "'",
                           e->args[i]->span);
                }
                e->field_indices.push_back(index);
                expression(e->args[i], f->type);
            }
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                if (!seen.contains(i)) {
                    s.fail("E0103",
                           "missing required initializer field '" + structure.fields[i].name + "'",
                           e->span);
                }
            }
            break;
        }
        case Expr::Member: {
            expression(e->args[0]);
            auto [f, index] = field(e->args[0]->type, e->text, e->span);
            e->type = f->type;
            e->field_indices.push_back(index);
            break;
        }
        case Expr::Call: {
            // A local with this name shadows the module function, but is not callable.
            for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
                if (i->contains(e->text)) {
                    s.fail("E0102", "binding '" + e->text + "' is not callable", e->span);
                }
            }
            auto function = find_function(e->text, e->span);
            if (!function) {
                s.fail("E0100", "unknown function '" + e->text + "'", e->span);
            }
            auto& f = *function;
            e->link_name = f.link_name;
            if (e->args.size() != f.parameters.size()) {
                s.fail("E0102", "wrong argument count for '" + e->text + "'", e->span);
            }
            for (size_t i = 0; i < e->args.size(); ++i) {
                expression(e->args[i], f.parameters[i].type);
            }
            e->type = f.result;
            break;
        }
        case Expr::Cast: {
            expression(e->args[0]);
            e->type = resolve_type(program, unit, e->cast_type, e->span);
            if (!e->type.numeric() || !e->args[0]->type.numeric()) {
                s.fail("E0102", "'as' requires numeric types", e->span);
            }
            if (e->args[0]->constant) {
                auto value = *e->args[0]->constant;
                if (e->type.floating()) {
                    e->floating_constant = integer_to_floating(value, e->type);
                } else {
                    if (value < minimum(e->type) || value > maximum(e->type)) {
                        s.fail("E0501", "constant checked cast is out of range", e->span);
                    }
                    e->constant = value;
                }
            } else if (e->args[0]->floating_constant) {
                double value = *e->args[0]->floating_constant;
                if (e->type.integer()) {
                    if (!floating_in_integer_range(value, e->type)) {
                        s.fail("E0501",
                               "constant float-to-integer cast is non-finite or out of range",
                               e->span);
                    }
                    e->constant = static_cast<Wide>(value);
                } else {
                    if (e->type.name == "f32" && std::isfinite(value) &&
                        std::abs(value) > std::numeric_limits<float>::max()) {
                        s.fail("E0501", "constant floating cast is out of range", e->span);
                    }
                    e->floating_constant = round_floating(value, e->type);
                }
            }
            break;
        }
        case Expr::Unary: {
            Type target =
                e->text == "!" ? Type{"bool"}
                : expected && expected->numeric()
                    ? *expected
                    : hint(e->args[0]).value_or(Type{floating_literal(e->args[0]) ? "f64" : "i32"});
            if (e->text == "-" && e->args[0]->kind == Expr::Integer && target.integer()) {
                e->type = target;
                e->constant = integer(*e->args[0], target, true);
                e->args[0]->type = std::move(target);
                break;
            }
            expression(e->args[0], target);
            e->type = e->args[0]->type;
            if (e->text == "!" && e->type.name != "bool") {
                s.fail("E0102", "logical negation requires bool", e->span);
            }
            if (e->text != "!" && !e->type.numeric()) {
                s.fail("E0102", "numeric unary operator requires a number", e->span);
            }
            if (e->text == "~" && !e->type.integer()) {
                s.fail("E0102", "bitwise complement requires an integer", e->span);
            }
            if (e->args[0]->floating_constant) {
                e->floating_constant = e->text == "-" ? -*e->args[0]->floating_constant
                                                      : *e->args[0]->floating_constant;
            }
            if (e->args[0]->constant) {
                Wide v = *e->args[0]->constant;
                if (e->text == "-") {
                    v = fold("-", 0, v, e->type, e->span);
                } else if (e->text == "!") {
                    v = !v;
                } else if (e->text == "~") {
                    v = e->type.signed_int() ? ~v : (~v) & maximum(e->type);
                }
                e->constant = v;
            }
            break;
        }
        case Expr::Binary: {
            const auto& op = e->text;
            if (op == "??") {
                bool fallback_checked = false;
                if (e->args[0]->kind == Expr::Null) {
                    auto payload = expected;
                    if (!payload) {
                        expression(e->args[1]);
                        fallback_checked = true;
                        payload = e->args[1]->type;
                    }
                    if (payload->name == "void") {
                        s.fail("E0102", "null-default requires a payload value", e->span);
                    }
                    expression(e->args[0], Type::compose(Type::Optional, *payload));
                } else {
                    expression(e->args[0]);
                }
                if (e->args[0]->type.form != Type::Optional) {
                    s.fail("E0102", "null-default left operand must be optional", e->args[0]->span);
                }
                e->type = *e->args[0]->type.element;
                if (!fallback_checked) {
                    expression(e->args[1], e->type);
                }
                break;
            }
            if ((op == "==" || op == "!=") &&
                (e->args[0]->kind == Expr::Null || e->args[1]->kind == Expr::Null)) {
                size_t value_index = e->args[0]->kind == Expr::Null ? 1 : 0;
                expression(e->args[value_index]);
                if (e->args[value_index]->type.form != Type::Optional) {
                    s.fail("E0102", "null comparison requires an optional value", e->span);
                }
                auto value = std::move(e->args[value_index]);
                e->args.clear();
                e->args.push_back(std::move(value));
                e->kind = Expr::OptionalTest;
                e->type = Type{"bool"};
                break;
            }
            bool logical = op == "&&" || op == "||";
            bool compare =
                op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
            bool shift = op == "<<" || op == ">>";
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            Type fallback{floating_literal(e->args[0]) || floating_literal(e->args[1]) ? "f64"
                                                                                       : "i32"};
            Type target = logical ? Type{"bool"}
                          : (!compare && expected && expected->numeric())
                              ? *expected
                              : a.value_or(b.value_or(fallback));
            if (!logical && !shift && a && b && a->integer() && b->integer() &&
                a->signed_int() == b->signed_int() && b->bits() > target.bits()) {
                target = *b;
            }
            expression(e->args[0], target);
            expression(e->args[1], shift ? std::optional<Type>{} : std::optional<Type>{target});
            if (shift && !e->args[1]->type.integer()) {
                s.fail("E0102", "shift count must be an integer", e->args[1]->span);
            }
            if (logical && target.name != "bool") {
                s.fail("E0102", "logical operators require bool", e->span);
            }
            if (!logical && !(compare && (op == "==" || op == "!=") && target.name == "bool") &&
                !target.numeric()) {
                s.fail("E0102", "operator requires numeric operands", e->span);
            }
            if (target.floating() && !compare && op != "+" && op != "-" && op != "*" && op != "/") {
                s.fail("E0102", "operator requires integers", e->span);
            }
            e->type = logical || compare ? Type{"bool"} : target;
            if (e->args[0]->constant && e->args[1]->constant) {
                e->constant =
                    fold(op, *e->args[0]->constant, *e->args[1]->constant, target, e->span);
            }
            if (e->args[0]->floating_constant && e->args[1]->floating_constant) {
                double left = *e->args[0]->floating_constant,
                       right = *e->args[1]->floating_constant;
                if (compare) {
                    if (op == "==") {
                        e->constant = left == right;
                    } else if (op == "!=") {
                        e->constant = left != right;
                    } else if (op == "<") {
                        e->constant = left < right;
                    } else if (op == "<=") {
                        e->constant = left <= right;
                    } else if (op == ">") {
                        e->constant = left > right;
                    } else {
                        e->constant = left >= right;
                    }
                } else {
                    double value = op == "+"   ? left + right
                                   : op == "-" ? left - right
                                   : op == "*" ? left * right
                                               : left / right;
                    e->floating_constant = round_floating(value, target);
                }
            }
            break;
        }
        }
        if (expected) {
            coerce(e, *expected);
        }
    }
    bool statement(Stmt& st, bool own_scope = true) {
        switch (st.kind) {
        case Stmt::Block: {
            if (own_scope) {
                scopes.emplace_back();
            }
            bool returned = false;
            for (auto& child : st.statements) {
                bool r = statement(*child);
                returned = returned || r;
            }
            if (own_scope) {
                scopes.pop_back();
            }
            return returned;
        }
        case Stmt::Binding:
            if (st.annotation) {
                st.annotation = resolve_type(program, unit, *st.annotation, st.span);
            }
            expression(st.expr, st.annotation);
            st.type = st.expr->type;
            st.symbol = bind(st.name, st.type, st.mutable_binding, st.span);
            break;
        case Stmt::Expression:
            expression(st.expr);
            break;
        case Stmt::Assign: {
            auto b = lookup(st.name, st.span, &st.projection);
            if (!b.mut) {
                s.fail("E0104", "cannot assign to immutable binding '" + st.name + "'", st.span);
            }
            st.symbol = b.id;
            st.type = b.type;
            if (st.op != "=") {
                auto bin = std::make_unique<Expr>();
                bin->kind = Expr::Binary;
                bin->text = st.op.substr(0, st.op.size() - 1);
                bin->span = st.span;
                auto name = std::make_unique<Expr>();
                name->kind = Expr::Name;
                name->text = st.name;
                name->span = st.span;
                bin->args.push_back(std::move(name));
                bin->args.push_back(std::move(st.expr));
                st.expr = std::move(bin);
            }
            expression(st.expr, st.type);
            break;
        }
        case Stmt::Return:
            if (st.expr) {
                expression(st.expr, result);
            } else if (result.name != "void") {
                s.fail("E0102", "return requires a " + result.name + " value", st.span);
            }
            return true;
        case Stmt::If: {
            expression(st.condition, Type{"bool"});
            bool a = statement(*st.body), b = st.otherwise ? statement(*st.otherwise) : false;
            return a && b;
        }
        case Stmt::IfLet: {
            expression(st.condition);
            if (st.condition->type.form != Type::Optional) {
                s.fail("E0102", "if let requires an optional scrutinee", st.condition->span);
            }
            scopes.emplace_back();
            st.type = *st.condition->type.element;
            st.symbol = bind(st.name, st.type, false, st.span);
            bool a = statement(*st.body, false);
            scopes.pop_back();
            bool b = st.otherwise ? statement(*st.otherwise) : false;
            return a && b;
        }
        case Stmt::While:
        case Stmt::For:
            scopes.emplace_back();
            if (st.init) {
                statement(*st.init);
            }
            if (st.condition) {
                expression(st.condition, Type{"bool"});
            }
            ++loops;
            statement(*st.body);
            if (st.increment) {
                statement(*st.increment);
            }
            --loops;
            scopes.pop_back();
            break;
        case Stmt::Break:
        case Stmt::Continue:
            if (!loops) {
                s.fail("E0105", "break/continue requires an enclosing loop", st.span);
            }
            break;
        }
        return false;
    }

  public:
    Checker(Program& program, Unit& unit)
        : s(*unit.source), module(unit.module), unit(unit), program(program) {}
    void run(bool executable) {
        for (auto& f : module.functions) {
            if (functions.contains(f.name)) {
                s.fail("E0101", "duplicate function '" + f.name + "'", f.span);
            }
            functions[f.name] = &f;
        }
        for (auto& c : module.constants) {
            if (functions.contains(c.name)) {
                s.fail("E0101", "constant conflicts with function '" + c.name + "'", c.span);
            }
            expression(c.expr, c.type);
            if (!c.expr->constant && !c.expr->floating_constant) {
                s.fail("E0901",
                       "constant requires a scalar constant expression; function evaluation is not "
                       "implemented",
                       c.span);
            }
            c.symbol =
                bind(c.name, c.type, false, c.span, c.expr->constant, c.expr->floating_constant);
        }
        if (executable) {
            auto it = functions.find("main");
            if (it == functions.end()) {
                s.fail("E0107", "executable requires fn main() or fn main(): i32", {0, 0});
            }
            auto& f = *it->second;
            if (!f.parameters.empty() || (f.result.name != "void" && f.result.name != "i32")) {
                s.fail("E0107", "main must take no parameters and return void or i32", f.span);
            }
        }
        for (auto& f : module.functions) {
            scopes.emplace_back();
            result = f.result;
            for (auto& p : f.parameters) {
                p.symbol = bind(p.name, p.type, p.mutable_binding, p.span);
            }
            bool returns = statement(*f.body, false);
            if (f.result.name != "void" && !returns) {
                s.fail("E0108",
                       "non-void function must return on every path (loop termination is not "
                       "inferred)",
                       f.span);
            }
            scopes.pop_back();
        }
    }
};
} // namespace
void check(Program& program, bool executable) {
    // Allocate semantic lookup state after loading. Moving a Program remains allocation-free.
    program.structures = std::make_unique<std::map<std::string, Structure*>>();
    for (auto& unit : program.units) {
        auto& source = *unit->source;
        std::set<std::string> names;
        auto declare = [&](const std::string& name, Span span) {
            if (Type{name}.bits() || name == "void" || !names.insert(name).second) {
                source.fail("E0101", "duplicate or reserved declaration name '" + name + "'", span);
            }
        };
        try {
            for (const auto& import : unit->module.imports) {
                declare(import.alias, import.span);
            }
            for (auto& structure : unit->module.structures) {
                declare(structure.name, structure.span);
                structure.type = Type{unit->module.name + "." + structure.name};
                (*program.structures)[structure.type.name] = &structure;
            }
            for (const auto& constant : unit->module.constants) {
                declare(constant.name, constant.span);
            }
            for (const auto& f : unit->module.functions) {
                declare(f.name, f.span);
            }
        } catch (const Stop&) {
            if (unit.get() != program.units[0].get()) {
                program.units[0]->source->diagnostics.insert(
                    program.units[0]->source->diagnostics.end(), source.diagnostics.begin(),
                    source.diagnostics.end());
            }
            throw;
        }
        for (auto& f : unit->module.functions) {
            f.link_name = "crn_" + unit->module.name + "." + f.name;
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    for (auto& unit : program.units) {
        try {
            for (auto& structure : unit->module.structures) {
                std::set<std::string> fields;
                for (auto& field : structure.fields) {
                    if (!fields.insert(field.name).second) {
                        unit->source->fail("E0101", "duplicate field '" + field.name + "'",
                                           field.span);
                    }
                    field.type = resolve_type(program, *unit, field.type, field.span);
                    if (field.type.name == "void") {
                        unit->source->fail("E0102", "struct fields cannot have type void",
                                           field.span);
                    }
                }
            }
            for (auto& constant : unit->module.constants) {
                constant.type = resolve_type(program, *unit, constant.type, constant.span);
            }
            for (auto& f : unit->module.functions) {
                for (auto& parameter : f.parameters) {
                    parameter.type = resolve_type(program, *unit, parameter.type, parameter.span);
                    if (parameter.type.name == "void") {
                        unit->source->fail("E0102", "parameters cannot have type void",
                                           parameter.span);
                    }
                }
                f.result = resolve_type(program, *unit, f.result, f.span);
            }
        } catch (const Stop&) {
            if (unit.get() != program.units[0].get()) {
                program.units[0]->source->diagnostics.insert(
                    program.units[0]->source->diagnostics.end(), unit->source->diagnostics.begin(),
                    unit->source->diagnostics.end());
            }
            throw;
        }
    }
    // Bound acyclic by-value layouts before LLVM sees them. Pointer/owner recursion is a later
    // feature.
    std::set<std::string> active;
    std::map<std::string, std::pair<size_t, size_t>> layouts;
    std::function<std::pair<size_t, size_t>(const Type&, Source&, Span)> layout;
    layout = [&](const Type& type, Source& source, Span span) -> std::pair<size_t, size_t> {
        if (type.form == Type::Optional) {
            auto [bytes, depth] = layout(*type.element, source, span);
            if (bytes > size_t{1024} * 1024 - 8 || depth >= 64) {
                source.fail("E0002", "prototype aggregate layout exceeds 1 MiB or 64 levels", span);
            }
            return {bytes + 8, depth + 1};
        }
        if (type.bits()) {
            return {8, 0};
        }
        if (active.contains(type.name)) {
            source.fail("E0102", "recursive by-value struct layout involving " + type.name, span);
        }
        if (layouts.contains(type.name)) {
            return layouts.at(type.name);
        }
        if (active.size() >= 64) {
            source.fail("E0002", "prototype aggregate nesting limit is 64", span);
        }
        active.insert(type.name);
        size_t bytes = 0, depth = 1;
        const auto& structure = *program.structures->at(type.name);
        for (const auto& field : structure.fields) {
            auto [field_bytes, field_depth] = layout(field.type, source, span);
            bytes += field_bytes;
            depth = std::max(depth, field_depth + 1);
            if (bytes > size_t{1024} * 1024 || depth > 64) {
                source.fail("E0002", "prototype aggregate layout exceeds 1 MiB or 64 levels", span);
            }
        }
        active.erase(type.name);
        auto result = std::pair{std::max<size_t>(bytes, 8), depth};
        layouts[type.name] = result;
        return result;
    };
    for (size_t index : program.order) {
        auto& unit = *program.units[index];
        try {
            for (const auto& structure : unit.module.structures) {
                layout(structure.type, *unit.source, structure.span);
            }
            Checker(program, unit).run(executable && index == 0);
        } catch (const Stop&) {
            if (index != 0) {
                program.units[0]->source->diagnostics.insert(
                    program.units[0]->source->diagnostics.end(), unit.source->diagnostics.begin(),
                    unit.source->diagnostics.end());
            }
            throw;
        }
    }
}
std::string interface_text(const Module& module) {
    std::ostringstream out;
    out << module.name << '\n';
    for (const auto& structure : module.structures) {
        // Private layout dependencies also affect the representation of public aggregates.
        out << "struct " << structure.name << " public=" << structure.public_symbol
            << " copyable=1 destructor=0 {";
        for (const auto& field : structure.fields) {
            out << field.name << ':' << field.type.name << " public=" << field.public_symbol << ';';
        }
        out << "}\n";
    }
    for (const auto& c : module.constants) {
        if (c.public_symbol) {
            if (c.expr->floating_constant) {
                out << "const " << c.name << ':' << c.type.name << '='
                    << floating_bits(*c.expr->floating_constant) << '\n';
                continue;
            }
            Wide value = *c.expr->constant;
            bool negative = value < 0;
            if (negative) {
                value = -value;
            }
            std::string digits;
            do {
                digits += static_cast<char>('0' + value % 10);
                value /= 10;
            } while (value);
            if (negative) {
                digits += '-';
            }
            std::reverse(digits.begin(), digits.end());
            out << "const " << c.name << ':' << c.type.name << '=' << digits << '\n';
        }
    }
    for (const auto& f : module.functions) {
        if (f.public_symbol) {
            out << "fn " << f.name << '(';
            for (const auto& p : f.parameters) {
                out << p.type.name << ',';
            }
            out << "):" << f.result.name << '\n';
        }
    }
    return out.str();
}
} // namespace cairn
