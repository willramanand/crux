// R6a.1 (spec 14, r6a-os-interop.md): the C calling convention for `extern C fn` /
// `export C fn`. Scalars and raw pointers are one register value each; this file adds the
// target's C extension attributes the way clang spells them (`clang -S -emit-llvm`): x86_64 SysV
// and Apple arm64 callers sign / zero extend 8- and 16-bit integers (`signext` / `zeroext`);
// Win64, AAPCS64 and Windows ARM64 do not. `_Bool` is `zeroext` on every x86_64 target and Apple
// arm64, plain on linux / windows arm64.
// A `c_bool` argument keeps the native `i8 zeroext` form: the same registers as clang's
// `i1 zeroext`, and its low byte is 0 / 1 by C's `_Bool` rule (read as bit 0, D-C2 twin).
// Crux's native ABI (abi.cpp signature) is untouched.
//
// R6a.6 records by value (`c struct` / `c union`) and `i128` / `u128` (CPass per element):
// - Win64 (MSVC x64, clang `WinX86_64ABIInfo`): a record of 1 / 2 / 4 / 8 bytes travels as one
//   `iN` (Coerce: its bytes loaded / stored as the integer, layout-agnostic so packed / bits /
//   aligned records follow H3's storage layout), any other size as a pointer to a caller copy
//   (Indirect, no byval); a result of another size goes through a leading sret pointer.
//   `__int128` parameters are Indirect (16-aligned copy); results (XMM0 `<2 x i64>`) are refused
//   by the checker (E0609).
// - SysV x64 and every other target: the checker refuses records by value (E0609, R6a.6b);
//   `i128` is the plain scalar there (clang `i128 noundef`, the backend places it).
#include "lowering/backend.hpp"
#include "target.hpp"

#include <stdexcept>

namespace crux::lowering {
CPass Backend::c_pass(const Type& type, bool result) {
    const auto rule = c_aggregate_rule(*program.target);
    if (!memory(type)) {
        if (rule == CAggregateRule::Win64 && type.integer() && type.bits() == 128) {
            if (result) {
                throw std::logic_error("internal error: 128-bit Win64 C result passed the checker");
            }
            return {CPass::Kind::Indirect, {}, 16};
        }
        return {};
    }
    if (rule != CAggregateRule::Win64) {
        throw std::logic_error("internal error: C record by value on a target without the rule");
    }
    const auto layout = storage_layout(program, type);
    const uint64_t size = layout.size;
    if (size == 1 || size == 2 || size == 4 || size == 8) {
        return {CPass::Kind::Coerce, types.integer(static_cast<unsigned>(size * 8)), layout.align};
    }
    return {CPass::Kind::Indirect, {}, layout.align};
}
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
    const auto result = c_pass(f.result, true);
    Callee callee{f.link_name,
                  result.kind == CPass::Kind::Indirect ? types.void_type()
                  : result.kind == CPass::Kind::Coerce ? result.coerce
                                                       : ir(f.result),
                  {},
                  {},
                  result.kind == CPass::Kind::Indirect ? ir(f.result) : IrType()};
    if (result.kind == CPass::Kind::Scalar) {
        callee.result_attributes = extension(f.result);
    }
    callee.foreign = f.c_abi == Function::CAbi::Extern;
    callee.c_abi = true;
    callee.c_result = result;
    for (const auto& p : f.parameters) {
        const auto how = c_pass(p.type, false);
        callee.c_params.push_back(how);
        if (how.kind == CPass::Kind::Coerce) {
            callee.params.push_back(how.coerce);
            callee.pointees.push_back(IrType());
            callee.param_attributes.emplace_back();
            continue;
        }
        if (how.kind == CPass::Kind::Indirect) {
            callee.params.push_back(types.ptr());
            callee.pointees.push_back(ir(p.type));
            callee.param_attributes.emplace_back();
            continue;
        }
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
const Callee* Backend::c_callee(const Expr& call) {
    if (call.dyn_slot >= 0 || call.link_name.empty()) {
        return nullptr;
    }
    const auto& callee = module.callee(call.link_name);
    return callee.c_abi ? &callee : nullptr;
}
// One C argument from the caller copy `copy` (Coerce / Indirect) or the value in it (Scalar).
Arg Backend::c_argument(const CPass& how, const Addr& copy) {
    switch (how.kind) {
    case CPass::Kind::Coerce:
        return fn.raw_load(how.coerce, copy.value(types), static_cast<unsigned>(how.align), false);
    case CPass::Kind::Indirect:
        return {copy, types};
    case CPass::Kind::Scalar:
        break;
    }
    auto value = fn.load(copy);
    return value.type == types.i1() ? widen_bool(value) : value;
}
// Stores a Coerce result `value` into `dest` (the record's bytes).
void Backend::c_store_result(const CPass& how, const Value& value, const Addr& dest) {
    const auto align = dest.align != 0 && dest.align < how.align ? dest.align : how.align;
    fn.raw_store(value, dest.value(types), static_cast<unsigned>(align), false);
}
} // namespace crux::lowering
