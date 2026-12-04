// H1.2 (debug-sanitizers.md step 2): Crux types -> DebugType descriptions, and the variable
// records for parameters + locals. Only reached at debug = full.
#include "../layout.hpp" // src/layout.hpp (H3.1b engine), not lowering/layout.hpp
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
    // The target of `&T` / `own T`: a struct / enum still being described is a Forward to it
    // (recursive types; the sink forward-declares it and replaces the declaration once done).
    const auto pointee = [&](const Type& element) -> std::shared_ptr<const DebugType> {
        if (element.form == Type::Named) {
            // An alias of an open struct / enum is the open type too (`type Link = Node`).
            Type stripped = element;
            stripped.spelling.clear();
            if (auto open = debug_types_open.find(display_type(stripped));
                open != debug_types_open.end()) {
                auto forward = std::make_shared<DebugType>();
                forward->kind = DebugType::Forward;
                forward->key = open->first;
                forward->name = open->second->name;
                forward->size_bits = open->second->size_bits;
                forward->align_bits = open->second->align_bits;
                forward->definition = open->second;
                return forward;
            }
        }
        return debug_type(element);
    };
    // The tag of an enum / optional / result: an enumeration of `bits` named `name`.
    const auto tag = [&](const std::string& tag_key, const std::string& name, uint64_t bits,
                         std::vector<std::pair<std::string, int64_t>> enumerators) {
        if (auto found = debug_types.find(tag_key); found != debug_types.end()) {
            return found->second;
        }
        auto made_tag = std::make_shared<DebugType>();
        made_tag->kind = DebugType::Enumeration;
        made_tag->key = tag_key;
        made_tag->name = name;
        made_tag->size_bits = bits;
        made_tag->align_bits = static_cast<uint32_t>(bits);
        made_tag->enumerators = std::move(enumerators);
        std::shared_ptr<const DebugType> shared = made_tag;
        debug_types.emplace(tag_key, shared);
        return shared;
    };
    // Members laid out naturally after `offset` bytes (struct fields, variant payloads).
    const auto record = [&](DebugType& into, const std::vector<Field>& fields,
                            const Structure* owner) {
        uint64_t offset = 0, align = 1;
        // H3.3a: a bitfield record's members at the engine's places (bit offsets).
        if (owner && layout::has_bitfields(*owner)) {
            std::vector<StorageLayout> own;
            own.reserve(fields.size());
            for (const auto& field : fields) {
                own.push_back(layout::field_layout(storage_layout(program, field.type), *owner,
                                                   field, *program.target));
            }
            const auto places = layout::c_struct_places(*owner, own, *program.target);
            for (size_t i = 0; i < fields.size(); ++i) {
                const auto& at = places.fields[i];
                const uint64_t bit = at.byte_offset * 8 + at.bit_offset;
                auto member_type = debug_type(fields[i].type);
                uint64_t storage = 0;
                if (at.bit_width != 0) {
                    // Itanium + MSVC never straddle an aligned unit of the declared type.
                    const uint64_t unit = std::max<uint64_t>(member_type->size_bits, 8);
                    storage = bit / unit * unit;
                }
                into.members.push_back(
                    {fields[i].name, bit, std::move(member_type), at.bit_width, storage});
            }
            const auto whole =
                layout::aligned(places.whole, layout::record_alignment(owner->annotations));
            into.size_bits = whole.size * 8;
            into.align_bits = static_cast<uint32_t>(whole.align * 8);
            return;
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto natural = storage_layout(program, fields[i].type);
            const auto field_layout =
                owner ? layout::field_layout(natural, *owner, fields[i], *program.target)
                      : layout::field_aligned(natural,
                                              layout::record_alignment(fields[i].annotations));
            offset = align_up(offset, field_layout.align);
            align = std::max<uint64_t>(align, field_layout.align);
            auto name = fields[i].name.empty() ? "_" + std::to_string(i) : fields[i].name;
            into.members.push_back({std::move(name), offset * 8, debug_type(fields[i].type)});
            offset += field_layout.size;
        }
        into.size_bits = align_up(offset, align) * 8;
        into.align_bits = static_cast<uint32_t>(align * 8);
    };
    if (type.slice()) {
        // H1.2c: a view `Slice<T>` / `SliceMut<T>` is `{ptr: *T, len: usize}` as stored; a
        // debugger reads the elements through `ptr` (`view.ptr[0]`).
        made->kind = DebugType::Struct;
        const Type element = *type.element->element;
        auto pointer = std::make_shared<DebugType>();
        pointer->kind = DebugType::Pointer;
        pointer->key = "crux.view.ptr " + display_type(element);
        pointer->name = "*" + display_type(element);
        pointer->target = debug_type(element);
        pointer->size_bits = 64;
        pointer->align_bits = 64;
        made->members.push_back({"ptr", 0, pointer});
        made->members.push_back({"len", 64, debug_type(Type("usize"))});
    } else if (type.interface_reference() || type.owned_closure()) {
        // R4d d1: `&I` = `{data: *u8, vtable: *u8}` (the referent's type is erased).
        made->kind = DebugType::Struct;
        for (const char* part : {"data", "vtable"}) {
            auto pointer = std::make_shared<DebugType>();
            pointer->kind = DebugType::Pointer;
            pointer->key = "crux.dyn.ptr";
            pointer->name = "*u8";
            pointer->target = debug_type(Type("u8"));
            pointer->size_bits = 64;
            pointer->align_bits = 64;
            made->members.push_back({part, made->members.empty() ? 0u : 64u, pointer});
        }
    } else if (type.form == Type::Array && type.length != Type::unsized) {
        // H1.2c: `T[N]` = N elements of T (DW_TAG_array_type / LF_ARRAY with one subrange).
        made->kind = DebugType::Array;
        made->target = debug_type(*type.element);
        made->count = type.length;
    } else if (type.reference()) {
        made->kind = DebugType::Reference;
        made->mutable_reference = type.form == Type::MutableReference;
        made->target = pointee(*type.element);
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.fn_pointer()) {
        // R4d d2: a code pointer, shown as `void*` (no subroutine debug type yet).
        made->kind = DebugType::Pointer;
        made->target = pointee(Type{"void"});
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.form == Type::Owner || type.pointer()) {
        made->kind = DebugType::Pointer;
        made->target = pointee(*type.element);
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.null_niche()) {
        // H4.2c (D889): one pointer word, None = null; shown as the pointer (0x0 = none).
        made->kind = DebugType::Pointer;
        made->target =
            type.element->pointer() ? pointee(*type.element->element) : pointee(Type{"void"});
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.form == Type::Optional) {
        // D296: `{tag: none | some (u8), value: T}` as stored (i1 tag, natural layout).
        made->kind = DebugType::Struct;
        // D501: named `Optional<T>` (not `T?`) so one natvis wildcard entry and the lldb / gdb
        // name regexes match every optional, like `Result<T, E>` / `Slice<T>`.
        // A nested optional names the inner one the same way: `Optional<Optional<i32>>`.
        const Type* innermost = type.element.get();
        size_t depth = 1;
        while (innermost->form == Type::Optional) {
            ++depth;
            innermost = innermost->element.get();
        }
        made->name.clear();
        for (size_t i = 0; i < depth; ++i) {
            made->name += "Optional<";
        }
        made->name += display_type(*innermost) + std::string(depth, '>');
        made->members.push_back(
            {"tag", 0, tag("crux.optional.tag", "OptionalTag", 8, {{"none", 0}, {"some", 1}})});
        const auto element = storage_layout(program, *type.element);
        made->members.push_back(
            {"value", align_up(1, element.align) * 8, debug_type(*type.element)});
    } else if (type.form == Type::Result) {
        // D296: `{tag: ok | err (u32), ok: T, err: E}`; both payloads have their own storage.
        made->kind = DebugType::Struct;
        made->members.push_back(
            {"tag", 0, tag("crux.result.tag", "ResultTag", 32, {{"ok", 0}, {"err", 1}})});
        uint64_t offset = 4;
        const auto element = storage_layout(program, *type.element);
        offset = align_up(offset, element.align);
        if (type.element->name != "void") {
            made->members.push_back({"ok", offset * 8, debug_type(*type.element)});
        }
        offset += element.size;
        const auto error = storage_layout(program, *type.error);
        offset = align_up(offset, error.align);
        made->members.push_back({"err", offset * 8, debug_type(*type.error)});
    } else if (type.form == Type::Named && type.floating()) {
        made->kind = DebugType::Float;
    } else if (type.form == Type::Named && type.name == "bool") {
        made->kind = DebugType::Boolean;
    } else if (type.form == Type::Named && type.name == "char") {
        made->kind = DebugType::Character;
    } else if (type.form == Type::Named && type.integer()) {
        made->kind = type.signed_int() ? DebugType::Signed : DebugType::Unsigned;
    } else if (type.form == Type::Named && program.enumerations &&
               program.enumerations->count(type.name.str()) != 0) {
        const auto& enumeration = *program.enumerations->at(type.name.str());
        std::vector<std::pair<std::string, int64_t>> enumerators;
        bool payload = false;
        for (size_t i = 0; i < enumeration.variants.size(); ++i) {
            const int64_t disc =
                enumeration.variants[i].has_discriminant
                    ? static_cast<int64_t>(enumeration.variants[i].discriminant_value)
                    : static_cast<int64_t>(i);
            enumerators.emplace_back(enumeration.variants[i].name, disc);
            payload = payload || !enumeration.variants[i].fields.empty();
        }
        if (!payload) {
            // A C-like enum or integer-backed fieldless enum.
            made->kind = DebugType::Enumeration;
            made->enum_signed = enumeration.repr_type && enumeration.repr_type->signed_int();
            made->enumerators = std::move(enumerators);
        } else {
            // D296: `{tag, <Variant>: {fields}...}` with each payload at its own offset (the
            // storage does not overlap payloads, so D74's union would misplace them).
            made->kind = DebugType::Struct;
            debug_types_open.emplace(key, made.get());
            made->members.push_back(
                {"tag", 0, tag(key + "::tag", made->name + "::tag", 32, std::move(enumerators))});
            uint64_t offset = 4;
            for (const auto& variant : enumeration.variants) {
                auto body = std::make_shared<DebugType>();
                body->kind = DebugType::Struct;
                body->key = key + "::" + variant.name;
                body->name = body->key;
                record(*body, variant.fields, nullptr);
                offset = align_up(offset, body->align_bits / 8);
                if (!variant.fields.empty()) {
                    made->members.push_back({variant.name, offset * 8, body});
                }
                offset += body->size_bits / 8;
            }
            debug_types_open.erase(key);
        }
    } else if (type.form == Type::Named && program.structures &&
               program.structures->count(type.name.str()) != 0) {
        made->kind = DebugType::Struct;
        const auto& structure = *program.structures->at(type.name.str());
        debug_types_open.emplace(key, made.get());
        record(*made, structure.fields, &structure);
        if (structure.c_union) {
            for (auto& member : made->members) {
                member.offset_bits = 0; // H3.1b3: overlapping members (DWARF union kind: debt)
            }
        }
        made->size_bits = layout.size * 8;
        made->align_bits = static_cast<uint32_t>(layout.align * 8);
        debug_types_open.erase(key);
    }
    // Everything else stays Opaque (an unsized `T[]` referent only reached through a view).
    // Overwrite: a recursive use may have cached an entry first; the outer one is complete.
    debug_types[key] = made;
    return made;
}

void Backend::debug_variable(const std::string& name, size_t at, const Type& type, Ref storage,
                             unsigned argument) {
    if (options.debug != LoweringOptions::Debug::Full || fn.ended() || !storage) {
        return;
    }
    const auto [line, column] = source->position(at);
    sink.debug_variable(name, line, column, *debug_type(type), storage, argument);
    if (async_frame) {
        // R9 step 4: a resume enters past the declaration; await_binding declares it again.
        async_frame->declared.push_back({name, at, type, storage});
    }
}
} // namespace crux::lowering
