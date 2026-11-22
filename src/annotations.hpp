#pragma once

// H3.1a (layout-control.md "Built-in annotation framework", spec section 0 "Built-in
// annotations"): one registry of the compiler's `@ns::name(args)` directives. The parser reads
// every `@ns::name(args)` through it; later phases add rows, not parsing.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace crux::annotations {

// What a directive attaches to (bit set). `CStruct` / `CUnion` rows exist before the decls land
// (H3.1b, D-C57), so those directives are refused on every current declaration (E0801).
enum Target : unsigned {
    Declaration = 1U << 0, // any top-level declaration or import (`@target`)
    Struct = 1U << 1,
    CStruct = 1U << 2,
    CUnion = 1U << 3,
    Field = 1U << 4,    // field of a struct / c struct / c union
    GpuField = 1U << 5, // field of a `@layout::gpu` c struct
    Static = 1U << 6,   // module-level `let` / `var`
};

enum class Argument {
    None,               // `@layout::vec`
    TargetValue,        // `@target::os("windows")`: own E0120-E0122 path (D-C51)
    PowerOfTwo,         // `@layout::align(N)`
    OptionalPowerOfTwo, // `@layout::packed` / `@layout::packed(N)`
    BitWidth,           // `@layout::bits(W)`, W >= 1 (upper bound = field width, H3.3a)
    Choice,             // `@layout::gpu("std140")`: one string of `choices`
};

struct Entry {
    std::string_view space, name;
    unsigned targets;
    Argument argument;
    std::span<const std::string_view> choices;
    std::string_view attaches; // diagnostic text: "struct, c struct, c union, field, static"
    // H3.1a fix (D695): the targets on which the directive has its effect; on any other valid
    // target it is parsed and checked but its engine has not landed (`lands` names the step) ->
    // refused (E0901), never silently ignored. 0 = no effect anywhere yet.
    unsigned effective;
    std::string_view lands;
};

// Fixed built-in namespaces (spec): `target build link codegen layout runtime`. Any other
// namespace is a user annotation (E0901).
bool reserved_namespace(std::string_view space);
const Entry* find(std::string_view space, std::string_view name);
// The step that lands `entry` on `target` (E0901 text), empty when effective there.
std::string_view pending(const Entry& entry, unsigned target);
std::span<const Entry> entries();
// `"builtin_annotations":[...]` body for `crux capabilities`: one object per row.
std::string capabilities_json();
// Largest `align` / `packed` argument: LLVM's maximum alignment (representation limit, D-C55).
constexpr std::uint64_t max_alignment = std::uint64_t{1} << 32U;

} // namespace crux::annotations
