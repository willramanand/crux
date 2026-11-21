// H1.2a (debug-sanitizers.md step 2): Crux types -> DebugType descriptions, and the variable
// records for parameters + locals. Only reached at debug = full.
#include "lowering/backend.hpp"

#include <memory>

namespace crux::lowering {
namespace {
uint64_t align_up(uint64_t value, uint64_t align) {
    return align <= 1 ? value : (value + align - 1) / align * align;
}
} // namespace

std::shared_ptr<const DebugType> Backend::debug_type(const Type& type) {
    if (!type.spelling.empty() && type.form == Type::Named) {
        // An alias: a typedef named as written, over the aliased type.
        Type target = type;
        target.spelling.clear();
        auto key = "alias " + type.spelling + " = " + display_type(target);
        if (auto found = debug_types.find(key); found != debug_types.end()) {
            return found->second;
        }
        auto made = std::make_shared<DebugType>();
        made->kind = DebugType::Typedef;
        made->key = key;
        made->name = display_name(type.spelling);
        made->target = debug_type(target);
        made->size_bits = made->target->size_bits;
        made->align_bits = made->target->align_bits;
        debug_types.emplace(key, made);
        return made;
    }
    auto key = display_type(type);
    if (auto found = debug_types.find(key); found != debug_types.end()) {
        return found->second;
    }
    const auto layout = storage_layout(program, type);
    auto made = std::make_shared<DebugType>();
    made->key = key;
    made->name = key;
    made->size_bits = layout.size * 8;
    made->align_bits = static_cast<uint32_t>(layout.align * 8);
    if (type.reference() && !type.slice()) {
        made->kind = DebugType::Reference;
        made->mutable_reference = type.form == Type::MutableReference;
        const auto& element = *type.element;
        if (element.form == Type::Named && debug_types_open.count(display_type(element)) != 0) {
            // A reference back into a struct being described (recursive types: H1.2b
            // replaceable composites): an opaque target of the right name.
            auto opaque = std::make_shared<DebugType>();
            opaque->key = "opaque " + display_type(element);
            opaque->name = display_type(element);
            made->target = opaque;
        } else {
            made->target = debug_type(element);
        }
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.form == Type::Named && type.floating()) {
        made->kind = DebugType::Float;
    } else if (type.form == Type::Named && type.name == "bool") {
        made->kind = DebugType::Boolean;
    } else if (type.form == Type::Named && type.name == "char") {
        made->kind = DebugType::Character;
    } else if (type.form == Type::Named && type.integer()) {
        made->kind = type.signed_int() ? DebugType::Signed : DebugType::Unsigned;
    } else if (type.form == Type::Named && program.structures &&
               program.structures->count(type.name.str()) != 0) {
        made->kind = DebugType::Struct;
        const auto& structure = *program.structures->at(type.name.str());
        debug_types_open.insert(key);
        uint64_t offset = 0;
        for (const auto& field : structure.fields) {
            const auto field_layout = storage_layout(program, field.type);
            offset = align_up(offset, field_layout.align);
            made->members.push_back({field.name, offset * 8, debug_type(field.type)});
            offset += field_layout.size;
        }
        debug_types_open.erase(key);
    }
    // Everything else stays Opaque (H1.2b / H1.2c).
    debug_types.emplace(key, made);
    return made;
}

void Backend::debug_variable(const std::string& name, size_t at, const Type& type, Ref storage,
                             unsigned argument) {
    if (options.debug != LoweringOptions::Debug::Full || fn.ended() || !storage) {
        return;
    }
    const auto [line, column] = source->position(at);
    sink.debug_variable(name, line, column, *debug_type(type), storage, argument);
}
} // namespace crux::lowering
