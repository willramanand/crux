#include "coval.hpp"

namespace coval {
IrFault ir_fault(const std::optional<std::string>& value) {
    if (value == "ir-text") {
        return IrFault::Text;
    }
    if (value == "ir-verify") {
        return IrFault::Verify;
    }
    return IrFault::None;
}
void inject_ir_fault(std::string& ir, IrFault fault) {
    if (fault == IrFault::Text) {
        ir += "coval_internal_ir_fault ir-text\n";
    } else if (fault == IrFault::Verify) {
        // Parses, but the verifier rejects it: %a uses %b before its definition.
        ir += "define internal void @coval.fault() {\n"
              "entry:\n"
              "  %a = add i32 %b, 1\n"
              "  %b = add i32 0, 1\n"
              "  ret void\n"
              "}\n";
    }
}
} // namespace coval
