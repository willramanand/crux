#pragma once

// H3.1b (layout-control.md "One layout engine", D-C53): the record layout rules the checker's
// storage layout, the H2.3a queries (memory::size_of / align_of / offset_of) and lowering share.
// Native records keep declaration order + natural alignment; `@layout::align(N)` on a struct
// raises its alignment to N (never lowers it, L2) and rounds its size up to N (L3). Lowering
// spells the raise as a trailing zero-byte marker `[0 x <N x i8>]` (IrTypes::align_marker), so
// LLVM's own struct layout equals this one by construction and field indices do not move.
// Later slices add `c struct` / `c union` (H3.1b2), packed (H3.2) and bitfields (H3.3).

#include "crux.hpp"

#include <cstdint>
#include <vector>

namespace crux::layout {

// The record-level `@layout::align(N)` among `annotations`, 0 when there is none.
std::uint64_t record_alignment(const std::vector<BuiltinAnnotation>& annotations);
// `natural` raised to `alignment` (0 = none): align = max, size rounded up to the new align.
StorageLayout aligned(StorageLayout natural, std::uint64_t alignment);
// H3.1b2: a field's `@layout::align(N)` (`record_alignment` of the field's directives) like C
// `_Alignas` on a member: align = max, size unchanged (the next field follows the value).
StorageLayout field_aligned(StorageLayout natural, std::uint64_t alignment);
// H3.2a (layout-control.md "Packed"): the record's `@layout::packed[(N)]` cap, 0 when not
// packed, 1 for a bare `@layout::packed`.
std::uint64_t packed_cap(const std::vector<BuiltinAnnotation>& annotations);
// H3.2b (layout-control.md "Packed", L13): the alignment of `field` (natural alignment
// `natural`) inside `record` on `target`, the one rule every layout site uses. Not packed:
// max(natural, raise). Native records and MSVC `c struct`s (clang-cl): max(min(natural, cap),
// raise), so a field `@layout::align` raises past the cap. Itanium `c struct` (linux / macos)
// with `packed(N)` = `#pragma pack(N)`: min(max(natural, raise), N), the pack caps the raise
// too; a bare `packed` = `__attribute__((packed))` keeps the raise.
std::uint64_t field_alignment(std::uint64_t natural, const Structure& record, const Field& field,
                              const TargetDescription& target);
// `natural` with field_alignment's align, size unchanged.
StorageLayout field_layout(StorageLayout natural, const Structure& record, const Field& field,
                           const TargetDescription& target);
// H3.1b3 (D701): a `c union` of `members` (each already field_aligned): every member at offset
// 0, align = max, size = max rounded up to the align (C11 6.7.2.1).
StorageLayout union_of(const std::vector<StorageLayout>& members);
// H3.3a (layout-control.md "Bitfields"): a field's `@layout::bits(W)` width, 0 when the field
// is a whole field.
std::uint64_t bit_width(const Field& field);
// Whether any field of `record` is a bitfield.
bool has_bitfields(const Structure& record);
// One field's place: `byte_offset` + `bit_offset` (0..7, from the byte's low bit) for a
// bitfield of `bit_width` bits; a whole field has bit_width 0 and bit_offset 0.
struct FieldPlace {
    std::uint64_t byte_offset = 0, bit_offset = 0, bit_width = 0;
};
struct RecordPlaces {
    StorageLayout whole;
    std::vector<FieldPlace> fields;
};
// H3.3a: a `c struct` with bitfields laid out by the target's C rule; `fields` = each field's
// storage after field_layout. Itanium (linux / macos): a bitfield joins the current bits while
// it fits the aligned unit of its declared type, so types share a unit (L16: one byte); MSVC
// (windows): a bitfield joins the open unit only when its declared type has the unit's size
// and the bits fit, else it opens a new unit at the type's alignment, never straddling (L16:
// 1 + pad + 4 = 8). `whole` is before any record `@layout::align` raise.
RecordPlaces c_struct_places(const Structure& record, const std::vector<StorageLayout>& fields,
                             const TargetDescription& target);

// H3.4a (layout-control.md "GPU check", rule 6, D-C60): `@layout::gpu("std140" | "std430" |
// "scalar")` on `record` only checks, never re-lays out: every field's engine (CPU) offset /
// array stride must be valid for the rule (Vulkan "Offset and Stride Assignment": base
// alignment, std140 16-rounded arrays / structs, vec3 = 4s aligned, no vector straddle, no
// member inside the padding after a struct / array). `@layout::vec` on `T[2..4]` maps a field
// to vecN (else E0802). The first mismatch -> E0841 naming the field, the CPU value, the
// rule's and a fix. No directive, or `hlsl_cbuffer` (H3.4b, refused by the parser) -> no-op.
// Needs every nominal layout of `program` measured.
void gpu_check(const Program& program, Source& source, const Structure& record);
// H3.4a: per field of a `@layout::gpu` record, before the c struct field checks (E0609):
// `@layout::vec` on anything but a scalar `T[2..4]` or a c struct of 2..4 fields of one scalar
// (std `Vec3`, H7.9 slice 2) -> E0802 (L23c), `bool` -> E0841 (L25).
void gpu_field_check(const Program& program, Source& source, const Structure& record,
                     const Field& field);

} // namespace crux::layout
