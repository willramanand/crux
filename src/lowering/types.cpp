#include "lowering/backend.hpp"

namespace crux::lowering {
IrType ir_type(IrTypes& types, const Type& t) {
    if (t.form == Type::Result) {
        std::vector<IrType> value;
        if (t.element->name != "void") {
            value.push_back(ir_type(types, *t.element));
        }
        auto ok = types.literal(value, false);
        auto error = types.literal({ir_type(types, *t.error)}, false);
        return types.literal({types.i32(), ok, error}, true);
    }
    if (t.slice()) {
        return types.literal({types.ptr(), types.i64()}, true);
    }
    if (t.reference() || t.form == Type::Owner) {
        return types.ptr();
    }
    if (t.form == Type::Array) {
        return types.array(t.length, ir_type(types, *t.element));
    }
    if (t.form == Type::Optional) {
        return types.literal({types.i1(), ir_type(types, *t.element)}, true);
    }
    if (t.form != Type::Named) {
        throw std::logic_error("internal error: unsupported type reached LLVM lowering");
    }
    // f32 / f64 report bits() too, so the floats go first; bits() runs once.
    if (t.name == "f32") {
        return types.f32();
    }
    if (t.name == "f64") {
        return types.f64();
    }
    if (const int bits = t.bits()) {
        return types.integer(static_cast<unsigned>(bits));
    }
    return t.name == "void" ? types.void_type() : types.named("crux_user_" + t.name);
}
IrType Backend::ir(const Type& t) {
    return ir_type(types, t);
}
std::string Backend::ty(const Type& t) {
    return ir(t).text();
}
std::string Backend::size_of(const Type& t) {
    return fn.size_of(ir(t)).text;
}
std::string Backend::type_label(const Type& type) {
    auto found = type_labels.find(type.name);
    if (found != type_labels.end()) {
        return found->second;
    }
    auto name = "@.resource_type." + std::to_string(type_labels.size());
    type_labels[type.name] = name;
    module.global(name, "private unnamed_addr constant",
                  types.array(type.name.size() + 1, types.i8()),
                  "c\"" + llvm_bytes(type.name) + "\"");
    return name;
}
std::string Backend::drop_name(const Type& type) {
    auto found = drop_names.find(type.name);
    if (found != drop_names.end()) {
        return found->second;
    }
    auto name = "crux_user_drop_" + std::to_string(drop_types.size());
    drop_names[type.name] = name;
    drop_types.push_back(type);
    module.declare({name, types.void_type(), {types.ptr()}, {ir(type)}, {}});
    return name;
}
// Registers every named body, so field access through the builder is checked, and declares it:
// an enum is `{ i32, {variant 0 fields}, ... }`, a struct `{field, ...}`.
void Backend::declare_types() {
    auto declare = [&](const Type& type, IrType body) { module.define_type(ir(type), body); };
    for (const auto& unit : program.units) {
        for (const auto& enumeration : unit->module.enumerations) {
            std::vector<IrType> fields{types.i32()};
            for (const auto& variant : enumeration.variants) {
                std::vector<IrType> payload;
                payload.reserve(variant.fields.size());
                for (const auto& field : variant.fields) {
                    payload.push_back(ir(field.type));
                }
                fields.push_back(types.literal(payload, false));
            }
            declare(enumeration.type, types.literal(fields, true));
        }
        for (const auto& structure : unit->module.structures) {
            std::vector<IrType> fields;
            fields.reserve(structure.fields.size());
            for (const auto& field : structure.fields) {
                fields.push_back(ir(field.type));
            }
            declare(structure.type, types.literal(fields, false));
        }
    }
}
void Backend::declare_constants(const Unit& unit) {
    for (const auto& c : unit.module.constants) {
        auto value = c.expr->floating_constant ? floating_bits(*c.expr->floating_constant)
                                               : number(*c.expr->constant);
        constants[c.link_name] =
            module.global('@' + c.link_name, "internal constant", ir(c.type), value);
    }
}
} // namespace crux::lowering
