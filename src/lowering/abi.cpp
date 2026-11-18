#include "lowering/backend.hpp"

#include <algorithm>
#include <iterator>
#include <optional>

namespace crux::lowering {
Backend::Passing Backend::passing(const Type& type) const {
    if (!memory(type)) {
        return Passing::Scalar;
    }
    return !contains_array(program, type) && storage_layout(program, type).size <= direct_limit
               ? Passing::Direct
               : Passing::Indirect;
}
Backend::Passing Backend::returning(const Type& type) {
    const auto how = passing(type);
    if (how == Passing::Direct && types.leaves(ir(type)).size() > direct_result_leaves) {
        return Passing::Indirect;
    }
    return how;
}
// The IR signature of `f`: an Indirect result becomes a leading sret pointer, an Indirect
// parameter a pointer to the caller's copy. Computes types only; prints nothing.
Callee Backend::signature(const Function& f) {
    const auto result = returning(f.result);
    Callee callee{f.link_name,
                  result == Passing::Indirect ? types.void_type() : ir(f.result),
                  {},
                  {},
                  result == Passing::Indirect ? ir(f.result) : IrType()};
    if (callee.result == types.i1()) {
        callee.result_attribute = "zeroext";
    }
    const auto add = [&](IrType type, IrType pointee) {
        const bool boolean = type == types.i1();
        callee.params.push_back(boolean ? types.i8() : type);
        callee.pointees.push_back(pointee);
        callee.param_attributes.emplace_back(boolean ? "zeroext" : "");
    };
    for (const auto& p : f.parameters) {
        const auto how = passing(p.type);
        if (how == Passing::Direct) {
            for (const auto& leaf : types.leaves(ir(p.type))) {
                add(leaf.type, IrType());
            }
            continue;
        }
        const bool indirect = how == Passing::Indirect;
        add(indirect ? types.ptr() : ir(p.type), indirect ? ir(p.type) : IrType());
    }
    return callee;
}
Value Backend::widen_bool(const Value& value) {
    if (value.text == "true" || value.text == "1") {
        return fn.integer(types.i8(), "1");
    }
    if (value.text == "false" || value.text == "0") {
        return fn.integer(types.i8(), "0");
    }
    return fn.cast(CastOp::Zext, value, types.i8());
}
void Backend::begin_function(const Function& f) {
    const auto result = returning(f.result);
    std::vector<Parameter> parameters;
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        // An Indirect parameter is the caller's fresh copy: the callee uses it as its slot. Only
        // assignment through a `var` binding or a drop writes it, and no reference to a local
        // outlives the call, so an immutable one without cleanup is readonly and not captured.
        if (passing(p.type) == Passing::Indirect) {
            const bool written = p.mutable_binding || p.type.needs_cleanup();
            parameters.push_back(
                {written ? "noalias" : "noalias readonly captures(none)", slot(p.symbol)});
        } else if (passing(p.type) == Passing::Direct) {
            const auto count = types.leaves(ir(p.type)).size();
            for (size_t j = 0; j < count; ++j) {
                parameters.push_back({"", "%arg" + std::to_string(i) + "." + std::to_string(j)});
            }
        } else {
            parameters.push_back({"", "%arg" + std::to_string(i)});
        }
    }
    std::vector<std::string> attributes;
    if (f.inline_hint == "inline") {
        attributes.emplace_back("inlinehint");
    } else if (f.inline_hint == "noinline") {
        attributes.emplace_back("noinline");
    }
    // Large frames (arrays) must touch each guard page: Windows uses __chkstk; other
    // targets need explicit probes so a frame cannot skip past the stack guard.
    if (std::string_view{program.target->os} != "windows") {
        attributes.emplace_back("\"probe-stack\"=\"inline-asm\"");
    }
    const auto& callee = module.callee(f.link_name);
    fn.define("internal", callee, parameters, attributes);
    result_slot = {};
    if (result == Passing::Indirect) {
        result_slot = fn.parameter("%ret", callee.sret);
    } else if (result == Passing::Direct) {
        result_slot = fn.stack_slot("%retslot", callee.result);
    }
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        auto& local = locals[p.symbol];
        const auto how = passing(p.type);
        if (how == Passing::Indirect) {
            local.slot = fn.parameter(slot(p.symbol), ir(p.type));
        } else if (how == Passing::Direct) {
            // One scalar parameter per leaf, stored straight into the slot.
            local.slot = fn.stack_slot(slot(p.symbol), ir(p.type));
            const auto leaves = types.leaves(ir(p.type));
            for (size_t j = 0; j < leaves.size(); ++j) {
                Value arg{leaves[j].type, "%arg" + std::to_string(i) + "." + std::to_string(j)};
                if (arg.type == types.i1()) {
                    arg = fn.cast(CastOp::Trunc, {types.i8(), arg.text}, types.i1());
                }
                fn.store(arg, fn.at(local.slot, leaves[j].path));
            }
        } else if (ir(p.type) == types.i1()) {
            // A widened bool: back to `i1` in the body, before the slot store.
            local.slot = fn.stack_slot(slot(p.symbol), types.i1());
            fn.store(fn.cast(CastOp::Trunc, {types.i8(), "%arg" + std::to_string(i)}, types.i1()),
                     local.slot);
        } else {
            local.slot = fn.stack_slot(slot(p.symbol), ir(p.type));
            fn.frame_store({ir(p.type), "%arg" + std::to_string(i)}, local.slot);
        }
        if (p.type.needs_cleanup()) {
            local.live = fn.stack_slot(live(p.symbol), types.i1());
            fn.frame_store(fn.boolean(true), local.live);
            scopes.back().push_back(local_resource(p.symbol, p.type));
        }
    }
}
std::vector<Arg> Backend::operands(const Expr& call) {
    std::vector<Arg> out;
    out.reserve(call.args.size());
    for (const auto& arg : call.args) {
        const auto& type = arg->type;
        switch (passing(type)) {
        case Passing::Scalar: {
            auto value = expression(*arg);
            if (value.type == types.i1()) {
                value = widen_bool(value);
            }
            out.emplace_back(std::move(value));
            break;
        }
        case Passing::Direct: {
            // Read at the argument's position: later arguments may mutate the place.
            auto place = view(*arg);
            for (auto& leaf : fn.load_leaves(place)) {
                out.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : std::move(leaf));
            }
            break;
        }
        case Passing::Indirect: {
            auto copy = scratch(type);
            into(*arg, copy);
            out.emplace_back(copy, types);
            break;
        }
        }
    }
    for (const auto& arg : call.args) {
        consume(*arg);
    }
    return out;
}
Value Backend::call_value(const Expr& call, const Addr& dest) {
    auto args = operands(call);
    auto value = invoke(call, args, dest);
    // args holds one entry per IR parameter: a Direct argument spans its leaves.
    size_t index = 0;
    for (size_t i = 0; i < call.args.size(); ++i) {
        const auto how = passing(call.args[i]->type);
        if (how == Passing::Direct) {
            index += types.leaves(ir(call.args[i]->type)).size();
            continue;
        }
        const auto at = index++;
        if (how == Passing::Indirect) {
            auto slot = args[at].value.text;
            auto taken = std::find_if(taken_scratch.rbegin(), taken_scratch.rend(),
                                      [&](const auto& entry) { return entry.second == slot; });
            if (taken == taken_scratch.rend()) {
                throw std::logic_error("internal error: argument copy released twice");
            }
            taken_scratch.erase(std::next(taken).base());
            spare_scratch[ty(call.args[i]->type)].push_back(std::move(slot));
        }
    }
    return value;
}
Value Backend::invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest) {
    const auto& callee = module.callee(f.link_name);
    auto result = fn.call(callee, operands, callee.sret ? &dest : nullptr);
    return result ? *result : Value{};
}
void Backend::finish_return() {
    flush_temporaries();
    cleanup_from(0);
    if (result_slot.ptr == "%ret") {
        fn.ret();
    } else {
        auto value = fn.load(result_slot);
        fn.ret(value);
    }
}
void Backend::emit_entry_point() {
    for (const auto& f : program.units[0]->module.functions) {
        if (f.name == "main") {
            module.entry_point(module.callee(f.link_name));
        }
    }
}
} // namespace crux::lowering
