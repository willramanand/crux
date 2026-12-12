// R9 step 4 (docs/architecture/async.md 2.1, D1057): the frontend half of the async transform.
// After the borrow check, each `async fn` body is normalised so every `await` is the whole
// initializer of its own `let $awaitN = await op;` statement (lowering emits one suspension point
// per such statement and nothing else crosses one), then the operation type's frame is laid out:
// a `$state` word plus a value field (and a drop flag when it needs cleanup) per local symbol.
#include "crux.hpp"
#include "diagnostic_render.hpp"

#include <algorithm>
#include <functional>
#include <map>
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
    Program& program;
    Source& source;
    Function& f;
    int next = 0;
    size_t awaits = 0;
    bool defers = false;

    [[noreturn]] void refuse(const std::string& what, Span span) {
        source.fail("E0901",
                    what + " is not implemented yet in an `async fn`; " +
                        "bind the awaited value with `let` first",
                    span);
    }
    // `$awaitN` read back where the `await` stood (moved out when it owns a resource).
    static E read(const Stmt& binding, Span span) {
        auto name = make_expr();
        name->kind = Expr::Name;
        name->text = binding.name;
        name->symbol = binding.symbol;
        name->type = binding.type;
        name->span = span;
        name->is_place = true;
        if (!binding.type.needs_cleanup() && !binding.type.contains_linear()) {
            return name;
        }
        auto moved = make_expr();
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
    // A fresh local `let <name> = value;` (lowering gives it a frame slot like any binding).
    S local(const std::string& name, E value) {
        auto st = make_stmt();
        st->kind = Stmt::Binding;
        st->span = value->span;
        st->name = name + std::to_string(next);
        st->type = value->type;
        st->symbol = next++;
        st->expr = std::move(value);
        return st;
    }
    // D1118: an `if c { .. } else { .. }` expression (text "if", a bool value match) whose arms
    // await; D1124: also an `if let PATTERN = v` or value `match` expression.
    static bool if_awaits(const Expr& e) {
        return e.kind == Expr::Match && !e.statement_match && !e.args.empty() &&
               std::any_of(e.arms.begin(), e.arms.end(),
                           [](const auto& arm) { return arm_awaits(*arm); });
    }
    // An awaiting `if` / `match` expression `e` would lift (not inside another one's arms: those
    // lift into the arm's statements).
    static bool holds_awaiting_if(const Expr& e) {
        if (if_awaits(e)) {
            return true;
        }
        return e.kind != Expr::Match &&
               std::any_of(e.args.begin(), e.args.end(),
                           [](const auto& a) { return a && holds_awaiting_if(*a); });
    }
    // Review 1 (D1118 / D1124): an operand evaluated before a lifted awaiting `if` / `match`
    // stays in place, so it runs after the arms; it is unaffected when no arm can change it:
    // constants, reads of immutable locals (fresh `$await` / `$if` slots included) and their
    // fields (not through `&mut` or a raw pointer).
    static bool inert(const Expr& e) {
        switch (e.kind) {
        case Expr::Integer:
        case Expr::Float:
        case Expr::Boolean:
        case Expr::Null:
            return true;
        case Expr::Name:
            return !e.is_place || !e.mutable_place;
        case Expr::Move:
            return !e.args.empty() && e.args[0]->kind == Expr::Name && inert(*e.args[0]);
        case Expr::Member:
            return !e.args.empty() && e.args[0]->type.form != Type::MutableReference &&
                   !e.args[0]->type.pointer() && inert(*e.args[0]);
        default:
            return static_cast<bool>(e.constant);
        }
    }
    // A copyable operand evaluated before the lifted `if` (`x`, `x + s.v`; no call runs there:
    // an await after a call is refused first) is evaluated into a fresh slot first (`let $argN
    // = x;`), so it keeps its place in the evaluation order.
    static bool copied_read(const Expr& e) {
        return e.type.copyable() && !e.type.needs_cleanup() && e.kind != Expr::Move &&
               !expression_awaits(e);
    }
    // D1118: makes each arm of the awaiting `if` expression `e` suspend in its own statements.
    // The condition is bound first (`let $ifN = c;`), so no temporary of the statement is in
    // flight when an arm suspends; an arm's value that awaits is lifted into the arm's
    // statements (`{ ..; let $awaitN = await op; $awaitN }`), and an `else if` nests the same
    // way. Lowering takes the arm statements in the arm's scope (arm_statements), so each
    // suspension is an ordinary suspension statement.
    // D1124: an `if let PATTERN = v` / `match` scrutinee stays in place (its arms bind into it,
    // as for a `match` statement); a temporary one that owns a resource is refused like there.
    void if_arms(Expr& e, std::vector<S>& before) {
        lift(e.args[0], before, false);
        if (e.text != "if") {
            if (!e.args[0]->is_place && e.args[0]->type.needs_cleanup()) {
                refuse("an `await` in an arm of a `match` on a temporary that owns a resource",
                       e.span);
            }
        } else if (e.args[0]->kind != Expr::Name && e.args[0]->kind != Expr::Boolean) {
            auto condition = local("$if", std::move(e.args[0]));
            e.args[0] = read(*condition, condition->span);
            before.push_back(std::move(condition));
        }
        for (auto& arm : e.arms) {
            if (!arm_awaits(*arm)) {
                continue;
            }
            if (arm->guard && expression_awaits(*arm->guard)) {
                refuse("an `await` in a match guard", arm->guard->span);
            }
            if (arm->body) {
                nested(arm->body);
            }
            if (arm->expr && expression_awaits(*arm->expr)) {
                std::vector<S> value;
                if (if_awaits(*arm->expr)) {
                    if_arms(*arm->expr, value); // `else if`: the nested value stays in place
                } else {
                    lift(arm->expr, value, false);
                }
                if (!arm->body) {
                    arm->body = make_stmt();
                    arm->body->kind = Stmt::Block;
                    arm->body->span = arm->expr->span;
                }
                for (auto& part : value) {
                    arm->body->statements.push_back(std::move(part));
                }
            }
        }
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
            auto st = make_stmt();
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
        if (if_awaits(*e)) {
            if (conditional) {
                refuse("an `await` that runs only on some paths of an expression (`&&`, `||`, "
                       "`??`)",
                       e->span);
            }
            if_arms(*e, before);
            // The value waits in its own slot, so what the statement evaluates around the `if`
            // (`x + if c { await a } else { b }`) runs after the arms, like a lifted `await`.
            auto st = local("$if", std::move(e));
            e = read(*st, st->span);
            before.push_back(std::move(st));
            return;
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
            if (holds_awaiting_if(*a)) {
                // operands_first (`a.f(b)` taking b first): args[1..] run before args[0].
                const bool first = e->operands_first && e->args.size() > 1;
                for (size_t j = 0; j < e->args.size(); ++j) {
                    const bool before_a = first ? (i == 0 ? j > 0 : j > 0 && j < i) : j < i;
                    auto& earlier = e->args[j];
                    if (!before_a || !earlier || inert(*earlier)) {
                        continue;
                    }
                    if (!copied_read(*earlier)) {
                        refuse("an `if` / `match` expression whose arms await, after an operand "
                               "of the same expression its arms may change",
                               a->span);
                    }
                    auto copy = local("$arg", std::move(earlier));
                    earlier = read(*copy, copy->span);
                    before.push_back(std::move(copy));
                }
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
        auto wrapped = make_stmt();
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
            } else if (st->expr && if_awaits(*st->expr)) {
                if_arms(*st->expr, before); // the whole value: it stays in place (D1118)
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
                if (arm->guard && expression_awaits(*arm->guard)) {
                    refuse("an `await` in a `match` guard", arm->guard->span);
                }
                if (arm->expr && arm->body && expression_awaits(*arm->expr)) {
                    refuse("an `await` in a `match` arm value after its statements", arm->span);
                }
                if (arm->expr && !arm->body && expression_awaits(*arm->expr)) {
                    // D1124: `p => await op,` runs as the block arm `p => { discard await op; }`.
                    auto value = make_stmt();
                    const auto& type = arm->expr->type;
                    value->kind = type.form == Type::Named && type.name == "void" ? Stmt::Expression
                                                                                  : Stmt::Discard;
                    value->span = arm->expr->span;
                    value->expr = std::move(arm->expr);
                    arm->body = make_stmt();
                    arm->body->kind = Stmt::Block;
                    arm->body->span = value->span;
                    arm->body->statements.push_back(std::move(value));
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
    // A slot is observable by another thread only if the poll can return pending
    // with the slot live. Keep the first incompatible binding in each lexical
    // scope, even if its only remaining use is cleanup on cancellation.
    struct Conflict {
        std::string name;
        const Type* type;
        ThreadMarker marker;
    };
    std::optional<Conflict> conflict;
    bool transfer = false;
    bool share = false;
    void retain(const std::string& name, const Type& type) {
        if (conflict) {
            return;
        }
        if (transfer && !thread_marker(program, type, ThreadMarker::Transfer)) {
            conflict = Conflict{name, &type, ThreadMarker::Transfer};
        } else if (share && !thread_marker(program, type, ThreadMarker::Share)) {
            conflict = Conflict{name, &type, ThreadMarker::Share};
        }
    }
    void check_child(const Expr& e) {
        retain("awaited operation", e.args[0]->type);
        if (conflict) {
            const auto& [name, type, marker] = *conflict;
            std::string shown = name.starts_with('$') ? "temporary" : name;
            shown += ": " + display_diagnostic_type(program, *type);
            const auto promise = marker == ThreadMarker::Transfer ? "Transfer" : "Share";
            const auto policy =
                marker == ThreadMarker::Transfer ? "@task::local" : "@task::no_share";
            source.fail("E0865",
                        "`" + shown + "` is kept across `await` in an operation that promises " +
                            promise + ". End its scope before suspension or mark the async fn `" +
                            policy + "`",
                        e.span);
        }
    }
    void collect(const Stmt& st, bool arm_scope = false) {
        const auto outer = conflict;
        if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet) && st.symbol >= 0) {
            slot(st.symbol, st.name, st.type);
        }
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                collect(**e);
            }
        }
        if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet) && st.symbol >= 0) {
            // The value of `let x = await child` does not exist while child is pending.
            retain(st.name, st.type);
        }
        for (const auto& inner : st.statements) {
            if (inner) {
                collect(*inner);
            }
        }
        if (st.init) {
            collect(*st.init);
        }
        if (st.body) {
            collect(*st.body);
        }
        if (st.otherwise) {
            conflict = outer;
            collect(*st.otherwise);
        }
        if (st.increment) {
            collect(*st.increment);
        }
        if (st.kind != Stmt::Binding && !arm_scope) {
            conflict = outer;
        }
    }
    void collect(const Expr& e) {
        for (const auto& a : e.args) {
            if (a) {
                collect(*a);
            }
        }
        // A checker temporary dies with its statement, which never spans a suspension.
        if (e.kind == Expr::Await && !f.generator) {
            check_child(e);
        }
        if (e.kind == Expr::Await && !e.args[0]->is_place) {
            slot(e.symbol, "$awaiting", e.args[0]->type);
        }
        for (const auto& arm : e.arms) {
            const auto outer = conflict;
            for (size_t i = 0; i < arm->symbols.size() && i < arm->types.size(); ++i) {
                slot(arm->symbols[i], i < arm->bindings.size() ? arm->bindings[i] : "$arm",
                     arm->types[i]);
                if (arm->symbols[i] >= 0) {
                    retain(i < arm->bindings.size() ? arm->bindings[i] : "$arm", arm->types[i]);
                }
            }
            if (arm->guard) {
                collect(*arm->guard);
            }
            if (arm->body) {
                // In an expression arm the final value remains in the scope of the arm's
                // statements, including an `if` value that can itself suspend.
                collect(*arm->body, true);
            }
            if (arm->expr) {
                collect(*arm->expr);
            }
            conflict = outer;
        }
    }

    // R9 step 5 (D1088): an operation may move after its first poll (no `Pin`, no moved-after-poll
    // check yet), so a frame slot live across a suspension must not hold a loan on the frame
    // itself. Loans reached through a borrowed parameter (`s: &mut Swapchain`) point outside the
    // frame and are fine: the caller's borrow check keeps them alive while the operation lives
    // (the operation is a ref struct holding them). A local holding a borrow is "external" when
    // every value stored into it is; liveness is by position in the lifted body (statement
    // order, loops counted whole), so a loan that dies before the first `await` is accepted.
    std::set<int> parameter_symbols;
    std::map<int, const Type*> slot_types;
    std::map<int, std::vector<const Expr*>> definers; // values stored into a borrowing local
    std::set<int> external_locals;
    std::map<int, size_t> declared, last_use;
    std::map<int, Span> spans; // where a borrowing local is bound
    std::vector<size_t> suspensions;
    std::vector<std::pair<int, Span>> held_by_await; // named ops polled in place / children
    std::vector<std::pair<size_t, size_t>> loops;    // [start, end) of loops that suspend
    size_t position = 0;

    bool borrowing_local(int symbol) const {
        const auto found = slot_types.find(symbol);
        return found != slot_types.end() && !parameter_symbols.contains(symbol) &&
               stores_borrow(*found->second);
    }
    // Whether the loans of value `e` all point outside the frame.
    bool external(const Expr& e) const {
        switch (e.kind) {
        case Expr::Name:
            if (!e.link_name.empty() || e.symbol < 0) {
                return true; // a global / function: static storage
            }
            if (!stores_borrow(e.type)) {
                return true; // a plain value carries no loan
            }
            return parameter_symbols.contains(e.symbol) || external_locals.contains(e.symbol);
        case Expr::Borrow:
        case Expr::Subslice:
            return place_external(*e.args[0]);
        case Expr::Member:
        case Expr::Index:
            return !stores_borrow(e.type) || place_external(e);
        case Expr::Dereference:
            return external(*e.args[0]);
        case Expr::Temporary:
            return e.args.empty() || std::all_of(e.args.begin(), e.args.end(),
                                                 [&](const E& a) { return !a || external(*a); });
        default:
            break;
        }
        if (e.kind == Expr::MethodCall && !e.args.empty() && e.args[0] &&
            !stores_borrow(e.args[0]->type) && e.args[0]->is_place && !place_external(*e.args[0])) {
            return false; // a receiver auto-borrowed from the frame
        }
        for (const auto& a : e.args) {
            if (a && stores_borrow(a->type) && !external(*a)) {
                return false;
            }
        }
        for (const auto& arm : e.arms) {
            if (arm->expr && stores_borrow(arm->expr->type) && !external(*arm->expr)) {
                return false;
            }
        }
        return true;
    }
    // Whether place `e` lies outside the frame (behind a borrowed parameter, or a global).
    bool place_external(const Expr& e) const {
        switch (e.kind) {
        case Expr::Name:
            if (!e.link_name.empty()) {
                return true;
            }
            // A reference names its referent's place (auto-deref); an owned value is the frame.
            return e.type.reference() && external(e);
        case Expr::Member:
        case Expr::Index:
        case Expr::Subslice: {
            const Expr& base = *e.args[0];
            return stores_borrow(base.type) && !base.type.ref_struct() ? external(base)
                                                                       : place_external(base);
        }
        case Expr::Dereference:
            return external(*e.args[0]);
        default:
            return false; // a temporary lives on the poll's stack: never across a suspension
        }
    }
    // What a binding of `value` stores: its own loans, or a borrow of its place.
    bool binding_external(const Expr& value) const {
        return stores_borrow(value.type) ? external(value) : place_external(value);
    }
    void define(int symbol, const Expr* value) {
        if (symbol >= 0 && value) {
            definers[symbol].push_back(value);
        }
    }
    size_t now = 0; // the position uses are noted at
    void note_uses(const Expr& e) {
        each_symbol(e, [&](int s) {
            if (s >= 0) {
                auto [at, added] = last_use.try_emplace(s, now);
                at->second = std::max(at->second, now);
            }
        });
    }
    void mark_expression(const Expr& e) {
        note_uses(e);
        for (const auto& arm : e.arms) {
            for (int s : arm->symbols) {
                declared.try_emplace(s, now);
                define(s, e.args.empty() ? nullptr : e.args[0].get());
            }
            if (arm->body) {
                mark(*arm->body);
            }
        }
    }
    void mark(const Stmt& st) {
        const size_t here = position++;
        now = here;
        switch (st.kind) {
        case Stmt::Binding:
            if (st.expr && st.expr->kind == Expr::Await) {
                const Expr& operand = *st.expr->args[0];
                note_uses(operand);
                suspensions.push_back(here);
                if (operand.is_place) {
                    // Polled in place: the named operation (and its loans) waits in the frame.
                    // Lowering re-evaluates the operand's address after every resume, so each
                    // borrowing local it reads (`await *r`, `await holder.c`) is held too.
                    each_symbol(operand, [&](int s) {
                        if (s >= 0 && borrowing_local(s)) {
                            held_by_await.emplace_back(s, st.span);
                        }
                    });
                } else if (stores_borrow(operand.type) && !external(operand)) {
                    held_by_await.emplace_back(-1, st.span); // the child waits in the frame
                }
                declared.try_emplace(st.symbol, here);
                return;
            }
            if (st.expr) {
                mark_expression(*st.expr);
            }
            declared.try_emplace(st.symbol, here);
            spans.try_emplace(st.symbol, st.span);
            define(st.symbol, st.expr.get());
            return;
        case Stmt::IfLet:
            if (st.condition) {
                mark_expression(*st.condition);
            }
            declared.try_emplace(st.symbol, here);
            spans.try_emplace(st.symbol, st.span);
            define(st.symbol, st.condition.get());
            break;
        case Stmt::Assign: {
            if (st.expr) {
                mark_expression(*st.expr);
            }
            if (st.place) {
                note_uses(*st.place);
                const Expr* root = st.place.get();
                while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                       !root->args[0]->type.reference()) {
                    root = root->args[0].get();
                }
                if (root->kind == Expr::Name) {
                    define(root->symbol, st.expr.get());
                }
            }
            return;
        }
        case Stmt::While:
        case Stmt::For: {
            if (st.init) {
                mark(*st.init);
            }
            const size_t start = position;
            const size_t first_suspension = suspensions.size();
            if (st.body) {
                mark(*st.body);
            }
            if (st.increment) {
                mark(*st.increment);
            }
            // The condition runs again after each pass: its uses sit at the loop's end.
            now = position++;
            if (st.condition) {
                mark_expression(*st.condition);
            }
            if (suspensions.size() > first_suspension) {
                loops.emplace_back(start, position);
            }
            return;
        }
        default:
            for (const E* e : {&st.expr, &st.condition, &st.place}) {
                if (*e) {
                    mark_expression(**e);
                }
            }
            break;
        }
        for (const auto& inner : st.statements) {
            if (inner) {
                mark(*inner);
            }
        }
        for (const S* inner : {&st.init, &st.body, &st.otherwise, &st.increment}) {
            if (*inner) {
                mark(**inner);
            }
        }
    }
    void frame_loans() {
        for (const auto& p : f.parameters) {
            parameter_symbols.insert(p.symbol);
        }
        for (const auto& [symbol, named] : frame) {
            slot_types[symbol] = &named.second;
        }
        mark(*f.body);
        // Greatest fixpoint: a borrowing local stays external while all its stored values are.
        for (const auto& [symbol, type] : slot_types) {
            if (borrowing_local(symbol)) {
                external_locals.insert(symbol);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (auto it = external_locals.begin(); it != external_locals.end();) {
                const auto& values = definers[*it];
                const bool ok = std::all_of(values.begin(), values.end(),
                                            [&](const Expr* v) { return binding_external(*v); });
                if (ok) {
                    ++it;
                } else {
                    it = external_locals.erase(it);
                    changed = true;
                }
            }
        }
        const auto fail = [&](int symbol, Span span) {
            const auto found = std::find_if(frame.begin(), frame.end(),
                                            [&](const auto& slot) { return slot.first == symbol; });
            std::string name = "the awaited operation";
            if (found != frame.end()) {
                name = found->second.first.starts_with('$') ? "a `for` loop's view"
                                                            : "'" + found->second.first + "'";
            }
            source.fail("E0209",
                        name + " holds a borrow of the operation's own frame across an `await`; "
                               "the operation may move once suspended: borrow from a "
                               "parameter instead, or end the borrow before the `await`",
                        span);
        };
        for (const auto& [symbol, span] : held_by_await) {
            if (symbol < 0 || !external_locals.contains(symbol)) {
                fail(symbol, span);
            }
        }
        for (const auto& [symbol, type] : slot_types) {
            if (!borrowing_local(symbol) || external_locals.contains(symbol)) {
                continue;
            }
            const auto decl = declared.find(symbol);
            const auto use = last_use.find(symbol);
            if (decl == declared.end() || use == last_use.end()) {
                continue;
            }
            bool across = std::any_of(suspensions.begin(), suspensions.end(), [&](size_t at) {
                return decl->second < at && at < use->second;
            });
            for (const auto& [first, end] : loops) {
                // A loop that suspends carries a local declared before it into its next pass.
                across =
                    across || (decl->second < first && use->second >= first && use->second < end);
            }
            if (across) {
                const auto at = spans.find(symbol);
                fail(symbol, at == spans.end() ? f.span : at->second);
            }
        }
    }

  public:
    Transform(Program& program, Source& source, Function& f)
        : program(program), source(source), f(f) {}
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
        if (awaits && !f.generator) {
            transfer = thread_marker(program, op.type, ThreadMarker::Transfer);
            share = thread_marker(program, op.type, ThreadMarker::Share);
        }
        for (const auto& p : f.parameters) {
            slot(p.symbol, p.name, p.type);
        }
        collect(*f.body);
        if (awaits > 0) {
            frame_loans();
        }
        // A syntactic move to the left of a nested await executes only after
        // resumption. Check the pending set on the normalized body, even for
        // operations whose only cancellation point is their unpolled state.
        if (std::ranges::any_of(frame, [](const auto& binding) {
                return binding.second.second.contains_linear();
            })) {
            check_frame_cancellation(program, source, f);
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
        for (auto& parameter : poll.parameters) { // poll(self, cx); a gen fn's next(self)
            parameter.symbol = next++;
        }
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

static void transform_bodies(Program& program, bool root_only) {
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t limit =
        root_only ? std::min<size_t>(1, program.units.size()) : program.units.size();
    bool failed = false;
    for (size_t ui = 0; ui < limit; ++ui) {
        auto& unit = program.units[ui];
        AstArenaScope arena_scope(ensure_arena(unit->module).get());
        for (auto& f : unit->module.functions) {
            if (!f.async_function || !f.async_op || !f.async_poll || !f.body ||
                !f.generics.empty()) {
                continue; // R9 s5: a generic body transforms per instance
                          // (async_transform_instance)
            }
            if (unit->snapshot_hydrated) {
                // G5.0: std.cxmod carries the transformed body and laid-out frame (and its
                // layout); transforming again would re-lift the lifted awaits.
                if (!program.nominal_layouts->contains(f.async_op->type.name.str())) {
                    measure_async_frame(program, *f.async_op, *unit->source);
                }
                continue;
            }
            if (!recover(*unit->source, [&] { Transform(program, *unit->source, f).run(); })) {
                failed = true;
                continue;
            }
            done.emplace_back(unit.get(), &f);
        }
    }
    if (failed) {
        throw Stop{};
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
void async_transform(Program& program, bool root_only) {
    if (root_only || program.units.empty()) {
        transform_bodies(program, root_only);
        return;
    }
    with_merged_diagnostics(*program.units.front()->source, program.units,
                            [&] { transform_bodies(program, false); });
}
void async_transform_instance(Program& program, Source& source, Function& f) {
    Transform(program, source, f).run();
    std::set<const Structure*> open;
    open.insert(f.async_op);
    for (const auto& field : f.async_op->fields) {
        if (holds(field.type, *f.async_op, open, program)) {
            source.fail("E0901",
                        "a recursive `async fn` ('" + f.name +
                            "' awaits itself) needs the recursive call boxed: its frame would "
                            "hold itself",
                        f.span);
        }
    }
}
void remeasure_async_frames(Program& program, const std::vector<const Structure*>& extra) {
    // Every concrete frame, after the instance frames got their fields: a frame holding a child
    // instance's operation measured that child's pre-transform stub (R9 s5).
    std::vector<std::pair<const Structure*, Source*>> frames;
    for (auto& unit : program.units) {
        for (const auto& f : unit->module.functions) {
            if (f.async_function && f.async_op && f.async_poll && f.body && f.generics.empty()) {
                frames.emplace_back(f.async_op, unit->source);
            }
        }
    }
    Source* fallback = program.units.empty() ? nullptr : program.units[0]->source;
    for (const auto* op : extra) {
        frames.emplace_back(op, fallback);
    }
    // Concrete structs holding a frame by value (`Task<run$op<Tag>>` slots) measured it stale too.
    std::set<const Structure*> stale;
    for (const auto& [op, source] : frames) {
        stale.insert(op);
    }
    std::vector<std::pair<std::string_view, const Structure*>> extra_frames;
    for (const auto& [name, s] : *program.structures) {
        if (stale.contains(s) || !s->generics.empty() ||
            (s->type.traits && s->type.traits->parametric)) {
            continue;
        }
        for (const auto* op : extra) {
            std::set<const Structure*> open;
            if (std::ranges::any_of(s->fields, [&](const Field& field) {
                    return holds(field.type, *op, open, program);
                })) {
                extra_frames.emplace_back(name, s);
                stale.insert(s);
                break;
            }
        }
    }
    std::ranges::sort(extra_frames, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [name, s] : extra_frames) {
        (void)name;
        frames.emplace_back(s, fallback);
    }
    for (const auto& [op, source] : frames) {
        program.nominal_layouts->erase(op->type.name.str());
        program.nominal_depths->erase(op->type.name.str());
    }
    for (const auto& [op, source] : frames) {
        if (source && !program.nominal_layouts->contains(op->type.name.str())) {
            measure_async_frame(program, *op, *source);
        }
    }
}
} // namespace crux
