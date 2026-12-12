#pragma once

#include <array>
#include <string_view>

namespace crux {

// H4.2 (memory-model.md B, D-H4.3): the compiler-provided `Atomic<T>` methods (each also as
// `<name>_explicit` taking `orders` constant `MemoryOrder`s after the values).
// `parameters` / `result` = the signature after the name (`(<parameters>)`
// then `result`); `values` = value arguments after the receiver; `integer_only` = no bool /
// pointer `T`; `bitwise` = bool allowed (and / or / xor).
struct AtomicOperation {
    std::string_view name;
    std::string_view parameters, result;
    unsigned values, orders;
    bool integer_only, bitwise;
};

inline constexpr std::array<AtomicOperation, 13> atomic_methods = {{
    {"load", "self: &Self", ": T", 0, 1, false, false},
    {"store", "self: &Self, value: T", "", 1, 1, false, false},
    {"swap", "self: &Self, value: T", ": T", 1, 1, false, false},
    {"compare_exchange", "self: &Self, expected: T, desired: T", ": T fails T", 2, 2, false, false},
    {"compare_exchange_weak", "self: &Self, expected: T, desired: T", ": T fails T", 2, 2, false,
     false},
    {"fetch_add_wrapping", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_sub_wrapping", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_and", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_or", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_xor", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_nand", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_min", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_max", "self: &Self, value: T", ": T", 1, 1, true, false},
}};

// D-H4.5: which ops an `Atomic<T>` has for its `T`: integers all; bool load / store / swap /
// compare_exchange + and / or / xor; pointers load / store / swap / compare_exchange. One rule
// for the checker (E0102) and the LSP member list.
inline constexpr bool atomic_method_allowed(const AtomicOperation& op, bool pointer, bool flag) {
    return !op.integer_only || !(pointer || flag) || (flag && op.bitwise);
}

// The table row for `name` (`load`, `load_explicit`, ..), or null; `is_explicit` tells which.
inline constexpr const AtomicOperation* find_atomic_method(std::string_view name,
                                                           bool& is_explicit) {
    constexpr std::string_view suffix = "_explicit";
    is_explicit = name.ends_with(suffix);
    if (is_explicit) {
        name.remove_suffix(suffix.size());
    }
    for (const auto& op : atomic_methods) {
        if (op.name == name) {
            return &op;
        }
    }
    return nullptr;
}

} // namespace crux
