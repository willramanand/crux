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
namespace {
void append(Layout& record, const Layout& field) {
    record.size = (record.size + field.align - 1) / field.align * field.align + field.size;
    record.align = std::max(record.align, field.align);
    record.array = record.array || field.array;
}
Layout finished(Layout record) {
    record.size = (record.size + record.align - 1) / record.align * record.align;
    return record;
}
} // namespace
// The natural x86-64 / AArch64 layout LLVM gives `ty(type)`.
Layout Backend::layout(const Type& type) const {
    auto record = [&](const std::vector<Field>& fields) {
        Layout out;
        for (const auto& field : fields) {
            append(out, layout(field.type));
        }
        return finished(out);
    };
    if (type.form == Type::Result) {
        Layout out;
        append(out, {4, 4, false});
        append(out, layout(*type.element));
        append(out, layout(*type.error));
        return finished(out);
    }
    if (type.slice()) {
        return {16, 8, false};
    }
    if (type.reference() || type.form == Type::Owner) {
        return {8, 8, false};
    }
    if (type.form == Type::Array) {
        auto element = layout(*type.element);
        return {element.size * type.length, element.align, true};
    }
    if (type.form == Type::Optional) {
        Layout out;
        append(out, {1, 1, false});
        append(out, layout(*type.element));
        return finished(out);
    }
    if (type.name == "void") {
        return {};
    }
    if (auto bits = static_cast<uint64_t>(type.bits())) {
        auto bytes = (bits + 7) / 8;
        return {bytes, bytes, false};
    }
    if (auto found = program.structures->find(type.name); found != program.structures->end()) {
        return record(found->second->fields);
    }
    Layout out;
    append(out, {4, 4, false});
    for (const auto& variant : program.enumerations->at(type.name)->variants) {
        append(out, record(variant.fields));
    }
    return finished(out);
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
