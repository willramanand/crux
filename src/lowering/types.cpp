#include "lowering/backend.hpp"

namespace coval::lowering {
std::string ty(const Type& t) {
    if (t.form == Type::Result) {
        auto value = t.element->name == "void" ? std::string{} : ty(*t.element);
        return "{ i32, {" + value + "}, {" + ty(*t.error) + "} }";
    }
    if (t.slice()) {
        return "{ ptr, i64 }";
    }
    if (t.reference() || t.form == Type::Owner) {
        return "ptr";
    }
    if (t.form == Type::Array) {
        return "[" + std::to_string(t.length) + " x " + ty(*t.element) + "]";
    }
    if (t.form == Type::Optional) {
        return "{ i1, " + ty(*t.element) + " }";
    }
    if (t.form != Type::Named) {
        throw std::logic_error("internal error: unsupported type reached LLVM lowering");
    }
    return t.name == "void"  ? "void"
           : t.name == "f32" ? "float"
           : t.name == "f64" ? "double"
           : t.bits()        ? "i" + std::to_string(t.bits())
                             : "%coval_user_" + t.name;
}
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
    return t.name == "void"  ? types.void_type()
           : t.name == "f32" ? types.f32()
           : t.name == "f64" ? types.f64()
           : t.bits()        ? types.integer(static_cast<unsigned>(t.bits()))
                             : types.named("coval_user_" + t.name);
}
std::string Backend::type_label(const Type& type) {
    auto found = type_labels.find(type.name);
    if (found != type_labels.end()) {
        return found->second;
    }
    auto name = "@.resource_type." + std::to_string(type_labels.size());
    type_labels[type.name] = name;
    globals << name << " = private unnamed_addr constant [" << type.name.size() + 1 << " x i8] c\""
            << llvm_bytes(type.name) << "\"\n";
    return name;
}
std::string Backend::drop_name(const Type& type) {
    auto found = drop_names.find(type.name);
    if (found != drop_names.end()) {
        return found->second;
    }
    auto name = "coval_user_drop_" + std::to_string(drop_types.size());
    drop_names[type.name] = name;
    drop_types.push_back(type);
    return name;
}
void Backend::declare_types() {
    for (const auto& unit : program.units) {
        for (const auto& enumeration : unit->module.enumerations) {
            declarations << ty(enumeration.type) << " = type { i32";
            for (const auto& variant : enumeration.variants) {
                declarations << ", {";
                for (size_t i = 0; i < variant.fields.size(); ++i) {
                    declarations << (i ? ", " : "") << ty(variant.fields[i].type);
                }
                declarations << '}';
            }
            declarations << " }\n";
        }
        for (const auto& structure : unit->module.structures) {
            declarations << ty(structure.type) << " = type {";
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                declarations << (i ? ", " : "") << ty(structure.fields[i].type);
            }
            declarations << "}\n";
        }
    }
}
void Backend::declare_constants(const Unit& unit) {
    for (const auto& c : unit.module.constants) {
        auto value = c.expr->floating_constant ? floating_bits(*c.expr->floating_constant)
                                               : number(*c.expr->constant);
        globals << '@' << c.link_name << " = internal constant " << ty(c.type) << ' ' << value
                << '\n';
    }
}
} // namespace coval::lowering
