#include "lowering/backend.hpp"

namespace crux::lowering {
std::string Backend::live(int symbol) {
    return "%live" + std::to_string(symbol);
}
Backend::ResourceSlot Backend::local_resource(int symbol, const Type& type) {
    return {place(symbol), locals.at(symbol).live, type};
}
void Backend::drop_at(const Type& type, const Addr& pointer) {
    if (type.needs_cleanup()) {
        fn.call(module.callee(drop_name(type)), {Arg(pointer, types)});
    }
}
void Backend::guarded_drop(const ResourceSlot& resource) {
    auto active = fn.load(resource.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), resource.flag);
    drop_at(resource.type, resource.pointer);
    jump(end);
    begin(end);
}
void Backend::cleanup_from(size_t depth) {
    for (size_t i = scopes.size(); i > depth; --i) {
        for (auto action = scopes[i - 1].rbegin(); action != scopes[i - 1].rend(); ++action) {
            if (action->deferred) {
                cleanup_deferred(*action->deferred);
            } else {
                guarded_drop(action->resource);
            }
        }
    }
}
void Backend::cleanup_deferred(const Stmt& st) {
    const auto& deferred = deferred_calls.at(&st);
    const auto& call = *st.expr;
    auto active = fn.load(deferred.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), deferred.flag);
    // The captured argument slots are fresh copies: Indirect ones are handed over as is.
    std::vector<Arg> captured;
    captured.reserve(call.args.size());
    for (size_t i = 0; i < call.args.size(); ++i) {
        const auto& slot = deferred.arguments[i];
        const auto how = passing(call.args[i]->type);
        if (how == Passing::Indirect) {
            captured.emplace_back(slot, types);
        } else if (how == Passing::Direct) {
            for (auto& leaf : fn.load_leaves(slot)) {
                captured.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : std::move(leaf));
            }
        } else {
            auto value = fn.load(slot);
            if (value.type == types.i1()) {
                value = widen_bool(value);
            }
            captured.emplace_back(std::move(value));
        }
    }
    // The result is discarded; one that needs cleanup is dropped at once.
    const bool owned = call.type.needs_cleanup();
    Addr dest;
    if (returning(call.type) == Passing::Indirect) {
        dest = owned ? owned_temporary(call, false).pointer : deferred.result;
    }
    auto result = invoke(call, captured, dest);
    if (owned) {
        const auto& resource = owned_temporary(call, false);
        if (returning(call.type) == Passing::Direct) {
            fn.store_leaves(result, resource.pointer);
        } else if (dest.ptr.empty()) {
            fn.store(result, resource.pointer);
        }
        drop_at(call.type, resource.pointer);
    }
    jump(end);
    begin(end);
}
void Backend::flush_temporaries() {
    for (auto action = pending_temporaries.rbegin(); action != pending_temporaries.rend();
         ++action) {
        guarded_drop(*action);
    }
    pending_temporaries.clear();
}
void Backend::consume(const Expr& e) {
    if (!e.type.needs_cleanup()) {
        return;
    }
    if (e.kind == Expr::Temporary) {
        fn.store(fn.boolean(false), locals.at(e.symbol).live);
    } else {
        if (e.is_place) {
            throw std::logic_error("internal error: unchecked resource copy reached lowering");
        }
        fn.store(fn.boolean(false), owned_temporary(e).flag);
    }
}
void Backend::local_slot(int symbol, const Type& type) {
    auto& local = locals[symbol];
    local.slot = fn.stack_slot(slot(symbol), ir(type));
    if (type.needs_cleanup()) {
        local.live = fn.flag(live(symbol));
    }
}
// A local that dies within its statement (an `if let` or arm binding, a checker temporary): a
// memory value takes a pooled statement slot, so sibling statements share one; its drop flag
// stays its own.
void Backend::statement_local(int symbol, const Type& type) {
    if (!memory(type)) {
        local_slot(symbol, type);
        return;
    }
    if (locals.count(symbol) != 0) {
        throw std::logic_error("internal error: statement local lowered twice");
    }
    auto& local = locals[symbol];
    local.slot = statement_slot(type);
    if (type.needs_cleanup()) {
        local.live = fn.flag(live(symbol));
    }
}
// The slot that keeps an owned (non-place) value droppable until it is consumed. A memory value
// takes a statement slot: it is consumed or dropped with the statement's pending temporaries. A
// defer's result (`pooled` false) keeps its own slot, since every exit re-emits the call.
const Backend::ResourceSlot& Backend::owned_temporary(const Expr& e, bool pooled) {
    auto found = owned_temporaries.find(&e);
    if (found == owned_temporaries.end()) {
        auto id = std::to_string(owned_temporary_id++);
        ResourceSlot resource{{}, {}, e.type};
        if (pooled && memory(e.type)) {
            resource.pointer = statement_slot(e.type);
        } else {
            resource.pointer = fn.stack_slot("%ot" + id, ir(e.type));
        }
        resource.flag = fn.flag("%otlive" + id);
        found = owned_temporaries.emplace(&e, std::move(resource)).first;
    }
    return found->second;
}
// Evaluates `e` for its effects; a memory value lands in a scratch slot or owned temporary.
void Backend::discard(const Expr& e) {
    if (memory(e.type)) {
        view(e);
    } else {
        expression(e);
    }
}
// Scratch copies never outlive their statement: bindings, assignments, `if let` and match arms
// copy out of them, and borrowed rvalues live in Temporary slots instead. Statement slots die
// with their statement too: an `if let` or arm binding's scope closes inside it, a match
// scrutinee is copied out of or dropped in its arms, and a checker temporary is dropped with the
// statement's pending temporaries (the checker rejects retaining a reference into one). Slots
// taken by an enclosing statement (a match scrutinee, an `if` condition) stay taken while its
// body runs.
void Backend::statement(const Stmt& st) {
    if (fn.ended()) {
        return;
    }
    const auto mark = taken_scratch.size();
    const auto slot_mark = statement_slots.size();
    lower_statement(st);
    release_scratch(mark);
    release_statement_slots(slot_mark);
}
void Backend::lower_statement(const Stmt& st) {
    switch (st.kind) {
    case Stmt::Block:
        scopes.emplace_back();
        for (const auto& child : st.statements) {
            statement(*child);
        }
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
        }
        scopes.pop_back();
        break;
    case Stmt::Binding: {
        local_slot(st.symbol, st.type);
        const auto& local = locals.at(st.symbol);
        if (memory(st.type)) {
            into(*st.expr, local.slot);
        } else {
            fn.store(expression(*st.expr), local.slot);
        }
        consume(*st.expr);
        if (st.type.needs_cleanup()) {
            fn.store(fn.boolean(true), local.live);
            scopes.back().push_back(local_resource(st.symbol, st.type));
        }
        flush_temporaries();
        break;
    }
    case Stmt::Assign: {
        auto target = address(*st.place);
        Value value;
        Addr built;
        const bool in_memory = memory(st.type);
        if (in_memory) {
            // The target is live and may be read by the right side (`p = P{a: p.b, b: p.a}`).
            built = scratch(st.type);
            into(*st.expr, built);
        } else if (st.op == "=") {
            value = expression(*st.expr);
        } else {
            auto old = fn.load(target);
            auto rhs = expression(*st.expr->args[1]);
            value = arithmetic(*st.expr, old, rhs);
        }
        if (st.type.needs_cleanup()) {
            if (st.place->kind == Expr::Name) {
                auto resource = local_resource(st.place->symbol, st.type);
                guarded_drop(resource);
                fn.store(fn.boolean(true), resource.flag);
            } else {
                drop_at(st.type, target);
            }
            consume(*st.expr);
        }
        if (in_memory) {
            copy(target, built);
        } else {
            fn.store(value, target);
        }
        flush_temporaries();
        break;
    }
    case Stmt::Expression:
    case Stmt::Discard:
        discard(*st.expr);
        flush_temporaries();
        break;
    case Stmt::Match:
        discard(*st.expr);
        if (!fn.ended()) {
            flush_temporaries();
        }
        break;
    case Stmt::Defer: {
        auto name = "%defer" + std::to_string(deferred_calls.size());
        DeferredSlot slots{fn.flag(name + ".live"), {}, {}};
        for (size_t i = 0; i < st.expr->args.size(); ++i) {
            slots.arguments.push_back(
                fn.stack_slot(name + ".arg" + std::to_string(i), ir(st.expr->args[i]->type)));
        }
        const auto& result = st.expr->type;
        if (returning(result) == Passing::Indirect && !result.needs_cleanup()) {
            slots.result = fn.stack_slot(name + ".result", ir(result));
        }
        const auto& deferred = deferred_calls.emplace(&st, std::move(slots)).first->second;
        for (size_t i = 0; i < st.expr->args.size(); ++i) {
            into(*st.expr->args[i], deferred.arguments[i]);
        }
        for (const auto& argument : st.expr->args) {
            consume(*argument);
        }
        fn.store(fn.boolean(true), deferred.flag);
        scopes.back().emplace_back(&st);
        flush_temporaries();
        break;
    }
    case Stmt::Return: {
        if (st.expr && memory(st.expr->type)) {
            into(*st.expr, result_slot);
            consume(*st.expr);
            finish_return();
        } else if (st.expr) {
            auto value = expression(*st.expr);
            consume(*st.expr);
            flush_temporaries();
            cleanup_from(0);
            if (st.expr->type.name == "void") {
                fn.ret();
            } else {
                fn.ret(value);
            }
        } else {
            flush_temporaries();
            cleanup_from(0);
            fn.ret();
        }
        fn.set_ended(true);
        break;
    }
    case Stmt::If:
    case Stmt::IfLet: {
        if (st.kind == Stmt::IfLet) {
            statement_local(st.symbol, st.type);
        }
        Value cond;
        if (st.kind == Stmt::IfLet) {
            // The payload is copied before temporaries are flushed, present or not; it only
            // becomes live on the present edge.
            auto optional = view(*st.condition);
            cond = fn.load(fn.field(optional, 0));
            transfer(place(st.symbol), fn.field(optional, 1), st.type);
            consume(*st.condition);
        } else {
            cond = expression(*st.condition);
        }
        flush_temporaries();
        auto yes = label(), no = label(), end = label();
        fn.br(cond, yes, no);
        begin(yes);
        scopes.emplace_back();
        if (st.kind == Stmt::IfLet) {
            if (st.type.needs_cleanup()) {
                auto resource = local_resource(st.symbol, st.type);
                fn.store(fn.boolean(true), resource.flag);
                scopes.back().push_back(std::move(resource));
            }
        }
        statement(*st.body);
        bool a = fn.ended();
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
        }
        scopes.pop_back();
        jump(end);
        begin(no);
        if (st.otherwise) {
            statement(*st.otherwise);
        }
        bool b = fn.ended();
        jump(end);
        if (a && b) {
            fn.set_ended(true);
        } else {
            begin(end);
        }
        break;
    }
    case Stmt::While:
    case Stmt::For: {
        scopes.emplace_back();
        if (st.init) {
            statement(*st.init);
        }
        auto head = label(), body = label(), step = label(), exit = label();
        jump(head);
        begin(head);
        auto cond = st.condition ? expression(*st.condition) : fn.boolean(true);
        flush_temporaries();
        fn.br(cond, body, exit);
        begin(body);
        loops.push_back({exit, step});
        loop_scopes.push_back(scopes.size());
        statement(*st.body);
        jump(step);
        begin(step);
        scopes.emplace_back();
        if (st.increment) {
            statement(*st.increment);
        }
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
        jump(head);
        loops.pop_back();
        loop_scopes.pop_back();
        begin(exit);
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
        break;
    }
    case Stmt::Break:
        flush_temporaries();
        cleanup_from(loop_scopes.back());
        jump(loops.back().first);
        break;
    case Stmt::Continue:
        flush_temporaries();
        cleanup_from(loop_scopes.back());
        jump(loops.back().second);
        break;
    }
}
} // namespace crux::lowering
