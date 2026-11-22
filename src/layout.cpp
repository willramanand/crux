#include "layout.hpp"

#include <algorithm>
#include <limits>

namespace crux::layout {

std::uint64_t record_alignment(const std::vector<BuiltinAnnotation>& annotations) {
    for (const auto& a : annotations) {
        if (a.space == "layout" && a.name == "align" && a.number) {
            return *a.number; // the parser proved a power of two <= 2^32, one per record (E0803)
        }
    }
    return 0;
}

StorageLayout aligned(StorageLayout natural, std::uint64_t alignment) {
    if (alignment <= natural.align) {
        return natural; // L2: never lowers
    }
    natural.align = alignment;
    // A saturated size (over the storage limit, refused by the caller) stays saturated.
    if (natural.size <= std::numeric_limits<std::uint64_t>::max() - (alignment - 1)) {
        natural.size = (natural.size + alignment - 1) / alignment * alignment;
    }
    return natural;
}

StorageLayout field_aligned(StorageLayout natural, std::uint64_t alignment) {
    natural.align = std::max(natural.align, alignment);
    return natural;
}

std::uint64_t packed_cap(const std::vector<BuiltinAnnotation>& annotations) {
    for (const auto& a : annotations) {
        if (a.space == "layout" && a.name == "packed") {
            return a.number ? *a.number : 1; // power of two (parser / const fold), one per record
        }
    }
    return 0;
}

StorageLayout capped(StorageLayout natural, std::uint64_t cap) {
    if (cap != 0) {
        natural.align = std::min(natural.align, cap);
    }
    return natural;
}

StorageLayout union_of(const std::vector<StorageLayout>& members) {
    StorageLayout out{0, 1};
    for (const auto& member : members) {
        out.size = std::max(out.size, member.size);
        out.align = std::max(out.align, member.align);
    }
    return aligned({out.size, 1}, out.align);
}

} // namespace crux::layout
