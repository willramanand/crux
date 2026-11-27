// R9 steps 4 + 6 (docs/architecture/async.md 2.1, D1057-D1061): an `async fn` lowers as two
// functions. The fn itself is the constructor: it moves its arguments into a zeroed operation
// frame (state 0) and returns it. `<f>$op.poll` runs the body as a state machine over that
// frame: every local the body binds lives in a frame field (with its drop flag beside it), so it
// survives a suspension; each `let x = await child;` (async_transform made every await one) is a
// resume state that polls the child and returns `pending` until it is ready. Dropping the frame
// at any state drops exactly the slots whose flags are set (drop_async_frame).
#include "lowering/backend.hpp"

namespace crux::lowering {
const Type& Backend::lowered_result(const Function& f) {
    return f.async_op ? f.async_op->type : f.result;
}
void Backend::lower_async_constructor(const Function& f) {
    const auto& op = *f.async_op;
    auto out = result_slot ? result_slot : fn.stack_slot("%opslot", ir(op.type));
    fn.memset0(out); // state 0, every drop flag clear
    for (const auto& slot : op.async_slots) {
        const auto parameter =
            std::find_if(f.parameters.begin(), f.parameters.end(),
                         [&](const crux::Parameter& p) { return p.symbol == slot.symbol; });
        if (parameter == f.parameters.end()) {
            continue;
        }
        auto& local = locals.at(slot.symbol);
        copy(fn.field(out, slot.value), local.slot);
        if (slot.flag != SIZE_MAX) {
            // The frame owns the argument now: the constructor's own exit must not drop it.
            fn.store(fn.boolean(false), local.live);
            fn.store(fn.boolean(true), fn.field(out, slot.flag));
        }
    }
    cleanup_from(0);
    if (result_indirect) {
        fn.ret();
    } else if (result_slot) {
        fn.ret(direct_result());
    } else {
        fn.ret(fn.load(out));
    }
}
void Backend::lower_async_poll(const Function& p) {
    const auto& f = *p.async_body;
    const auto& op = *f.async_op;
    current_result = f.result;
    partial_moves = &f.partial_moves;
    auto& frame = async_frame.emplace();
    frame.body = &f;
    frame.passing = returning(p.result);
    frame.done = false;
    const auto self = fn.load(locals.at(p.parameters[0].symbol).slot);
    if (!f.generator) {
        frame.cx = fn.load(locals.at(p.parameters[1].symbol).slot);
    }
    const auto base = Addr::assume(self, ir(op.type));
    // Every frame address is computed here, in the entry block, so it dominates each resume.
    frame.state = fn.field(base, 0);
    for (const auto& slot : op.async_slots) {
        Local local;
        local.slot = fn.field(base, slot.value);
        if (slot.flag != SIZE_MAX) {
            local.live = fn.field(base, slot.flag);
        }
        frame.slots.emplace(slot.symbol, local);
    }
    frame.poll_slot = result_slot ? result_slot : fn.stack_slot("%pollslot", ir(p.result));
    const bool empty = f.generator || (f.result.form == Type::Named && f.result.name == "void");
    result_slot = empty ? Addr{} : fn.field(frame.poll_slot, 1, 0);
    result_indirect = false;
    const auto start = label(), invalid = label();
    const auto finished = f.generator ? label() : std::string();
    frame.resumes.reserve(op.async_states);
    std::vector<std::pair<Value, std::string>> cases;
    cases.reserve(op.async_states + 1);
    cases.emplace_back(fn.integer(types.i32(), "0"), start);
    for (size_t k = 1; k <= op.async_states; ++k) {
        frame.resumes.push_back(label());
        cases.emplace_back(fn.integer(types.i32(), std::to_string(k)), frame.resumes.back());
    }
    if (f.generator) {
        // D652: a finished generator keeps answering null (a fused iterator, like a for loop
        // that asks once more), not P0012.
        cases.emplace_back(fn.integer(types.i32(), std::to_string(Structure::async_done)),
                           finished);
    }
    frame.begun.assign(op.async_states, false);
    fn.switch_(fn.load(frame.state), invalid, cases);
    if (f.generator) {
        begin(finished);
        optional_none(frame.poll_slot, p.result);
        async_return();
    }
    // A poll after `ready` (or of a corrupted frame) is a contract violation (D1084).
    begin(invalid);
    guard(fn.boolean(true), "P0012", f.span);
    fn.unreachable();
    begin(start);
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& parameter = f.parameters[i];
        auto& local = locals[parameter.symbol] = frame.slots.at(parameter.symbol);
        if (debug()) {
            debug_variable(parameter.name, parameter.span.start, parameter.type, local.slot.ptr, 0);
        }
        if (parameter.type.needs_cleanup()) {
            moved_slots(parameter.symbol);
            scopes.back().push_back(local_resource(parameter.symbol, parameter.type));
        }
    }
    statement(*f.body);
    if (!fn.ended()) {
        finish_return(); // falling off a void body completes the operation
    }
    // A resume state the body never reached (an await after a `return`) is dead.
    for (size_t k = 0; k < frame.resumes.size(); ++k) {
        if (!frame.begun[k]) {
            begin(frame.resumes[k]);
            fn.unreachable();
        }
    }
    async_frame.reset();
}
bool Backend::async_local(int symbol) {
    if (!async_frame) {
        return false;
    }
    const auto found = async_frame->slots.find(symbol);
    if (found == async_frame->slots.end()) {
        return false;
    }
    locals[symbol] = found->second;
    return true;
}
void Backend::async_return() {
    auto& frame = *async_frame;
    if (frame.passing == Passing::Indirect) {
        fn.ret();
    } else if (frame.passing == Passing::Direct) {
        const auto saved = result_slot;
        result_slot = frame.poll_slot;
        fn.ret(direct_result());
        result_slot = saved;
    } else {
        fn.ret(fn.load(frame.poll_slot));
    }
    fn.set_ended(true);
}
void Backend::async_complete() {
    auto& frame = *async_frame;
    flush_temporaries();
    cleanup_from(0);
    if (frame.body->generator) {
        optional_none(frame.poll_slot, Type::compose(Type::Optional, frame.body->result));
    } else {
        fn.store(fn.integer(types.i32(), "0"), fn.field(frame.poll_slot, 0));
    }
    fn.store(fn.integer(types.i32(), std::to_string(Structure::async_done)), frame.state);
    async_return();
}
void Backend::async_return_statement(const Stmt& st) {
    if (st.expr) {
        if (st.expr->type.form == Type::Named && st.expr->type.name == "void") {
            expression(*st.expr);
        } else if (memory(st.expr->type)) {
            into(*st.expr, result_slot);
        } else {
            fn.store(expression(*st.expr), result_slot);
        }
        consume(*st.expr);
    }
    async_complete();
}
void Backend::await_binding(const Stmt& st) {
    auto& frame = *async_frame;
    const auto& awaited = *st.expr;
    const auto& operand = *awaited.args[0];
    const size_t k = ++frame.next_state;
    if (k > frame.resumes.size()) {
        throw std::logic_error("internal error: more await states than the transform counted");
    }
    local_slot(st.symbol, st.type);
    if (awaited.yield_value) {
        yield_binding(k, operand);
        return;
    }
    const bool owned = !operand.is_place;
    if (owned) {
        // The child operation lives in its frame slot until it is ready (or the frame drops).
        local_slot(awaited.symbol, operand.type);
        const auto& child = locals.at(awaited.symbol);
        into(operand, child.slot);
        consume(operand);
        if (operand.type.needs_cleanup()) {
            fn.store(fn.boolean(true), child.live);
        }
        flush_temporaries();
    }
    const auto& resume = frame.resumes[k - 1];
    frame.begun[k - 1] = true;
    fn.jump(resume);
    begin(resume);
    if (options.debug == LoweringOptions::Debug::Full) {
        // A resume enters here from the dispatch switch, past every earlier declaration: the
        // frame locals declared so far are declared again (H1 rule: debuggable after a resume).
        const auto replay = frame.declared;
        for (const auto& variable : replay) {
            const auto [line, column] = source->position(variable.at);
            sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                variable.storage, 0);
        }
    }
    const auto child = owned ? locals.at(awaited.symbol).slot : address(operand);
    const auto& poll_fn = *partition.functions.at(awaited.link_name);
    const auto& callee = module.callee(awaited.link_name);
    const auto polled = scratch(poll_fn.result);
    const auto value =
        fn.call(callee, {Arg(child.value(types)), Arg(frame.cx)}, callee.sret ? &polled : nullptr);
    if (!callee.sret && value) {
        if (returning(poll_fn.result) == Passing::Direct) {
            fn.store_leaves(*value, polled);
        } else {
            fn.store(*value, polled);
        }
    }
    const auto pending =
        fn.icmp(Pred::Eq, fn.load(fn.field(polled, 0)), fn.integer(types.i32(), "1"));
    const auto suspend = label(), ready = label();
    fn.br(pending, suspend, ready);
    begin(suspend);
    fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
    fn.store(fn.integer(types.i32(), "1"), fn.field(frame.poll_slot, 0));
    async_return();
    begin(ready);
    const auto& local = locals.at(st.symbol);
    if (!(st.type.form == Type::Named && st.type.name == "void")) {
        const auto payload = fn.field(polled, 1, 0);
        if (memory(st.type)) {
            copy(local.slot, payload);
        } else {
            fn.store(fn.load(payload), local.slot);
        }
    }
    if (owned && operand.type.needs_cleanup()) {
        const auto& done = locals.at(awaited.symbol);
        fn.store(fn.boolean(false), done.live);
        drop_at(operand.type, done.slot);
    }
    if (debug()) {
        debug_variable(st.name, st.span.start, st.type, local.slot.ptr, 0);
    }
    if (st.type.needs_cleanup()) {
        fn.store(fn.boolean(true), local.live);
        reset_moved(st.symbol);
        scopes.back().push_back(local_resource(st.symbol, st.type));
    }
    flush_temporaries();
}
// R9 step 8 (D652): `yield v;` (the transform made it `let $awaitN = yield v;`): `next` returns
// Some(v) with the frame at resume state k, and the next call continues after the yield.
void Backend::yield_binding(size_t k, const Expr& operand) {
    auto& frame = *async_frame;
    const auto item = Type::compose(Type::Optional, frame.body->result);
    if (!item.null_niche()) {
        fn.store(fn.boolean(true), fn.field(frame.poll_slot, 0));
    }
    into(operand, optional_payload(frame.poll_slot, item));
    consume(operand);
    flush_temporaries();
    fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
    async_return();
    const auto& resume = frame.resumes[k - 1];
    frame.begun[k - 1] = true;
    begin(resume);
    if (options.debug == LoweringOptions::Debug::Full) {
        const auto replay = frame.declared; // H1 rule: debuggable after a resume
        for (const auto& variable : replay) {
            const auto [line, column] = source->position(variable.at);
            sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                variable.storage, 0);
        }
    }
}
void Backend::drop_async_frame(const Structure& op, const Addr& object) {
    for (size_t i = op.async_slots.size(); i > 0; --i) {
        const auto& slot = op.async_slots[i - 1];
        if (slot.flag == SIZE_MAX) {
            continue;
        }
        ResourceSlot resource{fn.field(object, slot.value), fn.field(object, slot.flag),
                              op.fields[slot.value].type};
        guarded_drop(resource);
    }
}
} // namespace crux::lowering
