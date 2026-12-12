#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace crux {

// Only the registry names a lang item's defining declaration. The order of these
// rows is also the order advertised by the annotation registry in capabilities.
enum class LangItem { StringView, CStr, WStr, Uninit, InteriorMut, Atomic, Count };

struct LangItemSpec {
    LangItem id;
    const char* path;
    bool ref_struct;
    size_t arity;

    constexpr std::string_view module() const {
        const std::string_view text(path);
        return text.substr(0, text.rfind('.'));
    }
    constexpr std::string_view name() const {
        const std::string_view text(path);
        return text.substr(text.rfind('.') + 1);
    }
};

inline constexpr std::array<LangItemSpec, static_cast<size_t>(LangItem::Count)> lang_item_specs = {{
    {LangItem::StringView, "std.string.view.StringView", true, 0},
    {LangItem::CStr, "std.ffi.cstr.CStr", true, 0},
    {LangItem::WStr, "std.ffi.cstr.WStr", true, 0},
    {LangItem::Uninit, "std.memory.core.Uninit", false, 1},
    {LangItem::InteriorMut, "std.memory.core.InteriorMut", false, 1},
    {LangItem::Atomic, "std.atomic.Atomic", false, 1},
}};

constexpr const LangItemSpec& lang_item_spec(LangItem id) {
    return lang_item_specs[static_cast<size_t>(id)];
}

static_assert([] {
    for (size_t i = 0; i < lang_item_specs.size(); ++i) {
        if (static_cast<size_t>(lang_item_specs[i].id) != i) {
            return false;
        }
    }
    return true;
}());
} // namespace crux
