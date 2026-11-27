// R9 step 4 (docs/architecture/async.md 2.1, D1057): the frontend half of the async transform.
// After the borrow check, each `async fn` body is normalised so every `await` is the whole
// initializer of its own `let $awaitN = await op;` statement (lowering emits one suspension point
// per such statement and nothing else crosses one), then the operation type's frame is laid out:
// a `$state` word plus a value field (and a drop flag when it needs cleanup) per local symbol.
#include "crux.hpp"

#include <functional>
#include <set>

namespace crux {
namespace {
bool expression_awaits(const Expr& e);
bool statement_awaits(const Stmt& st) {
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e && expression_awaits(**e)) {
            return true;
        }
    }
    for (const auto& inner : st.statements) {
        if (inner && statement_awaits(*inner)) {
            return true;
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*inner && statement_awaits(**inner)) {
            return true;
        }
    }
    return false;
}
bool arm_awaits(const MatchArm& arm) {
    return (arm.guard && expression_awaits(*arm.guard)) ||
           (arm.expr && expression_awaits(*arm.expr)) || (arm.body && statement_awaits(*arm.body));
}
bool expression_awaits(const Expr& e) {
    if (e.kind == Expr::Await) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_awaits(*a)) {
            return true;
        }
    }
    for (const auto& arm : e.arms) {
        if (arm && arm_awaits(*arm)) {
            return true;
        }
    }
    return false;
}
// Whether evaluating `e` runs code with effects that lifting an `await` past it would reorder.
bool expression_calls(const Expr& e) {
    if (e.kind == Expr::Call || e.kind == Expr::MethodCall || e.kind == Expr::New) {
        return true;
    }
    for (const auto& a : e.args) {
        if (a && expression_calls(*a)) {
            return true;
        }
    }
    return !e.arms.empty();
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit);
void each_symbol(const Expr& e, const std::function<void(int)>& visit) {
    visit(e.symbol);
    for (const auto& a : e.args) {
        if (a) {
            each_symbol(*a, visit);
        }
    }
    for (const auto& arm : e.arms) {
        for (int s : arm->symbols) {
            visit(s);
        }
        for (const E* x : {&arm->guard, &arm->expr}) {
            if (*x) {
                each_symbol(**x, visit);
            }
        }
        if (arm->body) {
            each_symbol(*arm->body, visit);
        }
    }
}
void each_symbol(const Stmt& st, const std::function<void(int)>& visit) {
    visit(st.symbol);
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            each_symbol(**e, visit);
        }
    }
    for (const auto& inner : st.statements) {
        if (inner) {
            each_symbol(*inner, visit);
        }
    }
    for (const S* inner : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*inner) {
            each_symbol(**inner, visit);
        }
    }
}

class Transform {
    Source& source;
    Function& f;
    int next = 0;
    size_t awaits = 0;
    bool defers = false;

    [[noreturn]] void refuse(const std::string& what, Span span) {
        source.fail("E0901",
                    what + " is not implemented yet in an `async fn` (R9 v1); " +
                        "bind the awaited value with `let` first",
                    span);
    }
    // `$awaitN` read back where the `await` stood (moved out when it owns a resource).
    static E read(const Stmt& binding, Span span) {
        auto name = std::make_unique<Expr>();
        name->kind = Expr::Name;
        name->text = binding.name;
        name->symbol = binding.symbol;
        name->type = binding.type;
        name->span = span;
        name->is_place = true;
        if (!binding.type.needs_cleanup()) {
            return name;
        }
        auto moved = std::make_unique<Expr>();
        moved->kind = Expr::Move;
        moved->type = binding.type;
        moved->span = span;
        moved->args.push_back(std::move(name));
        return moved;
    }
    // Turns `st` (a Binding or an expression statement whose whole expression is `await op`)
    // into the suspension statement `let <name> = await op;`.
    void suspension(Stmt& st, std::vector<S>& before) {
        lift(st.expr->args[0], before, false);
        if (st.kind != Stmt::Binding) {
            st.kind = Stmt::Binding;
            st.name = "$await" + std::to_string(awaits);
            st.type = st.expr->type;
            st.symbol = next++;
            st.mutable_binding = false;
        }
        st.expr->symbol = next++;
        ++awaits;
    }
    void lift(E& e, std::vector<S>& before, bool conditional) {
        if (!e || !expression_awaits(*e)) {
            return;
        }
        if (e->kind == Expr::Await) {
            if (conditional) {
                refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                       "`??`)",
                       e->span);
            }
            const Span span = e->span;
            auto st = std::make_unique<Stmt>();
            st->kind = Stmt::Binding;
            st->span = span;
            st->name = "$await" + std::to_string(awaits);
            st->type = e->type;
            st->symbol = next++;
            st->expr = std::move(e);
            suspension(*st, before);
            e = read(*st, span);
            before.push_back(std::move(st));
            return;
        }
        for (const auto& arm : e->arms) {
            if (arm_awaits(*arm)) {
                refuse("an `await` inside a `match` expression arm", arm->span);
            }
        }
        const bool short_circuit =
            e->kind == Expr::Binary && (e->text == "&&" || e->text == "||" || e->text == "??");
        bool effects = false;
        for (size_t i = 0; i < e->args.size(); ++i) {
            auto& a = e->args[i];
            if (!a) {
                continue;
            }
            if (effects && expression_awaits(*a)) {
                refuse("an `await` after a call in the same expression", a->span);
            }
            lift(a, before, conditional || (short_circuit && i > 0));
            effects = effects || expression_calls(*a);
        }
    }
    void nested(S& body) {
        if (!body) {
            return;
        }
        if (body->kind == Stmt::Block) {
            block(body->statements);
            return;
        }
        std::vector<S> before;
        statement(body, before);
        if (before.empty()) {
            return;
        }
        auto wrapped = std::make_unique<Stmt>();
        wrapped->kind = Stmt::Block;
        wrapped->span = body->span;
        before.push_back(std::move(body));
        wrapped->statements = std::move(before);
        body = std::move(wrapped);
    }
    void statement(S& st, std::vector<S>& before) {
        switch (st->kind) {
        case Stmt::Block:
            block(st->statements);
            break;
        case Stmt::Binding:
        case Stmt::Expression:
        case Stmt::Discard:
            if (st->expr && st->expr->kind == Expr::Await && !st->destructure_end) {
                suspension(*st, before);
            } else {
                lift(st->expr, before, false);
            }
            break;
        case Stmt::Assign:
            if (st->place && expression_awaits(*st->place)) {
                refuse("an `await` in an assignment's place", st->place->span);
            }
            lift(st->expr, before, false);
            break;
        case Stmt::Return:
            lift(st->expr, before, false);
            break;
        case Stmt::If:
        case Stmt::IfLet:
            lift(st->condition, before, false);
            nested(st->body);
            nested(st->otherwise);
            break;
        case Stmt::While:
        case Stmt::For:
            if (st->init) {
                statement(st->init, before);
            }
            if ((st->condition && expression_awaits(*st->condition)) ||
                (st->increment && statement_awaits(*st->increment))) {
                refuse("an `await` in a loop condition or step", st->span);
            }
            nested(st->body);
            break;
        case Stmt::Match: {
            auto& m = *st->expr;
            if (m.kind != Expr::Match) {
                lift(st->expr, before, false);
                break;
            }
            lift(m.args[0], before, false);
            const auto& scrutinee = *m.args[0];
            for (auto& arm : m.arms) {
                if ((arm->guard && expression_awaits(*arm->guard)) ||
                    (arm->expr && expression_awaits(*arm->expr))) {
                    refuse("an `await` in a `match` guard or expression arm (write the arm as a "
                           "block)",
                           arm->span);
                }
                if (arm->body && statement_awaits(*arm->body) && !scrutinee.is_place &&
                    scrutinee.type.needs_cleanup()) {
                    refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                           arm->span);
                }
                nested(arm->body);
            }
            break;
        }
        case Stmt::Defer:
            defers = true;
            if (statement_awaits(*st)) {
                refuse("an `await` in a `defer`", st->span);
            }
            break;
        default:
            break;
        }
    }
    void block(std::vector<S>& statements) {
        std::vector<S> out;
        out.reserve(statements.size());
        for (auto& st : statements) {
            std::vector<S> before;
            statement(st, before);
            for (auto& b : before) {
                out.push_back(std::move(b));
            }
            out.push_back(std::move(st));
        }
        statements = std::move(out);
    }

    // The frame: every symbol the poll fn binds (lowering's local_slot / statement_local).
    std::vector<std::pair<int, std::pair<std::string, Type>>> frame;
    std::set<int> seen;
    void slot(int symbol, const std::string& name, const Type& type) {
        if (symbol >= 0 && seen.insert(symbol).second) {
            frame.push_back({symbol, {name, type}});
        }
    }
    void collect(const Stmt& st) {
        if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet) && st.symbol >= 0) {
            slot(st.symbol, st.name, st.type);
        }
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                collect(**e);
            }
        }
        for (const auto& inner : st.statements) {
            if (inner) {
                collect(*inner);
            }
        }
        for (const S* inner : {&st.init, &st.body, &st.otherwise, &st.increment}) {
            if (*inner) {
                collect(**inner);
            }
        }
    }
    void collect(const Expr& e) {
        for (const auto& a : e.args) {
            if (a) {
                collect(*a);
            }
        }
        // A checker temporary dies with its statement, which never spans a suspension.
        if (e.kind == Expr::Await && !e.args[0]->is_place) {
            slot(e.symbol, "$awaiting", e.args[0]->type);
        }
        for (const auto& arm : e.arms) {
            for (size_t i = 0; i < arm->symbols.size() && i < arm->types.size(); ++i) {
                slot(arm->symbols[i], i < arm->bindings.size() ? arm->bindings[i] : "$arm",
                     arm->types[i]);
            }
            for (const E* x : {&arm->guard, &arm->expr}) {
                if (*x) {
                    collect(**x);
                }
            }
            if (arm->body) {
                collect(*arm->body);
            }
        }
    }

  public:
    Transform(Source& source, Function& f) : source(source), f(f) {}
    void run() {
        int top = -1;
        const auto highest = [&](int s) { top = std::max(top, s); };
        for (const auto& p : f.parameters) {
            highest(p.symbol);
        }
        each_symbol(*f.body, highest);
        next = top + 1;
        std::vector<S> before;
        statement(f.body, before);
        if (defers && awaits > 0) {
            refuse("`defer`", f.span);
        }
        if (!f.partial_moves.empty() && awaits > 0) {
            refuse("moving a field out of a local (a partial move)", f.span);
        }
        auto& op = *f.async_op;
        op.async_states = awaits;
        for (const auto& p : f.parameters) {
            slot(p.symbol, p.name, p.type);
        }
        collect(*f.body);
        if (awaits > 0) {
            // A frame self-reference breaks when the operation moves after its first poll
            // (D1058 moved-after-poll is not checked yet), so no loan may sit in the frame.
            for (const auto& [symbol, named] : frame) {
                if (stores_borrow(named.second)) {
                    source.fail("E0901",
                                "a borrow held across an `await` ('" + named.first +
                                    "') is not implemented yet (R9 step 5)",
                                f.span);
                }
            }
        }
        op.fields.clear();
        op.async_slots.clear();
        op.fields.reserve(frame.size() * 2 + 1);
        op.async_slots.reserve(frame.size());
        const auto field = [&](const std::string& name, const Type& type) {
            Field made;
            made.name = name;
            made.type = type;
            made.span = f.span;
            op.fields.push_back(std::move(made));
            return op.fields.size() - 1;
        };
        field("$state", Type{"u32"});
        for (const auto& [symbol, named] : frame) {
            const auto& [name, type] = named;
            Structure::AsyncSlot entry;
            entry.symbol = symbol;
            const bool empty = type.form == Type::Named && type.name == "void";
            entry.value = field(name + "$" + std::to_string(symbol), empty ? Type{"u8"} : type);
            if (type.needs_cleanup()) {
                entry.flag = field("$live" + std::to_string(symbol), Type{"bool"});
            }
            op.async_slots.push_back(entry);
        }
        auto& poll = *f.async_poll;
        poll.parameters[0].symbol = next++;
        poll.parameters[1].symbol = next++;
    }
};
// A frame holding its own operation by value (directly or through a child's frame) has no
// finite size: a recursive `async fn` must box the recursive call.
bool holds(const Type& type, const Structure& target, std::set<const Structure*>& open,
           const Program& program) {
    if (type.form == Type::Result) {
        return holds(*type.element, target, open, program) ||
               holds(*type.error, target, open, program);
    }
    if (type.form == Type::Optional || type.form == Type::Array) {
        return holds(*type.element, target, open, program);
    }
    if (type.form != Type::Named) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    const auto* s = found->second;
    if (s == &target) {
        return true;
    }
    if (!open.insert(s).second) {
        return false;
    }
    for (const auto& field : s->fields) {
        if (holds(field.type, target, open, program)) {
            return true;
        }
    }
    return false;
}
} // namespace

void async_transform(Program& program) {
    std::vector<std::pair<Unit*, Function*>> done;
    for (auto& unit : program.units) {
        for (auto& f : unit->module.functions) {
            if (!f.async_function || !f.async_op || !f.async_poll || !f.body) {
                continue;
            }
            Transform(*unit->source, f).run();
            done.emplace_back(unit.get(), &f);
        }
    }
    for (const auto& [unit, f] : done) {
        std::set<const Structure*> open;
        open.insert(f->async_op);
        for (const auto& field : f->async_op->fields) {
            if (holds(field.type, *f->async_op, open, program)) {
                unit->source->fail("E0901",
                                   "a recursive `async fn` ('" + f->name +
                                       "' awaits itself) needs the recursive call boxed: its "
                                       "frame would hold itself",
                                   f->span);
            }
        }
    }
    // Inner frames first does not matter: measure_layout recurses into a child operation.
    for (const auto& [unit, f] : done) {
        measure_async_frame(program, *f->async_op, *unit->source);
    }
}
} // namespace crux
