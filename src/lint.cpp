// Lints (warnings that never change the exit code): `cruxc check --lint` and the editor.
// L1 slice 3 (D-C219, core-ergonomics.md section 1): W0920, a counting C-style `for` that
// `for (i in a..b)` says the same way, with the rewrite as the diagnostic's fix.

#include "crux.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_set>

namespace crux {
namespace {

bool literal_bound(const Expr& e) {
    if (e.kind == Expr::Unary && e.text == "-" && e.args.size() == 1) {
        return literal_bound(*e.args[0]);
    }
    return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else nullptr.
const Expr* root_name(const Expr* e) {
    while (e) {
        if (e->kind == Expr::Name) {
            return e;
        }
        if ((e->kind == Expr::Member || e->kind == Expr::Dereference || e->kind == Expr::Borrow ||
             e->kind == Expr::Index || e->kind == Expr::Length || e->kind == Expr::PlaceValue) &&
            !e->args.empty()) {
            e = e->args[0].get();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

// The local a non-literal simple bound reads (`n`, `s.n`, `xs.len()`, `b.len()`), else nullptr.
// A len call is rooted at its first argument, not at the call itself.
const Expr* bound_root(const Expr& e) {
    if (e.kind == Expr::Name || e.kind == Expr::Member) {
        return root_name(&e);
    }
    const bool len = e.kind == Expr::Length ||
                     ((e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
                      (e.text == "len" || e.text.ends_with(".len")) && e.args.size() == 1);
    return len && !e.args.empty() ? root_name(e.args[0].get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a local / field
// read, or a `len()` of one. Returns the root local name ("" for a literal), nullopt otherwise.
std::optional<std::string> simple_bound(const Expr& e) {
    if (literal_bound(e)) {
        return std::string{};
    }
    const auto* root = bound_root(e);
    return root ? std::optional<std::string>{root->text} : std::nullopt;
}

// Locals the body may change: assigned places, `&mut` borrows, method receivers.
struct Touched {
    std::vector<std::string> names;
    bool calls = false; // any call: an aliased bound (`&mut`, pointer) may change through it
    void add(const Expr* place) {
        if (const auto* root = root_name(place)) {
            names.push_back(root->text);
        }
    }
    bool has(std::string_view name) const {
        for (const auto& n : names) {
            if (n == name) {
                return true;
            }
        }
        return false;
    }
    void expr(const Expr* e) {
        if (!e) {
            return;
        }
        if (e->kind == Expr::Call || e->kind == Expr::MethodCall) {
            calls = true;
        }
        if ((e->kind == Expr::Borrow && e->text.starts_with("&mut")) ||
            (e->kind == Expr::RawAddress && e->text == "&raw mut") ||
            (e->kind == Expr::MethodCall && !e->args.empty())) {
            add(e->args[0].get());
        }
        for (const auto& a : e->args) {
            expr(a.get());
        }
        for (const auto& arm : e->arms) {
            expr(arm->guard.get());
            expr(arm->expr.get());
            stmt(arm->body.get());
        }
    }
    void stmt(const Stmt* st) {
        if (!st) {
            return;
        }
        if (st->kind == Stmt::Assign) {
            add(st->place.get());
        }
        expr(st->expr.get());
        expr(st->condition.get());
        expr(st->place.get());
        for (const auto& s : st->statements) {
            stmt(s.get());
        }
        stmt(st->body.get());
        stmt(st->otherwise.get());
        stmt(st->init.get());
        stmt(st->increment.get());
    }
};

std::string_view text_of(const Source& source, Span span) {
    if (span.end > source.text.size() || span.start >= span.end) {
        return {};
    }
    return std::string_view{source.text}.substr(span.start, span.end - span.start);
}

struct Linter {
    const Source& source;
    std::vector<Diagnostic>& out;

    void counting_for(const Stmt& st) {
        const auto* init = st.init.get();
        const auto* cond = st.condition.get();
        const auto* step = st.increment.get();
        if (!init || !cond || !step || !st.body || init->kind != Stmt::Binding ||
            !init->mutable_binding || !init->expr || cond->kind != Expr::Binary ||
            (cond->text != "<" && cond->text != "<=") || cond->args.size() != 2 ||
            step->kind != Stmt::Assign || !step->place || !step->expr) {
            return;
        }
        const auto& name = init->name;
        const auto one = [](const Expr& e) {
            return e.kind == Expr::Integer && e.literal == Expr::Literal::Number && e.text == "1";
        };
        const auto named = [&](const Expr& e) { return e.kind == Expr::Name && e.text == name; };
        // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
        const auto& value = *step->expr;
        const bool plus_one = value.kind == Expr::Binary && value.text == "+" &&
                              value.args.size() == 2 && one(*value.args[1]);
        const bool steps_one = step->op == "+="  ? one(value) || plus_one
                               : step->op == "=" ? plus_one && named(*value.args[0])
                                                 : false;
        if (name.starts_with('$') || !named(*cond->args[0]) || !named(*step->place) || !steps_one) {
            return;
        }
        const auto& start = *init->expr;
        const auto& stop = *cond->args[1];
        const auto start_root = simple_bound(start);
        const auto stop_root = simple_bound(stop);
        if (!start_root || !stop_root) {
            return;
        }
        // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
        // the rewrite keeps `i`'s type only when every non-literal bound already has it.
        const auto& type = init->type;
        if (!type.integer()) {
            return;
        }
        const bool start_literal = start_root->empty(), stop_literal = stop_root->empty();
        if (start_literal && stop_literal ? !(type == Type{"i32"})
                                          : (!start_literal && !(start.type == type)) ||
                                                (!stop_literal && !(stop.type == type))) {
            return;
        }
        Touched touched;
        touched.stmt(st.body.get());
        if (touched.has(name) || (!stop_literal && touched.has(*stop_root))) {
            return;
        }
        // A bound read through a mutable reference / pointer can change inside any call that
        // is handed the same reference (`bump(p)` with `p.n`), which the names above miss.
        if (!stop_literal) {
            const auto* root = bound_root(stop);
            if (!root) {
                return;
            }
            const auto& root_type = root->type;
            if (root_type.pointer() || (touched.calls && (root_type.contains_mutable_borrow() ||
                                                          root_type.contains_ref_struct()))) {
                return;
            }
        }
        // The head's parentheses: `(` after `for` (a label comes before it), `)` before the body.
        const auto open = source.text.find('(', st.span.start);
        const auto body = st.body->span.start;
        if (open == std::string::npos || body > source.text.size() || open >= body) {
            return;
        }
        auto close = source.text.rfind(')', body);
        if (close == std::string::npos || close <= open) {
            return;
        }
        const auto first = text_of(source, start.span), last = text_of(source, stop.span);
        if (first.empty() || last.empty()) {
            return;
        }
        std::string fix = "(";
        fix.append(name).append(" in ").append(first);
        fix.append(cond->text == "<=" ? "..=" : "..").append(last).append(")");
        Diagnostic d;
        d.code = "W0920";
        d.message = "counting `for` loop: write `for ";
        d.message.append(fix).append("`");
        d.span = {open, close + 1};
        d.location = source.locate(d.span);
        d.fix = fix;
        out.push_back(std::move(d));
    }
    void stmt(const Stmt* st) {
        if (!st) {
            return;
        }
        if (st->kind == Stmt::For) {
            counting_for(*st);
        }
        for (const auto& s : st->statements) {
            stmt(s.get());
        }
        stmt(st->body.get());
        stmt(st->otherwise.get());
        stmt(st->init.get());
        stmt(st->increment.get());
        lambda(st->expr.get());
        lambda(st->condition.get());
        lambda(st->place.get());
    }
    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void redundant_cast(const Expr& e) {
        const auto operand = text_of(source, e.args[0]->span);
        const auto whole = text_of(source, e.span);
        if (operand.empty() || whole.empty()) {
            return;
        }
        Diagnostic d;
        d.code = "W0921";
        d.message = "redundant `as " + display_type(e.type) + "`: the value already converts here";
        d.span = e.span;
        d.location = source.locate(d.span);
        d.fix = std::string(operand);
        out.push_back(std::move(d));
    }
    // Match arms hold statement bodies.
    void lambda(const Expr* e) {
        if (!e) {
            return;
        }
        if (e->redundant_cast) {
            redundant_cast(*e);
        }
        for (const auto& arm : e->arms) {
            stmt(arm->body.get());
        }
        for (const auto& a : e->args) {
            lambda(a.get());
        }
    }
};

} // namespace

namespace {
bool word_byte(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
// D1105: W0922, an explicit `import` whose binding the module never names. Conservative (no
// false positives): a binding counts as used when its name appears as a word anywhere after
// the import header (bodies, types, comments and doc links, string and interpolation text,
// and every inactive `@target` block, which the check never saw), except right after a `.`
// (a member), or when a method resolved through the imported module (an impl or conformance
// statement there, `Unit::implicit_import_uses`). `pub import` re-exports are never flagged.
// The scan runs only when linting, so builds pay nothing.
void unused_imports(const Program& program, const Unit& unit, std::vector<Diagnostic>& out) {
    const auto& text = unit.source->text;
    const auto& imports = unit.module.imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto written = [&](const Import& import) {
        return !import.alias.empty() && import.alias.front() != '$' &&
               !import.alias.starts_with("__crux") && import.span.start < import.span.end &&
               import.span.end <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports) {
        if (written(import)) {
            header = std::max(header, import.span.end);
        }
    }
    if (header == 0) {
        return;
    }
    std::unordered_set<std::string_view> named;
    const std::string_view all(text);
    for (size_t i = header; i < all.size();) {
        if (!word_byte(all[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < all.size() && word_byte(all[i])) {
            ++i;
        }
        if (std::isdigit(static_cast<unsigned char>(all[start])) || all[start - 1] == '.') {
            continue;
        }
        named.insert(all.substr(start, i - start));
    }
    const auto implicit = [&](size_t dependency) {
        return std::ranges::find(unit.implicit_import_uses, &program.units[dependency]->module) !=
               unit.implicit_import_uses.end();
    };
    for (const auto& import : imports) {
        if (import.public_symbol || !written(import) || named.contains(import.alias)) {
            continue;
        }
        if (const auto module = unit.imports.find(import.alias);
            module != unit.imports.end() &&
            (implicit(module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(
                 program.units[module->second]->module.functions,
                 [](const Function& f) { return f.c_abi == Function::CAbi::Export; }))) {
            continue;
        }
        if (const auto symbol = unit.imported_symbols.find(import.alias);
            symbol != unit.imported_symbols.end() && implicit(symbol->second.unit)) {
            continue;
        }
        std::string spelled;
        for (const char c : import.path) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        Diagnostic d;
        d.code = "W0922";
        d.message = "unused import `" + spelled + "`";
        if (import.alias != spelled.substr(spelled.rfind(':') + 1)) {
            d.message += " (as `" + import.alias + "`)";
        }
        d.span = import.span;
        d.location = unit.source->locate(d.span);
        // A flat import declaration goes whole; one name of a group has no fix (D1105).
        // (A flat import's span is its whole declaration, through the `;`.)
        if (all[import.span.end - 1] == ';') {
            d.fix = std::string{};
        }
        out.push_back(std::move(d));
    }
}
} // namespace
std::vector<Diagnostic> lint(const Program& program, const Source* only) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    const auto& package = program.units[0]->package_id;
    for (const auto& unit : program.units) {
        if (unit->package_id != package || (only && unit->source != only)) {
            continue;
        }
        Linter linter{*unit->source, out};
        for (const auto& f : unit->module.functions) {
            if (!f.instance && !f.poisoned && !f.partial_body) {
                linter.stmt(f.body.get());
            }
        }
        // The shipped std is linted only when it is the package being checked.
        if (!unit->shipped_std || program.units[0]->shipped_std) {
            unused_imports(program, *unit, out);
        }
    }
    return out;
}

} // namespace crux
