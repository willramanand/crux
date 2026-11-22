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

std::uint64_t bit_width(const Field& field) {
    for (const auto& a : field.annotations) {
        if (a.space == "layout" && a.name == "bits" && a.number) {
            return *a.number; // checker proved 1..width (E0842)
        }
    }
    return 0;
}

bool has_bitfields(const Structure& record) {
    return std::any_of(record.fields.begin(), record.fields.end(),
                       [](const Field& f) { return bit_width(f) != 0; });
}

namespace {
std::uint64_t align_up(std::uint64_t value, std::uint64_t align) {
    return (value + align - 1) / align * align;
}
} // namespace

RecordPlaces c_struct_places(const Structure& record, const std::vector<StorageLayout>& fields,
                             const TargetDescription& target) {
    RecordPlaces out;
    out.fields.resize(fields.size());
    std::uint64_t align = 1;
    if (std::string_view{target.abi} != "msvc") {
        // clang ItaniumRecordLayoutBuilder::LayoutBitField: a bitfield that would cross the
        // aligned unit of its declared type starts at the next such unit. Under any pack
        // (bare or N) clang never pads a bitfield: it straddles units (D814).
        const bool packed = !record.c_union && packed_cap(record.annotations) != 0;
        std::uint64_t bits = 0;
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto field = fields[i];
            const auto width = bit_width(record.fields[i]);
            align = std::max(align, field.align);
            if (width == 0) {
                const auto offset = align_up((bits + 7) / 8, field.align);
                out.fields[i] = {offset, 0, 0};
                bits = (offset + field.size) * 8;
                continue;
            }
            const auto unit = field.align * 8;
            if (!packed && bits % unit + width > field.size * 8) {
                bits = align_up(bits, unit);
            }
            out.fields[i] = {bits / 8, bits % 8, width};
            bits += width;
        }
        out.whole = {align_up((bits + 7) / 8, align), align};
        return out;
    }
    // clang MicrosoftRecordLayoutBuilder::layoutBitField: units never straddle and only a
    // bitfield of the same declared size shares the open unit.
    std::uint64_t size = 0, unit_size = 0, remaining = 0;
    bool open = false;
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto field = fields[i];
        const auto width = bit_width(record.fields[i]);
        if (width != 0 && open && unit_size == field.size && width <= remaining) {
            const auto at = size * 8 - remaining;
            out.fields[i] = {at / 8, at % 8, width};
            remaining -= width;
            continue;
        }
        align = std::max(align, field.align);
        const auto offset = align_up(size, field.align);
        size = offset + field.size;
        open = width != 0;
        unit_size = field.size;
        remaining = open ? field.size * 8 - width : 0;
        out.fields[i] = {offset, 0, width};
    }
    out.whole = {align_up(size, align), align};
    return out;
}

} // namespace crux::layout
