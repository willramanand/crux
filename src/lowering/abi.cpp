#include "lowering/backend.hpp"

#include <algorithm>
#include <iterator>
#include <optional>

namespace coval::lowering {
Backend::Passing Backend::passing(const Type& type) const {
    if (!memory(type)) {
        return Passing::Scalar;
    }
    return !contains_array(program, type) && storage_layout(program, type).size <= direct_limit
               ? Passing::Direct
               : Passing::Indirect;
}
// The IR signature of `f`: an Indirect result becomes a leading sret pointer, an Indirect
// parameter a pointer to the caller's copy. Computes types only; prints nothing.
Callee Backend::signature(const Function& f) {
    const auto result = passing(f.result);
    Callee callee{f.link_name,
                  result == Passing::Indirect ? types.void_type() : ir(f.result),
                  {},
                  {},
                  result == Passing::Indirect ? ir(f.result) : IrType()};
    for (const auto& p : f.parameters) {
        const bool indirect = passing(p.type) == Passing::Indirect;
        callee.params.push_back(indirect ? types.ptr() : ir(p.type));
        callee.pointees.push_back(indirect ? ir(p.type) : IrType());
    }
    return callee;
}
void Backend::begin_function(const Function& f) {
    const auto result = passing(f.result);
    code << "define internal " << (result == Passing::Indirect ? "void" : ty(f.result)) << " @"
         << f.link_name << '(';
    const char* separator = "";
    if (result == Passing::Indirect) {
        code << "ptr noalias sret(" << ty(f.result) << ") %ret";
        separator = ", ";
    }
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        code << separator;
        separator = ", ";
        // An Indirect parameter is the caller's fresh copy: the callee uses it as its slot. Only
        // assignment through a `var` binding or a drop writes it, and no reference to a local
        // outlives the call, so an immutable one without cleanup is readonly and not captured.
        if (passing(p.type) == Passing::Indirect) {
            code << "ptr noalias "
                 << (p.mutable_binding || p.type.needs_cleanup() ? "" : "readonly captures(none) ")
                 << slot(p.symbol);
        } else {
            code << ty(p.type) << " %arg" << i;
        }
    }
    code << ")";
    if (f.inline_hint == "inline") {
        code << " inlinehint";
    } else if (f.inline_hint == "noinline") {
        code << " noinline";
    }
    // Large frames (arrays) must touch each guard page: Windows uses __chkstk; other
    // targets need explicit probes so a frame cannot skip past the stack guard.
    if (std::string_view{program.target->os} != "windows") {
        code << " \"probe-stack\"=\"inline-asm\"";
    }
    code << " {\n";
    const auto& callee = module.callee(f.link_name);
    open_function(f.link_name, callee.result);
    result_slot.clear();
    if (result == Passing::Indirect) {
        result_slot = fn.parameter("%ret", callee.sret).ptr;
    } else if (result == Passing::Direct) {
        result_slot = fn.stack_slot("%retslot", callee.result).ptr;
    }
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        auto& local = locals[p.symbol];
        if (passing(p.type) == Passing::Indirect) {
            local.slot = fn.parameter(slot(p.symbol), callee.pointees[i]);
        } else {
            local.slot = fn.stack_slot(slot(p.symbol), callee.params[i]);
            fn.frame_store({callee.params[i], "%arg" + std::to_string(i)}, local.slot);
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
            out.emplace_back(Value{ir(type), value});
            break;
        }
        case Passing::Direct: {
            // Read at the argument's position: later arguments may mutate the place.
            auto place = view(*arg);
            out.emplace_back(fn.load(bridge(place, type)));
            break;
        }
        case Passing::Indirect: {
            auto copy = scratch(type);
            into(*arg, copy);
            out.emplace_back(bridge(copy, type), types);
            break;
        }
        }
    }
    for (const auto& arg : call.args) {
        consume(*arg);
    }
    return out;
}
std::string Backend::call_value(const Expr& call, const std::string& dest) {
    auto args = operands(call);
    auto value = invoke(call, args,
                        passing(call.type) == Passing::Indirect ? bridge(dest, call.type) : Addr{});
    for (size_t i = 0; i < call.args.size(); ++i) {
        if (passing(call.args[i]->type) == Passing::Indirect) {
            auto slot = args[i].value.text;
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
std::string Backend::invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest) {
    const auto& callee = module.callee(f.link_name);
    auto result = fn.call(callee, operands, callee.sret ? &dest : nullptr);
    return result ? result->text : std::string{};
}
void Backend::finish_return() {
    flush_temporaries();
    cleanup_from(0);
    if (result_slot == "%ret") {
        fn.ret();
    } else {
        auto value = fn.load(bridge(result_slot, current_result));
        fn.ret(value);
    }
}
void Backend::emit_entry_point() {
    for (const auto& f : program.units[0]->module.functions) {
        if (f.name == "main") {
            code << "define i32 @main() {\nentry:\n";
            if (f.result.name == "void") {
                code << "  call void @" << f.link_name << "()\n  ret i32 0\n";
            } else {
                code << "  %status = call i32 @" << f.link_name << "()\n  ret i32 %status\n";
            }
            code << "}\n";
        }
    }
}
} // namespace coval::lowering
