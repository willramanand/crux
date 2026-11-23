// R6a.1 (spec 14, r6a-os-interop.md): the C calling convention for `extern C fn` /
// `export C fn`. The checker admits scalars and raw pointers only (E0609), so every element is
// one register value; this file adds the target's C extension attributes the way clang spells
// them (`clang -S -emit-llvm`): x86_64 SysV and Apple arm64 callers sign / zero extend 8- and
// 16-bit integers (`signext` / `zeroext`); Win64, AAPCS64 and Windows ARM64 do not. `_Bool` is
// `zeroext` on every x86_64 target and Apple arm64, plain on linux / windows arm64.
// A `c_bool` argument keeps the native `i8 zeroext` form: the same registers as clang's
// `i1 zeroext`, and its low byte is 0 / 1 by C's `_Bool` rule (read as bit 0, D-C2 twin).
// Crux's native ABI (abi.cpp signature) is untouched; aggregates arrive with R6a.6.
#include "lowering/backend.hpp"
#include "target.hpp"

#include <stdexcept>

namespace crux::lowering {
Callee Backend::c_signature(const Function& f) {
    const bool extend = c_extends_small_integers(*program.target);
    const bool extend_bool = c_bool_zeroext(*program.target);
    const auto extension = [&](const Type& type) {
        Attributes attributes;
        if (type.form == Type::Named && type.name == "bool") {
            if (extend_bool) {
                attributes.kinds.push_back(Attribute::ZeroExt);
            }
        } else if (extend && type.integer() && type.bits() < 32) {
            attributes.kinds.push_back(type.signed_int() ? Attribute::SignExt : Attribute::ZeroExt);
        }
        return attributes;
    };
    Callee callee{f.link_name, ir(f.result), {}, {}, IrType()};
    callee.result_attributes = extension(f.result);
    callee.foreign = f.c_abi == Function::CAbi::Extern;
    for (const auto& p : f.parameters) {
        if (passing(p.type) != Passing::Scalar) {
            throw std::logic_error("internal error: C signature element is not a scalar");
        }
        const auto type = ir(p.type);
        callee.params.push_back(type == types.i1() ? types.i8() : type);
        callee.pointees.push_back(IrType());
        callee.param_attributes.push_back(extension(p.type));
    }
    return callee;
}
} // namespace crux::lowering
