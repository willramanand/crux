#pragma once

// H3.1a (layout-control.md "Built-in annotation framework", spec section 0 "Built-in
// annotations"): one registry of the compiler's `@ns::name(args)` directives. The parser reads
// every `@ns::name(args)` through it; later phases add rows, not parsing.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace crux::annotations {

// What a directive attaches to (bit set). `c struct` landed in H3.1b2 (D-C57), `c union` in
// H3.1b3.
enum Target : unsigned {
    Declaration = 1U << 0, // any top-level declaration or import (`@target`)
    Struct = 1U << 1,
    CStruct = 1U << 2,
    CUnion = 1U << 3,
    Field = 1U << 4,    // field of a struct / c struct / c union
    GpuField = 1U << 5, // field of a `@layout::gpu` c struct
    Static = 1U << 6,   // module-level `let` / `var`
    // L4 (D-C217): an expression; only `@build::embed` / `@build::embed_text`, which the parser
    // reads in expression position (Parser::embedding), never through a declaration stack.
    Expression = 1U << 7,
    // R6a.8: an `extern C fn` / `export C fn` (`@link::name`).
    CFunction = 1U << 8,
    // SA.6 slice 3 (D-C296): a plain `fn` declaration (`@runtime::builtin`, shipped std only).
    Function = 1U << 9,
    // H9.2b (D-C69): a field of a `c struct` (`@link::name` = the `load_table` symbol).
    CField = 1U << 10,
    // UA.1 (D-GX.79): `enum` and `variant` targets for `@meta::annotation(...)`.
    Enum = 1U << 11,
    Variant = 1U << 12,
    // Test declarations (`@test::tag(...)`, `@test::serial`).
    Test = 1U << 13,
};

enum class Argument {
    None,               // `@layout::vec`
    TargetValue,        // `@target::os("windows")`: own E0120-E0122 path (D-C51)
    PowerOfTwo,         // `@layout::align(N)`
    OptionalPowerOfTwo, // `@layout::packed` / `@layout::packed(N)`
    BitWidth,           // `@layout::bits(W)`, W >= 1 (upper bound = field width, H3.3a)
    Choice,             // `@layout::gpu("std140")`: one string of `choices`
    EmbedPath,          // `@build::embed("file")`: a package-relative path literal (L4)
    Symbol,             // `@link::name("sym")`: a C symbol text (R6a.8; checked E0603 / E0611)
    FeatureList,        // `@codegen::target_feature("avx2", "fma")`: 1+ texts (H7.4, E0802)
    TargetList,         // `@meta::annotation("field", "struct")`: 1+ texts from `choices` (UA.1)
    TagList,            // `@test::tag("slow", "gpu")`: 1+ tag texts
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

// Fixed built-in namespaces (spec): `target build link codegen layout runtime meta`. Any other
// namespace is a user annotation (UA.1).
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
