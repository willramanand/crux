#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace crux {

// Only the registry names a lang item's defining declaration. The order of these
// rows is also the order advertised by the annotation registry in capabilities.
enum class LangItem {
    StringView,
    CStr,
    WStr,
    Uninit,
    InteriorMut,
    Atomic,
    Caller,
    PanicInfo,
    Context,
    MemoryOrder,
    AllocError,
    Poll,
    Count
};
enum class LangItemKind { Struct, RefStruct, Enum };
// Stable tags in the verified std snapshot. Ordinary declarations have no role.
enum class LiteralRole : uint8_t { None, Text, CText, WText };

struct LangItemSpec {
    LangItem id;
    const char* path;
    LangItemKind kind;
    size_t arity;
    LiteralRole literal = LiteralRole::None;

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
    {LangItem::StringView, "std.string.view.StringView", LangItemKind::RefStruct, 0,
     LiteralRole::Text},
    {LangItem::CStr, "std.ffi.cstr.CStr", LangItemKind::RefStruct, 0, LiteralRole::CText},
    {LangItem::WStr, "std.ffi.cstr.WStr", LangItemKind::RefStruct, 0, LiteralRole::WText},
    {LangItem::Uninit, "std.memory.core.Uninit", LangItemKind::Struct, 1},
    {LangItem::InteriorMut, "std.memory.core.InteriorMut", LangItemKind::Struct, 1},
    {LangItem::Atomic, "std.atomic.Atomic", LangItemKind::Struct, 1},
    {LangItem::Caller, "std.source.Caller", LangItemKind::Struct, 0},
    {LangItem::PanicInfo, "std.panic.PanicInfo", LangItemKind::RefStruct, 0},
    {LangItem::Context, "std.task.Context", LangItemKind::RefStruct, 0},
    {LangItem::MemoryOrder, "std.atomic.MemoryOrder", LangItemKind::Enum, 0},
    {LangItem::AllocError, "std.memory.core.AllocError", LangItemKind::Enum, 0},
    {LangItem::Poll, "std.task.Poll", LangItemKind::Enum, 1},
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
