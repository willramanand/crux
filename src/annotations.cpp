#include "annotations.hpp"

#include <array>

namespace crux::annotations {
namespace {

constexpr std::array<std::string_view, 8> namespaces = {"target", "build",   "link", "codegen",
                                                        "layout", "runtime", "meta", "test"};
constexpr std::array<std::string_view, 5> annotation_targets = {"struct", "enum", "field",
                                                                "variant", "fn"};
constexpr std::array<std::string_view, 1> meta_fields_choices = {"all"};
constexpr std::array<std::string_view, 4> gpu_rules = {"std140", "std430", "scalar",
                                                       "hlsl_cbuffer"};
// D780: the compiler-known shipped-std structs (`@runtime::lang_item("StringView")`).
constexpr std::array<std::string_view, 3> lang_items = {"StringView", "CStr", "WStr"};
// SA.6 slice 2 (D-C295): `@runtime::print` stream kinds; the index is the `Handler.to` argument.
constexpr std::array<std::string_view, 4> print_streams = {"stdout", "stdout_line", "stderr",
                                                           "stderr_line"};
constexpr unsigned record = Struct | CStruct | CUnion;
// Attachment table (layout-control.md, D-C52 [L]).
// Layout rows not effective yet (D695) on a target are refused (E0901): align is effective on
// struct since H3.1b, field + c struct since H3.1b2 (c union H3.1b3, static H4.3, D696), packed
// on struct since H3.2a, c struct since H3.2b, bits on c struct fields since H3.3a (native +
// packed H3.3b, checker), gpu (std140 / std430 / scalar) + vec H3.4a, hlsl_cbuffer + cb_element
// H3.4b.
constexpr std::array<Entry, 23> table = {{
    {"target",
     "os",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration,
     {}},
    {"target",
     "arch",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration,
     {}},
    {"target",
     "family",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration,
     {}},
    {"layout",
     "align",
     record | Field | Static,
     Argument::PowerOfTwo,
     {},
     "struct, c struct, c union, their fields, static",
     Struct | CStruct | CUnion | Field | Static,
     "H4.3"},
    {"layout",
     "packed",
     Struct | CStruct,
     Argument::OptionalPowerOfTwo,
     {},
     "struct, c struct",
     Struct | CStruct,
     {}},
    {"layout", "bits", Field, Argument::BitWidth, {}, "fields of struct, c struct", Field, {}},
    // H3.4a: std140 / std430 / scalar check (layout::gpu_check); `hlsl_cbuffer` lands in H3.4b
    // (Parser::attach_builtins refuses it, E0901).
    {"layout", "gpu", CStruct, Argument::Choice, gpu_rules, "c struct", CStruct, "H3.4b"},
    {"layout",
     "vec",
     GpuField,
     Argument::None,
     {},
     "fields of a @layout::gpu c struct",
     GpuField,
     {}},
    {"layout", "cb_element", CStruct, Argument::None, {}, "c struct", 0, "H3.4b"},
    // R6a.7 slice 4 (D-C241): an `extern C let / var` defined in a DLL; Windows reads it
    // through the import table (`__imp_name`), other targets ignore it.
    {"link", "dllimport", Static, Argument::None, {}, "extern C let / var", Static, {}},
    // R6a.8 (spec 15, D-C242): the C symbol of an `extern` / `export C fn` or an
    // `extern C let / var` when it differs from the Crux name; an ASCII C identifier. H9.2b
    // (D-C69): on a `c struct` field, the symbol `Library.load_table` resolves for it.
    {"link",
     "name",
     CFunction | Static | CField,
     Argument::Symbol,
     {},
     "extern / export C fn, extern C let / var, c struct fields",
     CFunction | Static | CField,
     {}},
    // L4: compile-time file / directory embed (core-ergonomics.md section 4); expression position
    // only.
    {"build", "embed", Expression, Argument::EmbedPath, {}, "expressions", Expression, {}},
    {"build", "embed_text", Expression, Argument::EmbedPath, {}, "expressions", Expression, {}},
    {"build", "embed_dir", Expression, Argument::EmbedPath, {}, "expressions", Expression, {}},
    // StringView to std source slice 2c (D780): a shipped-std struct the compiler names (the
    // type of a text literal); the checker refuses it outside shipped std (E0801).
    {"runtime",
     "lang_item",
     Struct,
     Argument::Choice,
     lang_items,
     "struct declarations in shipped std",
     Struct,
     {}},
    // SA.6 slice 3 (D-C296): a bodiless shipped-std `fn` whose semantics the compiler provides
    // (`std::memory` intrinsics); the checker binds calls by this marker, not by a name list.
    {"runtime",
     "builtin",
     Function,
     Argument::None,
     {},
     "fn declarations in shipped std",
     Function,
     {}},
    // SA.6 slice 2 (D-C295): a shipped-std print fn; a statement call `f($"..")` formats into
    // the callee module's `fmt::Handler` type made by `Handler.to(k)`, k = the choice's index.
    {"runtime",
     "print",
     Function,
     Argument::Choice,
     print_streams,
     "fn declarations in shipped std",
     Function,
     {}},
    // H7.4 (spec 15 SIMD rule 7, D-H7.8): a fn compiled with these LLVM per-arch features
    // (names checked against the target's feature table, E0802); calls outside a context that
    // enables them need `unsafe` (E0851).
    {"codegen",
     "target_feature",
     Function,
     Argument::FeatureList,
     {},
     "fn declarations",
     Function,
     {}},
    // RO.5 (vortex-mid-gaps.md): hosted process-wide panic hook in executable builds.
    {"runtime", "panic", Function, Argument::None, {}, "free function", Function, {}},
    // UA.1 (user-annotations.md, D-GX.79): marks a struct as a user annotation type.
    {"meta",
     "annotation",
     Struct,
     Argument::TargetList,
     annotation_targets,
     "struct declarations",
     Struct,
     {}},
    // UA.6 (spec 13, D-GX.85): opts a struct into exposing non-pub fields to external
    // `meta::fields<T>()`.
    {"meta",
     "fields",
     Struct | CStruct,
     Argument::Choice,
     meta_fields_choices,
     "struct and c struct declarations",
     Struct | CStruct,
     {}},
    // Test filtering and concurrency metadata on `test "..."` declarations.
    {"test", "tag", Test, Argument::TagList, {}, "test declarations", Test, {}},
    {"test", "serial", Test, Argument::None, {}, "test declarations", Test, {}},
}};

std::string_view argument_name(Argument argument) {
    switch (argument) {
    case Argument::None:
        return "none";
    case Argument::TargetValue:
        return "target_string";
    case Argument::PowerOfTwo:
        return "const_power_of_two";
    case Argument::OptionalPowerOfTwo:
        return "optional_const_power_of_two";
    case Argument::BitWidth:
        return "const_bit_width";
    case Argument::Choice:
        return "string_choice";
    case Argument::EmbedPath:
        return "embed_path";
    case Argument::Symbol:
        return "symbol_text";
    case Argument::FeatureList:
        return "feature_texts";
    case Argument::TargetList:
        return "target_list";
    case Argument::TagList:
        return "tag_texts";
    }
    return "none";
}

} // namespace

bool reserved_namespace(std::string_view space) {
    for (const auto name : namespaces) {
        if (name == space) {
            return true;
        }
    }
    return false;
}

const Entry* find(std::string_view space, std::string_view name) {
    for (const auto& entry : table) {
        if (entry.space == space && entry.name == name) {
            return &entry;
        }
    }
    return nullptr;
}

std::string_view pending(const Entry& entry, unsigned target) {
    if ((entry.effective & target) != 0) {
        return {};
    }
    return entry.lands;
}

std::span<const Entry> entries() {
    return table;
}

std::string capabilities_json() {
    // Names, argument kinds and choices are fixed identifiers: no JSON escaping needed.
    std::string out = "[";
    for (const auto& entry : table) {
        if (out.size() > 1) {
            out += ',';
        }
        out += "{\"name\":\"";
        out += entry.space;
        out += "::";
        out += entry.name;
        out += "\",\"argument\":\"";
        out += argument_name(entry.argument);
        out += "\",\"attaches\":\"";
        out += entry.attaches;
        out += "\",\"effective\":";
        out += entry.effective != 0 ? "true" : "false";
        if (!entry.choices.empty()) {
            out += ",\"choices\":[";
            for (size_t i = 0; i < entry.choices.size(); ++i) {
                out += i == 0 ? "\"" : ",\"";
                out += entry.choices[i];
                out += '"';
            }
            out += ']';
        }
        out += '}';
    }
    out += ']';
    return out;
}

} // namespace crux::annotations
