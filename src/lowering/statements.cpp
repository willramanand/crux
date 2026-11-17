#include "lowering/backend.hpp"

namespace coval::lowering {
std::string Backend::live(int symbol) {
    return "%live" + std::to_string(symbol);
}
Backend::ResourceSlot Backend::local_resource(int symbol, const Type& type) {
    return {place(symbol), live(symbol), type};
}
void Backend::drop_at(const Type& type, const std::string& pointer) {
    if (type.needs_cleanup()) {
        line("call void @" + drop_name(type) + "(ptr " + pointer + ")");
    }
}
void Backend::guarded_drop(const ResourceSlot& resource) {
    auto active = instruction("load i1, ptr " + resource.flag);
    auto yes = label(), end = label();
    line("br i1 " + active + ", label %" + yes + ", label %" + end);
    begin(yes);
    line("store i1 false, ptr " + resource.flag);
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
    auto active = instruction("load i1, ptr " + deferred.flag);
    auto yes = label(), end = label();
    line("br i1 " + active + ", label %" + yes + ", label %" + end);
    begin(yes);
    line("store i1 false, ptr " + deferred.flag);
    // The captured argument slots are fresh copies: Indirect ones are handed over as is.
    std::vector<std::string> captured;
    captured.reserve(call.args.size());
    for (size_t i = 0; i < call.args.size(); ++i) {
        const auto& type = call.args[i]->type;
        if (passing(type) == Passing::Indirect) {
            captured.push_back("ptr " + deferred.arguments[i]);
        } else {
            captured.push_back(ty(type) + ' ' +
                               instruction("load " + ty(type) + ", ptr " + deferred.arguments[i]));
        }
    }
    // The result is discarded; one that needs cleanup is dropped at once.
    const bool owned = call.type.needs_cleanup();
    std::string dest;
    if (passing(call.type) == Passing::Indirect) {
        dest = owned ? owned_temporary(call, false).pointer : deferred.result;
    }
    auto result = invoke(call, captured, dest);
    if (owned) {
        const auto& resource = owned_temporary(call, false);
        if (dest.empty()) {
            line("store " + ty(call.type) + " " + result + ", ptr " + resource.pointer);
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
        line("store i1 false, ptr " + live(e.symbol));
    } else {
        if (e.is_place) {
            throw std::logic_error("internal error: unchecked resource copy reached lowering");
        }
        line("store i1 false, ptr " + owned_temporary(e).flag);
    }
}
void Backend::local_slot(int symbol, const Type& type) {
    fn.frame_slot(slot(symbol), ty(type));
    if (type.needs_cleanup()) {
        fn.frame_flag(live(symbol));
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
    if (pooled_places.count(symbol) != 0) {
        throw std::logic_error("internal error: statement local lowered twice");
    }
    pooled_places.emplace(symbol, statement_slot(type));
    if (type.needs_cleanup()) {
        fn.frame_flag(live(symbol));
    }
}
// The slot that keeps an owned (non-place) value droppable until it is consumed. A memory value
// takes a statement slot: it is consumed or dropped with the statement's pending temporaries. A
// defer's result (`pooled` false) keeps its own slot, since every exit re-emits the call.
const Backend::ResourceSlot& Backend::owned_temporary(const Expr& e, bool pooled) {
    auto found = owned_temporaries.find(&e);
    if (found == owned_temporaries.end()) {
        auto id = std::to_string(owned_temporary_id++);
        ResourceSlot resource{"%ot" + id, "%otlive" + id, e.type};
        if (pooled && memory(e.type)) {
            resource.pointer = statement_slot(e.type);
        } else {
            fn.frame_slot(resource.pointer, ty(e.type));
        }
        fn.frame_flag(resource.flag);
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
        if (memory(st.type)) {
            into(*st.expr, slot(st.symbol));
        } else {
            auto value = expression(*st.expr);
            line("store " + ty(st.type) + " " + value + ", ptr " + slot(st.symbol));
        }
        consume(*st.expr);
        if (st.type.needs_cleanup()) {
            line("store i1 true, ptr " + live(st.symbol));
            scopes.back().push_back(local_resource(st.symbol, st.type));
        }
        flush_temporaries();
        break;
    }
    case Stmt::Assign: {
        auto target = address(*st.place);
        std::string value;
        const bool in_memory = memory(st.type);
        if (in_memory) {
            // The target is live and may be read by the right side (`p = P{a: p.b, b: p.a}`).
            value = scratch(st.type);
            into(*st.expr, value);
        } else if (st.op == "=") {
            value = expression(*st.expr);
        } else {
            auto old = instruction("load " + ty(st.type) + ", ptr " + target);
            auto rhs = expression(*st.expr->args[1]);
            value = arithmetic(*st.expr, old, rhs);
        }
        if (st.type.needs_cleanup()) {
            if (st.place->kind == Expr::Name) {
                guarded_drop(local_resource(st.place->symbol, st.type));
                line("store i1 true, ptr " + live(st.place->symbol));
            } else {
                drop_at(st.type, target);
            }
            consume(*st.expr);
        }
        if (in_memory) {
            copy(target, value, st.type);
        } else {
            line("store " + ty(st.type) + " " + value + ", ptr " + target);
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
        DeferredSlot slots{fn.frame_flag(name + ".live"), {}, {}};
        for (size_t i = 0; i < st.expr->args.size(); ++i) {
            slots.arguments.push_back(
                fn.frame_slot(name + ".arg" + std::to_string(i), ty(st.expr->args[i]->type)));
        }
        const auto& result = st.expr->type;
        if (passing(result) == Passing::Indirect && !result.needs_cleanup()) {
            slots.result = fn.frame_slot(name + ".result", ty(result));
        }
        const auto& deferred = deferred_calls.emplace(&st, std::move(slots)).first->second;
        for (size_t i = 0; i < st.expr->args.size(); ++i) {
            into(*st.expr->args[i], deferred.arguments[i]);
        }
        for (const auto& argument : st.expr->args) {
            consume(*argument);
        }
        line("store i1 true, ptr " + deferred.flag);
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
            line(st.expr->type.name == "void" ? "ret void"
                                              : "ret " + ty(st.expr->type) + " " + value);
        } else {
            flush_temporaries();
            cleanup_from(0);
            line("ret void");
        }
        fn.set_ended(true);
        break;
    }
    case Stmt::If:
    case Stmt::IfLet: {
        if (st.kind == Stmt::IfLet) {
            statement_local(st.symbol, st.type);
        }
        std::string cond;
        if (st.kind == Stmt::IfLet) {
            // The payload is copied before temporaries are flushed, present or not; it only
            // becomes live on the present edge.
            auto optional = view(*st.condition);
            cond = instruction("load i1, ptr " + member(st.condition->type, optional, 0));
            transfer(place(st.symbol), member(st.condition->type, optional, 1), st.type);
            consume(*st.condition);
        } else {
            cond = expression(*st.condition);
        }
        flush_temporaries();
        auto yes = label(), no = label(), end = label();
        line("br i1 " + cond + ", label %" + yes + ", label %" + no);
        begin(yes);
        scopes.emplace_back();
        if (st.kind == Stmt::IfLet) {
            if (st.type.needs_cleanup()) {
                line("store i1 true, ptr " + live(st.symbol));
                scopes.back().push_back(local_resource(st.symbol, st.type));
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
        auto cond = st.condition ? expression(*st.condition) : "true";
        flush_temporaries();
        line("br i1 " + cond + ", label %" + body + ", label %" + exit);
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
} // namespace coval::lowering
