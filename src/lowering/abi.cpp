#include "lowering/backend.hpp"

#include <algorithm>
#include <iterator>

namespace coval::lowering {
Backend::Passing Backend::passing(const Type& type) const {
    if (!memory(type)) {
        return Passing::Scalar;
    }
    return !contains_array(program, type) && storage_layout(program, type).size <= direct_limit
               ? Passing::Direct
               : Passing::Indirect;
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
    open_function(f.link_name,
                  result == Passing::Indirect ? types.void_type() : ir_type(types, f.result));
    result_slot.clear();
    if (result == Passing::Indirect) {
        result_slot = "%ret";
    } else if (result == Passing::Direct) {
        result_slot = fn.frame_slot("%retslot", ty(f.result));
    }
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        if (passing(p.type) != Passing::Indirect) {
            fn.frame_slot(slot(p.symbol), ty(p.type));
            fn.frame_line("store " + ty(p.type) + " %arg" + std::to_string(i) + ", ptr " +
                          slot(p.symbol));
        }
        if (p.type.needs_cleanup()) {
            fn.frame_slot(live(p.symbol), "i1");
            fn.frame_line("store i1 true, ptr " + live(p.symbol));
            scopes.back().push_back(local_resource(p.symbol, p.type));
        }
    }
}
std::vector<std::string> Backend::operands(const Expr& call) {
    std::vector<std::string> out;
    out.reserve(call.args.size());
    for (const auto& arg : call.args) {
        const auto& type = arg->type;
        switch (passing(type)) {
        case Passing::Scalar:
            out.push_back(ty(type) + ' ' + expression(*arg));
            break;
        case Passing::Direct:
            // Read at the argument's position: later arguments may mutate the place.
            out.push_back(ty(type) + ' ' + instruction("load " + ty(type) + ", ptr " + view(*arg)));
            break;
        case Passing::Indirect: {
            auto copy = scratch(type);
            into(*arg, copy);
            out.push_back("ptr " + copy);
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
    auto value = invoke(call, args, dest);
    for (size_t i = 0; i < call.args.size(); ++i) {
        if (passing(call.args[i]->type) == Passing::Indirect) {
            auto slot = args[i].substr(4); // "ptr %aggN"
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
std::string Backend::invoke(const Expr& f, const std::vector<std::string>& operands,
                            const std::string& dest) {
    const bool indirect = passing(f.type) == Passing::Indirect;
    std::string args;
    if (indirect) {
        args = "ptr noalias sret(" + ty(f.type) + ") " + dest;
    }
    for (const auto& operand : operands) {
        args.append(args.empty() ? "" : ", ").append(operand);
    }
    auto text = "call " + (indirect ? std::string{"void"} : ty(f.type)) + " @" + f.link_name + "(" +
                args + ")";
    if (indirect || f.type.name == "void") {
        line(text);
        return {};
    }
    return instruction(text);
}
void Backend::finish_return() {
    flush_temporaries();
    cleanup_from(0);
    if (result_slot == "%ret") {
        line("ret void");
    } else {
        auto value = instruction("load " + ty(current_result) + ", ptr " + result_slot);
        line("ret " + ty(current_result) + " " + value);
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
