#include "lowering/backend.hpp"

namespace crux::lowering {
std::string Backend::live(int symbol) {
    return "%live" + std::to_string(symbol);
}
Backend::ResourceSlot Backend::local_resource(int symbol, const Type& type) {
    const auto& local = locals.at(symbol);
    return {place(symbol), local.live, type, local.moved};
}
void Backend::moved_slots(int symbol) {
    if (!partial_moves) {
        return;
    }
    auto first = std::lower_bound(partial_moves->begin(), partial_moves->end(), symbol,
                                  [](const auto& entry, int key) { return entry.first < key; });
    auto& local = locals.at(symbol);
    local.moved.clear();
    for (; first != partial_moves->end() && first->first == symbol; ++first) {
        const auto& path = first->second;
        auto name = live(symbol) + ".moved";
        for (size_t index : path) {
            name += "." + std::to_string(index);
        }
        local.moved.emplace_back(path, fn.flag(name));
    }
}
void Backend::reset_moved(int symbol, const std::vector<size_t>& prefix) {
    auto found = locals.find(symbol);
    if (found == locals.end()) {
        return;
    }
    for (const auto& [path, flag] : found->second.moved) {
        if (path.size() >= prefix.size() &&
            std::equal(prefix.begin(), prefix.end(), path.begin())) {
            fn.store(fn.boolean(false), flag);
        }
    }
}
bool Backend::field_chain(const Expr& place, int& symbol, std::vector<size_t>& path) {
    path.clear();
    const Expr* at = &place;
    for (; at->kind == Expr::Member; at = at->args[0].get()) {
        path.push_back(at->field_indices[0]);
    }
    if (at->kind != Expr::Name || !at->link_name.empty() || path.empty()) {
        return false;
    }
    std::reverse(path.begin(), path.end());
    symbol = at->symbol;
    return true;
}
void Backend::moved_out(const Expr& place) {
    if (!place.type.needs_cleanup()) {
        return;
    }
    int symbol = -1;
    std::vector<size_t> path;
    if (!field_chain(place, symbol, path)) {
        fn.store(fn.boolean(false), locals.at(place.symbol).live);
        return;
    }
    for (const auto& [moved, flag] : locals.at(symbol).moved) {
        if (moved == path) {
            fn.store(fn.boolean(true), flag);
            return;
        }
    }
    throw std::logic_error("internal error: a partial move has no drop flag");
}
// Fields on a moved path are skipped by their flag; an aggregate above a moved field is
// dropped field by field in reverse declaration order, as its drop function would (no custom
// destructor: the checker rejects partial moves out of those, D110).
void Backend::partial_drop(const Type& type, const Addr& pointer, std::vector<size_t>& prefix,
                           const MovedFlags& moved) {
    if (!type.needs_cleanup()) {
        return;
    }
    std::string skip;
    bool nested = false;
    for (const auto& [path, flag] : moved) {
        if (path == prefix) {
            auto keep = label();
            skip = label();
            fn.br(fn.load(flag), skip, keep);
            begin(keep);
        } else if (path.size() > prefix.size() &&
                   std::equal(prefix.begin(), prefix.end(), path.begin())) {
            nested = true;
        }
    }
    if (!nested) {
        drop_at(type, pointer);
    } else {
        const auto& structure = *program.structures->at(type.name);
        for (size_t field = structure.fields.size(); field > 0; --field) {
            const auto& member = structure.fields[field - 1];
            if (member.type.needs_cleanup()) {
                prefix.push_back(field - 1);
                partial_drop(member.type, fn.field(pointer, field - 1), prefix, moved);
                prefix.pop_back();
            }
        }
    }
    if (!skip.empty()) {
        jump(skip);
        begin(skip);
    }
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
    if (resource.moved.empty()) {
        drop_at(resource.type, resource.pointer);
    } else {
        std::vector<size_t> prefix;
        partial_drop(resource.type, resource.pointer, prefix, resource.moved);
    }
    jump(end);
    begin(end);
}
// R4-4: the end of a destructuring `let`: the fields left in the hidden binding (the `..` rest)
// drop now, field by field; the struct destructor never runs (spec 6 destructuring).
void Backend::destructured_drop(int symbol, const Type& type) {
    if (!type.needs_cleanup()) {
        return;
    }
    const auto resource = local_resource(symbol, type);
    auto active = fn.load(resource.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), resource.flag);
    const auto& structure = *program.structures->at(type.name);
    std::vector<size_t> prefix;
    for (size_t field = structure.fields.size(); field > 0; --field) {
        const auto& member = structure.fields[field - 1];
        if (member.type.needs_cleanup()) {
            prefix.push_back(field - 1);
            partial_drop(member.type, fn.field(resource.pointer, field - 1), prefix,
                         resource.moved);
            prefix.pop_back();
        }
    }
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
    const auto* c = c_callee(call);
    for (size_t i = 0; i < call.args.size(); ++i) {
        const auto& slot = deferred.arguments[i];
        const auto how = passing(call.args[i]->type);
        if (c) {
            c_arguments(c->c_params[i], slot, captured); // R6a.6
        } else if (how == Passing::Indirect) {
            captured.emplace_back(slot, types);
        } else if (how == Passing::Direct) {
            for (auto& leaf : fn.load_leaves(slot)) {
                captured.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : leaf);
            }
        } else if (call.args[i]->type.slice()) {
            captured.emplace_back(fn.load(fn.field(slot, 0)));
            captured.emplace_back(fn.load(fn.field(slot, 1)));
        } else {
            auto value = fn.load(slot);
            if (value.type == types.i1()) {
                value = widen_bool(value);
            }
            captured.emplace_back(value);
        }
    }
    // The result is discarded; one that needs cleanup is dropped at once.
    const bool owned = call.type.needs_cleanup();
    Addr dest;
    if (c ? c->c_result.kind == CPass::Kind::Indirect : returning(call.type) == Passing::Indirect) {
        dest = owned ? owned_temporary(call, false).pointer : deferred.result;
    }
    auto result = invoke(call, captured, dest);
    if (owned) {
        const auto& resource = owned_temporary(call, false);
        if (returning(call.type) == Passing::Direct) {
            fn.store_leaves(result, resource.pointer);
        } else if (!dest) {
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
    if (async_local(symbol)) {
        if (type.needs_cleanup()) {
            moved_slots(symbol);
        }
        return;
    }
    auto& local = locals[symbol];
    // A generic R = void local holds nothing; a byte slot keeps the alloca sized (never read).
    // R9 step 4: an empty record, the shape of a void payload field (`task::Poll<void>`).
    local.slot =
        fn.stack_slot(slot(symbol), type.name == "void" ? types.literal({}, false) : ir(type));
    if (type.needs_cleanup()) {
        local.live = fn.flag(live(symbol));
        moved_slots(symbol);
    }
}
// A local that dies within its statement (an `if let` or arm binding, a checker temporary): a
// memory value takes a pooled statement slot, so sibling statements share one; its drop flag
// stays its own.
void Backend::statement_local(int symbol, const Type& type) {
    if (!memory(type) || (async_frame && async_frame->slots.contains(symbol))) {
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
        moved_slots(symbol);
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
namespace {
std::optional<bool> const_bool(const Expr& e) {
    if (e.kind == Expr::Boolean) {
        if (e.constant) {
            return *e.constant != 0;
        }
        return e.text == "true";
    }
    if (e.constant && e.type.name == "bool") {
        return *e.constant != 0;
    }
    if (e.kind == Expr::Unary && e.text == "!" && e.args.size() == 1 && e.args[0]) {
        if (auto inner = const_bool(*e.args[0])) {
            return !*inner;
        }
        return std::nullopt;
    }
    if (e.kind == Expr::Binary && (e.text == "&&" || e.text == "||") && e.args.size() == 2 &&
        e.args[0] && e.args[1]) {
        const auto a = const_bool(*e.args[0]);
        const auto b = const_bool(*e.args[1]);
        if (a && b) {
            return e.text == "&&" ? (*a && *b) : (*a || *b);
        }
    }
    return std::nullopt;
}
} // namespace

void Backend::statement(const Stmt& st) {
    if (fn.ended()) {
        return;
    }
    const auto mark = taken_scratch.size();
    const auto slot_mark = statement_slots.size();
    const DebugRestore at(*this, st.span.start);
    lower_statement(st);
    release_scratch(mark);
    release_statement_slots(slot_mark);
}
void Backend::lower_statement(const Stmt& st) {
    switch (st.kind) {
    case Stmt::Block: {
        // H1.1: one lexical block per body; its cleanup / defer runs at the closing brace.
        const bool scoped = debug() && st.span.end > st.span.start;
        if (scoped) {
            const auto [line, column] = source->position(st.span.start);
            sink.scope_open(line, column);
        }
        scopes.emplace_back();
        for (const auto& child : st.statements) {
            statement(*child);
        }
        if (!fn.ended()) {
            if (scoped) {
                locate_at(st.span.end - 1);
            }
            cleanup_from(scopes.size() - 1);
        }
        scopes.pop_back();
        if (scoped) {
            sink.scope_close();
        }
        break;
    }
    case Stmt::Binding: {
        if (async_frame && st.expr && st.expr->kind == Expr::Await) {
            await_binding(st); // R9 step 4: one suspension point
            break;
        }
        local_slot(st.symbol, st.type);
        const auto& local = locals.at(st.symbol);
        if (debug()) {
            debug_variable(st.name, st.span.start, st.type, local.slot.ptr, 0);
        }
        if (!st.expr) {
            // D1121: set by the `if` statement that follows (the statement form of its `if`
            // initializer); it owns nothing until an arm assigns it.
            if (st.type.needs_cleanup()) {
                fn.store(fn.boolean(false), local.live);
                reset_moved(st.symbol);
                scopes.back().push_back(local_resource(st.symbol, st.type));
            }
            break;
        }
        if (memory(st.type)) {
            into(*st.expr, local.slot);
        } else if (st.type.name == "void") {
            // A generic `let r = f();` instantiated with R = void (`thread::scope` over a void
            // body): the call runs, nothing is stored.
            expression(*st.expr);
        } else {
            fn.store(expression(*st.expr), local.slot);
        }
        consume(*st.expr);
        if (st.type.needs_cleanup()) {
            fn.store(fn.boolean(true), local.live);
            reset_moved(st.symbol);
            scopes.back().push_back(local_resource(st.symbol, st.type));
        }
        flush_temporaries();
        break;
    }
    case Stmt::Assign: {
        // c7 slice 4: `a[i] = v` through `a.index_mut(i)` runs `v` before the place (the borrow
        // engine's order), so the `&mut a` loan starts after the operands are computed.
        const bool late = st.value_first;
        Addr target;
        bool placed = false;
        if (!late) {
            target = address(*st.place);
            placed = true;
        }
        Value value;
        Addr built;
        const bool in_memory = memory(st.type);
        // R4c c7: `a op= b` on a user type is `a = a.op(b)`; its PlaceValue reads `target`.
        const bool operator_call = st.op != "=" && st.expr->kind != Expr::Binary;
        std::optional<Addr> outer = std::exchange(compound_place, std::nullopt);
        const Expr* outer_late = std::exchange(compound_late, nullptr);
        if (operator_call) {
            if (late) {
                compound_late = st.place.get(); // taken when the call reads the old value
            } else {
                compound_place = target;
            }
        }
        if (in_memory) {
            // The target is live and may be read by the right side (`p = P{a: p.b, b: p.a}`).
            built = scratch(st.type);
            into(*st.expr, built);
        } else if (st.op == "=" || operator_call) {
            value = expression(*st.expr);
        } else if (late) {
            auto rhs = expression(*st.expr->args[1]);
            target = address(*st.place);
            placed = true;
            auto old = fn.load(target);
            value = arithmetic(*st.expr, old, rhs);
        } else {
            auto old = fn.load(target);
            auto rhs = expression(*st.expr->args[1]);
            value = arithmetic(*st.expr, old, rhs);
        }
        if (!placed) {
            // The right side ran; the place's address is next (or the call already took it).
            target = late && operator_call && compound_place ? *compound_place : address(*st.place);
        }
        compound_place = outer;
        compound_late = outer_late;
        if (st.type.needs_cleanup()) {
            int symbol = -1;
            std::vector<size_t> path;
            if (st.place->kind == Expr::Name) {
                auto resource = local_resource(st.place->symbol, st.type);
                guarded_drop(resource);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.place->symbol);
            } else if (field_chain(*st.place, symbol, path) && !locals.at(symbol).moved.empty()) {
                // D110: the old field value may be (partly) moved out; it is whole again after.
                const auto moved = locals.at(symbol).moved;
                partial_drop(st.type, target, path, moved);
                reset_moved(symbol, path);
            } else {
                drop_at(st.type, target);
            }
            consume(*st.expr);
        }
        if (in_memory) {
            copy(target, built);
        } else {
            bit_range(value, target, st.expr->span);
            fn.store(value, target);
        }
        flush_temporaries();
        break;
    }
    case Stmt::Expression:
    case Stmt::Discard:
        if (st.destructure_end) {
            destructured_drop(st.expr->symbol, st.expr->type);
            break;
        }
        discard(*st.expr);
        if (st.kind == Stmt::Expression && st.expr->kind == Expr::Call && st.expr->terminates) {
            // H2.1d: a `never` call does not come back: no temporaries, cleanup or defers run, so
            // the argument temporaries are dropped from the list, not flushed.
            pending_temporaries.clear();
            fn.unreachable();
            fn.set_ended(true);
            break;
        }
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
        const auto* c = c_callee(*st.expr);
        if ((c ? c->c_result.kind == CPass::Kind::Indirect
               : returning(result) == Passing::Indirect) &&
            !result.needs_cleanup()) {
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
        if (async_frame) {
            async_return_statement(st); // R9 step 4: completes the operation
            fn.set_ended(true);
            break;
        }
        if (st.expr && memory(st.expr->type)) {
            if (st.expr->kind == Expr::Match && st.expr->terminates) {
                // Every arm leaves the function. Lower the arms without making
                // a temporary live or copying a result after their terminators.
                const ValueScope value_scope(raw_place);
                const DebugRestore at_match(*this, st.expr->span.start);
                construct(*st.expr, result_slot);
                if (!fn.ended()) {
                    throw std::logic_error("internal error: terminating return match fell through");
                }
                // matching restores its pre-arm temporary list for a possible join.
                // Each returning arm already emitted its own cleanup. No join exists.
                pending_temporaries.clear();
                break;
            }
            into(*st.expr, result_slot);
            consume(*st.expr);
            finish_return();
        } else if (st.expr && c_result.kind == CPass::Kind::Coerce) {
            // R6a.6: a Win64 `i128` C result leaves through `%retslot` as `<2 x i64>`.
            fn.store(expression(*st.expr), result_slot);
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
        // D-GX.91: constant-condition `if` / `if let` lowers only the taken arm at every opt level.
        if (st.kind == Stmt::If && st.condition) {
            if (const auto taken = const_bool(*st.condition)) {
                if (*taken) {
                    statement(*st.body);
                } else if (st.otherwise) {
                    statement(*st.otherwise);
                }
                break;
            }
        }
        if (st.kind == Stmt::IfLet && st.condition && st.condition->kind == Expr::Null) {
            if (st.otherwise) {
                statement(*st.otherwise);
            }
            break;
        }
        if (st.kind == Stmt::IfLet && st.condition && st.condition->kind == Expr::Present &&
            !st.condition->type.reference() && st.condition->args.size() == 1) {
            statement_local(st.symbol, st.type);
            if (memory(st.type)) {
                into(*st.condition->args[0], place(st.symbol));
            } else {
                fn.store(expression(*st.condition->args[0]), place(st.symbol));
            }
            consume(*st.condition->args[0]);
            flush_temporaries();
            scopes.emplace_back();
            if (debug()) {
                debug_variable(st.name, st.span.start, st.type, locals.at(st.symbol).slot.ptr, 0);
            }
            if (st.type.needs_cleanup()) {
                auto resource = local_resource(st.symbol, st.type);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.symbol);
                scopes.back().push_back(std::move(resource));
            }
            statement(*st.body);
            if (!fn.ended()) {
                cleanup_from(scopes.size() - 1);
            }
            scopes.pop_back();
            break;
        }
        if (st.kind == Stmt::IfLet) {
            statement_local(st.symbol, st.type);
        }
        Value cond;
        if (st.kind == Stmt::IfLet && st.condition->type.reference()) {
            // A borrowed scrutinee (`if let v = &o`) binds a reference to the payload in place.
            const auto& optional_type = *st.condition->type.element;
            auto optional = referent(*st.condition, optional_type);
            cond = optional_present(optional, optional_type);
            fn.store(optional_payload(optional, optional_type).value(types), place(st.symbol));
        } else if (st.kind == Stmt::IfLet) {
            // The payload is copied before temporaries are flushed, present or not; it only
            // becomes live on the present edge.
            auto optional = view(*st.condition);
            cond = optional_present(optional, st.condition->type);
            transfer(place(st.symbol), optional_payload(optional, st.condition->type), st.type);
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
            if (debug()) {
                debug_variable(st.name, st.span.start, st.type, locals.at(st.symbol).slot.ptr, 0);
            }
            if (st.type.needs_cleanup()) {
                auto resource = local_resource(st.symbol, st.type);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.symbol);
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
        loops.push_back({exit, step, nullptr, nullptr});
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
    case Stmt::ConstFor: {
        bool exit_used = false;
        const std::string exit = label();
        for (size_t i = 0; i < st.statements.size(); ++i) {
            const bool last = i + 1 == st.statements.size();
            bool next_used = false;
            const std::string next = last ? exit : label();
            loops.push_back({exit, next, &exit_used, last ? &exit_used : &next_used});
            loop_scopes.push_back(scopes.size());
            statement(*st.statements[i]);
            loops.pop_back();
            loop_scopes.pop_back();
            if (last) {
                break;
            }
            if (fn.ended()) {
                if (!next_used) {
                    break;
                }
                begin(next);
            } else if (next_used) {
                jump(next);
                begin(next);
            }
        }
        if (exit_used) {
            if (fn.ended()) {
                begin(exit);
            } else {
                jump(exit);
                begin(exit);
            }
        }
        break;
    }
    case Stmt::Break:
    case Stmt::Continue: {
        // L5: a labeled jump leaves every scope inside its target loop (checker-resolved depth).
        const size_t target =
            st.loop_depth >= 0 ? static_cast<size_t>(st.loop_depth) : loops.size() - 1;
        flush_temporaries();
        cleanup_from(loop_scopes[target]);
        auto& loop = loops[target];
        if (st.kind == Stmt::Break) {
            if (loop.exit_used) {
                *loop.exit_used = true;
            }
            jump(loop.exit);
        } else {
            if (loop.next_used) {
                *loop.next_used = true;
            }
            jump(loop.next);
        }
        break;
    }
    }
}
} // namespace crux::lowering
