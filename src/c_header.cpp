#include "c_header.hpp"

#include "layout.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

namespace crux {
namespace {

// Words a C11 or C++17 compiler reserves: a Crux name spelled like one gets a trailing `_`.
bool c_reserved(std::string_view word) {
    static constexpr std::string_view words[] = {"_Alignas",
                                                 "_Alignof",
                                                 "_Atomic",
                                                 "_Bool",
                                                 "_Complex",
                                                 "_Generic",
                                                 "_Imaginary",
                                                 "_Noreturn",
                                                 "_Static_assert",
                                                 "_Thread_local",
                                                 "alignas",
                                                 "alignof",
                                                 "and",
                                                 "asm",
                                                 "auto",
                                                 "bool",
                                                 "break",
                                                 "case",
                                                 "catch",
                                                 "char",
                                                 "class",
                                                 "const",
                                                 "constexpr",
                                                 "continue",
                                                 "decltype",
                                                 "default",
                                                 "delete",
                                                 "do",
                                                 "double",
                                                 "else",
                                                 "enum",
                                                 "explicit",
                                                 "export",
                                                 "extern",
                                                 "false",
                                                 "float",
                                                 "for",
                                                 "friend",
                                                 "goto",
                                                 "if",
                                                 "inline",
                                                 "int",
                                                 "long",
                                                 "mutable",
                                                 "namespace",
                                                 "new",
                                                 "noexcept",
                                                 "not",
                                                 "nullptr",
                                                 "operator",
                                                 "or",
                                                 "private",
                                                 "protected",
                                                 "public",
                                                 "register",
                                                 "restrict",
                                                 "return",
                                                 "short",
                                                 "signed",
                                                 "sizeof",
                                                 "static",
                                                 "static_assert",
                                                 "struct",
                                                 "switch",
                                                 "template",
                                                 "this",
                                                 "throw",
                                                 "true",
                                                 "try",
                                                 "typedef",
                                                 "typeid",
                                                 "typename",
                                                 "union",
                                                 "unsigned",
                                                 "using",
                                                 "virtual",
                                                 "void",
                                                 "volatile",
                                                 "while",
                                                 "xor"};
    return std::find(std::begin(words), std::end(words), word) != std::end(words);
}

std::string c_word(const std::string& word) {
    return c_reserved(word) ? word + "_" : word;
}

// `Name` of a nominal type's internal `pkg.module.Name<args>`: the last path part of the base,
// then the args with every non-identifier byte as `_`.
std::string c_type_name(const std::string& internal) {
    const auto open = internal.find('<');
    const std::string base = internal.substr(0, open);
    const auto dot = base.rfind('.');
    std::string out = dot == std::string::npos ? base : base.substr(dot + 1);
    if (open != std::string::npos) {
        for (char c : internal.substr(open)) {
            const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_';
            out += ident ? c : '_';
        }
        while (out.size() > 1 && out.back() == '_') {
            out.pop_back();
        }
    }
    return c_word(out);
}

// The include guard / macro prefix of `cmath.h`: `CMATH`.
std::string macro_prefix(const std::string& file_name) {
    std::string stem = file_name.substr(0, file_name.rfind('.'));
    std::string out;
    for (char c : stem) {
        if (c >= 'a' && c <= 'z') {
            out += static_cast<char>(c - 'a' + 'A');
        } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out += c;
        } else {
            out += '_';
        }
    }
    if (out.empty() || (out[0] >= '0' && out[0] <= '9')) {
        out = "CRUX_" + out;
    }
    return out;
}

// A `c enum` constant as written (`-1`, `0x10`, `1_000`, `7u8`): sign + magnitude.
std::optional<std::pair<bool, uint64_t>> enum_value(const std::string& text) {
    std::string_view rest = text;
    const bool negative = rest.starts_with('-');
    if (negative) {
        rest.remove_prefix(1);
    }
    unsigned base = 10;
    if (rest.size() > 2 && rest[0] == '0' && (rest[1] == 'x' || rest[1] == 'b' || rest[1] == 'o')) {
        base = rest[1] == 'x' ? 16 : rest[1] == 'b' ? 2 : 8;
        rest.remove_prefix(2);
    }
    uint64_t value = 0;
    bool digits = false;
    for (char c : rest) {
        if (c == '_') {
            continue;
        }
        unsigned digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<unsigned>(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = static_cast<unsigned>(c - 'a' + 10);
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = static_cast<unsigned>(c - 'A' + 10);
        } else {
            break; // a type suffix (`u8`, `i32`)
        }
        if (digit >= base || value > (UINT64_MAX - digit) / base) {
            return std::nullopt;
        }
        value = value * base + digit;
        digits = true;
    }
    if (!digits) {
        return std::nullopt;
    }
    return std::pair{negative, value};
}

class Writer {
  public:
    Writer(const Program& program, const CHeaderOptions& options)
        : program(program), prefix(macro_prefix(options.file_name)), shared(options.shared) {}

    CHeader run() {
        std::vector<std::pair<const Unit*, const Function*>> exports;
        for (const auto& unit : program.units) {
            for (const auto& f : unit->module.functions) {
                if (library_export(program, *unit, f)) {
                    exports.emplace_back(unit.get(), &f);
                }
            }
        }
        std::string prototypes;
        for (const auto& [unit, f] : exports) {
            at_unit = unit;
            at_span = f->span;
            prototypes += prototype(*unit, *f);
        }
        return assemble(prototypes);
    }

  private:
    const Program& program;
    std::string prefix;
    bool shared;
    const Unit* at_unit = nullptr;
    Span at_span;
    // C name -> the internal name that owns it (one C name, one type).
    std::map<std::string, std::string> owners;
    std::set<std::string> forward_done, defined, simd_done;
    std::string forwards, definitions, simd_types;

    [[noreturn]] void refuse(const std::string& why) const {
        at_unit->source->fail("E0614", "the C header cannot spell this export: " + why, at_span);
    }

    const Structure* nominal(const Type& t) const {
        if (t.form != Type::Named || !program.structures) {
            return nullptr;
        }
        const auto found = program.structures->find(t.name.str());
        return found == program.structures->end() ? nullptr : found->second;
    }

    std::string claim(const std::string& internal) {
        const auto name = c_type_name(internal);
        const auto [it, inserted] = owners.emplace(name, internal);
        if (!inserted && it->second != internal) {
            refuse("types `" + display_name(it->second) + "` and `" + display_name(internal) +
                   "` would both be `" + name + "` in C; rename one");
        }
        return name;
    }

    static std::string scalar(const Type& t) {
        const std::string name = t.name.str();
        static const std::map<std::string, std::string> table = {{"i8", "int8_t"},
                                                                 {"i16", "int16_t"},
                                                                 {"i32", "int32_t"},
                                                                 {"i64", "int64_t"},
                                                                 {"u8", "uint8_t"},
                                                                 {"u16", "uint16_t"},
                                                                 {"u32", "uint32_t"},
                                                                 {"u64", "uint64_t"},
                                                                 {"usize", "size_t"},
                                                                 {"isize", "ptrdiff_t"},
                                                                 {"f32", "float"},
                                                                 {"f64", "double"},
                                                                 {"f16", "_Float16"},
                                                                 {"bf16", "__bf16"},
                                                                 {"bool", "bool"},
                                                                 {"i128", "__int128"},
                                                                 {"u128", "unsigned __int128"},
                                                                 {"void", "void"}};
        const auto found = table.find(name);
        return found == table.end() ? std::string{} : found->second;
    }

    // `crux_f32x4`: one typedef per Simd shape, guarded so two generated headers can meet.
    std::string simd(const Type& t) {
        const auto lane = scalar(*t.element);
        if (lane.empty() || t.element->name == "bool") {
            refuse("`" + display_name(t.name.str()) + "` has no C lane type");
        }
        const std::string name = "crux_" + t.element->name.str() + "x" + std::to_string(t.length);
        if (simd_done.insert(name).second) {
            const auto shape = simd_layout(t);
            const std::string guard =
                "CRUX_SIMD_" + t.element->name.str() + "X" + std::to_string(t.length);
            std::string upper;
            for (char c : guard) {
                upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
            }
            simd_types += "#ifndef " + upper + "\n#define " + upper + "\n#if defined(__clang__)\n" +
                          "typedef " + lane + " " + name + " __attribute__((ext_vector_type(" +
                          std::to_string(t.length) + ")));\n#else\ntypedef struct " + name +
                          " {\n" + "    " + prefix + "_ALIGNAS(" + std::to_string(shape.align) +
                          ") " + lane + " v[" + std::to_string(t.length) + "];\n} " + name +
                          ";\n#endif\n#endif\n" + assert_size(name, shape) + "\n";
        }
        return name;
    }

    std::string assert_size(const std::string& name, StorageLayout shape) const {
        return prefix + "_STATIC_ASSERT(sizeof(" + name + ") == " + std::to_string(shape.size) +
               ", \"" + name + " size\");\n" + prefix + "_STATIC_ASSERT(" + prefix + "_ALIGNOF(" +
               name + ") == " + std::to_string(shape.align) + ", \"" + name + " alignment\");\n";
    }

    void forward(const std::string& keyword, const std::string& name) {
        if (forward_done.insert(name).second) {
            forwards += "typedef " + keyword + " " + name + " " + name + ";\n";
        }
    }

    // The C spelling of `t` as a base type (declarators add `*` / `[N]` / `(..)`), defining what a
    // value of it needs; `pointee`: reached through a pointer, so a native record is a handle.
    std::string base(const Type& t, bool pointee) {
        if (t.simd()) {
            return simd(t);
        }
        if (const auto s = scalar(t); !s.empty()) {
            return s;
        }
        const auto* record = nominal(t);
        if (!record) {
            if (pointee && t.form == Type::Named && program.enumerations &&
                program.enumerations->contains(t.name.str())) {
                const auto name = claim(t.name.str());
                forward("struct", name);
                return name;
            }
            refuse("type `" + display_name(t.name.str()) + "` has no C spelling");
        }
        const auto name = claim(t.name.str());
        if (record->c_opaque) {
            forward("struct", name);
            return name;
        }
        if (record->distinct) {
            define_distinct(*record, name);
            return name;
        }
        if (record->c_layout) {
            const auto laid = program.nominal_layouts->find(t.name.str());
            if (laid == program.nominal_layouts->end() || laid->second.size == 0) {
                // C has no empty struct: an empty or unsized record is a handle.
                forward(record->c_union ? "union" : "struct", name);
                return name;
            }
            forward(record->c_union ? "union" : "struct", name);
            define_record(*record, name);
            return name;
        }
        if (pointee) {
            forward("struct", name); // a native record: opaque to C
            return name;
        }
        refuse("native type `" + display_name(t.name.str()) + "` crosses by value");
    }

    // `decl(t, "x")` = `int32_t x`, `const float *x`, `int32_t (*x)(int32_t)`, `uint8_t x[4]`.
    std::string declare(const Type& t, const std::string& inner, bool pointee = false,
                        bool constant = false) {
        const std::string qualifier = constant ? "const " : "";
        switch (t.form) {
        case Type::Pointer:
        case Type::ConstPointer: {
            std::string next = "*" + (constant ? std::string(" const ") : std::string()) + inner;
            const auto& element = *t.element;
            if (element.form == Type::Array || element.fn_pointer()) {
                next = "(" + next + ")";
            }
            return declare(element, next, true, t.form == Type::ConstPointer);
        }
        case Type::Optional:
            if (!t.null_niche()) {
                refuse("optional `" + display_name(t.name.str()) + "` has no C form");
            }
            return declare(*t.element, inner, pointee, constant);
        case Type::Array:
            if (t.length == Type::unsized) {
                refuse("an unsized array has no C form");
            }
            return declare(*t.element, inner + "[" + std::to_string(t.length) + "]", false,
                           constant);
        case Type::FnPointer: {
            if (!t.c_fn_pointer() || t.fn_abi() != Abi::C) {
                refuse("only `extern C fn` pointers cross into C");
            }
            std::string params;
            for (const auto& p : *t.params) {
                params += (params.empty() ? "" : ", ") + declare(p, "");
            }
            if (t.c_variadic()) {
                params += params.empty() ? "..." : ", ...";
            }
            if (params.empty()) {
                params = "void";
            }
            return declare(*t.element, "(*" + (constant ? std::string("const ") : "") + inner +
                                           ")(" + params + ")");
        }
        case Type::Named: {
            const auto b = base(t, pointee);
            return qualifier + b + (inner.empty() ? "" : " " + inner);
        }
        default:
            refuse("type `" + display_name(t.name.str()) + "` has no C form");
        }
    }

    void define_distinct(const Structure& record, const std::string& name) {
        if (!defined.insert(name).second) {
            return;
        }
        std::string text = "typedef " + declare(record.fields[0].type, name) + ";\n";
        if (record.c_enum) {
            std::string constants, defines;
            for (const auto& member : record.c_enum_members) {
                const auto value = enum_value(member.value);
                if (!value) {
                    refuse("c enum constant `" + member.name + "` is not an integer literal");
                }
                const auto [negative, magnitude] = *value;
                const std::string constant = name + "_" + member.name;
                if (magnitude <= (negative ? 2147483648ULL : 2147483647ULL)) {
                    constants += "    " + constant + " = " + (negative ? "-" : "") +
                                 std::to_string(magnitude) + ",\n";
                } else {
                    defines.append("#define ").append(constant).append(" ((").append(name);
                    defines.append(negative ? ")-" : ")").append(std::to_string(magnitude));
                    defines.append(negative ? "LL)\n" : "ULL)\n");
                }
            }
            if (!constants.empty()) {
                text += "enum {\n" + constants + "};\n";
            }
            text += defines;
        }
        definitions += text + "\n";
    }

    void define_record(const Structure& record, const std::string& name) {
        if (!defined.insert(name).second) {
            return;
        }
        if (layout::has_bitfields(record)) {
            refuse("c struct `" + name + "` has bitfields (no portable C spelling yet)");
        }
        if (layout::packed_cap(record.annotations) != 0) {
            refuse("c struct `" + name + "` is packed (no portable C spelling yet)");
        }
        const auto laid = record_layout(program, record);
        const auto raise = layout::record_alignment(record.annotations);
        std::string body, asserts;
        for (size_t i = 0; i < record.fields.size(); ++i) {
            const auto& field = record.fields[i];
            const auto natural = storage_layout(program, field.type);
            auto align = laid.fields[i].storage.align;
            if (i == 0 && raise > align) {
                align = raise; // the record's raise, spelled on its first member
            }
            const std::string member = c_word(field.name);
            const std::string alignas_text =
                align > natural.align ? prefix + "_ALIGNAS(" + std::to_string(align) + ") "
                                      : std::string{};
            body += "    " + alignas_text + declare(field.type, member) + ";\n";
            asserts.append(prefix).append("_STATIC_ASSERT(offsetof(").append(name).append(", ");
            asserts.append(member).append(") == ").append(std::to_string(laid.fields[i].offset));
            asserts.append(", \"").append(name).append(".").append(member).append(" offset\");\n");
        }
        definitions += doc_lines(unit_of(record.module_name), record.span.start) +
                       std::string(record.c_union ? "union " : "struct ") + name + " {\n" + body +
                       "};\n" + assert_size(name, laid.whole) + asserts + "\n";
    }

    // The `///` lines directly above the declaration starting at byte `start` of `unit`, as `//`
    // lines (the checker does not attach doc comments; only `crux doc` does).
    static std::string doc_lines(const Unit* unit, size_t start) {
        if (!unit || start > unit->source->text.size()) {
            return {};
        }
        const std::string_view text(unit->source->text);
        std::vector<std::string_view> lines;
        size_t line_start = text.rfind('\n', start == 0 ? 0 : start - 1);
        line_start = line_start == std::string_view::npos || start == 0 ? 0 : line_start + 1;
        while (line_start > 0) {
            const size_t end = line_start - 1; // the '\n' ending the previous line
            const auto before = end == 0 ? std::string_view::npos : text.rfind('\n', end - 1);
            const size_t begin = before == std::string_view::npos ? 0 : before + 1;
            auto line = text.substr(begin, end - begin);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
                line.remove_prefix(1);
            }
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.remove_suffix(1);
            }
            if (!line.starts_with("///") || lines.size() >= 64) {
                break;
            }
            line.remove_prefix(3);
            lines.push_back(line);
            line_start = begin;
        }
        std::string out;
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            // A trailing backslash (even before spaces) would splice the next line into the
            // comment (C translation phase 2), so end such a line with a harmless dot.
            out += "//" + std::string(*it) + (it->ends_with('\\') ? " .\n" : "\n");
        }
        return out;
    }
    const Unit* unit_of(const std::string& module_name) const {
        for (const auto& unit : program.units) {
            if (unit->module.name == module_name) {
                return unit.get();
            }
        }
        return nullptr;
    }

    std::string prototype(const Unit& unit, const Function& f) {
        if (f.abi != Abi::C) {
            refuse("only the C calling convention is spelled");
        }
        std::string params;
        for (const auto& p : f.parameters) {
            params += (params.empty() ? "" : ", ") + declare(p.type, c_word(p.name));
        }
        if (params.empty()) {
            params = "void";
        }
        return doc_lines(&unit, f.span.start) + prefix + "_API " +
               declare(f.result, f.link_name + "(" + params + ")") + ";\n";
    }

    CHeader assemble(const std::string& prototypes) const {
        const std::string guard = prefix + "_H";
        std::string out = "// Generated by cruxc --emit-header; do not edit.\n#ifndef " + guard +
                          "\n#define " + guard +
                          "\n\n#include <stdbool.h>\n#include "
                          "<stddef.h>\n#include <stdint.h>\n\n";
        out += "#if defined(__cplusplus)\n#define " + prefix + "_STATIC_ASSERT static_assert\n" +
               "#define " + prefix + "_ALIGNOF(T) alignof(T)\n#define " + prefix +
               "_ALIGNAS(N) alignas(N)\n#else\n#define " + prefix +
               "_STATIC_ASSERT _Static_assert\n#define " + prefix + "_ALIGNOF(T) _Alignof(T)\n" +
               "#define " + prefix + "_ALIGNAS(N) _Alignas(N)\n#endif\n";
        // F-039: one header for every target of a shared library (a repo shared by a Windows
        // and a Linux build gets the same bytes), so the import spelling is chosen by the C
        // compiler, not by the build that wrote the header.
        if (shared) {
            out += "#if defined(_WIN32)\n#define " + prefix +
                   "_API __declspec(dllimport)\n#elif defined(__GNUC__)\n#define " + prefix +
                   "_API __attribute__((visibility(\"default\")))\n#else\n#define " + prefix +
                   "_API\n#endif\n";
        } else {
            out += "#define " + prefix + "_API\n";
        }
        out += "\n#if defined(__cplusplus)\nextern \"C\" {\n#endif\n\n";
        if (!simd_types.empty()) {
            out += simd_types;
        }
        if (!forwards.empty()) {
            out += forwards + "\n";
        }
        out += definitions + prototypes;
        // The ABI tie: the symbol names a hash of everything above, the library defines it
        // (LoweringOptions::abi_symbol) and the header references it from every translation
        // unit, so a host built with a stale header fails to link with the symbol named.
        // `/include:` on MSVC-style links (a DLL's data is reached through `__imp_`).
        const std::string symbol = prefix + "_CRUX_ABI_" + fingerprint(out).substr(0, 16);
        out += "\n// ABI check: the library generated with this header defines " + symbol +
               ".\n// \"undefined symbol " + symbol +
               "\" = this header and the library come from different builds;\n// regenerate "
               "the header with the library (cruxc --emit-header).\n" +
               prefix + "_API extern const unsigned char " + symbol +
               ";\n#if defined(_MSC_VER)\n#pragma comment(linker, \"/include:" +
               (shared ? "__imp_" : "") + symbol +
               "\")\n#else\nstatic const unsigned char* const " + prefix +
               "_crux_abi_ref __attribute__((used)) = &" + symbol + ";\n#endif\n";
        out += "\n#if defined(__cplusplus)\n}\n#endif\n\n#endif // " + guard + "\n";
        return {out, symbol};
    }
};

} // namespace

CHeader c_header(const Program& program, const CHeaderOptions& options) {
    return Writer(program, options).run();
}

} // namespace crux
