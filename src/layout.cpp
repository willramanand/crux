#include "layout.hpp"

#include <algorithm>
#include <limits>
#include <string_view>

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

std::uint64_t field_alignment(std::uint64_t natural, const Structure& record, const Field& field,
                              const TargetDescription& target) {
    const auto raise = record_alignment(field.annotations);
    const auto cap = record.c_union ? 0 : packed_cap(record.annotations);
    if (cap == 0) {
        return std::max(natural, raise);
    }
    const bool pragma =
        std::any_of(record.annotations.begin(), record.annotations.end(), [](const auto& a) {
            return a.space == "layout" && a.name == "packed" && a.number;
        });
    if (record.c_layout && pragma && std::string_view{target.abi} != "msvc") {
        return std::min(std::max(natural, raise), cap); // Itanium: the pack caps the raise (L13)
    }
    return std::max(std::min(natural, cap), raise);
}

StorageLayout field_layout(StorageLayout natural, const Structure& record, const Field& field,
                           const TargetDescription& target) {
    natural.align = field_alignment(natural.align, record, field, target);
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
