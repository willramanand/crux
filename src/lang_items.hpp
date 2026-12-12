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
    // Add through IndexMut form the operator family.
    Add,
    Sub,
    Mul,
    Div,
    Rem,
    Neg,
    BitAnd,
    BitOr,
    BitXor,
    Shl,
    Shr,
    BitNot,
    Eq,
    Order,
    Index,
    IndexMut,
    Iterator,
    Operation,
    Hash,
    Task,
    LocalExecutor,
    Record,
    Enum,
    Field,
    Variant,
    Type,
    Method,
    LayoutId,
    TypeId,
    Range,
    RangeInclusive,
    Flags,
    Bencher,
    Vec3A,
    Mat3,
    Count
};
enum class LangItemKind { Struct, RefStruct, CStruct, Enum, Interface };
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
    {LangItem::Add, "std.ops.Add", LangItemKind::Interface, 1},
    {LangItem::Sub, "std.ops.Sub", LangItemKind::Interface, 1},
    {LangItem::Mul, "std.ops.Mul", LangItemKind::Interface, 1},
    {LangItem::Div, "std.ops.Div", LangItemKind::Interface, 1},
    {LangItem::Rem, "std.ops.Rem", LangItemKind::Interface, 1},
    {LangItem::Neg, "std.ops.Neg", LangItemKind::Interface, 0},
    {LangItem::BitAnd, "std.ops.BitAnd", LangItemKind::Interface, 1},
    {LangItem::BitOr, "std.ops.BitOr", LangItemKind::Interface, 1},
    {LangItem::BitXor, "std.ops.BitXor", LangItemKind::Interface, 1},
    {LangItem::Shl, "std.ops.Shl", LangItemKind::Interface, 1},
    {LangItem::Shr, "std.ops.Shr", LangItemKind::Interface, 1},
    {LangItem::BitNot, "std.ops.BitNot", LangItemKind::Interface, 0},
    {LangItem::Eq, "std.ops.Eq", LangItemKind::Interface, 1},
    {LangItem::Order, "std.ops.Order", LangItemKind::Interface, 0},
    {LangItem::Index, "std.ops.Index", LangItemKind::Interface, 1},
    {LangItem::IndexMut, "std.ops.IndexMut", LangItemKind::Interface, 1},
    {LangItem::Iterator, "std.iter.Iterator", LangItemKind::Interface, 0},
    {LangItem::Operation, "std.task.Operation", LangItemKind::Interface, 0},
    {LangItem::Hash, "std.hash.Hash", LangItemKind::Interface, 0},
    {LangItem::Task, "std.task.local.Task", LangItemKind::Struct, 1},
    {LangItem::LocalExecutor, "std.task.local.LocalExecutor", LangItemKind::Struct, 0},
    {LangItem::Record, "std.meta.Record", LangItemKind::Interface, 0},
    {LangItem::Enum, "std.meta.Enum", LangItemKind::Interface, 0},
    {LangItem::Field, "std.meta.Field", LangItemKind::Struct, 2},
    {LangItem::Variant, "std.meta.Variant", LangItemKind::Struct, 1},
    {LangItem::Type, "std.meta.Type", LangItemKind::Struct, 1},
    {LangItem::Method, "std.meta.Method", LangItemKind::Struct, 1},
    {LangItem::LayoutId, "std.reflect.LayoutId", LangItemKind::Struct, 0},
    {LangItem::TypeId, "std.reflect.TypeId", LangItemKind::Struct, 0},
    {LangItem::Range, "std.ops.Range", LangItemKind::Struct, 1},
    {LangItem::RangeInclusive, "std.ops.RangeInclusive", LangItemKind::Struct, 1},
    {LangItem::Flags, "std.flags.Flags", LangItemKind::Struct, 1},
    {LangItem::Bencher, "std.test.Bencher", LangItemKind::CStruct, 0},
    {LangItem::Vec3A, "std.math.linalg.Vec3A", LangItemKind::CStruct, 0},
    {LangItem::Mat3, "std.math.linalg.Mat3", LangItemKind::CStruct, 0},
}};

// Parser-only import aliases for range values. Neither is a source identifier.
inline constexpr char range_alias[] = "$Range";
inline constexpr char inclusive_range_alias[] = "$RangeInclusive";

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
