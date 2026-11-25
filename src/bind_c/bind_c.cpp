#include "bind_c/bind_c.hpp"

#include "bind_c/libclang.hpp"
#include "bind_c/manifest.hpp"
#include "bind_c/overlay.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "target.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace crux::bind_c {
namespace fs = std::filesystem;
namespace {
struct Options {
    fs::path header;
    std::string module;
    std::string target;
    std::vector<fs::path> includes;
    std::vector<std::string> defines;
    std::optional<fs::path> sysroot;
    // R6a.9d: trusted `-isystem` roots whose declarations are not bound (clang's builtin
    // headers, a C runtime / SDK's support headers).
    std::vector<fs::path> system_includes;
    // R6a.9e slice 3 (D795): add libclang's own builtin headers (stddef.h, stdint.h) as the
    // last system root, found beside the configured libclang without loading it.
    bool clang_builtins = false;
    fs::path out;
    // HX1.7 (L1604): `crux build` passes the package root (+ env-rooted include dirs): the
    // manifest checked its paths at parse; a link swapped in since then resolves outside here.
    std::vector<fs::path> confine;
    // R6a.9e slice 3 (D794): wall-clock budget for the libclang work (parse + collect).
    unsigned timeout_seconds = 600;
    // H9.3a (D-C74): annotation overlay TOML (hand-written or scripts/vk_overlay.py output).
    std::optional<fs::path> overlay;
    std::string overlay_digest; // set by generate(): part of the cache key
};

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

bool ascii_c_identifier(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    auto head = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    if (!head(name.front())) {
        return false;
    }
    for (char c : name) {
        if (!head(c) && !(c >= '0' && c <= '9')) {
            return false;
        }
    }
    return true;
}

// The names the checker reserves for built-in types (E0101 "duplicate or reserved declaration
// name"): scalars (`u8`, `c_int`, `bool`, ..) and the std-less generics.
bool reserved_type_name(const std::string& name) {
    return Type{name}.bits() || name == "void" || name == "Result" || name == "Slice" ||
           name == "SliceMut";
}

// D985: a C name that is a Crux reserved word or built-in type name gets a trailing `_`
// (`type` -> `type_`, `u8` -> `u8_`).
std::string crux_name(const std::string& c_name) {
    return reserved_word(c_name) || reserved_type_name(c_name) ? c_name + "_" : c_name;
}

bool module_path_ok(std::string_view path) {
    size_t start = 0;
    while (true) {
        const size_t end = path.find("::", start);
        const std::string_view part = path.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!valid_identifier(part)) {
            return false;
        }
        if (end == std::string_view::npos) {
            return true;
        }
        start = end + 2;
    }
}

fs::path canonical_or_empty(const fs::path& path) {
    std::error_code error;
    fs::path result = fs::weakly_canonical(fs::absolute(path, error), error);
    return error ? fs::path() : result;
}

bool under(const fs::path& file, const fs::path& root) {
    const fs::path relative = file.lexically_relative(root);
    return !relative.empty() && *relative.begin() != ".." && !relative.is_absolute();
}

// Parses `bind-c` arguments: `--opt value` or `--opt=value`.
Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string value;
        bool has_value = false;
        if (const size_t eq = arg.find('='); arg.starts_with("--") && eq != std::string::npos) {
            value = arg.substr(eq + 1);
            arg.resize(eq);
            has_value = true;
        }
        auto take = [&]() -> std::string {
            if (has_value) {
                return value;
            }
            if (i + 1 >= argc) {
                throw Failure("missing value after " + arg);
            }
            return argv[++i];
        };
        if (arg == "--header") {
            options.header = take();
        } else if (arg == "--module") {
            options.module = take();
        } else if (arg == "--target") {
            options.target = take();
        } else if (arg == "--include") {
            options.includes.emplace_back(take());
        } else if (arg == "--define") {
            options.defines.push_back(take());
        } else if (arg == "--sysroot") {
            options.sysroot = fs::path(take());
        } else if (arg == "--system-include") {
            options.system_includes.emplace_back(take());
        } else if (arg == "--confine") {
            if (options.confine.size() >= 256) {
                throw Failure("--confine is given at most 256 times");
            }
            options.confine.emplace_back(take());
        } else if (arg == "--overlay") {
            if (options.overlay) {
                throw Failure("--overlay is given at most once");
            }
            options.overlay = fs::path(take());
        } else if (arg == "--clang-builtins" && !has_value) {
            options.clang_builtins = true;
        } else if (arg == "--out") {
            options.out = take();
        } else if (arg == "--timeout") {
            const std::string seconds = take();
            unsigned parsed = 0;
            const auto [end, error] =
                std::from_chars(seconds.data(), seconds.data() + seconds.size(), parsed);
            if (error != std::errc() || end != seconds.data() + seconds.size() || parsed == 0 ||
                parsed > 86400) {
                throw Failure("--timeout takes whole seconds from 1 to 86400");
            }
            options.timeout_seconds = parsed;
        } else {
            throw Failure("unknown bind-c option (see crux bind-c --help)");
        }
    }
    if (options.header.empty() || options.module.empty() || options.target.empty() ||
        options.out.empty()) {
        throw Failure("--header, --module, --target and --out are required");
    }
    if (!module_path_ok(options.module)) {
        throw Failure("--module must be a Crux module path (identifiers joined by ::)");
    }
    for (const std::string& define : options.defines) {
        const size_t eq = define.find('=');
        if (!ascii_c_identifier(std::string_view(define).substr(0, eq))) {
            throw Failure("--define takes NAME or NAME=VALUE with an ASCII C identifier NAME");
        }
    }
    return options;
}

std::string text(const LibClang& clang, CXString value) {
    const char* raw = clang.clang_getCString(value);
    std::string result = raw ? raw : "";
    clang.clang_disposeString(value);
    return result;
}

std::string float_literal(double value);

// The Crux literal of a clang-evaluated initializer (consumes `result`): an integer (exact) or a
// finite floating value; "" for anything else (string, pointer, not constant).
std::string evaluated_literal(const LibClang& clang, CXEvalResult result) {
    std::string literal;
    if (!result) {
        return literal;
    }
    const int kind = clang.clang_EvalResult_getKind(result);
    if (kind == CXEval_Int) {
        literal = clang.clang_EvalResult_isUnsignedInt(result)
                      ? std::to_string(clang.clang_EvalResult_getAsUnsigned(result))
                      : std::to_string(clang.clang_EvalResult_getAsLongLong(result));
    } else if (kind == CXEval_Float) {
        const double value = clang.clang_EvalResult_getAsDouble(result);
        if (std::isfinite(value)) {
            literal = float_literal(value);
        }
    }
    clang.clang_EvalResult_dispose(result);
    return literal;
}

// One generator run over a parsed translation unit.
class Generator {
  public:
    Generator(const LibClang& clang, const TargetDescription& target, std::vector<fs::path> bound,
              const Overlay* overlay)
        : clang_(clang), windows_(std::string_view(target.os) == "windows"),
          bound_(std::move(bound)), overlay_(overlay) {}

    // H9.3a (D-C74): a SAL annotation and the overlay disagree (E0803).
    const std::vector<std::string>& conflicts() const {
        return conflicts_;
    }

    void collect(CXTranslationUnit unit) {
        unit_ = unit;
        // Macros first: a handle typedef is recognised by the macro expansion it came from.
        clang_.clang_visitChildren(
            clang_.clang_getTranslationUnitCursor(unit),
            [](CXCursor cursor, CXCursor, CXClientData data) {
                static_cast<Generator*>(data)->preprocessor(cursor);
                return CXChildVisit_Continue;
            },
            this);
        clang_.clang_visitChildren(
            clang_.clang_getTranslationUnitCursor(unit),
            [](CXCursor cursor, CXCursor, CXClientData data) {
                static_cast<Generator*>(data)->top_level(cursor);
                return CXChildVisit_Continue;
            },
            this);
        // Anonymous enums no typedef named: their constants become `pub const`.
        for (const auto& [where, cursor] : anonymous_enums_) {
            if (!enums_.contains(where)) {
                enum_constants(cursor);
            }
        }
    }

    // Object-like macros with a body, in bound files, in definition order (R6a.9b).
    const std::vector<std::string>& macros() const {
        return macros_;
    }

    // A macro clang evaluated to an integer or floating constant of C type `type`.
    void constant(const std::string& name, CXType type, const std::string& literal,
                  std::string_view kind = "macro") {
        const char* mapped = scalar(clang_.clang_getCanonicalType(type).kind);
        if (!mapped || std::string_view(mapped) == "c_bool") {
            skip(kind, name, "E0606 constant of a C type with no Crux constant form");
            return;
        }
        const std::string crux = crux_name(name);
        // `enum { P_ONE = 1 }; #define P_ONE P_ONE` (glibc idiom): the macro re-states the enum
        // constant already bound, so it is dropped, not an E0611 collision. Only the same value:
        // `enum { A = 1 }; #define A 2` stays a collision.
        if (const auto taken = enum_constant_values_.find(crux);
            taken != enum_constant_values_.end() && taken->second == literal) {
            return;
        }
        if (claim(crux, kind, name)) {
            constants_.push_back("pub const " + crux + ": " + mapped + " = " + literal + ";\n");
            constant_notes_.push_back({crux, name, mapped});
        }
    }

    void macro_skipped(const std::string& name) {
        skip("macro", name, "E0606 not an integer or floating constant");
    }

    std::string render(const std::string& module, const std::string& header_name) {
        std::ostringstream out;
        // No generator version in the text: a version bump must not churn checked-in output
        // (the 9c manifest carries it).
        out << banner;
        if (ascii_c_identifier_path(header_name)) {
            out << banner_from << header_name;
        }
        out << banner_end << "\nmodule " << module << ";\n";
        for (const std::string& item : items_) {
            out << "\n" << item;
        }
        if (!constants_.empty()) {
            out << "\n";
            for (const std::string& item : constants_) {
                out << item;
            }
        }
        if (!skipped_.empty()) {
            out << "\n// Not bound:\n";
            for (const std::string& line : skipped_) {
                out << "// " << line << "\n";
            }
        }
        return out.str();
    }

    const std::vector<std::string>& collisions() const {
        return collisions_;
    }

    const std::vector<ManifestSkip>& skips() const {
        return skips_;
    }

    std::vector<std::string> manifest_items() const {
        std::vector<std::string> result = manifest_;
        for (const ConstantNote& c : constant_notes_) {
            result.push_back("\n[[item]]\nkind = \"constant\"\nname = " + toml_quote(c.crux) +
                             "\nc_name = " + toml_quote(c.c_name) +
                             "\ntype = " + toml_quote(c.type) + "\n");
        }
        return result;
    }

  private:
    static bool ascii_c_identifier_path(std::string_view name) {
        if (name.empty()) {
            return false;
        }
        for (char c : name) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    struct Location {
        std::string file;
        unsigned offset = 0;
        bool operator<(const Location& other) const {
            return file != other.file ? file < other.file : offset < other.offset;
        }
    };

    // H9.3a: one SAL annotation use and its macro arguments.
    struct SalSite {
        std::string name;
        std::vector<std::string> args;
    };

    Location location(CXCursor cursor) const {
        CXFile file = nullptr;
        unsigned line = 0, column = 0, offset = 0;
        clang_.clang_getFileLocation(clang_.clang_getCursorLocation(cursor), &file, &line, &column,
                                     &offset);
        Location result;
        if (file) {
            result.file = text(clang_, clang_.clang_getFileName(file));
        }
        result.offset = offset;
        return result;
    }

    bool in_bound_file(CXCursor cursor) const {
        const Location where = location(cursor);
        if (where.file.empty()) {
            return false;
        }
        const fs::path path = canonical_or_empty(where.file);
        for (const fs::path& root : bound_) {
            if (under(path, root)) {
                return true;
            }
        }
        return false;
    }

    std::string spelling(CXCursor cursor) const {
        return text(clang_, clang_.clang_getCursorSpelling(cursor));
    }

    void skip(std::string_view kind, const std::string& name, std::string_view reason) {
        std::string line(kind);
        line += ' ';
        line += name.empty()               ? std::string("<anonymous>")
                : ascii_c_identifier(name) ? name
                                           : std::string("<non-ASCII name>");
        line += ": ";
        line += reason;
        skipped_.push_back(std::move(line));
        skips_.push_back({std::string(kind),
                          name.empty()               ? std::string("<anonymous>")
                          : ascii_c_identifier(name) ? name
                                                     : std::string("<non-ASCII name>"),
                          std::string(reason)});
    }

    // R6a.9c manifest: the bound file `cursor` comes from, relative to its include root.
    std::string origin(CXCursor cursor) const {
        const fs::path path = canonical_or_empty(location(cursor).file);
        for (const fs::path& root : bound_) {
            if (!path.empty() && under(path, root)) {
                const std::string relative = path.lexically_relative(root).generic_string();
                return safe_relative_path(relative) ? relative : std::string("<non-ASCII path>");
            }
        }
        return "<unknown>";
    }

    // Strips the sugar a raw `kind` test must not see: an attributed type (`T* _Nonnull`, kept
    // by CXTranslationUnit_IncludeAttributedTypes so nullability survives) and elaboration.
    CXType unwrap(CXType type) const {
        for (;;) {
            if (type.kind == CXType_Attributed) {
                type = clang_.clang_Type_getModifiedType(type);
            } else if (type.kind == CXType_Elaborated) {
                type = clang_.clang_Type_getNamedType(type);
            } else {
                return type;
            }
        }
    }

    // Declared nullability of a C pointer type (`_Nonnull` / `_Nullable`), empty for a
    // non-pointer. Plain C pointers are "unspecified".
    std::string nullability(CXType type) const {
        if (clang_.clang_getCanonicalType(type).kind != CXType_Pointer) {
            return "";
        }
        switch (clang_.clang_Type_getNullability(type)) {
        case 0:
            return "nonnull";
        case 1:
        case 4: // _Nullable_result
            return "nullable";
        default:
            return "unspecified";
        }
    }

    // `{ name = "n", nullability = "x" }` (nullability only for pointers).
    std::string part(const std::string& name, CXType type,
                     const std::optional<Contract>& contract = std::nullopt) const {
        std::string result = "{ name = " + toml_quote(name);
        if (const std::string null = nullability(type); !null.empty()) {
            result += ", nullability = " + toml_quote(null);
        }
        if (contract) {
            result += ", contract = " + toml_quote(contract->kind);
            if (!contract->len.empty()) {
                result += ", len = " + toml_quote(contract->len);
            }
        }
        return result + " }";
    }

    // One `[[item]]` table per emitted item, in output order.
    void note(std::string_view kind, const std::string& crux, const std::string& c_name,
              const std::string& from, const std::string& extra = "") {
        std::string entry = "\n[[item]]\nkind = " + toml_quote(kind);
        entry += "\nname = " + toml_quote(crux);
        entry += "\nc_name = " + toml_quote(c_name);
        if (!from.empty()) {
            entry += "\norigin = " + toml_quote(from);
        }
        entry += "\n" + extra;
        manifest_.push_back(std::move(entry));
    }

    // D985: one Crux namespace for every emitted item; a second C entity mapping to a taken
    // name (C tag vs ordinary name, keyword escape `type` vs `type_`) is E0611.
    bool claim(const std::string& crux, std::string_view kind, const std::string& c_name) {
        auto [it, fresh] = names_.emplace(crux, std::string(kind) + " " + c_name);
        if (fresh) {
            return true;
        }
        std::string message = "error[E0611]: C ";
        message += kind;
        message += ' ';
        message += c_name;
        message += " maps to Crux name ";
        message += crux;
        message += ", already taken by C ";
        message += it->second;
        collisions_.push_back(std::move(message));
        return false;
    }

    void top_level(CXCursor cursor) {
        if (!in_bound_file(cursor)) {
            return;
        }
        const std::string name = spelling(cursor);
        switch (cursor.kind) {
        case CXCursor_FunctionDecl:
            function(cursor, name);
            break;
        case CXCursor_StructDecl:
            if (clang_.clang_isCursorDefinition(cursor) &&
                !clang_.clang_Cursor_isAnonymous(cursor)) {
                record(cursor, name, name);
            }
            break;
        case CXCursor_TypedefDecl:
            typedef_decl(cursor, name);
            break;
        case CXCursor_UnionDecl:
            if (clang_.clang_isCursorDefinition(cursor) &&
                !clang_.clang_Cursor_isAnonymous(cursor)) {
                record(cursor, name, name);
            }
            break;
        case CXCursor_EnumDecl:
            if (!clang_.clang_isCursorDefinition(cursor)) {
                break;
            }
            if (clang_.clang_Cursor_isAnonymous(cursor)) {
                anonymous_enums_.emplace_back(location(cursor), cursor);
            } else {
                enum_decl(cursor, name);
            }
            break;
        case CXCursor_VarDecl: {
            // R6a.9d: a `const` variable with a constant initializer (Vulkan's 64-bit flag
            // bits, `static const VkAccessFlagBits2 VK_ACCESS_2_.. = 0x..ULL;`) is a constant.
            const CXType type = clang_.clang_getCursorType(cursor);
            const std::string literal =
                clang_.clang_isConstQualifiedType(type)
                    ? evaluated_literal(clang_, clang_.clang_Cursor_Evaluate(cursor))
                    : std::string();
            if (name.starts_with("crux_")) {
                // The generator's own names (`crux_bind_c_macro_N`) never come from a header.
                skip("variable", name, "name reserved by the Crux runtime");
            } else if (literal.empty() || !ascii_c_identifier(name)) {
                skip("variable", name, "C globals are not bound yet");
            } else {
                constant(name, type, literal, "variable");
            }
            break;
        }
        default:
            break;
        }
    }

    // Pass 1: object-like macros (evaluated later through clang) and the expansion sites of
    // VK_DEFINE_NON_DISPATCHABLE_HANDLE (their typedefs bind as `distinct`).
    void preprocessor(CXCursor cursor) {
        if (cursor.kind == CXCursor_MacroExpansion) {
            const std::string name = spelling(cursor);
            if (name == "VK_DEFINE_NON_DISPATCHABLE_HANDLE") {
                handle_sites_.insert(location(cursor));
            } else if (sal_kind(name) && in_bound_file(cursor)) {
                const Location where = location(cursor);
                sal_[where.file][where.offset] = {name, macro_args(cursor)};
            }
            return;
        }
        if (cursor.kind != CXCursor_MacroDefinition || clang_.clang_Cursor_isMacroBuiltin(cursor) ||
            !in_bound_file(cursor)) {
            return;
        }
        const std::string name = spelling(cursor);
        if (clang_.clang_Cursor_isMacroFunctionLike(cursor)) {
            skip("macro", name, "function-like macros are not bound");
            return;
        }
        if (!ascii_c_identifier(name)) {
            skip("macro", name, "name is not an ASCII C identifier");
            return;
        }
        // An empty body (include guard, feature flag) is not a constant: ignored, not listed.
        CXToken* tokens = nullptr;
        unsigned count = 0;
        clang_.clang_tokenize(unit_, clang_.clang_getCursorExtent(cursor), &tokens, &count);
        clang_.clang_disposeTokens(unit_, tokens, count);
        if (count > 1 && seen_macros_.insert(name).second) {
            macros_.push_back(name);
        }
    }

    // H9.3a SAL table (native-interop.md "Binding overlays"): annotation -> contract kind;
    // `_Ret_maybenull_` is the one result annotation. Others are not read (never guessed).
    static const char* sal_kind(std::string_view name) {
        static const std::map<std::string_view, const char*> table = {
            {"_In_", "nonnull"},
            {"_Out_", "nonnull"},
            {"_Inout_", "nonnull"},
            {"_In_opt_", "optional"},
            {"_Out_opt_", "optional"},
            {"_Inout_opt_", "optional"},
            {"_In_reads_", "reads"},
            {"_In_reads_bytes_", "reads_bytes"},
            {"_Out_writes_", "writes"},
            {"_Out_writes_bytes_", "writes_bytes"},
            {"_Out_writes_to_", "writes"},
            {"_COM_Outptr_", "com_outptr"},
            {"_COM_Outptr_opt_", "com_outptr_opt"},
            {"_Outptr_opt_result_maybenull_", "com_outptr_opt"},
            {"_Ret_maybenull_", "nullable"},
        };
        const auto found = table.find(name);
        return found == table.end() ? nullptr : found->second;
    }

    // The top-level comma-separated arguments of a function-like macro use, each as its
    // tokens' spellings joined without spaces (`_In_reads_(a->n)` -> {"a->n"}); at most 8.
    std::vector<std::string> macro_args(CXCursor cursor) const {
        CXToken* tokens = nullptr;
        unsigned count = 0;
        clang_.clang_tokenize(unit_, clang_.clang_getCursorExtent(cursor), &tokens, &count);
        std::vector<std::string> args;
        int depth = 0;
        for (unsigned i = 1; i < count && args.size() <= 8; ++i) {
            const std::string token = text(clang_, clang_.clang_getTokenSpelling(unit_, tokens[i]));
            if (token == "(" && depth++ == 0) {
                args.emplace_back();
                continue;
            }
            if (token == ")" && --depth == 0) {
                break;
            }
            if (token == "," && depth == 1) {
                args.emplace_back();
                continue;
            }
            if (depth > 0 && !args.empty() && args.back().size() < 256) {
                args.back() += token;
            }
        }
        clang_.clang_disposeTokens(unit_, tokens, count);
        return args;
    }

    // File offset of a source location (0 when it has no file).
    unsigned offset_of(CXSourceLocation where) const {
        CXFile file = nullptr;
        unsigned line = 0, column = 0, offset = 0;
        clang_.clang_getFileLocation(where, &file, &line, &column, &offset);
        return offset;
    }

    // A SAL length argument: a sibling parameter, a member path `p->n` from one, or a decimal
    // constant; anything else is not resolved (N27: contract `unknown`, never guessed).
    static bool sal_length(const std::string& arg, const std::set<std::string>& params) {
        if (!arg.empty() &&
            std::all_of(arg.begin(), arg.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return arg.size() <= 19;
        }
        const std::string head = arg.substr(0, arg.find("->"));
        if (!params.contains(head)) {
            return false;
        }
        size_t start = head.size();
        while (start < arg.size()) {
            const size_t next = arg.find("->", start + 2);
            if (!ascii_c_identifier(arg.substr(start + 2, next - start - 2))) {
                return false;
            }
            start = next == std::string::npos ? arg.size() : next;
        }
        return true;
    }

    // The source contract of one SAL site; `unknown` (with `why`) for an unresolved length.
    Contract sal_contract(const SalSite& site, const std::set<std::string>& params,
                          std::string& why) const {
        Contract contract{sal_kind(site.name), ""};
        if (contract.kind.starts_with("reads") || contract.kind.starts_with("writes")) {
            if (site.args.empty() || !sal_length(site.args[0], params)) {
                why = site.name + "(" + (site.args.empty() ? "" : site.args[0]) +
                      "): length names no parameter or constant";
                return {"unknown", ""};
            }
            contract.len = site.args[0];
        }
        return contract;
    }

    // Merges a source (SAL) and an overlay contract: equal or one-sided -> that one; an
    // `unknown` side yields to the other; otherwise E0803 (source vs binding configuration).
    std::optional<Contract> merge_contract(const std::string& where,
                                           const std::optional<Contract>& source,
                                           const std::optional<Contract>& stated) {
        if (!source || (stated && source->kind == "unknown")) {
            return stated;
        }
        if (!stated || stated->kind == "unknown" || *stated == *source) {
            return source;
        }
        conflicts_.push_back("error E0803: source vs binding configuration: " + where +
                             ": the header says " + source->kind +
                             (source->len.empty() ? "" : "(" + source->len + ")") +
                             ", the overlay says " + stated->kind +
                             (stated->len.empty() ? "" : "(" + stated->len + ")"));
        return std::nullopt;
    }

    // Where a declaration was expanded from (a macro use site, else its own location).
    Location expansion(CXCursor cursor) const {
        CXFile file = nullptr;
        unsigned line = 0, column = 0, offset = 0;
        clang_.clang_getExpansionLocation(clang_.clang_getCursorLocation(cursor), &file, &line,
                                          &column, &offset);
        Location result;
        if (file) {
            result.file = text(clang_, clang_.clang_getFileName(file));
        }
        result.offset = offset;
        return result;
    }

    static const char* well_known(const std::string& name) {
        static const std::map<std::string, const char*, std::less<>> table = {
            {"size_t", "c_size"},   {"ptrdiff_t", "c_ptrdiff"}, {"intptr_t", "isize"},
            {"uintptr_t", "usize"}, {"int8_t", "i8"},           {"int16_t", "i16"},
            {"int32_t", "i32"},     {"int64_t", "i64"},         {"uint8_t", "u8"},
            {"uint16_t", "u16"},    {"uint32_t", "u32"},        {"uint64_t", "u64"},
        };
        const auto it = table.find(name);
        return it == table.end() ? nullptr : it->second;
    }

    static const char* scalar(int kind) {
        switch (kind) {
        case CXType_Bool:
            return "c_bool";
        case CXType_Char_S:
        case CXType_Char_U:
            return "c_char";
        case CXType_SChar:
            return "c_schar";
        case CXType_UChar:
            return "c_uchar";
        case CXType_Short:
            return "c_short";
        case CXType_UShort:
            return "c_ushort";
        case CXType_Int:
            return "c_int";
        case CXType_UInt:
            return "c_uint";
        case CXType_Long:
            return "c_long";
        case CXType_ULong:
            return "c_ulong";
        case CXType_LongLong:
            return "c_longlong";
        case CXType_ULongLong:
            return "c_ulonglong";
        case CXType_Int128:
            return "i128";
        case CXType_UInt128:
            return "u128";
        case CXType_Float:
            return "f32";
        case CXType_Double:
            return "f64";
        default:
            return nullptr;
        }
    }

    // Value = function signature, Field = struct field (pointers nullable in both: C stores
    // NULL there, and `T*?` is one null-niche word, H4.2c D889), Alias = typedef target (bare:
    // nullability is added where the alias is used), Pointee = behind a pointer (an incomplete
    // struct binds as `c opaque` only here).
    enum class Use { Value, Field, Alias, Pointee };

    // A parameter: as a value, except that an array parameter is a pointer to its element
    // (C11 6.7.6.3p7; Vulkan `const float blendConstants[4]`), nullable like any pointer.
    std::optional<std::string> map_param(CXType type, std::string& reason) {
        const CXType canonical = clang_.clang_getCanonicalType(type);
        if (canonical.kind != CXType_ConstantArray && canonical.kind != CXType_IncompleteArray) {
            return map_type(type, Use::Value, reason);
        }
        const CXType element = clang_.clang_getArrayElementType(canonical);
        const auto mapped = map_type(element, Use::Pointee, reason);
        if (!mapped) {
            return std::nullopt;
        }
        return clang_.clang_isConstQualifiedType(element) ? "(const " + *mapped + "*)?"
                                                          : *mapped + "*?";
    }

    // Crux spelling of `type`, or nullopt with `reason` set. A pointer in a function signature
    // is nullable (`T*?`, D-C251): C may pass or return NULL and a Crux `T*` is never null.
    std::optional<std::string> map_type(CXType type, Use use, std::string& reason) {
        if (use == Use::Field && nullability(type) == "nonnull") {
            use = Use::Alias; // D890: a `T* _Nonnull` field keeps the header's promise: `T*`
        }
        type = unwrap(type);
        if (const char* name = scalar(type.kind)) {
            return std::string(name);
        }
        switch (type.kind) {
        case CXType_Typedef: {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(type);
            const std::string name = spelling(declaration);
            // A pointer typedef used in a signature or a field is nullable too (D-C251, D889):
            // `HANDLE?`. C fn pointer typedefs too (`callback?`); a `distinct` handle is no
            // pointer.
            bool nullable = (use == Use::Value || use == Use::Field) &&
                            clang_.clang_getCanonicalType(type).kind == CXType_Pointer;
            if (const char* known = well_known(name)) {
                return std::string(known) + (nullable ? "?" : "");
            }
            if (const auto it = typedefs_.find(location(declaration)); it != typedefs_.end()) {
                if (it->second.empty()) {
                    reason = "uses typedef " + name + ", which is not bound";
                    return std::nullopt;
                }
                if (use != Use::Pointee && opaque_names_.contains(it->second)) {
                    reason = "uses incomplete type " + name + " by value";
                    return std::nullopt;
                }
                nullable = nullable && !distincts_.contains(it->second);
                return it->second + (nullable ? "?" : "");
            }
            return map_type(clang_.clang_getCanonicalType(type), use, reason);
        }
        case CXType_Record: {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(type);
            const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
            if (invalid(definition)) {
                // Incomplete `struct T`: an opaque type, usable only behind a pointer.
                if (use != Use::Pointee) {
                    reason = "uses incomplete type " + clang_type(type) + " by value";
                    return std::nullopt;
                }
                const std::string tag = spelling(declaration);
                if (const auto it = opaques_.find(tag); it != opaques_.end()) {
                    return it->second;
                }
                if (!ascii_c_identifier(tag) || !claim(crux_name(tag), "opaque struct", tag)) {
                    reason = "uses " + clang_type(type) + ", which is not bound";
                    return std::nullopt;
                }
                opaques_[tag] = crux_name(tag);
                opaque_names_.insert(crux_name(tag));
                items_.push_back("pub c opaque " + crux_name(tag) + ";\n");
                note("opaque", crux_name(tag), tag, origin(declaration));
                return crux_name(tag);
            }
            if ((definition.kind == CXCursor_StructDecl || definition.kind == CXCursor_UnionDecl) &&
                !clang_.clang_Cursor_isAnonymous(definition)) {
                // A record used before its own top-level visit (pointer field, typedef first).
                const std::string name = spelling(definition);
                record(definition, name, name);
            }
            if (const auto it = records_.find(location(definition)); it != records_.end()) {
                if (!it->second.empty()) {
                    return it->second;
                }
            }
            reason = "uses " + clang_type(type) + ", which is not bound";
            return std::nullopt;
        }
        case CXType_Pointer: {
            const CXType pointee = clang_.clang_getPointeeType(type);
            const CXType canonical = clang_.clang_getCanonicalType(pointee);
            if (canonical.kind == CXType_FunctionProto ||
                canonical.kind == CXType_FunctionNoProto) {
                auto signature = fn_pointer(pointee, reason);
                if (!signature) {
                    return std::nullopt;
                }
                if (use == Use::Alias) {
                    return signature;
                }
                return "(" + *signature + ")" + (use == Use::Pointee ? "" : "?");
            }
            std::string inner;
            if (canonical.kind == CXType_Void) {
                inner = "void";
            } else {
                const auto mapped = map_type(pointee, Use::Pointee, reason);
                if (!mapped) {
                    return std::nullopt;
                }
                inner = *mapped;
            }
            std::string pointer;
            if (clang_.clang_isConstQualifiedType(pointee)) {
                pointer = "const " + inner + "*";
            } else {
                pointer = inner + "*";
            }
            if (use == Use::Alias) {
                return pointer;
            }
            if (use == Use::Pointee) {
                return pointer.starts_with("const ") ? "(" + pointer + ")" : pointer;
            }
            return pointer.starts_with("const ") ? "(" + pointer + ")?" : pointer + "?";
        }
        case CXType_ConstantArray: {
            if (use == Use::Value) {
                reason = "array by value outside a struct field";
                return std::nullopt;
            }
            // Elements of a field array are nullable like the field (`(T*?)[4]`); elsewhere bare.
            const auto element = map_type(clang_.clang_getArrayElementType(type),
                                          use == Use::Field ? Use::Field : Use::Alias, reason);
            if (!element) {
                return std::nullopt;
            }
            const std::string size = "[" + std::to_string(clang_.clang_getArraySize(type)) + "]";
            return element->ends_with('?') ? "(" + *element + ")" + size : *element + size;
        }
        case CXType_Enum: {
            const CXCursor definition =
                clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(type));
            if (!invalid(definition) && !clang_.clang_Cursor_isAnonymous(definition)) {
                enum_decl(definition, spelling(definition));
            }
            if (const auto it = enums_.find(location(definition)); it != enums_.end()) {
                if (!it->second.empty()) {
                    return it->second;
                }
            }
            reason = "uses " + clang_type(type) + ", which is not bound";
            return std::nullopt;
        }
        default:
            reason = "C type " + clang_type(type) + " has no Crux binding yet";
            return std::nullopt;
        }
    }

    // A null cursor (no definition: incomplete type). CXCursor_FirstInvalid..LastInvalid.
    static bool invalid(CXCursor cursor) {
        return cursor.kind >= 70 && cursor.kind <= 73;
    }

    bool c_convention(CXType function) const {
        const int convention = clang_.clang_getFunctionTypeCallingConv(function);
        return convention == CXCallingConv_C ||
               convention == (windows_ ? CXCallingConv_Win64 : CXCallingConv_X86_64SysV);
    }

    // `extern C fn(A, B): R` for a C function type (R6a.7); parts map like a signature, so
    // pointers inside are nullable (R6a.7 slice 2).
    std::optional<std::string> fn_pointer(CXType function, std::string& reason) {
        function = unwrap(function);
        if (clang_.clang_getCanonicalType(function).kind != CXType_FunctionProto) {
            reason = "function pointer without a prototype";
            return std::nullopt;
        }
        if (clang_.clang_isFunctionTypeVariadic(function)) {
            reason = "variadic function pointers wait for H9.1a (D987)";
            return std::nullopt;
        }
        if (!c_convention(function)) {
            reason = "function pointer convention is not the target's C convention";
            return std::nullopt;
        }
        std::string result = "extern C fn(";
        const int count = clang_.clang_getNumArgTypes(function);
        for (int i = 0; i < count; ++i) {
            const auto mapped =
                map_param(clang_.clang_getArgType(function, static_cast<unsigned>(i)), reason);
            if (!mapped) {
                return std::nullopt;
            }
            result += (i ? ", " : "") + *mapped;
        }
        result += ')';
        const CXType result_type = clang_.clang_getResultType(function);
        if (clang_.clang_getCanonicalType(result_type).kind != CXType_Void) {
            const auto mapped = map_type(result_type, Use::Value, reason);
            if (!mapped) {
                return std::nullopt;
            }
            result += ": " + *mapped;
        }
        return result;
    }

    // `pub c enum E: T { a = 1, .. }` (R6a.7 slice 3): T = the enum's integer type on this
    // target, values exact.
    void enum_decl(CXCursor cursor, const std::string& crux_source) {
        const Location where = location(cursor);
        if (enums_.contains(where)) {
            return;
        }
        enums_[where] = "";
        if (!ascii_c_identifier(crux_source)) {
            skip("enum", crux_source, "name is not an ASCII C identifier");
            return;
        }
        std::string reason;
        auto members = enum_members(cursor, reason);
        if (!members) {
            skip("enum", crux_source, reason);
            return;
        }
        const std::string crux = crux_name(crux_source);
        if (!claim(crux, "enum", crux_source)) {
            return;
        }
        enums_[where] = crux;
        std::string item = "pub c enum " + crux + ": " + members->first + " {\n";
        for (size_t i = 0; i < members->second.size(); ++i) {
            const auto& [name, value] = members->second[i];
            item += "    " + crux_name(name) + " = " + value;
            item += i + 1 < members->second.size() ? ",\n" : "\n";
        }
        items_.push_back(item + "}\n");
        note("enum", crux, crux_source, origin(cursor),
             "repr = " + toml_quote(members->first) + "\n");
    }

    // An anonymous enum's constants as `pub const NAME: T = v;` (C uses them as plain ints).
    void enum_constants(CXCursor cursor) {
        std::string reason;
        auto members = enum_members(cursor, reason);
        if (!members) {
            skip("enum", "", reason);
            return;
        }
        for (const auto& [name, value] : members->second) {
            // C11 6.4.4.3: an enumeration constant has type `int` (clang extension: wider
            // values keep the enum's integer type).
            const long long number = std::stoll(value.front() == '-' ? value : "0");
            const bool fits = value.front() == '-'
                                  ? number >= INT32_MIN
                                  : value.size() < 10 || std::stoull(value) <= INT32_MAX;
            const std::string type = fits ? "c_int" : members->first;
            if (claim(crux_name(name), "enum constant", name)) {
                enum_constant_values_[crux_name(name)] = value;
                std::string item = "pub const " + crux_name(name);
                item += ": ";
                item += type;
                item += " = ";
                item += value;
                item += ";\n";
                constants_.push_back(std::move(item));
                constant_notes_.push_back({crux_name(name), name, type});
            }
        }
    }

    using Members = std::pair<std::string, std::vector<std::pair<std::string, std::string>>>;

    std::optional<Members> enum_members(CXCursor cursor, std::string& reason) {
        const CXType integer =
            clang_.clang_getCanonicalType(clang_.clang_getEnumDeclIntegerType(cursor));
        const char* repr = scalar(integer.kind);
        if (!repr || integer.kind == CXType_Bool || integer.kind == CXType_Int128 ||
            integer.kind == CXType_UInt128) {
            reason = "enum integer type has no Crux c enum form";
            return std::nullopt;
        }
        const bool is_unsigned = integer.kind == CXType_UChar || integer.kind == CXType_UShort ||
                                 integer.kind == CXType_UInt || integer.kind == CXType_ULong ||
                                 integer.kind == CXType_ULongLong || integer.kind == CXType_Char_U;
        struct State {
            Generator* self;
            bool is_unsigned;
            Members members;
            std::set<std::string> names;
            std::string reason;
        } state{this, is_unsigned, {repr, {}}, {}, {}};
        clang_.clang_visitChildren(
            cursor,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& s = *static_cast<State*>(data);
                if (child.kind != CXCursor_EnumConstantDecl) {
                    return CXChildVisit_Continue;
                }
                Generator& g = *s.self;
                const std::string name = g.spelling(child);
                if (!ascii_c_identifier(name) || !s.names.insert(crux_name(name)).second) {
                    s.reason = "a constant name is not an ASCII C identifier or clashes";
                    return CXChildVisit_Break;
                }
                const std::string value =
                    s.is_unsigned
                        ? std::to_string(g.clang_.clang_getEnumConstantDeclUnsignedValue(child))
                        : std::to_string(g.clang_.clang_getEnumConstantDeclValue(child));
                s.members.second.emplace_back(name, value);
                return CXChildVisit_Continue;
            },
            &state);
        if (!state.reason.empty()) {
            reason = state.reason;
            return std::nullopt;
        }
        if (state.members.second.empty()) {
            reason = "an enum without constants";
            return std::nullopt;
        }
        return state.members;
    }

    std::string clang_type(CXType type) const {
        std::string spelled = text(clang_, clang_.clang_getTypeSpelling(type));
        // An anonymous record spells as `struct (unnamed at <absolute host path>:L:C)`: never
        // print that (machine-dependent output, leaks local paths into committed bindings).
        if (spelled.find("(unnamed") != std::string::npos ||
            spelled.find("(anonymous") != std::string::npos) {
            return "an anonymous struct or union";
        }
        // Only an ASCII-safe spelling reaches the output.
        for (char c : spelled) {
            if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e) {
                return "a C type";
            }
        }
        return spelled;
    }

    void function(CXCursor cursor, const std::string& name) {
        if (!seen_functions_.insert(name).second) {
            return;
        }
        if (!ascii_c_identifier(name)) {
            skip("function", name, "name is not an ASCII C identifier");
            return;
        }
        if (clang_.clang_getCursorLinkage(cursor) != 4) { // CXLinkage_External
            skip("function", name, "no external linkage (static / inline)");
            return;
        }
        if (name == "main" || name.starts_with("crux_")) {
            skip("function", name, "symbol reserved by the Crux runtime");
            return;
        }
        // unwrap: a calling-convention attribute (`__cdecl`, `ms_abi`) makes libclang report an
        // attributed type, not the prototype, once IncludeAttributedTypes is on.
        const CXType type = unwrap(clang_.clang_getCursorType(cursor));
        if (type.kind != CXType_FunctionProto) {
            skip("function", name, "declared without a prototype");
            return;
        }
        if (clang_.clang_isFunctionTypeVariadic(type)) {
            skip("function", name, "variadic functions wait for H9.1a (D987)");
            return;
        }
        if (!c_convention(type)) {
            skip("function", name, "calling convention is not the target's C convention");
            return;
        }
        std::string reason;
        std::ostringstream params;
        std::string layout; // manifest `params`
        std::set<std::string> param_names;
        const int count = clang_.clang_getNumArgTypes(type);
        // H9.3a: SAL sites between the name and each parameter's end belong to it; a result
        // annotation sits between the previous function and the name.
        const Location here = location(cursor);
        const auto& sites = sal_[here.file];
        const int named = clang_.clang_Cursor_getNumArguments(cursor);
        std::set<std::string> c_params;
        for (int i = 0; i < named; ++i) {
            c_params.insert(spelling(clang_.clang_Cursor_getArgument(cursor, unsigned(i))));
        }
        const auto* stated =
            overlay_ && overlay_->params.contains(name) ? &overlay_->params.at(name) : nullptr;
        unsigned window = here.offset;
        std::optional<Contract> result_contract;
        if (const unsigned floor = sal_floor_[here.file]; floor < here.offset) {
            for (auto site = sites.lower_bound(floor);
                 site != sites.end() && site->first < here.offset; ++site) {
                if (std::string_view(sal_kind(site->second.name)) == "nullable") {
                    result_contract = Contract{"nullable", ""};
                }
            }
        }
        if (overlay_ && overlay_->results.contains(name)) {
            result_contract = merge_contract(name + " result", result_contract,
                                             Contract{overlay_->results.at(name), ""});
        }
        sal_floor_[here.file] =
            offset_of(clang_.clang_getRangeEnd(clang_.clang_getCursorExtent(cursor)));
        for (int i = 0; i < count; ++i) {
            std::optional<Contract> contract;
            const std::string c_param =
                i < named ? spelling(clang_.clang_Cursor_getArgument(cursor, unsigned(i))) : "";
            if (i < named) {
                const unsigned end =
                    offset_of(clang_.clang_getRangeEnd(clang_.clang_getCursorExtent(
                        clang_.clang_Cursor_getArgument(cursor, unsigned(i)))));
                for (auto site = sites.upper_bound(window);
                     site != sites.end() && site->first <= end; ++site) {
                    if (std::string_view(sal_kind(site->second.name)) == "nullable") {
                        continue;
                    }
                    std::string why;
                    contract = sal_contract(site->second, c_params, why);
                    if (!why.empty()) {
                        skip("contract", name,
                             "parameter " + c_param + ": " + why + " (raw declaration only)");
                    }
                }
                window = std::max(window, end);
            }
            if (stated && stated->contains(c_param)) {
                Contract over = stated->at(c_param);
                if ((over.kind.starts_with("reads") || over.kind.starts_with("writes")) &&
                    !sal_length(over.len, c_params)) {
                    skip("contract", name,
                         "parameter " + c_param + ": overlay length " + over.len +
                             " names no parameter (raw declaration only)");
                    over = {"unknown", ""};
                }
                contract = merge_contract(name + "." + c_param, contract, over);
            }
            if (contract && contract->kind == "unknown" && stated && stated->contains(c_param) &&
                stated->at(c_param).kind == "unknown") {
                skip("contract", name,
                     "parameter " + c_param + ": overlay marks it unknown (raw declaration only)");
            }
            const auto mapped =
                map_param(clang_.clang_getArgType(type, static_cast<unsigned>(i)), reason);
            if (!mapped) {
                skip("function", name, reason);
                return;
            }
            std::string param;
            if (i < clang_.clang_Cursor_getNumArguments(cursor)) {
                param = spelling(clang_.clang_Cursor_getArgument(cursor, static_cast<unsigned>(i)));
            }
            param = ascii_c_identifier(param) ? crux_name(param) : "";
            if (param.empty() || !param_names.insert(param).second) {
                param = "arg" + std::to_string(i);
                param_names.insert(param);
            }
            params << (i ? ", " : "") << param << ": " << *mapped;
            layout +=
                (i ? ", " : "") +
                part(param, clang_.clang_getArgType(type, static_cast<unsigned>(i)), contract);
        }
        std::string result;
        const CXType result_type = clang_.clang_getResultType(type);
        if (clang_.clang_getCanonicalType(result_type).kind != CXType_Void) {
            const auto mapped = map_type(result_type, Use::Value, reason);
            if (!mapped) {
                skip("function", name, reason);
                return;
            }
            result = ": " + *mapped;
        }
        const std::string crux = crux_name(name);
        if (!claim(crux, "function", name)) {
            return;
        }
        std::ostringstream item;
        if (crux != name) {
            item << "@link::name(\"" << name << "\")\n";
        }
        item << "pub extern C fn " << crux << "(" << params.str() << ")" << result << ";\n";
        items_.push_back(item.str());
        // Ownership of pointers is not in a C header: always "unknown" (a 9e overlay may say).
        std::string extra = "linkage = \"external\"\nconv = \"c\"\nownership = \"unknown\"\n";
        extra += "params = [" + layout + "]\n";
        if (const std::string null = nullability(result_type); !null.empty()) {
            extra += "result_nullability = " + toml_quote(null) + "\n";
        }
        if (result_contract) {
            extra += "result_contract = " + toml_quote(result_contract->kind) + "\n";
        }
        note("function", crux, name, origin(cursor), extra);
    }

    // `c struct` / `c union` for a record definition; `crux` is its Crux name (the typedef name
    // for an anonymous `typedef struct { .. } T;`). A bit-field binds as `@layout::bits(N)`
    // (H3 storage layout = the C layout, D-C253).
    void record(CXCursor cursor, const std::string& c_name, const std::string& crux_source) {
        const Location where = location(cursor);
        if (records_.contains(where)) {
            return;
        }
        const std::string kind = cursor.kind == CXCursor_UnionDecl ? "union" : "struct";
        if (!ascii_c_identifier(crux_source)) {
            records_[where] = "";
            skip(kind, crux_source, "name is not an ASCII C identifier");
            return;
        }
        const std::string crux = crux_name(crux_source);
        // Registered first so a self-referential field (`struct Node* next`) resolves.
        records_[where] = crux;
        struct Fields {
            Generator* self;
            std::ostringstream body;
            std::string layout; // manifest `fields`
            std::string reason;
            std::set<std::string> names;
            bool in_union;
            bool ok = true;
            long long natural_align = 1; // max field alignment (C natural record alignment)
            struct Placed {
                CXType type;
                long long offset_bits;
                long long width; // bit-field width, -1 for an ordinary field
            };
            std::vector<Placed> offsets;
        } fields{this, {}, {}, {}, {}, cursor.kind == CXCursor_UnionDecl, true, 1, {}};
        clang_.clang_visitChildren(
            cursor,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& state = *static_cast<Fields*>(data);
                Generator& g = *state.self;
                if ((child.kind == CXCursor_StructDecl || child.kind == CXCursor_UnionDecl) &&
                    g.clang_.clang_Cursor_isAnonymousRecordDecl(child)) {
                    // R6a.9d: a C11 anonymous member (`union { WORD AllFlags; struct {..}; };`)
                    // has no FieldDecl here; dropping it would shift every later field.
                    state.reason = "an anonymous struct / union member is not bound yet";
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                if (child.kind != CXCursor_FieldDecl) {
                    return CXChildVisit_Continue;
                }
                const std::string field = g.spelling(child);
                std::string bits;
                if (g.clang_.clang_Cursor_isBitField(child)) {
                    if (field.empty()) {
                        state.reason = "an unnamed (padding) bit-field is not bound yet";
                        state.ok = false;
                        return CXChildVisit_Break;
                    }
                    if (state.in_union) {
                        // E0801: `@layout::bits` is for struct / c struct fields only.
                        state.reason = "a bit-field in a union is not bound yet";
                        state.ok = false;
                        return CXChildVisit_Break;
                    }
                    bits = "@layout::bits(" +
                           std::to_string(g.clang_.clang_getFieldDeclBitWidth(child)) + ") ";
                }
                if (!ascii_c_identifier(field)) {
                    state.reason = "a field name is not an ASCII C identifier";
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                const CXType field_type = g.clang_.clang_getCursorType(child);
                std::optional<std::string> mapped;
                const CXType canonical = g.clang_.clang_getCanonicalType(field_type);
                if (!bits.empty() && canonical.kind == CXType_Enum) {
                    // E0842: `bits` needs an integer field type, so a bit-field of enum type
                    // binds as the enum's integer type (same storage in C).
                    const char* integer =
                        scalar(g.clang_
                                   .clang_getCanonicalType(g.clang_.clang_getEnumDeclIntegerType(
                                       g.clang_.clang_getTypeDeclaration(canonical)))
                                   .kind);
                    if (integer && std::string_view(integer) != "c_bool") {
                        mapped = integer;
                    } else {
                        state.reason = "an enum bit-field has no Crux integer type";
                    }
                } else {
                    mapped = g.map_type(field_type, Use::Field, state.reason);
                }
                if (!mapped) {
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                const std::string name = crux_name(field);
                if (!state.names.insert(name).second) {
                    state.reason = "field " + field + " maps to a Crux name already taken";
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                state.natural_align =
                    std::max(state.natural_align, g.clang_.clang_Type_getAlignOf(field_type));
                state.offsets.push_back(
                    {field_type, g.clang_.clang_Cursor_getOffsetOfField(child),
                     bits.empty() ? -1 : g.clang_.clang_getFieldDeclBitWidth(child)});
                state.body << "    " << bits << "pub " << name << ": " << *mapped << ";\n";
                std::string entry = "{ name = " + toml_quote(name) + ", offset_bits = " +
                                    std::to_string(g.clang_.clang_Cursor_getOffsetOfField(child));
                if (!bits.empty()) {
                    entry +=
                        ", bits = " + std::to_string(g.clang_.clang_getFieldDeclBitWidth(child));
                }
                if (const std::string null = g.nullability(field_type); !null.empty()) {
                    entry += ", nullability = " + toml_quote(null);
                }
                state.layout += (state.layout.empty() ? "" : ", ") + entry + " }";
                return CXChildVisit_Continue;
            },
            &fields);
        if (fields.ok && fields.body.str().empty()) {
            fields.reason = "a record without fields has no C layout";
            fields.ok = false;
        }
        // R6a.9d: `__declspec(align(16))` / `_Alignas` on the record -> `@layout::align(N)`,
        // `#pragma pack(N)` -> `@layout::packed(N)`. Then every non-bit-field offset and the size
        // must be the natural layout under that rule; else (an aligned field) skip, never emit
        // a record whose Crux layout differs from clang's.
        const CXType record_type = clang_.clang_getCursorType(cursor);
        const long long size = clang_.clang_Type_getSizeOf(record_type);
        const long long align = clang_.clang_Type_getAlignOf(record_type);
        std::string directive;
        long long cap = 0;
        if (fields.ok && align > fields.natural_align) {
            directive = "@layout::align(" + std::to_string(align) + ")\n";
        } else if (fields.ok && align < fields.natural_align) {
            directive = "@layout::packed(" + std::to_string(align) + ")\n";
            cap = align;
        }
        if (fields.ok) {
            // In bits. An ordinary field sits exactly at the next aligned offset; a bit-field
            // may share a unit, so it only must not start past the next aligned unit (a larger
            // gap = a member clang has but the visit did not see, e.g. an MS anonymous
            // `TOUCHPAD_PARAMETERS_V1;` member). The end, rounded to the alignment, is the size.
            long long end = 0;
            for (const auto& placed : fields.offsets) {
                long long field_align = clang_.clang_Type_getAlignOf(placed.type);
                if (cap) {
                    field_align = std::min(field_align, cap);
                }
                const long long unit = field_align * 8;
                const long long next = fields.in_union ? 0 : (end + unit - 1) / unit * unit;
                const bool placed_ok =
                    placed.width < 0 ? placed.offset_bits == next : placed.offset_bits <= next;
                if (!placed_ok) {
                    fields.ok = false;
                    break;
                }
                const long long type_bits = clang_.clang_Type_getSizeOf(placed.type) * 8;
                if (placed.width < 0) {
                    end = std::max(end, placed.offset_bits + type_bits);
                } else if (windows_ && type_bits > 0) {
                    // MSVC: a bit-field owns its whole storage unit.
                    end = std::max(end, placed.offset_bits / type_bits * type_bits + type_bits);
                } else {
                    end = std::max(end, placed.offset_bits + placed.width);
                }
            }
            if (fields.ok && ((end + 7) / 8 + align - 1) / align * align != size) {
                fields.ok = false;
            }
            if (!fields.ok) {
                fields.reason = "a field alignment attribute or hidden member is not bound yet";
            }
        }
        if (!fields.ok) {
            records_[where] = "";
            skip(kind, c_name.empty() ? crux_source : c_name, fields.reason);
            return;
        }
        if (!claim(crux, kind, crux_source)) {
            records_[where] = "";
            return;
        }
        items_.push_back(directive + "pub c " + kind + " " + crux + " {\n" + fields.body.str() +
                         "}\n");
        note(kind, crux, c_name.empty() ? crux_source : c_name, origin(cursor),
             "size = " + std::to_string(size) + "\nalign = " + std::to_string(align) +
                 "\nfields = [" + fields.layout + "]\n");
    }

    void typedef_decl(CXCursor cursor, const std::string& name) {
        const Location where = location(cursor);
        if (typedefs_.contains(where)) {
            return;
        }
        if (well_known(name)) {
            typedefs_[where] = well_known(name);
            return;
        }
        const CXType declared = clang_.clang_getTypedefDeclUnderlyingType(cursor);
        const CXType underlying = unwrap(declared);
        if (underlying.kind == CXType_Record) {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(underlying);
            if (clang_.clang_Cursor_isAnonymous(declaration)) {
                // `typedef struct { .. } T;` -> `c struct T` (union alike).
                record(declaration, "", name);
                typedefs_[where] = records_[location(declaration)];
                return;
            }
            const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
            const std::string tag = spelling(declaration);
            if (invalid(definition) && ascii_c_identifier(name) && !opaques_.contains(tag)) {
                // `typedef struct T_s T;` with no definition -> `c opaque T` for both names.
                if (!claim(crux_name(name), "opaque typedef", name)) {
                    typedefs_[where] = "";
                    return;
                }
                opaques_[tag] = crux_name(name);
                opaque_names_.insert(crux_name(name));
                typedefs_[where] = crux_name(name);
                items_.push_back("pub c opaque " + crux_name(name) + ";\n");
                note("opaque", crux_name(name), name, origin(cursor));
                return;
            }
            if (invalid(definition) && opaques_.contains(tag) && opaques_[tag] == name) {
                typedefs_[where] = opaques_[tag];
                return;
            }
            if (!invalid(definition) && spelling(definition) == name) {
                // `typedef struct T T;`: same name, the record item stands for both.
                record(definition, name, name);
                if (const std::string& crux = records_[location(definition)]; !crux.empty()) {
                    typedefs_[where] = crux;
                    return;
                }
            }
        }
        if (underlying.kind == CXType_Enum) {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(underlying);
            const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
            if (!invalid(definition) &&
                (clang_.clang_Cursor_isAnonymous(definition) || spelling(definition) == name)) {
                // `typedef enum { .. } T;` / `typedef enum T T;` -> `c enum T`.
                enum_decl(definition, name);
                typedefs_[where] = enums_[location(definition)];
                return;
            }
        }
        if (!ascii_c_identifier(name)) {
            typedefs_[where] = "";
            skip("typedef", name, "name is not an ASCII C identifier");
            return;
        }
        if (handle_sites_.contains(expansion(cursor))) {
            // VK_DEFINE_NON_DISPATCHABLE_HANDLE: a 64-bit handle value (a pointer to an opaque
            // struct on 64-bit targets, uint64_t elsewhere), never dereferenced -> `distinct`.
            const std::string crux = crux_name(name);
            if (clang_.clang_Type_getSizeOf(underlying) != 8) {
                typedefs_[where] = "";
                skip("typedef", name, "handle is not 64 bits wide");
                return;
            }
            if (!claim(crux, "handle", name)) {
                typedefs_[where] = "";
                return;
            }
            typedefs_[where] = crux;
            distincts_.insert(crux);
            items_.push_back("pub distinct " + crux + ": u64;\n");
            note("handle", crux, name, origin(cursor), "repr = \"u64\"\n");
            return;
        }
        std::string reason;
        // A typedef of an incomplete record (`typedef struct T_s T;` after `struct T_s*` was
        // seen) aliases the opaque type and stays pointer-only.
        const bool opaque_alias =
            underlying.kind == CXType_Record &&
            invalid(clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(underlying)));
        const auto mapped = map_type(underlying, opaque_alias ? Use::Pointee : Use::Alias, reason);
        if (!mapped) {
            typedefs_[where] = "";
            skip("typedef", name, reason);
            return;
        }
        const std::string crux = crux_name(name);
        // C11 6.7p3: a typedef may be restated with the same type (windows.h `INT`,
        // `__C_ASSERT__`); the restatement aliases the first item, a different type is E0611.
        if (const auto it = typedef_texts_.find(crux);
            it != typedef_texts_.end() && it->second == *mapped) {
            typedefs_[where] = crux;
            return;
        }
        if (!claim(crux, "typedef", name)) {
            typedefs_[where] = "";
            return;
        }
        typedef_texts_[crux] = *mapped;
        if (opaque_alias) {
            opaque_names_.insert(crux);
        }
        typedefs_[where] = crux;
        items_.push_back("pub type " + crux + " = " + *mapped + ";\n");
        const std::string null = nullability(declared);
        note("typedef", crux, name, origin(cursor),
             null.empty() ? std::string() : "nullability = " + toml_quote(null) + "\n");
    }

    const LibClang& clang_;
    bool windows_;
    std::map<std::string, std::string> typedef_texts_; // Crux typedef name -> its mapped type
    CXTranslationUnit unit_ = nullptr;
    std::vector<fs::path> bound_;
    std::vector<std::string> items_;
    std::vector<std::string> constants_;
    std::vector<std::string> macros_;
    std::set<std::string> seen_macros_;
    std::set<Location> handle_sites_;
    std::map<Location, std::string> enums_;
    std::vector<std::pair<Location, CXCursor>> anonymous_enums_;
    std::map<std::string, std::string> opaques_; // C tag -> Crux opaque name
    std::set<std::string> opaque_names_;         // Crux names that are opaque (pointer-only)
    std::set<std::string> distincts_;            // Crux handle names bound as `distinct`
    std::vector<std::string> skipped_;
    std::vector<ManifestSkip> skips_;
    std::vector<std::string> manifest_; // `[[item]]` tables
    struct ConstantNote {
        std::string crux;
        std::string c_name;
        std::string type;
    };
    std::vector<ConstantNote> constant_notes_; // after the items, like the `.cx`
    std::vector<std::string> collisions_;
    std::map<std::string, std::string> names_;
    std::map<std::string, std::string> enum_constant_values_; // bound anonymous-enum constants
    std::map<Location, std::string> records_;
    std::map<Location, std::string> typedefs_;
    std::set<std::string> seen_functions_;
    // H9.3a: SAL expansions per bound file, by offset; contracts from the overlay.
    std::map<std::string, std::map<unsigned, SalSite>> sal_;
    std::map<std::string, unsigned> sal_floor_; // per file: end of the last function bound
    const Overlay* overlay_ = nullptr;
    std::vector<std::string> conflicts_;
};

std::string float_literal(double value) {
    char buffer[64];
    const auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, value);
    std::string result(buffer, error == std::errc() ? end : buffer);
    // Crux needs a `.` in a float literal: `1e+30` -> `1.0e+30`, `2` -> `2.0`.
    if (result.find('.') == std::string::npos) {
        const size_t exponent = result.find('e');
        result.insert(exponent == std::string::npos ? result.size() : exponent, ".0");
    }
    return result;
}

// Numeric object-like macros (R6a.9b): a second parse of a synthetic TU that includes the header
// and declares `static const __typeof__((M)) crux_bind_c_macro_N = (M);` per macro; clang
// evaluates each initializer. Not an integer / finite floating constant -> listed (E0606).
void evaluate_macros(const LibClang& clang, CXIndex index, const fs::path& header,
                     const std::vector<std::string>& arguments, Generator& generator) {
    const std::vector<std::string>& macros = generator.macros();
    if (macros.empty()) {
        return;
    }
    std::string source = "#include \"" + header.generic_string() + "\"\n";
    for (size_t i = 0; i < macros.size(); ++i) {
        const std::string& m = macros[i];
        source += "static const __typeof__((";
        source += m;
        source += ")) crux_bind_c_macro_";
        source += std::to_string(i);
        source += " = (";
        source += m;
        source += ");\n";
    }
    // Same directory as the header: every opened file stays the header's own set (D985).
    const std::string name = (header.parent_path() / "crux_bind_c_macros.c").string();
    CXUnsavedFile unsaved{name.c_str(), source.c_str(),
                          static_cast<unsigned long>(source.size())}; // NOLINT(google-runtime-int)
    std::vector<const char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const std::string& argument : arguments) {
        argv.push_back(argument.c_str());
    }
    argv.push_back("-ferror-limit=0");
    CXTranslationUnit unit = nullptr;
    clang.clang_parseTranslationUnit2(index, name.c_str(), argv.data(),
                                      static_cast<int>(argv.size()), &unsaved, 1,
                                      CXTranslationUnit_SkipFunctionBodies, &unit);
    struct State {
        const LibClang* clang;
        fs::path synthetic;
        std::map<size_t, CXCursor> found;
    } state{&clang, fs::path(name).lexically_normal(), {}};
    if (unit) {
        clang.clang_visitChildren(
            clang.clang_getTranslationUnitCursor(unit),
            [](CXCursor cursor, CXCursor, CXClientData data) {
                auto& s = *static_cast<State*>(data);
                if (cursor.kind != CXCursor_VarDecl) {
                    return CXChildVisit_Continue;
                }
                // Only the synthetic file's own declarations: the untrusted header may declare
                // a `crux_bind_c_macro_*` name too (a non-number must not throw, nor win).
                CXFile file = nullptr;
                unsigned line = 0, column = 0, offset = 0;
                s.clang->clang_getFileLocation(s.clang->clang_getCursorLocation(cursor), &file,
                                               &line, &column, &offset);
                if (!file ||
                    fs::path(text(*s.clang, s.clang->clang_getFileName(file))).lexically_normal() !=
                        s.synthetic) {
                    return CXChildVisit_Continue;
                }
                const std::string var = text(*s.clang, s.clang->clang_getCursorSpelling(cursor));
                constexpr std::string_view prefix = "crux_bind_c_macro_";
                if (var.starts_with(prefix)) {
                    const std::string_view digits = std::string_view(var).substr(prefix.size());
                    size_t index = 0;
                    const auto parsed =
                        std::from_chars(digits.data(), digits.data() + digits.size(), index);
                    if (parsed.ec == std::errc() && parsed.ptr == digits.data() + digits.size()) {
                        s.found.emplace(index, cursor);
                    }
                }
                return CXChildVisit_Continue;
            },
            &state);
    }
    for (size_t i = 0; i < macros.size(); ++i) {
        const auto it = state.found.find(i);
        const std::string literal = evaluated_literal(
            clang, it == state.found.end() ? nullptr : clang.clang_Cursor_Evaluate(it->second));
        if (literal.empty()) {
            generator.macro_skipped(macros[i]);
        } else {
            generator.constant(macros[i], clang.clang_getCursorType(it->second), literal);
        }
    }
    if (unit) {
        clang.clang_disposeTranslationUnit(unit);
    }
}

void usage(std::ostream& out) {
    out << "usage: crux bind-c --header FILE.h --module PATH --target PROFILE --out FILE.cx\n"
           "                   [--include DIR].. [--define NAME[=VALUE]].. [--sysroot DIR]\n"
           "                   [--system-include DIR].. [--clang-builtins] [--timeout SECONDS]\n"
           "                   [--confine DIR].. [--overlay FILE.toml]\n"
           "  Every file the header opens must lie under the header's directory, an --include\n"
           "  directory, a --system-include directory or the sysroot (no default system include\n"
           "  paths). Declarations under the sysroot or a --system-include are not bound.\n"
           "  --clang-builtins adds libclang's lib/clang/<version>/include as a system root.\n"
           "  --timeout bounds the libclang work (default 600 s); past it bind-c exits 1 and\n"
           "  writes nothing.\n"
           "  --confine: the header and every --include / --system-include must resolve (links\n"
           "  followed, at bind-c time) under one of these directories.\n"
           "  --overlay: pointer contracts (SAL / vk.xml / hand) and COM config; a contract the\n"
           "  header's SAL contradicts is E0803 (native-interop.md Binding overlays).\n";
}

// D795: `<dir>/../lib/clang/<v>/include` (Windows bin/libclang.dll) or `<dir>/clang/<v>/include`
// (lib/libclang.so) holding stddef.h; the highest version wins. Path arithmetic only.
std::optional<fs::path> clang_builtin_include() {
    const fs::path library = libclang_path();
    if (library.empty() || !library.is_absolute()) {
        return std::nullopt;
    }
    std::error_code error;
    std::vector<fs::path> found;
    for (const fs::path& base :
         {library.parent_path().parent_path() / "lib" / "clang", library.parent_path() / "clang"}) {
        if (!fs::is_directory(base, error)) {
            continue;
        }
        for (fs::directory_iterator it(base, error), end; !error && it != end;
             it.increment(error)) {
            if (fs::is_regular_file(it->path() / "include" / "stddef.h", error)) {
                found.push_back(it->path() / "include");
            }
        }
    }
    if (found.empty()) {
        return std::nullopt;
    }
    return *std::max_element(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) {
        const auto version = [](const fs::path& p) {
            const std::string name = p.parent_path().filename().string();
            int number = 0;
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), number);
            return parsed.ec == std::errc() ? number : 0;
        };
        return version(a) < version(b);
    });
}

// Bound on one header read for the cache digests (the parse itself is clang's).
constexpr size_t header_max_bytes = size_t{256} * 1024 * 1024;

// R6a.9c cache key: generator version, target, module, header name, include roots (absolute:
// moving the tree is a miss), defines, libclang identity (path, size, mtime: a toolchain
// change is a miss without loading it) and every opened header's digest. Length-prefixed
// fields, so no two option lists hash alike.
std::string cache_key(const Options& options, const std::vector<fs::path>& roots,
                      const std::vector<ManifestInput>& inputs) {
    Hasher hasher;
    const auto field = [&](std::string_view value) {
        hasher.update(std::to_string(value.size()));
        hasher.update(":");
        hasher.update(value);
    };
    field("crux-bind-c");
    field(std::to_string(generator_version));
    field(options.target);
    field(options.module);
    field(options.header.filename().generic_string());
    field(options.sysroot ? "sysroot" : "no-sysroot");
    field(std::to_string(options.system_includes.size()));
    field(std::to_string(roots.size()));
    for (const fs::path& root : roots) {
        field(root.generic_string());
    }
    field(std::to_string(options.defines.size()));
    for (const std::string& define : options.defines) {
        field(define);
    }
    field(options.overlay_digest);
    std::error_code error;
    const fs::path library = libclang_path();
    field(library.generic_string());
    const auto size = fs::file_size(library, error);
    field(error ? std::string("?") : std::to_string(size));
    const auto stamp = fs::last_write_time(library, error);
    field(error ? std::string("?") : std::to_string(stamp.time_since_epoch().count()));
    field(std::to_string(inputs.size()));
    for (const ManifestInput& input : inputs) {
        field(std::to_string(input.root));
        field(input.path);
        field(input.digest);
    }
    return hasher.hex_digest();
}

// Whether `old` (an untrusted manifest) still describes `out`: every input re-read from the
// current roots (confined to its root), the key recomputed, the output bytes unchanged.
bool up_to_date(const Manifest& old, const Options& options, const std::vector<fs::path>& roots,
                const fs::path& out) {
    if (old.generator != generator_version || old.target != options.target ||
        old.module != options.module) {
        return false;
    }
    std::vector<ManifestInput> current;
    current.reserve(old.inputs.size());
    for (const ManifestInput& input : old.inputs) {
        if (input.root >= roots.size()) {
            return false;
        }
        const fs::path file = roots[input.root] / fs::path(input.path);
        // A link inside the root pointing out of it is not followed into the key.
        if (!under(canonical_or_empty(file), roots[input.root])) {
            return false;
        }
        const BoundedRead bytes = read_bounded(file, header_max_bytes);
        if (bytes.status != BoundedRead::Ok) {
            return false;
        }
        current.push_back({input.root, input.path, text_digest(bytes.text)});
    }
    if (cache_key(options, roots, current) != old.key) {
        return false;
    }
    const BoundedRead output = read_bounded(out, header_max_bytes);
    return output.status == BoundedRead::Ok && text_digest(output.text) == old.output;
}

// The skip report: every declaration not bound, with its reason (E0606 for macros).
void report_skips(const std::vector<ManifestSkip>& skips) {
    for (const ManifestSkip& skip : skips) {
        std::cerr << "warning: bind-c: not bound: " << skip.kind << " " << skip.name << ": "
                  << skip.reason << "\n";
    }
}

// R6a.9e slice 3 (D794): libclang has no cancellation and some hostile headers never finish
// parsing (tests/fuzz/bind_c/include_file_macro.h hangs clang itself). Past the budget the
// process exits 1 with a named error; nothing has been written yet (outputs are written after
// the watched section ends).
class Watchdog {
  public:
    explicit Watchdog(unsigned seconds) {
        thread_ = std::thread([this, seconds] {
            std::unique_lock lock(mutex_);
            if (!condition_.wait_for(lock, std::chrono::seconds(seconds),
                                     [this] { return done_; })) {
                std::cerr << "error: bind-c: libclang did not finish within " << seconds
                          << " s (--timeout); nothing written\n";
                std::cerr.flush();
                std::_Exit(1);
            }
        });
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;
    ~Watchdog() {
        {
            std::lock_guard lock(mutex_);
            done_ = true;
        }
        condition_.notify_all();
        thread_.join();
    }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread thread_;
    bool done_ = false;
};

int generate(const Options& options, const Overlay* overlay) {
    const TargetDescription* target = find_target(options.target);
    if (!target) {
        throw Failure("unknown target profile (crux capabilities lists them)");
    }
    std::error_code error;
    if (!fs::is_regular_file(options.header, error)) {
        throw Failure("--header is not a readable file: " + options.header.string());
    }
    const fs::path header = canonical_or_empty(options.header);
    std::vector<fs::path> roots{header.parent_path()};
    std::vector<fs::path> bound{header.parent_path()};
    std::vector<fs::path> system_roots;
    std::vector<std::string> arguments{"-x",       "c", "-std=c11", "-target", target->llvm_triple,
                                       "-nostdinc"};
    for (const fs::path& include : options.includes) {
        if (!fs::is_directory(include, error)) {
            throw Failure("--include is not a directory: " + include.string());
        }
        const fs::path root = canonical_or_empty(include);
        roots.push_back(root);
        bound.push_back(root);
        arguments.push_back("-I" + root.string());
    }
    if (options.sysroot) {
        if (!fs::is_directory(*options.sysroot, error)) {
            throw Failure("--sysroot is not a directory: " + options.sysroot->string());
        }
        const fs::path root = canonical_or_empty(*options.sysroot);
        roots.push_back(root);
        arguments.push_back("--sysroot=" + root.string());
        arguments.push_back("-isystem");
        arguments.push_back((root / "usr" / "include").string());
    }
    for (const fs::path& include : options.system_includes) {
        if (!fs::is_directory(include, error)) {
            throw Failure("--system-include is not a directory: " + include.string());
        }
        const fs::path root = canonical_or_empty(include);
        roots.push_back(root);
        system_roots.push_back(root);
        arguments.push_back("-isystem");
        arguments.push_back(root.string());
    }
    if (options.clang_builtins) {
        const auto builtins = clang_builtin_include();
        if (!builtins) {
            throw Failure("--clang-builtins: no lib/clang/<version>/include with stddef.h beside "
                          "the configured libclang");
        }
        const fs::path root = canonical_or_empty(*builtins);
        roots.push_back(root);
        arguments.push_back("-isystem");
        arguments.push_back(root.string());
    }
    if (!options.confine.empty()) {
        std::vector<fs::path> confine;
        confine.reserve(options.confine.size());
        for (const fs::path& directory : options.confine) {
            confine.push_back(canonical_or_empty(directory));
        }
        const auto confined = [&](const fs::path& path) {
            return !path.empty() &&
                   std::any_of(confine.begin(), confine.end(), [&](const fs::path& dir) {
                       return !dir.empty() && (path == dir || under(path, dir));
                   });
        };
        // The resolved roots clang gets (`bound` = header dir + includes): the inclusion check
        // after the parse holds every opened file to them. Sysroot / builtins: toolchain.
        if (!confined(header)) {
            throw Failure("--header resolves outside the --confine directories (a link "
                          "swapped in after the manifest check?)");
        }
        for (const fs::path& root : bound) {
            if (!confined(root)) {
                throw Failure("an --include resolves outside the --confine directories");
            }
        }
        for (const fs::path& root : system_roots) {
            if (!confined(root)) {
                throw Failure("a --system-include resolves outside the --confine directories");
            }
        }
    }
    for (const std::string& define : options.defines) {
        arguments.push_back("-D" + define);
    }
    const fs::path out = fs::absolute(options.out, error);
    if (error || canonical_or_empty(out) == header || fs::is_directory(out, error)) {
        throw Failure("--out must name a new or existing file other than the header");
    }
    const fs::path manifest_file = manifest_path(out);
    // R6a.9c cache: the manifest beside an existing output names every header the last run
    // opened; same bytes + same options + same libclang -> nothing to do, libclang not loaded.
    if (fs::exists(out, error) && fs::exists(manifest_file, error)) {
        std::string why;
        if (const auto old = read_manifest(manifest_file, why)) {
            if (up_to_date(*old, options, roots, out)) {
                report_skips(old->skipped);
                std::cout << "bind-c: " << out.filename().string() << " is up to date\n";
                return 0;
            }
        } else {
            std::cerr << "warning: bind-c: ignoring " << manifest_file.filename().string() << ": "
                      << why << "\n";
        }
    }

    std::string load_error;
    const LibClang* clang = libclang(load_error);
    if (!clang) {
        throw Failure(load_error);
    }
    std::vector<const char*> argv;
    argv.reserve(arguments.size());
    for (const std::string& argument : arguments) {
        argv.push_back(argument.c_str());
    }
    const std::string header_text = header.string();
    std::optional<Watchdog> watchdog(std::in_place, options.timeout_seconds);
    CXIndex index = clang->clang_createIndex(0, 0);
    CXTranslationUnit unit = nullptr;
    const int code = clang->clang_parseTranslationUnit2(
        index, header_text.c_str(), argv.data(), static_cast<int>(argv.size()), nullptr, 0,
        CXTranslationUnit_SkipFunctionBodies | CXTranslationUnit_DetailedPreprocessingRecord |
            CXTranslationUnit_IncludeAttributedTypes,
        &unit);
    struct Cleanup {
        const LibClang* clang;
        CXIndex index;
        CXTranslationUnit unit;
        ~Cleanup() {
            if (unit) {
                clang->clang_disposeTranslationUnit(unit);
            }
            clang->clang_disposeIndex(index);
        }
    } cleanup{clang, index, unit};
    if (code != 0 || !unit) {
        throw Failure("libclang could not parse " + header_text);
    }

    // D985: every file the header opened must lie under a declared root.
    struct Inclusions {
        const LibClang* clang;
        const std::vector<fs::path>* roots;
        std::vector<std::string> outside;
        std::set<std::pair<size_t, std::string>> inside; // (root index, relative path)
    } inclusions{clang, &roots, {}, {}};
    clang->clang_getInclusions(
        unit,
        [](CXFile file, CXSourceLocation*, unsigned, CXClientData data) {
            auto& state = *static_cast<Inclusions*>(data);
            const std::string name = text(*state.clang, state.clang->clang_getFileName(file));
            const fs::path path = canonical_or_empty(name);
            for (size_t i = 0; i < state.roots->size(); ++i) {
                const fs::path& root = (*state.roots)[i];
                if (!path.empty() && under(path, root)) {
                    state.inside.emplace(i, path.lexically_relative(root).generic_string());
                    return;
                }
            }
            state.outside.push_back(name);
        },
        &inclusions);
    if (!inclusions.outside.empty()) {
        std::string message = "header opens a file outside the declared include roots: ";
        message += inclusions.outside.front();
        throw Failure(message);
    }

    std::vector<std::string> errors;
    const unsigned diagnostics = clang->clang_getNumDiagnostics(unit);
    for (unsigned i = 0; i < diagnostics; ++i) {
        CXDiagnostic diagnostic = clang->clang_getDiagnostic(unit, i);
        if (clang->clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
            errors.push_back(text(*clang, clang->clang_formatDiagnostic(diagnostic, 0x3)));
        }
        clang->clang_disposeDiagnostic(diagnostic);
    }
    if (!errors.empty()) {
        for (const std::string& line : errors) {
            std::cerr << line << "\n";
        }
        throw Failure("the header has C errors; nothing written");
    }

    Generator generator(*clang, *target, bound, overlay);
    generator.collect(unit);
    evaluate_macros(*clang, index, header, arguments, generator);
    if (!generator.conflicts().empty()) {
        for (const std::string& line : generator.conflicts()) {
            std::cerr << line << "\n";
        }
        throw Failure("the overlay contradicts the header's annotations; nothing written");
    }
    if (!generator.collisions().empty()) {
        for (const std::string& line : generator.collisions()) {
            std::cerr << line << "\n";
        }
        throw Failure("Crux name collisions; nothing written");
    }
    const std::string output = generator.render(options.module, options.header.filename().string());
    watchdog.reset();
    // The include closure with digests (cache inputs); a path the manifest cannot carry safely
    // (non-ASCII, `:`) only disables caching for this output.
    std::vector<ManifestInput> inputs;
    bool cacheable = true;
    for (const auto& [root, relative] : inclusions.inside) {
        const BoundedRead bytes = read_bounded(roots[root] / relative, header_max_bytes);
        if (bytes.status != BoundedRead::Ok || !safe_relative_path(relative)) {
            cacheable = false;
            continue;
        }
        inputs.push_back({root, relative, text_digest(bytes.text)});
    }
    std::ofstream file(out, std::ios::binary | std::ios::trunc);
    file << output;
    file.close();
    if (!file) {
        throw Failure("cannot write " + out.string());
    }
    std::ostringstream manifest;
    manifest << "# Generated by crux bind-c. Do not edit.\n"
             << "schema_version = " << manifest_schema_version << "\n"
             << "generator = " << generator_version << "\n"
             << "target = " << toml_quote(options.target) << "\n"
             << "triple = " << toml_quote(target->llvm_triple) << "\n"
             << "module = " << toml_quote(options.module) << "\n"
             << "clang = " << toml_quote(text(*clang, clang->clang_getClangVersion())) << "\n"
             << "key = "
             << toml_quote(cacheable ? cache_key(options, roots, inputs) : std::string(64, '0'))
             << "\n"
             << "output = " << toml_quote(text_digest(output)) << "\n";
    for (const ManifestInput& input : inputs) {
        manifest << "\n[[input]]\nroot = " << input.root << "\npath = " << toml_quote(input.path)
                 << "\ndigest = " << toml_quote(input.digest) << "\n";
    }
    for (const std::string& item : generator.manifest_items()) {
        manifest << item;
    }
    for (const ManifestSkip& skip : generator.skips()) {
        manifest << "\n[[skipped]]\nkind = " << toml_quote(skip.kind)
                 << "\nname = " << toml_quote(skip.name) << "\nreason = " << toml_quote(skip.reason)
                 << "\n";
    }
    std::ofstream manifest_out(manifest_file, std::ios::binary | std::ios::trunc);
    manifest_out << manifest.str();
    manifest_out.close();
    if (!manifest_out) {
        throw Failure("cannot write " + manifest_file.string());
    }
    report_skips(generator.skips());
    return 0;
}
} // namespace

int run_bind_c(int argc, char** argv) {
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        usage(std::cout);
        return 0;
    }
    Options options;
    try {
        options = parse_options(argc, argv);
    } catch (const Failure& failure) {
        std::cerr << "error: bind-c: " << failure.what() << "\n";
        usage(std::cerr);
        return 2;
    }
    try {
        std::optional<Overlay> overlay;
        if (options.overlay) {
            std::string error;
            overlay = read_overlay(*options.overlay, error);
            if (!overlay) {
                throw Failure("--overlay: " + error);
            }
            options.overlay_digest =
                text_digest(read_bounded(*options.overlay, overlay_max_bytes).text);
        }
        return generate(options, overlay ? &*overlay : nullptr);
    } catch (const Failure& failure) {
        std::cerr << "error: bind-c: " << failure.what() << "\n";
        return 1;
    }
}
} // namespace crux::bind_c
