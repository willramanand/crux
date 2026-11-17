#include "lowering/backend.hpp"

namespace coval::lowering {
void Backend::begin_function(const Function& f) {
    code << "define internal " << ty(f.result) << " @" << f.link_name << '(';
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        code << (i ? ", " : "") << ty(f.parameters[i].type) << " %arg" << i;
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
    begin("entry");
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        line(slot(p.symbol) + " = alloca " + ty(p.type));
        line("store " + ty(p.type) + " %arg" + std::to_string(i) + ", ptr " + slot(p.symbol));
        if (p.type.needs_cleanup()) {
            line(live(p.symbol) + " = alloca i1");
            line("store i1 true, ptr " + live(p.symbol));
            scopes.back().push_back(local_resource(p.symbol, p.type));
        }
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
