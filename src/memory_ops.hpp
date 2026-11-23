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

inline constexpr std::array<MemoryOperation, 18> memory_operations = {{
    {"size_of", "size_of<T>(): usize"},
    {"align_of", "align_of<T>(): usize"},
    {"offset_of", "offset_of<T>(.field): usize"},
    {"bitcast", "bitcast<U>(v: T): U"},
    {"transmute", "unsafe transmute<U>(v: T): U"},
    {"bytes_of", "bytes_of(v: &T): Slice<u8>"},
    {"bytes_of_mut", "bytes_of_mut(v: &mut T): SliceMut<u8>"},
    {"zeroed", "zeroed<T>(): T"},
    {"read_from", "read_from<T>(bytes: Slice<u8>, offset: usize): T"},
    {"forget", "forget<T>(value: T)"},
    {"copy", "unsafe copy<T>(source: const T*, dest: T*, count: usize)"},
    {"copy_nonoverlapping",
     "unsafe copy_nonoverlapping<T>(source: const T*, dest: T*, count: usize)"},
    {"set_bytes", "unsafe set_bytes<T>(dest: T*, value: u8, count: usize)"},
    {"with_exposed_provenance", "unsafe with_exposed_provenance<T>(address: usize): T*"},
    {"without_provenance", "unsafe without_provenance<T>(address: usize): T*"},
    // R5.1b: raw allocation (runtime crux_rt_*); None on failure, align a power of two.
    {"allocate", "allocate(size: usize, align: usize): u8*?"},
    {"deallocate", "unsafe deallocate(p: u8*, size: usize, align: usize)"},
    {"reallocate",
     "unsafe reallocate(p: u8*, old_size: usize, align: usize, new_size: usize): u8*?"},
}};

inline constexpr bool is_memory_operation(std::string_view name) {
    for (const auto& op : memory_operations) {
        if (op.name == name) {
            return true;
        }
    }
    return false;
}

} // namespace crux
