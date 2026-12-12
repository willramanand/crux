#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace crux {

// A bodiless @runtime::builtin declaration is sealed to one implementation
// family. The registry slot is process-local and rebound after hydration.
enum class BuiltinFamily : uint8_t { None, Memory, Atomic, Arch, Hint, Meta, Reflect };

struct BuiltinRole {
    BuiltinFamily family;
    std::string_view name;

    constexpr std::string_view module() const {
        switch (family) {
        case BuiltinFamily::Memory:
            return "std.memory.core";
        case BuiltinFamily::Atomic:
            return "std.atomic";
        case BuiltinFamily::Arch:
            return "std.arch";
        case BuiltinFamily::Hint:
            return "std.hint";
        case BuiltinFamily::Meta:
            return "std.meta";
        case BuiltinFamily::Reflect:
            return "std.reflect";
        case BuiltinFamily::None:
            return {};
        }
        return {};
    }
};

inline constexpr auto builtin_roles = std::to_array<BuiltinRole>({
    {BuiltinFamily::Memory, "size_of"},
    {BuiltinFamily::Memory, "align_of"},
    {BuiltinFamily::Memory, "offset_of"},
    {BuiltinFamily::Memory, "bitcast"},
    {BuiltinFamily::Memory, "transmute"},
    {BuiltinFamily::Memory, "bytes_of"},
    {BuiltinFamily::Memory, "bytes_of_mut"},
    {BuiltinFamily::Memory, "zeroed"},
    {BuiltinFamily::Memory, "c_zeroed"},
    {BuiltinFamily::Memory, "read_from"},
    {BuiltinFamily::Memory, "forget"},
    {BuiltinFamily::Memory, "copy"},
    {BuiltinFamily::Memory, "copy_nonoverlapping"},
    {BuiltinFamily::Memory, "set_bytes"},
    {BuiltinFamily::Memory, "with_exposed_provenance"},
    {BuiltinFamily::Memory, "without_provenance"},
    {BuiltinFamily::Memory, "alloc"},
    {BuiltinFamily::Memory, "free"},
    {BuiltinFamily::Memory, "realloc"},
    {BuiltinFamily::Memory, "uninit_value"},
    {BuiltinFamily::Atomic, "fence"},
    {BuiltinFamily::Atomic, "compiler_fence"},
    {BuiltinFamily::Arch, "has_feature"},
    {BuiltinFamily::Hint, "black_box"},
    {BuiltinFamily::Meta, "of"},
    {BuiltinFamily::Meta, "fields"},
    {BuiltinFamily::Meta, "variants"},
    {BuiltinFamily::Meta, "has_hidden"},
    {BuiltinFamily::Meta, "annotation"},
    {BuiltinFamily::Meta, "has_annotation"},
    {BuiltinFamily::Meta, "Type.annotation"},
    {BuiltinFamily::Meta, "Type.has"},
    {BuiltinFamily::Meta, "Type.name"},
    {BuiltinFamily::Meta, "Field.name"},
    {BuiltinFamily::Meta, "Field.index"},
    {BuiltinFamily::Meta, "Field.offset"},
    {BuiltinFamily::Meta, "Field.annotation"},
    {BuiltinFamily::Meta, "Field.has"},
    {BuiltinFamily::Meta, "Field.is"},
    {BuiltinFamily::Meta, "Field.get"},
    {BuiltinFamily::Meta, "Field.get_mut"},
    {BuiltinFamily::Meta, "Field.get_if"},
    {BuiltinFamily::Meta, "Field.get_mut_if"},
    {BuiltinFamily::Meta, "Field.get_in"},
    {BuiltinFamily::Meta, "Field.get_mut_in"},
    {BuiltinFamily::Meta, "Field.get_if_in"},
    {BuiltinFamily::Meta, "Field.get_mut_if_in"},
    {BuiltinFamily::Meta, "Variant.name"},
    {BuiltinFamily::Meta, "Variant.tag"},
    {BuiltinFamily::Meta, "Variant.annotation"},
    {BuiltinFamily::Meta, "Variant.has"},
    {BuiltinFamily::Meta, "Variant.is"},
    {BuiltinFamily::Meta, "Variant.fields"},
    {BuiltinFamily::Meta, "methods"},
    {BuiltinFamily::Meta, "Method.name"},
    {BuiltinFamily::Meta, "Method.index"},
    {BuiltinFamily::Meta, "Method.arity"},
    {BuiltinFamily::Meta, "Method.has_receiver"},
    {BuiltinFamily::Meta, "Method.annotation"},
    {BuiltinFamily::Meta, "Method.has"},
    {BuiltinFamily::Meta, "Method.as_fn"},
    {BuiltinFamily::Meta, "Method.match_fn0"},
    {BuiltinFamily::Meta, "Method.match_fn1"},
    {BuiltinFamily::Meta, "Method.match_fn2"},
    {BuiltinFamily::Reflect, "reflect_descriptor"},
    {BuiltinFamily::Reflect, "reflect_kind"},
    {BuiltinFamily::Reflect, "reflect_field_annotation"},
    {BuiltinFamily::Reflect, "reflect_type_annotation"},
    {BuiltinFamily::Reflect, "reflect_variant_annotation"},
    {BuiltinFamily::Reflect, "layout_id"},
    {BuiltinFamily::Reflect, "fn_annotation"},
    {BuiltinFamily::Reflect, "type_id"},
    {BuiltinFamily::Reflect, "type_name"},
});

} // namespace crux
