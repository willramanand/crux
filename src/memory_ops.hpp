#pragma once

#include <array>
#include <string_view>
#include <utility>

namespace crux {

// Compiler-provided `std::memory` functions (layout queries H2.3a, byte operations H2.3b, raw
// copies / provenance H2.2): no declaration in std/memory.cx. One table for the checker
// (intrinsic dispatch) and the LSP (`memory::` completion detail) so the two cannot drift
// (c-raw-mem-ed3).
struct MemoryOperation {
    std::string_view name;
    std::string_view signature;
};

inline constexpr std::array<MemoryOperation, 19> memory_operations = {{
    {"size_of", "size_of<T>(): usize"},
    {"align_of", "align_of<T>(): usize"},
    {"offset_of", "offset_of<T>(.field): usize"},
    {"bitcast", "bitcast<U>(v: T): U"},
    {"transmute", "unsafe transmute<U>(v: T): U"},
    {"bytes_of", "bytes_of(v: &T): Slice<u8>"},
    {"bytes_of_mut", "bytes_of_mut(v: &mut T): SliceMut<u8>"},
    {"zeroed", "zeroed<T>(): T"},
    {"c_zeroed", "c_zeroed<T>(): T"}, // RF1.g: zero-valid T (padding / null pointers ok)
    {"read_from", "read_from<T>(bytes: Slice<u8>, offset: usize): T"},
    {"forget", "forget<T>(value: T)"},
    {"copy", "unsafe copy<T>(source: const T*, dest: T*, count: usize)"},
    {"copy_nonoverlapping",
     "unsafe copy_nonoverlapping<T>(source: const T*, dest: T*, count: usize)"},
    {"set_bytes", "unsafe set_bytes<T>(dest: T*, value: u8, count: usize)"},
    {"with_exposed_provenance", "unsafe with_exposed_provenance<T>(address: usize): T*"},
    {"without_provenance", "unsafe without_provenance<T>(address: usize): T*"},
    // R5.1b: raw allocation (runtime crux_rt_*); None on failure, align a power of two.
    {"alloc", "alloc(size: usize, align: usize): u8*?"},
    {"free", "unsafe free(p: u8*, size: usize, align: usize)"},
    {"realloc", "unsafe realloc(p: u8*, old_size: usize, align: usize, new_size: usize): u8*?"},
}};

inline constexpr bool is_memory_operation(std::string_view name) {
    for (const auto& op : memory_operations) {
        if (op.name == name) {
            return true;
        }
    }
    return false;
}

// H4.2 (memory-model.md B, D-H4.3): the compiler-provided `Atomic<T>` methods (each also as
// `<name>_explicit` taking `orders` constant `MemoryOrder`s after the values) and the
// `std::atomic` fences. `parameters` / `result` = the signature after the name (`(<parameters>)`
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

inline constexpr std::array<MemoryOperation, 2> atomic_fences = {{
    {"fence", "fence(order: MemoryOrder)"},
    {"compiler_fence", "compiler_fence(order: MemoryOrder)"},
}};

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

inline constexpr bool is_atomic_fence(std::string_view name) {
    return name == "fence" || name == "compiler_fence";
}

inline constexpr bool is_atomic_module(std::string_view unit) {
    return unit == "std.atomic";
}

// R5.3d slice 2 (D834): the operations above, `Uninit` and `InteriorMut` answer to the facade
// `std::memory` and to its leaf `std::memory::core` (where std's own modules import them from,
// so `std::memory` can re-export `AllocRef` without an import cycle).
inline constexpr bool is_memory_module(std::string_view unit) {
    return unit == "std.memory" || unit == "std.memory.core";
}

} // namespace crux
