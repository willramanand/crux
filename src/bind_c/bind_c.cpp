#include "bind_c/bind_c.hpp"

#include "bind_c/libclang.hpp"
#include "bind_c/manifest.hpp"
#include "bind_c/overlay.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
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
#include <utility>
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
    // H9.3b (D-C71): bind CINTERFACE COM declarations as interfaces + wrappers (Windows only).
    bool com = false;
    // H9.3d (D-C398): interfaces that also get a Crux implementation (`XImpl`, `X.implement`);
    // sorted + unique specs `X` or `X:Base1,Base2` (D-C399: the bases QueryInterface also
    // answers), a vector so Options stays nothrow-constructible.
    std::vector<std::string> com_implement;
    // NC.1 (vortex-net-crypto.md): strip a vendored-C symbol prefix (`crux_<lib>_<maj>_<min>_`)
    // from bound Crux function names while keeping `@link::name("<prefixed>")`.
    std::string strip_prefix;
    // CI.3 (D-CI3-1): also emit `pub reflect c struct <name>`, one extern fn-pointer field per
    // bound function, for std::dylib `load_table` / `resolve_table` (empty = off).
    std::string dylib_table;
};

// CI.3 (D-CI3-1): bounds on the dylib table built from an (untrusted-ish) header.
constexpr size_t dylib_table_max_fields = 65536;
constexpr size_t dylib_table_max_symbol = 1024;
constexpr size_t dylib_table_max_name = 255;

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

// Joins the parts into one string with a single allocation (a `+` chain makes a temporary per
// operator: clang-tidy performance-inefficient-string-concatenation).
template <typename... Parts> std::string cat(const Parts&... parts) {
    std::string out;
    out.reserve((std::string_view(parts).size() + ... + 0));
    (out.append(std::string_view(parts)), ...);
    return out;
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
        } else if (arg == "--com" && !has_value) {
            options.com = true;
        } else if (arg == "--com-implement") {
            if (options.com_implement.size() >= 4096) {
                throw Failure("--com-implement is given at most 4096 times");
            }
            const std::string spec = take();
            const size_t colon = spec.find(':');
            const std::string name = spec.substr(0, colon);
            bool valid = ascii_c_identifier(name);
            if (colon != std::string::npos) {
                const std::string bases = spec.substr(colon + 1);
                for (size_t at = 0; valid && at <= bases.size();) {
                    const size_t comma = std::min(bases.find(',', at), bases.size());
                    valid = ascii_c_identifier(bases.substr(at, comma - at));
                    at = comma + 1;
                }
            }
            if (!valid) {
                throw Failure("--com-implement takes a C interface name, optionally "
                              "`:Base1,Base2`");
            }
            const auto at = std::ranges::lower_bound(options.com_implement, spec);
            if (at == options.com_implement.end() || *at != spec) {
                for (const std::string& other : options.com_implement) {
                    if (other.substr(0, other.find(':')) == name) {
                        throw Failure("--com-implement names " + name + " twice");
                    }
                }
                options.com_implement.insert(at, spec);
            }
        } else if (arg == "--clang-builtins" && !has_value) {
            options.clang_builtins = true;
        } else if (arg == "--strip-prefix") {
            if (!options.strip_prefix.empty()) {
                throw Failure("--strip-prefix is given at most once");
            }
            const std::string prefix = take();
            if (!ascii_c_identifier(prefix)) {
                throw Failure("--strip-prefix takes a non-empty ASCII C identifier prefix");
            }
            options.strip_prefix = prefix;
        } else if (arg == "--dylib-table") {
            if (!options.dylib_table.empty()) {
                throw Failure("--dylib-table is given at most once");
            }
            const std::string name = take();
            if (!ascii_c_identifier(name) || name.size() > dylib_table_max_name ||
                crux_name(name) != name) {
                throw Failure("--dylib-table takes an ASCII identifier of at most 255 bytes that "
                              "is not a Crux reserved word or built-in type name");
            }
            options.dylib_table = name;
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
              const Overlay* overlay, bool com,
              std::map<std::string, std::vector<std::string>> implement = {},
              std::string strip_prefix = {}, std::string dylib_table = {})
        : clang_(clang), windows_(std::string_view(target.os) == "windows"),
          long64_(!windows_ && target.pointer_bits == 64), bound_(std::move(bound)),
          overlay_(overlay), com_(com), com_implement_(std::move(implement)),
          strip_prefix_(std::move(strip_prefix)), dylib_table_(std::move(dylib_table)) {
        if (!dylib_table_.empty()) {
            // Claimed first: a C declaration with the same Crux name is E0611.
            claim(dylib_table_, "dylib table", dylib_table_);
        }
    }

    // H9.3a (D-C74): a SAL annotation and the overlay disagree (E0803).
    const std::vector<std::string>& conflicts() const {
        return conflicts_;
    }

    // H9.3b: one bound file's raw text, before collect() (COM mode only).
    void scan_midl_text(std::string_view text) {
        if (com_) {
            scan_midl(text);
        }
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
        if (com_) {
            com_finish();
        }
        overlay_unused();
    }

    // An overlay entry that names nothing bound is a typo or a stale name: its contract / grant
    // would otherwise vanish silently, so each is reported (the parameter level is checked in
    // function()).
    void overlay_unused() {
        if (!overlay_) {
            return;
        }
        for (const auto& [function, params] : overlay_->params) {
            if (!seen_functions_.contains(function)) {
                skip("overlay", function,
                     "no such function in the bound headers: its parameter "
                     "contracts are not applied");
            }
        }
        for (const auto& [function, kind] : overlay_->results) {
            if (!seen_functions_.contains(function)) {
                skip("overlay", function,
                     "no such function in the bound headers: its result "
                     "contract is not applied");
            }
        }
        const std::set<std::string> bound(com_interfaces_.begin(), com_interfaces_.end());
        for (const auto& [iface, config] : overlay_->interfaces) {
            if (!bound.contains(iface)) {
                skip("overlay", iface,
                     "no such COM interface bound (--com): its Share / Transfer grants are not "
                     "applied");
            }
        }
        const auto report = [&](const std::string& method, const char* config) {
            const size_t dot = method.find('.');
            bool found = false;
            if (dot != std::string::npos) {
                const auto slots = com_vtbls_.find(method.substr(0, dot) + "Vtbl");
                if (slots != com_vtbls_.end() && bound.contains(method.substr(0, dot))) {
                    for (const ComSlot& slot : slots->second) {
                        found = found || slot.name == method.substr(dot + 1);
                    }
                }
            }
            if (!found) {
                skip("overlay", method.substr(0, dot),
                     cat("no such COM method ", method, " bound (--com): its ", config,
                         " config is not applied"));
            }
        };
        for (const std::string& method : overlay_->status) {
            report(method, "status");
        }
        for (const std::string& method : overlay_->unsafe_methods) {
            report(method, "unsafe");
        }
        // `[[single]]` "I.M.param": the method's slot must have that parameter.
        for (const std::string& entry : overlay_->single_params) {
            const size_t dot = entry.find('.');
            const size_t last = entry.rfind('.');
            bool found = false;
            if (dot != last) {
                const auto slots = com_vtbls_.find(entry.substr(0, dot) + "Vtbl");
                if (slots != com_vtbls_.end() && bound.contains(entry.substr(0, dot))) {
                    for (const ComSlot& slot : slots->second) {
                        found = found || (slot.name == entry.substr(dot + 1, last - dot - 1) &&
                                          slot.params.size() > 1 &&
                                          std::find(slot.params.begin() + 1, slot.params.end(),
                                                    entry.substr(last + 1)) != slot.params.end());
                    }
                }
            }
            if (!found) {
                skip("overlay", entry.substr(0, dot),
                     cat("no such COM parameter ", entry,
                         " bound (--com): its single config is not applied"));
            }
        }
        // `[[address]]`: a type no COM wrapper parameter reached (typo, or not used by --com).
        for (const std::string& type : overlay_->address_types) {
            if (!address_seen_.contains(type)) {
                skip("overlay", type,
                     "no COM wrapper parameter reaches this [[address]] type (--com): check "
                     "the spelling");
            }
        }
        // `[[addref]]`: a typo, an unbound method, or a method with no borrowed interface
        // argument (the entry vouches for nothing).
        for (const auto& [key, reason] : overlay_->addref) {
            if (!addref_used_.contains(key)) {
                skip("overlay", key.substr(0, key.find('.')),
                     cat("no borrowed interface argument of ", key,
                         " (--com): its addref entry is not applied"));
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
        const int canonical = clang_.clang_getCanonicalType(type).kind;
        const char* mapped = scalar(canonical);
        if (!mapped || std::string_view(mapped) == "c_bool") {
            skip(kind, name, "E0606 constant of a C type with no Crux constant form");
            return;
        }
        // RF1.m (Rhift F-026, D-C374): a 64-bit integer constant is fixed-width `u64` / `i64`,
        // not `c_ulong` (Linux) vs `c_ulonglong` (Windows) for one `uint64_t` / `0ULL`, so
        // portable code passes `VK_WHOLE_SIZE` to a `u64` field on every target.
        if (canonical == CXType_ULongLong || (long64_ && canonical == CXType_ULong)) {
            mapped = "u64";
        } else if (canonical == CXType_LongLong || (long64_ && canonical == CXType_Long)) {
            mapped = "i64";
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
        if (!com_interfaces_.empty() || com_guid_) {
            out << (com_memory_ ? "\nimport std::memory;\n" : "\n")
                << (com_bstr_ ? "import std::os::windows::bstr;\n" : "")
                << "import std::os::windows::com;\n";
        }
        for (const std::string& item : items_) {
            out << "\n" << item;
        }
        if (!dylib_table_.empty()) {
            out << "\n/// The bound functions as a dynamic-load table: fill it with\n"
                << "/// `(move lib).load_table<" << dylib_table_ << ">()` (std::dylib); a symbol "
                << "the library lacks\n/// is DylibError `missing` naming it.\n"
                << "pub reflect c struct " << dylib_table_ << " {\n";
            for (const std::string& field : table_fields_) {
                out << field;
            }
            out << "}\n";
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

    // H9.3b: one COM vtable slot (a function-pointer field of `XVtbl`).
    struct ComSlot {
        std::string name;
        CXType function;
        std::vector<std::string> params; // C parameter names (empty = unnamed)
        // SAL: the slot's file, the offset its name starts at, and each parameter's
        // (previous end, own end] offset window (sal_ sites are read after the visit).
        std::string file;
        unsigned begin = 0;
        std::vector<std::pair<unsigned, unsigned>> windows;
        // H9.3d: the slot's Crux parameter types (`this` first) + its result type last.
        std::vector<std::string> types;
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
    // CI.3 (D-CI3-1): one `--dylib-table` field, the bound function's type as an extern fn
    // pointer; `@link::name` keeps the C symbol when the Crux name differs. Bounded: a symbol
    // over dylib_table_max_symbol bytes stays out (noted), past dylib_table_max_fields fails.
    void table_field(const std::string& crux, const std::string& symbol, const char* abi,
                     const std::string& types, const std::string& result) {
        if (symbol.size() > dylib_table_max_symbol) {
            skip("dylib table", symbol, "symbol name over 1024 bytes (not in the table)");
            return;
        }
        if (table_fields_.size() >= dylib_table_max_fields) {
            throw Failure("--dylib-table: the header binds more than 65536 functions");
        }
        std::string field;
        if (crux != symbol) {
            field = cat("    @link::name(\"", symbol, "\")\n");
        }
        field += cat("    pub ", crux, ": extern ", abi, " fn(", types, ")", result, ";\n");
        table_fields_.push_back(std::move(field));
    }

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
            if (com_ && single_out_name(name) && in_bound_file(cursor)) {
                // Recorded beside (not instead of) the SAL / MIDL tables below: `_Out_` is both.
                const Location where = location(cursor);
                out_slot_[where.file].insert(where.offset);
            }
            if (name == "VK_DEFINE_NON_DISPATCHABLE_HANDLE") {
                handle_sites_.insert(location(cursor));
            } else if (com_ && name == "DEFINE_GUID" && in_bound_file(cursor)) {
                define_guid(macro_args(cursor, 12));
            } else if (sal_kind(name) && in_bound_file(cursor)) {
                const Location where = location(cursor);
                sal_[where.file][where.offset] = {name, macro_args(cursor)};
            } else if (com_ && rpc_sal(name) && in_bound_file(cursor)) {
                const Location where = location(cursor);
                rpc_sal_[where.file][where.offset] = rpc_sal(name);
            } else if (sal_sized_name(name) && in_bound_file(cursor)) {
                const Location where = location(cursor);
                sal_sized_[where.file].insert(where.offset);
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

    // H9.3e (D-C357): the MIDL spellings of the unsized SAL annotations (rpcsal.h; wincodec.h,
    // objidlbase.h slots use them) -> the SAL name they mean. Read only to prove a COM wrapper
    // parameter (slot_sal), plus the `deref_inout` marker (never a proof); sized forms
    // (`__RPC__in_ecount_full(n)`) are not listed, so such a parameter stays raw.
    static const char* rpc_sal(std::string_view name) {
        static const std::map<std::string_view, const char*> table = {
            {"__RPC__in", "_In_"},
            {"__RPC__in_opt", "_In_opt_"},
            {"__RPC__out", "_Out_"},
            {"__RPC__inout", "_Inout_"},
            {"__RPC__inout_opt", "_Inout_opt_"},
            // `[in, out] T*` on a `T**` / `BSTR*` slot: a caller string goes in. Its own name, not
            // `_Inout_`, so it keeps the Text guard and never proves a parameter.
            {"__RPC__deref_inout", "deref_inout"},
            {"__RPC__deref_inout_opt", "deref_inout"},
            {"__RPC__deref_inout_string", "deref_inout"},
            {"__RPC__deref_inout_opt_string", "deref_inout"},
        };
        const auto found = table.find(name);
        return found == table.end() ? nullptr : found->second;
    }

    // A sized buffer annotation the contract table does not read (`_Inout_updates_(n)`,
    // `_Outptr_result_buffer_(n)`, `_Out_writes_opt_(n)`, ..): it only tells a slot's pointer
    // parameter is an array, never a single `Com<Y>` out slot (slot_sized), so it carries no
    // contract.
    // H9.3e (D-C358): also the MIDL sized forms (`__RPC__in_ecount_full(n)`,
    // `__RPC__out_bcount_part(n, m)`, `[size_is]` / `[length_is]` slots) and the SAL 1 ones
    // (`__in_ecount(n)`, `_Out_cap_(n)`), so no COM wrapper proves a sized parameter.
    static bool sal_sized_name(std::string_view name) {
        const auto has = [&](std::string_view part) { return name.find(part) != name.npos; };
        if ((name.starts_with("_In_") || name.starts_with("_Out_") || name.starts_with("_Inout_") ||
             name.starts_with("_Outptr_")) &&
            (has("reads_") || has("writes_") || has("updates_") || has("result_buffer") ||
             has("result_bytebuffer") || has("cap_") || has("count_"))) {
            return true;
        }
        return name.starts_with("__") && (has("ecount") || has("bcount") || has("_cap") ||
                                          has("size_is") || has("length_is"));
    }

    // H9.3e (D-C358): an explicit single-element out-slot annotation on a trailing `Y**` /
    // `void**` / `BSTR*` (exact names; sized forms are sal_sized_name). Without one the trailing
    // result forms (`Com<Y>`, `Com<U>`, `Bstr`) keep the wrapper `unsafe`.
    static bool single_out_name(std::string_view name) {
        static const std::set<std::string_view> names = {
            "_Out_",
            "_Out_opt_",
            "_Outptr_",
            "_Outptr_opt_",
            "_Outptr_result_maybenull_",
            "_Outptr_opt_result_maybenull_",
            "_Outptr_result_nullonfailure_",
            "_Outptr_opt_result_nullonfailure_",
            "_COM_Outptr_",
            "_COM_Outptr_opt_",
            "_COM_Outptr_result_maybenull_",
            "_COM_Outptr_opt_result_maybenull_",
            "_Deref_out_",
            "_Deref_out_opt_",
            "__RPC__deref_out",
            "__RPC__deref_out_opt",
        };
        return names.contains(name);
    }

    // The top-level comma-separated arguments of a function-like macro use, each as its
    // tokens' spellings joined without spaces (`_In_reads_(a->n)` -> {"a->n"}); at most `most`
    // (one more collected so a caller sees "too many").
    std::vector<std::string> macro_args(CXCursor cursor, size_t most = 8) const {
        CXToken* tokens = nullptr;
        unsigned count = 0;
        clang_.clang_tokenize(unit_, clang_.clang_getCursorExtent(cursor), &tokens, &count);
        std::vector<std::string> args;
        int depth = 0;
        for (unsigned i = 1; i < count && args.size() <= most; ++i) {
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

    // The Crux `TxN` alias of a C vector type, or nullopt: lanes an integer or float, the whole
    // 64, 128, 256 or 512 bits, and C size = alignment = lanes x lane size (Crux Simd layout).
    std::optional<std::string> vector_alias(CXType type) {
        const CXType lane = clang_.clang_getCanonicalType(clang_.clang_getElementType(type));
        const long long count = clang_.clang_getNumElements(type);
        const long long lane_size = clang_.clang_Type_getSizeOf(lane);
        char kind = 0;
        switch (lane.kind) {
        case CXType_Float:
        case CXType_Double:
            kind = 'f';
            break;
        case CXType_Char_S:
        case CXType_SChar:
        case CXType_Short:
        case CXType_Int:
        case CXType_Long:
        case CXType_LongLong:
            kind = 'i';
            break;
        case CXType_Char_U:
        case CXType_UChar:
        case CXType_UShort:
        case CXType_UInt:
        case CXType_ULong:
        case CXType_ULongLong:
            kind = 'u';
            break;
        default:
            return std::nullopt;
        }
        const long long bytes = count * lane_size;
        if (count < 1 || lane_size < 1 ||
            (bytes != 8 && bytes != 16 && bytes != 32 && bytes != 64) ||
            clang_.clang_Type_getSizeOf(type) != bytes ||
            clang_.clang_Type_getAlignOf(type) != bytes) {
            return std::nullopt;
        }
        return std::string(1, kind) + std::to_string(lane_size * 8) + "x" + std::to_string(count);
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
        // Clang keeps an element's qualifiers on the array type itself (`T* const p[]`).
        if (!clang_.clang_isConstQualifiedType(element) &&
            !clang_.clang_isConstQualifiedType(canonical) &&
            !clang_.clang_isConstQualifiedType(type)) {
            return *mapped + "*?";
        }
        // `T* const p[]` = `const (T*)*` (see map_type's pointer case, D-C374).
        return mapped->ends_with('*') ? "(const (" + *mapped + ")*)?" : "(const " + *mapped + "*)?";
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
        if (type.kind == CXType_WChar && clang_.clang_Type_getSizeOf(type) == 2) {
            // H9.3 (Bstr): a 2-byte wchar_t (Windows: WCHAR / OLECHAR / BSTR) is a UTF-16
            // unit. A 4-byte one (glibc) stays unbound.
            return std::string("u16");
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
                if (mapped) {
                    inner = *mapped;
                } else if (com_slot_ && canonical.kind == CXType_Record) {
                    // H9.3b: a COM method taking a pointer to a record bind-c cannot express
                    // yet (D3D12_CLEAR_VALUE: anonymous union) keeps the method callable with an
                    // untyped pointer (null, or memory the caller lays out).
                    inner = "void";
                    reason.clear();
                } else {
                    return std::nullopt;
                }
            }
            std::string pointer;
            if (clang_.clang_isConstQualifiedType(pointee)) {
                // RF1.m (Rhift F-027, D-C374): `T* const*` (ExecuteCommandLists) is a const
                // pointer to `T*`: `const (T*)*`. Unparenthesized `const T**` would read as C
                // `const T**`, which a `T**` must never coerce to (unsound).
                pointer = inner.ends_with('*') ? "const (" + inner + ")*" : "const " + inner + "*";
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
        case CXType_Vector:
        case CXType_ExtVector:
            // RF2.b2: a clang / gcc vector whose lanes fill 64-512 bits = the Crux `TxN` alias
            // with the same size and alignment (the `crux_f32x4` typedef of a generated header).
            if (auto lanes = vector_alias(type)) {
                return lanes;
            }
            reason = "C vector " + clang_type(type) + " has no same-layout Crux Simd alias";
            return std::nullopt;
        default:
            reason = "C type " + clang_type(type) + " has no Crux binding yet";
            return std::nullopt;
        }
    }

    // A null cursor (no definition: incomplete type). CXCursor_FirstInvalid..LastInvalid.
    static bool invalid(CXCursor cursor) {
        return cursor.kind >= 70 && cursor.kind <= 73;
    }

    // H6.1: the Crux ABI name of a function type's convention (`C`, `win64`, `sysv64`,
    // `vectorcall`), or null when Crux has none. The target's own convention, and x64
    // `__stdcall` / `__fastcall` (which x86-64 compilers treat as C), are `C`; `ms_abi` off
    // Windows is `win64`, `sysv_abi` on Windows `sysv64`.
    // Asks the canonical type: unwrap() takes an attributed type's *modified* type, which is the
    // function before `__attribute__((ms_abi))` applied, so its convention is the default.
    const char* c_convention(CXType function) const {
        const int convention =
            clang_.clang_getFunctionTypeCallingConv(clang_.clang_getCanonicalType(function));
        if (convention == CXCallingConv_C || convention == CXCallingConv_X86StdCall ||
            convention == CXCallingConv_X86FastCall ||
            convention == (windows_ ? CXCallingConv_Win64 : CXCallingConv_X86_64SysV)) {
            return "C";
        }
        if (convention == CXCallingConv_Win64) {
            return "win64";
        }
        if (convention == CXCallingConv_X86_64SysV) {
            return "sysv64";
        }
        if (convention == CXCallingConv_X86VectorCall && windows_) {
            return "vectorcall";
        }
        return nullptr;
    }

    // `extern C fn(A, B): R` for a C function type (R6a.7); parts map like a signature, so
    // pointers inside are nullable (R6a.7 slice 2).
    // `parts` (H9.3d): each parameter's Crux type in order (`this`, then a member-form result
    // pointer) and, last, the result type (empty = none), for thunk definitions.
    std::optional<std::string> fn_pointer(CXType function, std::string& reason,
                                          std::vector<std::string>* parts = nullptr) {
        const CXType written = function; // keeps a `sysv_abi` / `ms_abi` attribute for c_convention
        function = unwrap(function);
        if (clang_.clang_getCanonicalType(function).kind != CXType_FunctionProto) {
            reason = "function pointer without a prototype";
            return std::nullopt;
        }
        if (clang_.clang_isFunctionTypeVariadic(function)) {
            reason = "variadic function pointers are not supported by bind-c";
            return std::nullopt;
        }
        const char* abi = c_convention(written);
        if (!abi) {
            reason = "function pointer convention has no Crux ABI name";
            return std::nullopt;
        }
        std::string result = std::string("extern ") + abi + " fn(";
        const int count = clang_.clang_getNumArgTypes(function);
        // H9.3b: a COM vtable slot (`com_this_` set) takes a non-null `this: X*`, and an
        // aggregate result is the member form (D-C71): MSVC methods return records through a
        // hidden pointer after `this` and hand it back, unlike a C function's register return.
        const std::string this_type = com_this_.empty() ? "" : com_this_ + "*";
        // Nested function types (a callback parameter) are plain C again.
        struct Restore {
            std::string& slot;
            std::string value;
            ~Restore() {
                slot = std::move(value);
            }
        } restore{com_this_, std::exchange(com_this_, std::string())};
        const CXType result_type = clang_.clang_getResultType(function);
        std::string member_result;
        if (!this_type.empty() &&
            clang_.clang_getCanonicalType(result_type).kind == CXType_Record) {
            const auto record = map_type(result_type, Use::Pointee, reason);
            if (!record) {
                return std::nullopt;
            }
            member_result = *record + "*";
        }
        for (int i = 0; i < count; ++i) {
            auto mapped =
                map_param(clang_.clang_getArgType(function, static_cast<unsigned>(i)), reason);
            if (!mapped) {
                return std::nullopt;
            }
            if (i == 0 && !this_type.empty()) {
                if (*mapped != this_type + "?") {
                    reason = "COM method whose first parameter is not " + this_type;
                    return std::nullopt;
                }
                mapped = this_type;
            }
            result += (i ? ", " : "") + *mapped;
            if (parts) {
                parts->push_back(*mapped);
            }
            if (i == 0 && !member_result.empty()) {
                result += ", " + member_result;
                if (parts) {
                    parts->push_back(member_result);
                }
            }
        }
        result += ')';
        if (!member_result.empty()) {
            if (parts) {
                parts->push_back(member_result);
            }
            return result + ": " + member_result;
        }
        if (clang_.clang_getCanonicalType(result_type).kind != CXType_Void) {
            const auto mapped = map_type(result_type, Use::Value, reason);
            if (!mapped) {
                return std::nullopt;
            }
            result += ": " + *mapped;
            if (parts) {
                parts->push_back(*mapped);
            }
        } else if (parts) {
            parts->emplace_back();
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
        std::string logical = name;
        const bool stripped = !strip_prefix_.empty() && logical.starts_with(strip_prefix_) &&
                              logical.size() > strip_prefix_.size();
        if (stripped) {
            logical = logical.substr(strip_prefix_.size());
        }
        if (logical == "main" || logical.starts_with("crux_")) {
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
            skip("function", name, "variadic functions are not supported by bind-c");
            return;
        }
        const char* abi = c_convention(type);
        if (!abi) {
            skip("function", name, "calling convention has no Crux ABI name");
            return;
        }
        std::string reason;
        std::ostringstream params;
        std::ostringstream types; // the parameter types alone (dylib table field)
        std::string layout;       // manifest `params`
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
        if (stated) {
            for (const auto& [stated_param, ignored] : *stated) {
                if (!c_params.contains(stated_param)) {
                    skip("overlay", name,
                         "parameter " + stated_param +
                             " does not exist: the overlay entry is not applied");
                }
            }
        }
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
                             cat("parameter ", c_param, ": ", why, " (raw declaration only)"));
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
                contract = merge_contract(cat(name, ".", c_param), contract, over);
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
            types << (i ? ", " : "") << *mapped;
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
        const std::string crux = crux_name(logical);
        if (!claim(crux, "function", name)) {
            return;
        }
        std::ostringstream item;
        if (crux != name) {
            item << "@link::name(\"" << name << "\")\n";
        }
        item << "pub extern " << abi << " fn " << crux << "(" << params.str() << ")" << result
             << ";\n";
        items_.push_back(item.str());
        if (!dylib_table_.empty()) {
            table_field(crux, name, abi, types.str(), result);
        }
        // Ownership of pointers is not in a C header: always "unknown" (a 9e overlay may say).
        std::string conv = abi;
        std::ranges::transform(conv, conv.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        std::string extra =
            "linkage = \"external\"\nconv = \"" + conv + "\"\nownership = \"unknown\"\n";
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
    // RF1.e: the first named field of a record, looking through leading anonymous members; it
    // sits at the record's offset 0, so the enclosing record's offset of it is the member's.
    std::string first_leaf_field(CXCursor record_cursor) {
        std::pair<Generator*, std::string> state{this, {}};
        clang_.clang_visitChildren(
            record_cursor,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& s = *static_cast<std::pair<Generator*, std::string>*>(data);
                if (child.kind == CXCursor_FieldDecl) {
                    s.second = s.first->spelling(child);
                    return CXChildVisit_Break;
                }
                if ((child.kind == CXCursor_StructDecl || child.kind == CXCursor_UnionDecl) &&
                    s.first->clang_.clang_Cursor_isAnonymousRecordDecl(child)) {
                    s.second = s.first->first_leaf_field(child);
                    return CXChildVisit_Break;
                }
                return CXChildVisit_Continue;
            },
            &state);
        return state.second;
    }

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
        if (com_ && kind == "struct" && crux_source == "_GUID") {
            // H9.3b: the SDK GUID is std::os::windows::com::Guid (same C layout), so IIDs and
            // `REFIID` parameters meet `Interface.iid()` without a cast.
            records_[where] = "com::Guid";
            com_guid_ = true;
            return;
        }
        const std::string crux = crux_name(crux_source);
        // Registered first so a self-referential field (`struct Node* next`) resolves.
        records_[where] = crux;
        // H9.3b: `XVtbl` in COM mode: its function-pointer fields are X's method slots.
        const std::string vtbl_of =
            com_ && kind == "struct" && crux.size() > 4 && crux.ends_with("Vtbl")
                ? crux.substr(0, crux.size() - 4)
                : std::string();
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
            std::string vtbl_of;        // H9.3b: the interface whose vtable this is
            std::vector<ComSlot> slots; // its method slots
            std::string crux;           // this record's Crux name (anonymous members' prefix)
            int anonymous = 0;          // anonymous members so far
            bool partial = false;       // H9.3d: a slot bound as untyped `void*?`
        } fields{this,    {}, {},   {}, {},   cursor.kind == CXCursor_UnionDecl, true, 1, {},
                 vtbl_of, {}, crux, 0,  false};
        clang_.clang_visitChildren(
            cursor,
            [](CXCursor child, CXCursor parent, CXClientData data) {
                auto& state = *static_cast<Fields*>(data);
                Generator& g = *state.self;
                if ((child.kind == CXCursor_StructDecl || child.kind == CXCursor_UnionDecl) &&
                    g.clang_.clang_Cursor_isAnonymousRecordDecl(child)) {
                    // RF1.e (D-C375): a C11 anonymous member (`union { WORD AllFlags; struct
                    // {..}; };`) has no FieldDecl here (dropping it would shift every later
                    // field). It binds as a synthesized named record `Outer_N` in a field
                    // `anonymous` / `anonymousN`, at its first leaf field's offset.
                    const int index = state.anonymous++;
                    const std::string inner_source = state.crux + "_" + std::to_string(index);
                    g.record(child, "", inner_source);
                    const std::string inner = g.records_[g.location(child)];
                    if (inner.empty()) {
                        state.reason =
                            "anonymous member " + inner_source + " is not bound (see its line)";
                        state.ok = false;
                        return CXChildVisit_Break;
                    }
                    const std::string leaf = g.first_leaf_field(child);
                    const long long offset =
                        leaf.empty() ? -1
                                     : g.clang_.clang_Type_getOffsetOf(
                                           g.clang_.clang_getCursorType(parent), leaf.c_str());
                    const std::string name =
                        index == 0 ? "anonymous" : "anonymous" + std::to_string(index);
                    if (offset < 0 || !state.names.insert(name).second) {
                        state.reason = "anonymous member " + inner_source + " has no field slot";
                        state.ok = false;
                        return CXChildVisit_Break;
                    }
                    const CXType inner_type = g.clang_.clang_getCursorType(child);
                    state.natural_align =
                        std::max(state.natural_align, g.clang_.clang_Type_getAlignOf(inner_type));
                    state.offsets.push_back({inner_type, offset, -1});
                    state.body << "    pub " << name << ": " << inner << ";\n";
                    state.layout += (state.layout.empty() ? "" : ", ") + std::string("{ name = ") +
                                    toml_quote(name) + ", offset_bits = " + std::to_string(offset) +
                                    " }";
                    return CXChildVisit_Continue;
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
                } else if (!state.vtbl_of.empty() && canonical.kind == CXType_Pointer &&
                           g.clang_.clang_getCanonicalType(g.clang_.clang_getPointeeType(canonical))
                                   .kind == CXType_FunctionProto) {
                    // H9.3b: a method slot: never null in a live vtable, `this` non-null.
                    const CXType function = g.unwrap(g.clang_.clang_getPointeeType(field_type));
                    g.com_this_ = state.vtbl_of;
                    g.com_slot_ = true;
                    std::vector<std::string> types;
                    mapped = g.fn_pointer(function, state.reason, &types);
                    g.com_slot_ = false;
                    g.com_this_.clear();
                    const bool typed = mapped.has_value();
                    if (!typed) {
                        // One unbindable method (an unbound parameter type) must not drop the
                        // interface: every slot is one pointer, so the slot stays as an untyped
                        // `void*?` (same layout) and only that method gets no wrapper.
                        g.skip("method", field, "of " + state.vtbl_of + ": " + state.reason);
                        state.reason.clear();
                        mapped = "void*?";
                        state.partial = true;
                        state.body << "    /// Not bound (see the skip line); layout only.\n";
                    }
                    const Location at = g.location(child);
                    ComSlot slot{field, function, {}, at.file, at.offset, {}, std::move(types)};
                    std::pair<Generator*, ComSlot*> names{&g, &slot};
                    g.clang_.clang_visitChildren(
                        child,
                        [](CXCursor parm, CXCursor, CXClientData data) {
                            auto& s = *static_cast<std::pair<Generator*, ComSlot*>*>(data);
                            if (parm.kind == CXCursor_ParmDecl) {
                                s.second->params.push_back(s.first->spelling(parm));
                                const unsigned from = s.second->windows.empty()
                                                          ? s.second->begin
                                                          : s.second->windows.back().second;
                                s.second->windows.emplace_back(
                                    from, s.first->offset_of(s.first->clang_.clang_getRangeEnd(
                                              s.first->clang_.clang_getCursorExtent(parm))));
                            }
                            return CXChildVisit_Continue;
                        },
                        &names);
                    if (typed) {
                        state.slots.push_back(std::move(slot));
                    }
                } else {
                    // RF1.e (D-C375): a named field of an unnamed record type (`struct { UINT
                    // Slot; } VertexBuffer;`, also an array of one) binds that record as
                    // `Outer_field` first, so map_type finds it.
                    CXType element = canonical;
                    while (element.kind == CXType_ConstantArray) {
                        element = g.clang_.clang_getCanonicalType(
                            g.clang_.clang_getArrayElementType(element));
                    }
                    if (element.kind == CXType_Record) {
                        const CXCursor definition = g.clang_.clang_getCursorDefinition(
                            g.clang_.clang_getTypeDeclaration(element));
                        if (!g.invalid(definition) &&
                            g.clang_.clang_Cursor_isAnonymous(definition) &&
                            !g.clang_.clang_Cursor_isAnonymousRecordDecl(definition)) {
                            g.record(definition, "", state.crux + "_" + field);
                        }
                    }
                    mapped = g.map_type(field_type, Use::Field, state.reason);
                    if (!mapped && canonical.kind == CXType_Pointer) {
                        const CXType pointee = g.clang_.clang_getCanonicalType(
                            g.clang_.clang_getPointeeType(canonical));
                        if (pointee.kind == CXType_FunctionProto &&
                            g.clang_.clang_isFunctionTypeVariadic(pointee)) {
                            state.reason.clear();
                            mapped = "void*?";
                            state.body
                                << "    /// Not bound (variadic function pointer); layout only.\n";
                        }
                    }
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
            if (kind == "union") {
                // E0801: `@layout::packed` is for struct / c struct only, and an unpacked union
                // would claim a larger alignment than C's (RF1.e: `#pragma pack` anonymous
                // unions in winnt.h).
                fields.reason = "a packed union is not bound yet";
                fields.ok = false;
            }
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
        std::string head = "pub c " + kind + " " + crux;
        std::string body = fields.body.str();
        if (!vtbl_of.empty()) {
            com_vtbls_[crux] = std::move(fields.slots);
            if (fields.partial) {
                com_partial_.insert(crux);
            }
        }
        // H9.3b: `X { lpVtbl: XVtbl* }` is a COM interface: the vtable pointer is never null,
        // and with an IID (DEFINE_GUID IID_X) X conforms to com::Interface. H9.3e (D-C352): a
        // sealed plain struct (private fields + com::Sealed -> not constructible, readable or
        // Copy outside this module), so a `&X` is always a live object's interface.
        if (com_ && kind == "struct" &&
            (body == "    pub lpVtbl: (const " + crux + "Vtbl*)?;\n" ||
             body == "    pub lpVtbl: " + crux + "Vtbl*?;\n")) {
            head = "pub struct " + crux;
            body = "    lpVtbl: const " + crux + "Vtbl*;\n    com_seal: com::Sealed;\n";
            com_interfaces_.push_back(crux);
            if (guids_.contains(crux) && !bad_guids_.contains(crux)) {
                head = "/// Invariant: generated (bind-c --com): sealed, so only COM objects hold "
                       "one; the IID is\n/// IID_" +
                       crux + " from the bound headers; the vtable pointer comes first.\n" + head +
                       " impl unsafe com::Interface";
                com_with_iid_.insert(crux);
            }
        }
        items_.push_back(directive + head + " {\n" + body + "}\n");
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
        // A typedef of an incomplete record (`typedef struct T_s T;`, or chained `typedef T U;`)
        // aliases the opaque type and stays pointer-only.
        const CXType canon_underlying = clang_.clang_getCanonicalType(underlying);
        const bool opaque_alias = canon_underlying.kind == CXType_Record &&
                                  invalid(clang_.clang_getCursorDefinition(
                                      clang_.clang_getTypeDeclaration(canon_underlying)));
        const auto mapped = map_type(underlying, opaque_alias ? Use::Pointee : Use::Alias, reason);
        if (!mapped) {
            typedefs_[where] = "";
            skip("typedef", name, reason);
            return;
        }
        const std::string crux = crux_name(name);
        // C11 6.7p3: a typedef may be restated with the same type (windows.h `INT`,
        // `__C_ASSERT__`); the restatement aliases the first item, a different type is E0611.
        // Same type = same mapped text or same canonical C type (wtypes.h `typedef USHORT
        // LANGID;` vs winnt.h `typedef WORD LANGID;`, both `unsigned short`).
        const std::string canonical =
            text(clang_, clang_.clang_getTypeSpelling(clang_.clang_getCanonicalType(declared)));
        if (const auto it = typedef_texts_.find(crux);
            it != typedef_texts_.end() &&
            (it->second == *mapped || typedef_canonical_.at(crux) == canonical)) {
            typedefs_[where] = crux;
            return;
        }
        if (!claim(crux, "typedef", name)) {
            typedefs_[where] = "";
            return;
        }
        typedef_texts_[crux] = *mapped;
        typedef_canonical_[crux] = canonical;
        if (opaque_alias) {
            opaque_names_.insert(crux);
        }
        typedefs_[where] = crux;
        items_.push_back("pub type " + crux + " = " + *mapped + ";\n");
        const std::string null = nullability(declared);
        note("typedef", crux, name, origin(cursor),
             null.empty() ? std::string() : "nullability = " + toml_quote(null) + "\n");
    }

    // H9.3b: `DEFINE_GUID(IID_X, l, w1, w2, b1, .., b8)` in a bound header: X's IID. Header text
    // is untrusted: exactly 12 arguments, each part an integer literal within its C type, the
    // name an `IID_` identifier; two different values for one name drop the IID (no guessing).
    void define_guid(const std::vector<std::string>& args) {
        if (args.size() != 12 || !args[0].starts_with("IID_") || !ascii_c_identifier(args[0])) {
            return;
        }
        std::array<unsigned long long, 11> parts{};
        for (size_t i = 0; i < 11; ++i) {
            std::string_view literal = args[i + 1];
            while (!literal.empty() &&
                   std::string_view("uUlL").find(literal.back()) != std::string_view::npos) {
                literal.remove_suffix(1);
            }
            int base = 10;
            if (literal.starts_with("0x") || literal.starts_with("0X")) {
                literal.remove_prefix(2);
                base = 16;
            }
            const unsigned long long limit = i == 0 ? 0xFFFFFFFFull : i < 3 ? 0xFFFFull : 0xFFull;
            const auto [end, error] =
                std::from_chars(literal.data(), literal.data() + literal.size(), parts[i], base);
            if (literal.empty() || error != std::errc() || end != literal.data() + literal.size() ||
                parts[i] > limit) {
                return;
            }
        }
        record_guid(args[0].substr(4), parts);
    }

    void record_guid(const std::string& name, const std::array<unsigned long long, 11>& parts) {
        if (const auto [it, fresh] = guids_.emplace(name, parts); !fresh && it->second != parts) {
            bad_guids_.insert(name);
        }
    }

    // H9.3b: MIDL headers (wincodec.h, objidlbase.h) carry most IIDs only as
    // `MIDL_INTERFACE("8-4-4-4-12") X` in their C++ section, which a C parse never expands; the
    // bound file's raw text is scanned for that exact shape. Untrusted text: the uuid is exactly
    // 36 characters of hex digits and dashes at fixed positions, the name an ASCII identifier of
    // at most 256 bytes; anything else is ignored. Same conflict rule as DEFINE_GUID.
    void scan_midl(std::string_view text) {
        static constexpr std::string_view open = "MIDL_INTERFACE(\"";
        for (size_t at = text.find(open); at != std::string_view::npos;
             at = text.find(open, at + 1)) {
            size_t i = at + open.size();
            if (text.size() - i < 38 || text.substr(i + 36, 2) != "\")") {
                continue;
            }
            const std::string_view uuid = text.substr(i, 36);
            i += 38;
            while (i < text.size() &&
                   (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
                ++i;
            }
            size_t end = i;
            while (end < text.size() && end - i <= 256 &&
                   (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
                ++end;
            }
            const std::string name(text.substr(i, end - i));
            if (name.empty() || name.size() > 256 || !ascii_c_identifier(name)) {
                continue;
            }
            std::array<unsigned long long, 11> parts{};
            if (parse_uuid(uuid, parts)) {
                record_guid(name, parts);
            }
        }
    }

    static bool parse_uuid(std::string_view uuid, std::array<unsigned long long, 11>& parts) {
        // Groups: 8-4-4-4-12; parts 3..10 are the last 16 digits as bytes.
        static constexpr std::array<std::pair<size_t, size_t>, 11> spans{{{0, 8},
                                                                          {9, 4},
                                                                          {14, 4},
                                                                          {19, 2},
                                                                          {21, 2},
                                                                          {24, 2},
                                                                          {26, 2},
                                                                          {28, 2},
                                                                          {30, 2},
                                                                          {32, 2},
                                                                          {34, 2}}};
        if (uuid.size() != 36 || uuid[8] != '-' || uuid[13] != '-' || uuid[18] != '-' ||
            uuid[23] != '-') {
            return false;
        }
        for (size_t k = 0; k < spans.size(); ++k) {
            const std::string_view digits = uuid.substr(spans[k].first, spans[k].second);
            for (const char c : digits) {
                if (!std::isxdigit(static_cast<unsigned char>(c))) {
                    return false;
                }
            }
            std::from_chars(digits.data(), digits.data() + digits.size(), parts[k], 16);
        }
        return true;
    }

    static std::string hex(unsigned long long value) {
        char buffer[24];
        std::snprintf(buffer, sizeof buffer, "0x%llx", value);
        return buffer;
    }

    // H9.3b: after the visit (slots and interfaces are both known): per interface its IID,
    // the overlay's Share / Transfer grants, and one wrapper method per non-IUnknown slot.
    void com_finish() {
        for (const std::string& iface : com_interfaces_) {
            if (com_with_iid_.contains(iface)) {
                const auto& g = guids_.at(iface);
                std::string bytes;
                for (size_t i = 3; i < 11; ++i) {
                    bytes += (i > 3 ? ", " : "") + hex(g[i]);
                }
                items_.push_back(cat("pub fn ", iface,
                                     ".iid(): com::Guid {\n    return com::Guid { ",
                                     "data1: ", hex(g[0]), ", data2: ", hex(g[1]),
                                     ", data3: ", hex(g[2]), ", data4: [", bytes, "] };\n}\n"));
            } else {
                skip("interface", iface,
                     bad_guids_.contains(iface)
                         ? cat("IID_", iface,
                               " is defined twice with different values: no com::Interface")
                         : cat("no DEFINE_GUID IID_", iface, " or MIDL_INTERFACE(..) ", iface,
                               " in the bound headers: no com::Interface"));
            }
            if (overlay_) {
                if (const auto it = overlay_->interfaces.find(iface);
                    it != overlay_->interfaces.end()) {
                    // D-C75: the citation is the invariant (overlay strings are printable, one
                    // line, bounded by the reader).
                    if (!it->second.transfer.empty()) {
                        items_.push_back("/// Invariant: " + it->second.transfer + "\n" + iface +
                                         " impl unsafe Transfer;\n");
                    }
                    if (!it->second.share.empty()) {
                        items_.push_back("/// Invariant: " + it->second.share + "\n" + iface +
                                         " impl unsafe Share;\n");
                    }
                }
            }
            const auto slots = com_vtbls_.find(iface + "Vtbl");
            if (slots == com_vtbls_.end()) {
                continue;
            }
            std::set<std::string> methods{"iid"};
            for (const ComSlot& slot : slots->second) {
                if (slot.name == "QueryInterface" || slot.name == "AddRef" ||
                    slot.name == "Release") {
                    continue; // Com<T> owns these
                }
                if (!methods.insert(crux_name(slot.name)).second) {
                    skip("method", slot.name, "of " + iface + ": a second slot with this name");
                    continue;
                }
                std::string reason;
                com_slot_ = true;
                auto wrapper = com_wrapper(iface, slot, reason);
                com_slot_ = false;
                if (wrapper) {
                    items_.push_back(std::move(*wrapper));
                } else {
                    skip("method", slot.name, cat("of ", iface, ": ", reason));
                }
            }
            if (com_implement_.contains(iface)) {
                std::string reason;
                if (auto server = com_server(iface, com_implement_.at(iface), slots->second,
                                             methods, reason)) {
                    items_.push_back(std::move(*server));
                } else {
                    skip("interface", iface, "no Crux implementation (X.implement): " + reason);
                }
            }
        }
        for (const auto& [name, bases] : com_implement_) {
            if (std::ranges::find(com_interfaces_, name) == com_interfaces_.end()) {
                skip("interface", name, "--com-implement names no bound COM interface");
            }
        }
    }

    // H9.3d (D-C73, D-C398): Crux-implemented `iface` objects. `ifaceImpl` = one method per slot
    // after IUnknown's with the slot's raw C parameters (callers are foreign code), one generic
    // `extern C` thunk per slot over `com::Object<ifaceVtbl, T>`, and `iface.implement(value)`
    // building the vtable. QueryInterface answers IUnknown, `iface` and each base the caller
    // listed (`--com-implement X:Base`, D-C399; libclang gives C vtables no base list, and a
    // same-shape unrelated interface must not answer S_OK). A listed base needs an IID and
    // slots of its own whose slot list (names + types after `this`) starts `iface`'s (never
    // an IUnknown-only marker such as IAgileObject: that is a promise), since the object hands
    // out one pointer for all of them.
    std::optional<std::string> com_server(const std::string& iface,
                                          const std::vector<std::string>& bases,
                                          const std::vector<ComSlot>& slots,
                                          std::set<std::string>& methods, std::string& reason) {
        const std::string vtbl = iface + "Vtbl";
        if (!com_with_iid_.contains(iface)) {
            reason = "no IID";
            return std::nullopt;
        }
        if (com_partial_.contains(vtbl)) {
            reason = "a slot is not bound";
            return std::nullopt;
        }
        // IUnknown's slots by their C types (typedefs as HRESULT / REFIID / ULONG seen
        // through): `long(X*, const GUID*, void**)`, `unsigned long(X*)` twice.
        const auto canonical = [&](CXType t) { return clang_.clang_getCanonicalType(t); };
        const auto pointee = [&](CXType t) {
            return canonical(clang_.clang_getPointeeType(canonical(t)));
        };
        const auto shaped = [&](size_t i, const char* name, bool query) {
            if (slots.size() <= i || slots[i].name != name || slots[i].types.empty() ||
                slots[i].types[0] != iface + "*") {
                return false;
            }
            const CXType f = slots[i].function;
            const int args = clang_.clang_getNumArgTypes(f);
            const auto result = canonical(clang_.clang_getResultType(f)).kind;
            if (!query) {
                return args == 1 && result == CXType_ULong;
            }
            if (args != 3 || result != CXType_Long) {
                return false;
            }
            const CXType riid = clang_.clang_getArgType(f, 1);
            const CXType ppv = clang_.clang_getArgType(f, 2);
            const CXType guid = pointee(riid);
            return canonical(riid).kind == CXType_Pointer && guid.kind == CXType_Record &&
                   clang_.clang_isConstQualifiedType(guid) != 0 &&
                   spelling(clang_.clang_getTypeDeclaration(guid)) == "_GUID" &&
                   canonical(ppv).kind == CXType_Pointer && pointee(ppv).kind == CXType_Pointer &&
                   canonical(clang_.clang_getPointeeType(pointee(ppv))).kind == CXType_Void;
        };
        if (!shaped(0, "QueryInterface", true) || !shaped(1, "AddRef", false) ||
            !shaped(2, "Release", false)) {
            reason = "the vtable does not start with IUnknown's three slots";
            return std::nullopt;
        }
        const std::string impl = iface + "Impl";
        const std::string prefix = iface + "_impl_";
        std::vector<std::string> own{impl, iface + ".implement"};
        for (const ComSlot& slot : slots) {
            own.push_back(prefix + slot.name);
        }
        for (const std::string& name : own) {
            if (names_.contains(name)) {
                reason = name + " is a bound C name";
                return std::nullopt;
            }
        }
        if (!methods.insert("implement").second) {
            reason = "a slot is named implement";
            return std::nullopt;
        }
        for (const std::string& name : own) {
            names_.emplace(name, "Crux implementation of " + iface);
        }
        // The listed interfaces this object also is (checked vtable prefixes), for
        // QueryInterface.
        std::string iids = iface + ".iid()";
        size_t iid_count = 1;
        std::set<std::string> answered{iface, "IUnknown"};
        for (const std::string& base : bases) {
            if (!answered.insert(base).second) {
                continue;
            }
            const auto other = com_vtbls_.find(base + "Vtbl");
            bool prefix_of = std::ranges::find(com_interfaces_, base) != com_interfaces_.end() &&
                             com_with_iid_.contains(base) && other != com_vtbls_.end() &&
                             !com_partial_.contains(base + "Vtbl") &&
                             other->second.size() < slots.size() && other->second.size() > 3;
            for (size_t i = 0; prefix_of && i < other->second.size(); ++i) {
                const auto& a = other->second[i].types;
                const auto& b = slots[i].types;
                prefix_of = other->second[i].name == slots[i].name && a.size() == b.size() &&
                            std::equal(a.begin() + 1, a.end(), b.begin() + 1);
            }
            if (!prefix_of) {
                reason = "base ";
                reason += base;
                reason += " is no bound COM interface with an IID whose own slots start ";
                reason += iface;
                reason += "'s";
                return std::nullopt;
            }
            iids += ", " + base + ".iid()";
            ++iid_count;
        }
        const std::string bound = "<T: " + impl + " + Share + Transfer>";
        const std::string object = "com::Object<" + vtbl + ", T>";
        std::string out =
            cat("/// `", iface,
                "` implemented in Crux: one method per vtable slot after "
                "IUnknown's, with\n/// the slot's raw C parameters (the callers are "
                "foreign code: check every pointer).\n/// `",
                iface, ".implement(value)` makes an object.\npub interface ", impl, " {\n");
        std::string thunks;
        std::string table;
        for (size_t s = 0; s < slots.size(); ++s) {
            const ComSlot& slot = slots[s];
            const std::vector<std::string>& types = slot.types;
            const std::string& result = types.back();
            const size_t count = types.size() - 1;
            // Parameter names: the C names where usable, else argN; `this_` for `this`.
            std::set<std::string> taken{"this_", "self", "T"};
            std::vector<std::string> names{"this_"};
            const bool member = count >= 2 && types[1] == result && !result.empty() &&
                                result.ends_with('*') && count == slot.params.size() + 1;
            for (size_t i = 1; i < count; ++i) {
                const size_t c = member && i >= 2 ? i - 1 : i;
                std::string name = member && i == 1 ? "result" : "";
                if (name.empty() && c < slot.params.size() && ascii_c_identifier(slot.params[c])) {
                    name = crux_name(slot.params[c]);
                }
                if (name.empty() || !taken.insert(name).second) {
                    // argN may itself be a C parameter's name: take the first free spelling.
                    name = "arg" + std::to_string(i);
                    while (!taken.insert(name).second) {
                        name += '_';
                    }
                }
                names.push_back(name);
            }
            std::string params;
            std::string args;
            for (size_t i = 0; i < count; ++i) {
                params += cat(i ? ", " : "", names[i], ": ", types[i]);
                if (i) {
                    args += cat(i > 1 ? ", " : "", names[i]);
                }
            }
            const std::string returns = result.empty() ? "" : ": " + result;
            std::string body;
            if (s == 0) {
                body = cat("    let iids: com::Guid[", std::to_string(iid_count), "] = [", iids,
                           "];\n",
                           "    // SAFETY: COM calls a slot with this object's own interface "
                           "pointer.\n    unsafe {\n        return ",
                           object, ".query(this_, ", names[1], ", ", names[2],
                           ", &iids) as c_long;\n    }\n");
            } else if (s < 3) {
                body =
                    cat("    // SAFETY: COM calls a slot with this object's own interface "
                        "pointer.\n    unsafe {\n        return ",
                        object, s == 1 ? ".add_ref" : ".release", "(this_) as c_ulong;\n    }\n");
            } else {
                const std::string method = crux_name(slot.name);
                out +=
                    cat("    fn ", method, "(self: &Self", count > 1 ? ", " : "",
                        params.substr(params.find(',') == std::string::npos ? params.size()
                                                                            : params.find(',') + 2),
                        ")", returns, ";\n");
                body = cat("    // SAFETY: COM calls a slot with this object's own interface "
                           "pointer, holding a\n    // reference for the call.\n    unsafe {\n"
                           "        ",
                           result.empty() ? "" : "return ", "(*", object, ".value_of(this_)).",
                           method, "(", args, ");\n    }\n");
            }
            thunks += cat("extern C fn ", prefix, slot.name, bound, "(", params, ")", returns,
                          " {\n", body, "}\n\n");
            table += cat("        ", crux_name(slot.name), ": ", prefix, slot.name, "<T>,\n");
        }
        out += "}\n\n" + thunks;
        out += cat("/// A new Crux `", iface,
                   "` object over `value` (count 1): COM callers reach its `", impl,
                   "`\n/// methods, QueryInterface answers IUnknown, ", iface,
                   " and its bases, the last Release drops `value`.\npub fn ", iface, ".implement",
                   bound, "(value: T): com::Com<", iface, "> {\n    let vtbl = ", vtbl, " {\n",
                   table, "    };\n    // SAFETY: ", iface,
                   "'s vtable, every slot this object's thunk.\n    unsafe {\n        return "
                   "com::new_object<",
                   iface, ", ", vtbl, ", T>(move value, vtbl);\n    }\n}\n");
        return out;
    }

    // `X**` (pointer to pointer to a bound COM interface with an IID): that interface's name.
    // `X* const*` is an input array (ID3D12Device.Evict), never an out-parameter.
    std::string com_out_interface(CXType type) {
        const CXType outer = clang_.clang_getCanonicalType(type);
        if (outer.kind != CXType_Pointer) {
            return "";
        }
        const CXType inner = clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
        if (inner.kind != CXType_Pointer || clang_.clang_isConstQualifiedType(inner)) {
            return "";
        }
        const CXType record = clang_.clang_getCanonicalType(clang_.clang_getPointeeType(inner));
        if (record.kind != CXType_Record) {
            return "";
        }
        const CXCursor definition =
            clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(record));
        const auto it = records_.find(location(definition));
        return it != records_.end() && com_with_iid_.contains(it->second) ? it->second : "";
    }

    // Whether parameter `index` of a slot carries the SAL annotation `name` (`_In_`, `_Inout_`..),
    // spelled as SAL or as its MIDL `__RPC__` form.
    bool slot_sal(const ComSlot& slot, int index, std::string_view name) {
        if (index < 0 || size_t(index) >= slot.windows.size()) {
            return false;
        }
        const auto& sites = sal_[slot.file];
        const auto [from, to] = slot.windows[size_t(index)];
        for (auto site = sites.upper_bound(from); site != sites.end() && site->first <= to;
             ++site) {
            if (site->second.name == name) {
                return true;
            }
        }
        const auto& rpc = rpc_sal_[slot.file];
        for (auto site = rpc.upper_bound(from); site != rpc.end() && site->first <= to; ++site) {
            if (site->second == name) {
                return true;
            }
        }
        return false;
    }

    // Whether parameter `index` of a slot carries a sized SAL annotation (`_Out_writes_(n)`,
    // `_In_reads_(n)`, `_Inout_updates_(n)`, `_Outptr_result_buffer_(n)`, ..): an array, never
    // the single out slot a `Com<Y>` wrapper passes.
    bool slot_sized(const ComSlot& slot, int index) {
        if (index < 0 || size_t(index) >= slot.windows.size()) {
            return false;
        }
        const auto& sites = sal_[slot.file];
        const auto [from, to] = slot.windows[size_t(index)];
        for (auto site = sites.upper_bound(from); site != sites.end() && site->first <= to;
             ++site) {
            const std::string_view kind =
                sal_kind(site->second.name) ? sal_kind(site->second.name) : std::string_view();
            if (kind.starts_with("reads") || kind.starts_with("writes")) {
                return true;
            }
        }
        const auto& sized = sal_sized_[slot.file];
        const auto first = sized.upper_bound(from);
        return first != sized.end() && *first <= to;
    }

    // Whether parameter `index` of a slot carries an explicit single-element out-slot
    // annotation (single_out_name: `_COM_Outptr_`, `_Out_`, `__RPC__deref_out_opt`, ..) and no
    // sized one (D-C358).
    bool slot_single_out(const ComSlot& slot, int index) {
        if (index < 0 || size_t(index) >= slot.windows.size() || slot_sized(slot, index)) {
            return false;
        }
        const auto [from, to] = slot.windows[size_t(index)];
        const auto& outs = out_slot_[slot.file];
        const auto first = outs.upper_bound(from);
        return first != outs.end() && *first <= to;
    }

    // H9.3e (D-C359): an integer parameter whose name says it counts something (`NumViews`,
    // `cCount`, `nItems`, `cbSize`, `Count`, `BufferSize`, `Length`): SAL / MIDL may annotate the
    // pointer beside it as one element although the callee reads or writes that many.
    static bool count_name(std::string_view name) {
        std::string lower(name);
        for (char& c : lower) {
            c = char(std::tolower(static_cast<unsigned char>(c)));
        }
        const auto has = [&](std::string_view part) { return lower.find(part) != lower.npos; };
        if (has("num") || has("count") || has("elements") || lower.ends_with("size") ||
            lower.ends_with("length") || lower.ends_with("len") || lower == "n" || lower == "c") {
            return true;
        }
        // Hungarian count prefixes: `c` / `cb` / `cch` / `n` before an upper-case letter or digit.
        for (std::string_view prefix : {"cch", "cb", "c", "n"}) {
            if (name.size() > prefix.size() && name.starts_with(prefix)) {
                const char next = name[prefix.size()];
                if ((next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') || next == '_') {
                    return true;
                }
            }
        }
        return false;
    }

    // H9.3e (D-C362): an interface parameter whose name says it is a COM aggregation's
    // controlling unknown (`pUnkOuter`, `punkOuter`, `pCtrlUnk`, `pUnkControlling`,
    // `controllingUnknown`, `OuterObject`). The inner object keeps that pointer WITHOUT AddRef
    // (COM aggregation rules), so a borrow would let safe code drop the outer while the inner
    // still delegates AddRef / QueryInterface to it. Matched loosely: a false hit only costs
    // an `unsafe fn`.
    static bool aggregation_outer_name(std::string_view name) {
        std::string lower(name);
        for (char& c : lower) {
            c = char(std::tolower(static_cast<unsigned char>(c)));
        }
        const auto has = [&](std::string_view part) { return lower.find(part) != lower.npos; };
        return has("outer") || has("ctrlunk") || has("unkcontrol") || has("controlling");
    }

    bool integer_type(CXType type) {
        switch (clang_.clang_getCanonicalType(type).kind) {
        case CXType_Char_U:
        case CXType_UChar:
        case CXType_UShort:
        case CXType_UInt:
        case CXType_ULong:
        case CXType_ULongLong:
        case CXType_UInt128:
        case CXType_Char_S:
        case CXType_SChar:
        case CXType_Short:
        case CXType_Int:
        case CXType_Long:
        case CXType_LongLong:
        case CXType_Int128:
            return true;
        default:
            return false;
        }
    }

    // H9.3e (D-C360): an integer that holds a CPU / GPU address (d3d12.h
    // `D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr; }`, `D3D12_GPU_VIRTUAL_ADDRESS`): any typedef or
    // record name on the sugar chain containing `HANDLE` / `ADDRESS` (any case) or listed under
    // overlay `[[address]]`, or a record whose sole field is a pointer-sized integer named
    // `ptr` / `address` / `addr`. Passing one lets the callee write anywhere.
    bool address_like(CXType type) {
        const auto named = [&](const std::string& name) {
            if (overlay_ && overlay_->address_types.contains(name)) {
                address_seen_.insert(name);
                return true;
            }
            std::string upper(name);
            for (char& c : upper) {
                c = char(std::toupper(static_cast<unsigned char>(c)));
            }
            return upper.find("HANDLE") != upper.npos || upper.find("ADDRESS") != upper.npos;
        };
        CXType at = unwrap(type);
        for (int depth = 0; at.kind == CXType_Typedef && depth < 64; ++depth) {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(at);
            if (named(spelling(declaration))) {
                return true;
            }
            at = unwrap(clang_.clang_getTypedefDeclUnderlyingType(declaration));
        }
        const CXType canonical = clang_.clang_getCanonicalType(type);
        if (canonical.kind != CXType_Record) {
            return false;
        }
        const CXCursor definition =
            clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(canonical));
        if (invalid(definition)) {
            return false;
        }
        if (named(spelling(definition))) {
            return true;
        }
        struct Fields {
            Generator* self;
            int count;
            bool address;
        } fields{this, 0, false};
        clang_.clang_visitChildren(
            definition,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& f = *static_cast<Fields*>(data);
                if (child.kind == CXCursor_FieldDecl) {
                    ++f.count;
                    const std::string name = f.self->spelling(child);
                    const CXType field = f.self->clang_.clang_getCursorType(child);
                    f.address = f.self->integer_type(field) &&
                                f.self->clang_.clang_Type_getSizeOf(field) >= 4 &&
                                (name == "ptr" || name == "address" || name == "addr");
                }
                return CXChildVisit_Continue;
            },
            &fields);
        return fields.count == 1 && fields.address;
    }

    bool guid_pointer(CXType type) {
        const CXType outer = clang_.clang_getCanonicalType(type);
        if (outer.kind != CXType_Pointer) {
            return false;
        }
        const CXType record = clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
        return record.kind == CXType_Record &&
               spelling(clang_.clang_getTypeDeclaration(record)) == "_GUID";
    }

    bool void_out(CXType type) {
        const CXType outer = clang_.clang_getCanonicalType(type);
        if (outer.kind != CXType_Pointer) {
            return false;
        }
        const CXType inner = clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
        return inner.kind == CXType_Pointer && !clang_.clang_isConstQualifiedType(inner) &&
               clang_.clang_getCanonicalType(clang_.clang_getPointeeType(inner)).kind ==
                   CXType_Void;
    }

    // The SDK `BSTR` typedef (`OLECHAR*`, wtypes.h), by name.
    bool bstr_type(CXType type) {
        type = unwrap(type);
        return type.kind == CXType_Typedef &&
               spelling(clang_.clang_getTypeDeclaration(type)) == "BSTR" &&
               clang_.clang_getCanonicalType(type).kind == CXType_Pointer;
    }

    // `BSTR*` (non-const BSTR): a callee-allocated out-parameter the caller frees.
    bool bstr_out(CXType type) {
        type = unwrap(type);
        if (type.kind == CXType_Typedef) {
            const CXType canonical = clang_.clang_getCanonicalType(type);
            if (canonical.kind != CXType_Pointer) {
                return false;
            }
            // `LPBSTR` = `BSTR*`: look through to the declared pointee.
            type = unwrap(
                clang_.clang_getTypedefDeclUnderlyingType(clang_.clang_getTypeDeclaration(type)));
        }
        if (type.kind != CXType_Pointer) {
            return false;
        }
        const CXType pointee = clang_.clang_getPointeeType(type);
        return !clang_.clang_isConstQualifiedType(pointee) && bstr_type(pointee);
    }

    // H9.3e (D-C354): a pointer-free value type (scalars, enums, structs / arrays of them; never
    // a union or anything holding a raw / fn pointer): passing it, or a reference to it, needs
    // no caller contract.
    bool pointer_free(CXType type, int depth = 0) {
        const CXType canonical = clang_.clang_getCanonicalType(type);
        if (depth > 32 || address_like(type)) {
            return false;
        }
        if (canonical.kind == CXType_Enum || scalar(canonical.kind) ||
            (canonical.kind == CXType_WChar && clang_.clang_Type_getSizeOf(canonical) == 2)) {
            return true;
        }
        if (canonical.kind == CXType_ConstantArray) {
            // The declared element (typedef sugar kept: `D3D12_GPU_VIRTUAL_ADDRESS a[4]`).
            CXType declared = unwrap(type);
            while (declared.kind == CXType_Typedef) {
                declared = unwrap(clang_.clang_getTypedefDeclUnderlyingType(
                    clang_.clang_getTypeDeclaration(declared)));
            }
            return pointer_free(declared.kind == CXType_ConstantArray
                                    ? clang_.clang_getArrayElementType(declared)
                                    : clang_.clang_getArrayElementType(canonical),
                                depth + 1);
        }
        if (canonical.kind != CXType_Record) {
            return false;
        }
        const CXCursor definition =
            clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(canonical));
        if (invalid(definition) || definition.kind != CXCursor_StructDecl) {
            return false;
        }
        struct Walk {
            Generator* self;
            int depth;
            bool ok;
        } walk{this, depth, true};
        clang_.clang_visitChildren(
            definition,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& w = *static_cast<Walk*>(data);
                // F-029: a C11 anonymous member (`union { .. };`, RF1.e `Outer_N`) has no
                // FieldDecl, so its record is walked here (a union is never pointer-free).
                const bool anonymous =
                    (child.kind == CXCursor_StructDecl || child.kind == CXCursor_UnionDecl) &&
                    w.self->clang_.clang_Cursor_isAnonymousRecordDecl(child);
                if (child.kind == CXCursor_FieldDecl || anonymous) {
                    w.ok = w.ok && w.self->pointer_free(w.self->clang_.clang_getCursorType(child),
                                                        w.depth + 1);
                }
                return w.ok ? CXChildVisit_Continue : CXChildVisit_Break;
            },
            &walk);
        return walk.ok;
    }

    // `[[status]]` (D-C72): `iface.method` returns its success code. D-C386 (F-032): an entry on
    // a base interface also covers every derived one, i.e. a bound interface whose vtable starts
    // with the base's whole slot list (`IDXGISwapChain.Present` -> `IDXGISwapChain3.Present`).
    bool status_method(const std::string& iface, const std::string& method) {
        if (!overlay_) {
            return false;
        }
        if (overlay_->status.contains(iface + "." + method)) {
            return true;
        }
        const auto own = com_vtbls_.find(iface + "Vtbl");
        if (own == com_vtbls_.end()) {
            return false;
        }
        for (const std::string& entry : overlay_->status) {
            const size_t dot = entry.find('.');
            if (dot == std::string::npos || entry.substr(dot + 1) != method) {
                continue;
            }
            const auto base = com_vtbls_.find(entry.substr(0, dot) + "Vtbl");
            if (base == com_vtbls_.end() || base->second.size() > own->second.size()) {
                continue;
            }
            bool prefix = true;
            bool has = false;
            for (size_t i = 0; i < base->second.size() && prefix; ++i) {
                prefix = base->second[i].name == own->second[i].name;
                has = has || base->second[i].name == method;
            }
            if (prefix && has) {
                return true;
            }
        }
        return false;
    }

    // The bound COM interface a record type is, else empty.
    std::string com_interface_name(CXType type) {
        const CXType record = clang_.clang_getCanonicalType(type);
        if (record.kind != CXType_Record) {
            return "";
        }
        const CXCursor definition =
            clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(record));
        const auto it = records_.find(location(definition));
        if (it == records_.end() || std::find(com_interfaces_.begin(), com_interfaces_.end(),
                                              it->second) == com_interfaces_.end()) {
            return "";
        }
        return it->second;
    }

    // One wrapper parameter: its Crux type (empty = not bindable, `reason` set) and how it is
    // passed (`#` = the parameter name). An empty `pass` is a raw C parameter passed as is,
    // which keeps the wrapper `unsafe`; a non-empty one is proved (H9.3e, D-C354).
    struct ComParam {
        std::string type;
        std::string pass;
        // A borrowed interface (`&X` / `(&X)?`): proved only under an [[addref]] entry (D-C363).
        bool borrow = false;
    };

    // H9.3e (D-C363): whether the overlay vouches that `iface.method` AddRefs every interface
    // argument it keeps (`[[addref]]` per method or `iface.*`). A callee may retain a borrowed
    // interface pointer WITHOUT AddRef (d3d12.h command lists: debug layer msg 921), and no
    // header shows it, so an unvouched interface borrow keeps the wrapper `unsafe fn`.
    bool addref_vouched(const std::string& iface, const std::string& method) {
        if (!overlay_) {
            return false;
        }
        for (const std::string& key : {cat(iface, ".", method), cat(iface, ".*")}) {
            if (overlay_->addref.contains(key)) {
                addref_used_.insert(key);
                return true;
            }
        }
        return false;
    }

    // `counted`: the method has a count-like integer parameter (count_name, D-C359), so a
    // pointer is proved only when overlay `[[single]]` names it (`single`).
    ComParam com_param(const ComSlot& slot, int index, CXType arg, std::string& reason,
                       bool counted, bool single) {
        const auto raw = [&]() -> ComParam {
            const auto mapped = map_param(arg, reason);
            if (!mapped) {
                return {};
            }
            // An array parameter is a pointer (C11 6.7.6.3p7), never a proved value.
            const auto kind = clang_.clang_getCanonicalType(arg).kind;
            const bool array = kind == CXType_ConstantArray || kind == CXType_IncompleteArray;
            return {*mapped, !array && pointer_free(arg) ? "#" : ""};
        };
        // Any sized annotation (SAL `_In_reads_(n)`, MIDL `__RPC__in_ecount_full(n)`) = an
        // array: never proved, whatever else the parameter carries (D-C358).
        if (slot_sized(slot, index)) {
            const auto mapped = map_param(arg, reason);
            return mapped ? ComParam{*mapped, ""} : ComParam{};
        }
        // The declared pointer (typedef sugar kept for the pointee's name: `const GUID*`).
        CXType pointer = unwrap(arg);
        while (pointer.kind == CXType_Typedef) {
            pointer = unwrap(clang_.clang_getTypedefDeclUnderlyingType(
                clang_.clang_getTypeDeclaration(pointer)));
        }
        if (pointer.kind != CXType_Pointer) {
            return raw();
        }
        const CXType pointee = clang_.clang_getPointeeType(pointer);
        const bool read_only = clang_.clang_isConstQualifiedType(pointee);
        const bool in = slot_sal(slot, index, "_In_");
        const bool in_opt = slot_sal(slot, index, "_In_opt_");
        const bool out = slot_sal(slot, index, "_Out_") || slot_sal(slot, index, "_Inout_");
        // D-C362: an aggregation outer is retained without AddRef: never a proved borrow.
        const bool outer = size_t(index) < slot.params.size() &&
                           aggregation_outer_name(slot.params[size_t(index)]);
        const std::string iface = com_interface_name(pointee);
        if (!iface.empty() && outer) {
            return raw();
        }
        if (!iface.empty() && !read_only && (in || in_opt)) {
            return in ? ComParam{"&" + iface, "com::this_ptr(#)", true}
                      : ComParam{"(&" + iface + ")?", "com::opt_this(#)", true};
        }
        if (!pointer_free(pointee) || !(read_only ? in || in_opt : out)) {
            return raw();
        }
        // SAL alone does not give an element count: beside a count-like integer the pointer may
        // be that many elements (d3d12.h `OMSetRenderTargets`), unless the overlay says one.
        if (counted && !single) {
            return raw();
        }
        // A character / 1- or 2-byte integer pointee is a string buffer in every direction
        // (`LPCWSTR`, `LPCSTR` in; `LPWSTR` / `char*` under `_Out_` / `_Inout_` /
        // `__RPC__inout`): the callee reads or writes past one element, so it is never a
        // proved single-element borrow (D-C354, D-C361).
        {
            const CXType element = clang_.clang_getCanonicalType(pointee);
            const long long size = clang_.clang_Type_getSizeOf(element);
            if ((scalar(element.kind) || element.kind == CXType_WChar) && size > 0 && size <= 2 &&
                element.kind != CXType_Bool) {
                return raw();
            }
        }
        std::string ignored;
        const auto inner = map_type(pointee, Use::Pointee, ignored);
        if (!inner) {
            return raw();
        }
        if (read_only) {
            return in ? ComParam{"&" + *inner, "&raw *#"}
                      : ComParam{"(&" + *inner + ")?", "com::opt_ptr(#)"};
        }
        return {"&mut " + *inner, "&raw mut *#"};
    }

    // One wrapper `pub fn X.Method(self: &X, ..): R` over a vtable slot (D-C71, D-C72). H9.3e
    // (D-C352..D-C357): `self` is a sealed struct only a live COM object yields, so the wrapper
    // is safe iff every parameter is proved (com_param: values, references SAL / MIDL annotate,
    // Bstr, Com results; an interface borrow only under `[[addref]]`, D-C363) and the overlay
    // has no `[[unsafe]]` entry; else `pub unsafe fn`:
    // - HRESULT + trailing `REFIID, void**` -> `<U: com::Interface>` returning `com::Com<U>`;
    // - HRESULT + trailing `Y**` (Y a COM interface) -> `com::Com<Y>`;
    // - HRESULT + overlay `status` -> the success code as `com::HResult`;
    // - HRESULT + trailing `BSTR*` (not SAL `_Inout_`) -> the callee-allocated `bstr::Bstr`,
    //   caller-owned (H9.3);
    // - other HRESULT -> `fails com::HResult` without a value;
    // - a `BSTR` parameter -> `&bstr::Bstr` (caller-owned borrow, passed with `as_raw()`);
    // - an aggregate result (member form, or the SDK's explicit `R* (X*, R* RetVal)`) -> `R`;
    // - anything else -> the slot's own result.
    std::optional<std::string> com_wrapper(const std::string& iface, const ComSlot& slot,
                                           std::string& reason) {
        const CXType function = slot.function;
        const int count = clang_.clang_getNumArgTypes(function);
        const CXType result = clang_.clang_getResultType(function);
        const CXType canonical_result = clang_.clang_getCanonicalType(result);
        const bool hresult = text(clang_, clang_.clang_getTypeSpelling(result)) == "HRESULT";
        const std::string method = iface + "." + slot.name;
        enum class Shape {
            Plain,
            Void,
            Status,
            Require,
            Generic,
            Typed,
            Text,
            Member,
            RetVal
        } shape;
        // The `Y` of a trailing `Y**` out-parameter (a bound COM interface), else empty.
        const std::string out_iface =
            hresult && count >= 2
                ? com_out_interface(clang_.clang_getArgType(function, unsigned(count - 1)))
                : std::string();
        std::string record; // Member / RetVal result type
        int last = count;   // parameters 1..last-1 are the wrapper's own
        if (canonical_result.kind == CXType_Record) {
            shape = Shape::Member;
            const auto mapped = map_type(result, Use::Pointee, reason);
            if (!mapped) {
                return std::nullopt;
            }
            record = *mapped;
        } else if (count == 2 && slot.params.size() == 2 && slot.params[1] == "RetVal" &&
                   canonical_result.kind == CXType_Pointer) {
            shape = Shape::RetVal;
            const auto mapped = map_type(clang_.clang_getPointeeType(result), Use::Pointee, reason);
            if (!mapped) {
                return std::nullopt;
            }
            record = *mapped;
            last = 1;
        } else if (hresult && status_method(iface, slot.name)) {
            shape = Shape::Status;
        } else if (hresult && count >= 3 &&
                   guid_pointer(clang_.clang_getArgType(function, unsigned(count - 2))) &&
                   void_out(clang_.clang_getArgType(function, unsigned(count - 1))) &&
                   !slot_sized(slot, count - 1)) {
            shape = Shape::Generic;
            last = count - 2;
        } else if (hresult && count >= 2 && !slot_sized(slot, count - 1) && !out_iface.empty()) {
            shape = Shape::Typed;
            last = count - 1;
        } else if (hresult && count >= 2 && !slot_sized(slot, count - 1) &&
                   !slot_sal(slot, count - 1, "_Inout_") &&
                   !slot_sal(slot, count - 1, "_Inout_opt_") &&
                   !slot_sal(slot, count - 1, "deref_inout") &&
                   bstr_out(clang_.clang_getArgType(function, unsigned(count - 1)))) {
            // `[in, out] BSTR*` (SAL `_Inout_`) passes a caller string in: never a pure out.
            shape = Shape::Text;
            last = count - 1;
        } else if (hresult) {
            shape = Shape::Require;
        } else {
            shape = canonical_result.kind == CXType_Void ? Shape::Void : Shape::Plain;
        }
        std::string params = "self: &" + iface;
        std::string args = "com_this";
        std::set<std::string> taken{"self"};
        bool uses_bstr = false; // set com_bstr_ only once the wrapper is emitted
        // H9.3e (D-C354): safe when every parameter is proved; the overlay may veto (D-C355).
        bool proved = !(overlay_ && overlay_->unsafe_methods.contains(method));
        // D-C358: a trailing result form (`Com<U>`, `Com<Y>`, `Bstr`) hands the callee one
        // out slot; only an explicit single-element out annotation proves that is all it writes.
        if (shape == Shape::Generic || shape == Shape::Typed || shape == Shape::Text) {
            proved = proved && slot_single_out(slot, count - 1);
        }
        // D-C359: a count-like integer anywhere in the slot (the trailing out slot included).
        bool counted = false;
        for (int i = 1; i < count; ++i) {
            const std::string name = size_t(i) < slot.params.size() ? slot.params[size_t(i)] : "";
            counted = counted || (integer_type(clang_.clang_getArgType(function, unsigned(i))) &&
                                  count_name(name));
        }
        for (int i = 1; i < last; ++i) {
            const CXType arg = clang_.clang_getArgType(function, unsigned(i));
            const bool text_in = bstr_type(arg);
            std::string key = method;
            key += '.';
            key += size_t(i) < slot.params.size() ? slot.params[size_t(i)] : std::string();
            const bool single = overlay_ && overlay_->single_params.contains(key);
            const ComParam form = text_in ? ComParam{"&bstr::Bstr", "#.as_raw()"}
                                          : com_param(slot, i, arg, reason, counted, single);
            if (form.type.empty()) {
                return std::nullopt;
            }
            const std::optional<std::string> mapped = form.type;
            // Asked even when already unproved: the entry is then used, not reported stale.
            const bool vouched = !form.borrow || addref_vouched(iface, slot.name);
            proved = proved && (text_in || !form.pass.empty()) && vouched;
            uses_bstr = uses_bstr || text_in;
            std::string name = size_t(i) < slot.params.size() ? slot.params[size_t(i)] : "";
            name = ascii_c_identifier(name) && !name.starts_with("com_") ? crux_name(name) : "";
            if (name.empty() || !taken.insert(name).second) {
                name = "a" + std::to_string(i);
                if (!taken.insert(name).second) {
                    reason = "parameter names collide";
                    return std::nullopt;
                }
            }
            params += ", " + name + ": " + *mapped;
            std::string pass = form.pass.empty() ? "#" : form.pass;
            pass.replace(pass.find('#'), 1, name);
            args += ", " + pass;
        }
        const std::string call = "((*self.lpVtbl)." + crux_name(slot.name) + ")(";
        std::string signature =
            (proved ? "pub fn " : "pub unsafe fn ") + iface + "." + crux_name(slot.name);
        std::string body = "        let com_this = com::this_ptr(self);\n";
        std::string after;
        switch (shape) {
        case Shape::Plain: {
            const auto mapped = map_type(result, Use::Value, reason);
            if (!mapped) {
                return std::nullopt;
            }
            signature += "(" + params + "): " + *mapped;
            body += "        return " + call + args + ");\n";
            break;
        }
        case Shape::Void:
            signature += "(" + params + ")";
            body += "        " + call + args + ");\n";
            break;
        case Shape::Status:
            signature += "(" + params + "): com::HResult fails com::HResult";
            body += "        return com::status(" + call + args + ") as i32);\n";
            break;
        case Shape::Require:
            signature += "(" + params + ") fails com::HResult";
            body += "        try com::require(" + call + args + ") as i32);\n";
            after = "    return ok();\n";
            break;
        case Shape::Generic:
            signature += "<U: com::Interface>(" + params + "): com::Com<U> fails com::HResult";
            body += "        let com_iid = U.iid();\n        var com_out: void*? = null;\n"
                    "        let com_hr = " +
                    call + args + ", &raw com_iid, com::void_slot(&mut com_out));\n" +
                    "        return com::Com<U>.adopt_out(com_hr as i32, com_out);\n";
            break;
        case Shape::Typed:
            signature += "(" + params + "): com::Com<" + out_iface + "> fails com::HResult";
            body += "        var com_out: " + out_iface +
                    "*? = null;\n        let com_hr = " + call + args +
                    ", com::out_slot(&mut com_out));\n        return com::Com<" + out_iface +
                    ">.adopt_ptr(com_hr as i32, com_out);\n";
            break;
        case Shape::Text:
            // Adopted before the HRESULT check: a failing callee should leave null, and if it
            // does not, the string is still freed.
            uses_bstr = true;
            signature += "(" + params + "): bstr::Bstr fails com::HResult";
            body += "        var com_out: u16*? = null;\n        let com_hr = " + call + args +
                    ", bstr::out_slot(&mut com_out));\n"
                    "        let com_text = bstr::Bstr.from_raw(com_out);\n"
                    "        try com::require(com_hr as i32);\n"
                    "        return ok(move com_text);\n";
            break;
        case Shape::Member:
        case Shape::RetVal:
            com_memory_ = true;
            signature += "(" + params + "): " + record;
            body = "        let com_this = com::this_ptr(self);\n"
                   "        var com_ret = memory::Uninit<" +
                   record + ">.new();\n" + "        discard " + call +
                   "com_this, com_ret.as_mut_ptr()" + args.substr(std::string("com_this").size()) +
                   ");\n" + "        return com_ret.assume_init();\n";
            break;
        }
        com_bstr_ = com_bstr_ || uses_bstr;
        const char* safety =
            proved ? " {\n    // SAFETY: generated (bind-c --com): `self` is a sealed interface "
                     "struct, so the interface\n    // of a live object (only com::Com.get() "
                     "yields one); every argument is a value or a\n    // reference the SAL "
                     "contract reads / writes during the call; the call is its vtable slot.\n"
                   : " {\n    // SAFETY: generated (bind-c --com): `self` is the interface of a "
                     "live object (sealed);\n    // the caller of this `unsafe fn` keeps every "
                     "pointer argument valid for the method's\n    // contract; the call is its "
                     "vtable slot.\n";
        return signature + safety + "    unsafe {\n" + body + "    }\n" + after + "}\n";
    }

    const LibClang& clang_;
    bool windows_;
    bool long64_; // C `long` is 64 bits (LP64: every non-Windows 64-bit target)
    std::map<std::string, std::string> typedef_texts_;     // Crux typedef name -> its mapped type
    std::map<std::string, std::string> typedef_canonical_; // -> its canonical C type spelling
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
    // Offsets of the sized-buffer annotations sal_kind does not read (sal_sized_name).
    std::map<std::string, std::set<unsigned>> sal_sized_;
    // H9.3e: MIDL `__RPC__in` .. expansions (--com) by offset -> the SAL name (rpc_sal).
    std::map<std::string, std::map<unsigned, std::string>> rpc_sal_;
    // H9.3e (D-C358): offsets of single-element out-slot annotations (single_out_name, --com).
    std::map<std::string, std::set<unsigned>> out_slot_;
    // H9.3e (D-C360): overlay `[[address]]` names a type walk reached (the rest are reported).
    std::set<std::string> address_seen_;
    // H9.3e (D-C363): overlay `[[addref]]` keys a borrowed interface argument asked for.
    std::set<std::string> addref_used_;
    std::map<std::string, unsigned> sal_floor_; // per file: end of the last function bound
    const Overlay* overlay_ = nullptr;
    std::vector<std::string> conflicts_;
    // H9.3b (D-C71): `--com` mode. Interface `X { lpVtbl: XVtbl* }` + `XVtbl` slots -> a
    // non-null vtable with `this: X*`, member-form aggregate returns, `X impl com::Interface`
    // with the DEFINE_GUID IID, typed wrapper methods on `X`.
    bool com_ = false;
    // H9.3d --com-implement: interface -> the bases QueryInterface also answers (D-C399)
    std::map<std::string, std::vector<std::string>> com_implement_;
    std::string strip_prefix_;
    // CI.3 (D-CI3-1): `--dylib-table` name (empty = off) and its fields in declaration order.
    std::string dylib_table_;
    std::vector<std::string> table_fields_;
    bool com_memory_ = false; // a wrapper uses memory::Uninit (member-form return)
    bool com_guid_ = false;   // the output names com::Guid (needs `import std::os::windows::com`)
    bool com_bstr_ = false;   // a wrapper uses bstr::Bstr (needs `import std::os::windows::bstr`)
    bool com_slot_ = false;   // mapping a COM slot / wrapper: unbound record pointee -> void
    std::string com_this_;    // while mapping a vtable: its interface's Crux name
    std::map<std::string, std::vector<ComSlot>> com_vtbls_; // vtable Crux name -> slots
    std::set<std::string> com_partial_;       // vtables with an untyped (unbound) slot
    std::vector<std::string> com_interfaces_; // in binding order
    std::set<std::string> com_with_iid_;      // interfaces given `impl Interface`
    std::map<std::string, std::array<unsigned long long, 11>> guids_; // interface -> IID parts
    std::set<std::string> bad_guids_;                                 // conflicting definitions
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
           "                   [--confine DIR].. [--overlay FILE.toml] [--com]\n"
           "                   [--com-implement INTERFACE[:BASE,..]]..\n"
           "                   [--strip-prefix PREFIX] [--dylib-table NAME]\n"
           "  Every file the header opens must lie under the header's directory, an --include\n"
           "  directory, a --system-include directory or the sysroot (no default system include\n"
           "  paths). Declarations under the sysroot or a --system-include are not bound.\n"
           "  --clang-builtins adds libclang's lib/clang/<version>/include as a system root.\n"
           "  --timeout bounds the libclang work (default 600 s); past it bind-c exits 1 and\n"
           "  writes nothing.\n"
           "  --confine: the header and every --include / --system-include must resolve (links\n"
           "  followed, at bind-c time) under one of these directories.\n"
           "  --overlay: pointer contracts (SAL / vk.xml / hand) and COM config; a contract the\n"
           "  header's SAL contradicts is E0803 (native-interop.md Binding overlays).\n"
           "  --com (windows targets): CINTERFACE `X` / `XVtbl` pairs bind as "
           "std::os::windows::com\n"
           "  interfaces (DEFINE_GUID IID, member-form record returns, wrapper methods on X).\n"
           "  --com-implement X[:Base,..] (repeatable): also `XImpl` + `X.implement(value)`, a\n"
           "  Crux object COM callers reach through X's vtable (opt-in: each one costs compile\n"
           "  time); QueryInterface also answers each listed base (a vtable prefix of X).\n"
           "  --strip-prefix PREFIX: strip a vendored-C symbol prefix from bound function\n"
           "  names while emitting `@link::name` to keep linking against the prefixed symbols.\n"
           "  --dylib-table NAME: also emit `pub reflect c struct NAME`, one extern fn-pointer\n"
           "  field per bound function, for std::dylib `load_table` / `resolve_table`.\n";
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

// rf1-c nit: the libclang identity in the cache key = BLAKE3 of its bytes (streamed), so an
// upgrade to a same-size build is a miss; still no load. Unreadable -> "?" (the load then fails).
std::string hash_libclang(const fs::path& library) {
    std::ifstream file(library, std::ios::binary);
    if (!file) {
        return "?";
    }
    Hasher hasher;
    std::vector<char> chunk(size_t{1} << 20);
    while (file) {
        file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hasher.update(chunk.data(), static_cast<size_t>(file.gcount()));
    }
    return file.bad() ? std::string("?") : hasher.hex_digest();
}

// Review fix (perf): the digest streams the whole library (84 MB for libclang.dll), and a
// no-op `crux build` over a c-import pays it on every run. Memoized per library path by
// (size, mtime) in a one-line file beside the per-user cache secret: "<size> <mtime> <digest>".
// A hint only (any read problem, mismatch or unwritable directory -> hash again); the stat is
// taken before the read so a change during the hash can only cause a later miss.
std::string stat_stamp(const fs::path& library) {
    std::error_code error;
    const auto size = fs::file_size(library, error);
    if (error) {
        return {};
    }
    const auto time = fs::last_write_time(library, error);
    if (error) {
        return {};
    }
    return std::to_string(size) + " " + std::to_string(time.time_since_epoch().count());
}

fs::path libclang_memo_file(const fs::path& library) {
    try {
        return cache_secret_path().parent_path() /
               ("libclang-" + hash_hex(library.generic_string()).substr(0, 16));
    } catch (const std::exception&) {
        return {}; // no locatable cache directory: no memo
    }
}

std::string libclang_digest() {
    static std::string memo_path; // per process: the key is computed twice on a miss
    static std::string memo_digest;
    const fs::path library = libclang_path();
    if (library.string() == memo_path) {
        return memo_digest;
    }
    const std::string stamp = stat_stamp(library);
    const fs::path file = stamp.empty() ? fs::path() : libclang_memo_file(library);
    std::string digest;
    if (!file.empty()) {
        std::ifstream memo(file, std::ios::binary);
        std::string line;
        // "<size> <mtime> <64 hex>": bounded read, never trusted beyond a matching stamp.
        if (memo && std::getline(memo, line) && line.size() == stamp.size() + 1 + 64 &&
            line.compare(0, stamp.size() + 1, stamp + " ") == 0 &&
            hex_digest(std::string_view(line).substr(stamp.size() + 1))) {
            digest = line.substr(stamp.size() + 1);
        }
    }
    if (digest.empty()) {
        digest = hash_libclang(library);
        if (!file.empty() && digest.size() == 64) {
            std::error_code error;
            fs::create_directories(file.parent_path(), error);
            const fs::path temporary = file.string() + ".tmp";
            {
                std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
                out << stamp << " " << digest << "\n";
            }
            fs::rename(temporary, file, error);
            if (error) {
                fs::remove(temporary, error);
            }
        }
    }
    memo_path = library.string();
    memo_digest = digest;
    return digest;
}

// R6a.9c cache key: generator version, target, module, header name, root count, defines,
// libclang content digest (a toolchain change is a miss without loading it) and every opened
// header's root index, relative path and digest. Length-prefixed fields, so no two option lists
// hash alike. RF1.k (Rhift F-019, D-C372): content only, no absolute root path or libclang path /
// mtime (libclang by content digest), so the same headers bound from another (temp) directory or
// machine give the same key.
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
    field(std::to_string(options.defines.size()));
    for (const std::string& define : options.defines) {
        field(define);
    }
    field(options.overlay_digest);
    if (options.com) {
        field("com"); // absent otherwise: non-COM cache keys stay as before
        if (!options.com_implement.empty()) {
            field("com-implement");
            field(std::to_string(options.com_implement.size()));
            for (const std::string& name : options.com_implement) {
                field(name);
            }
        }
    }
    if (!options.strip_prefix.empty()) {
        field("strip-prefix");
        field(options.strip_prefix);
    }
    if (!options.dylib_table.empty()) {
        field("dylib-table"); // absent otherwise: existing cache keys stay as before
        field(options.dylib_table);
    }
    field(libclang_digest());
    field(std::to_string(inputs.size()));
    for (const ManifestInput& input : inputs) {
        field(std::to_string(input.root));
        field(input.path);
        field(input.digest);
    }
    return hasher.hex_digest();
}

// CI.1 (D-CI1-2): the options alone (no libclang, no header bytes), so a vendored table can be
// checked against its current `[c-import]` config without libclang. Paths are spelled relative
// to the first --confine directory holding them (the package root under `build`, then each
// env root), so the digest is the same on every checkout; a path outside all of them counts by
// its filename (header) or as `outside` (roots). Header bytes outside the package are not
// part of any check (SDK / system headers differ per machine).
// Written to the manifest as `options`; generator version excluded (a vendored output is frozen
// across crux upgrades on purpose).
std::string options_digest(const Options& options) {
    Hasher hasher;
    const auto field = [&](std::string_view value) {
        hasher.update(std::to_string(value.size()));
        hasher.update(":");
        hasher.update(value);
    };
    // A path under a later --confine root (an env-rooted `${NAME}/sub` entry: the canonical
    // ${NAME} value, D793) is spelled `confine<i>/sub`: the same on every machine, and a `sub`
    // edit in the toml changes the digest.
    const auto spell = [&](const fs::path& path, bool header) {
        const fs::path normal = path.lexically_normal();
        for (size_t i = 0; i < options.confine.size(); ++i) {
            const fs::path relative =
                normal.lexically_relative(options.confine[i].lexically_normal());
            if (!relative.empty() && *relative.begin() != "..") {
                return i == 0 ? relative.generic_string()
                              : "confine" + std::to_string(i) + "/" + relative.generic_string();
            }
        }
        return header ? "outside/" + path.filename().generic_string() : std::string("outside");
    };
    field("crux-bind-c-options");
    field(options.target);
    field(options.module);
    field(spell(options.header, true));
    field(std::to_string(options.includes.size()));
    for (const fs::path& include : options.includes) {
        field(spell(include, false));
    }
    field(std::to_string(options.system_includes.size()));
    for (const fs::path& include : options.system_includes) {
        field(spell(include, false));
    }
    field(options.sysroot ? "sysroot" : "no-sysroot");
    field(options.clang_builtins ? "clang-builtins" : "no-clang-builtins");
    field(std::to_string(options.defines.size()));
    for (const std::string& define : options.defines) {
        field(define);
    }
    field(options.overlay_digest);
    field(options.com ? "com" : "no-com");
    field(std::to_string(options.com_implement.size()));
    for (const std::string& name : options.com_implement) {
        field(name);
    }
    field(options.strip_prefix);
    if (!options.dylib_table.empty()) {
        field("dylib-table"); // absent otherwise: vendored digests stay as before
        field(options.dylib_table);
    }
    return hasher.hex_digest();
}

// Whether `old` (an untrusted manifest) still describes `out`: every input re-read from the
// current roots (confined to its root), the key recomputed, the output bytes unchanged.
bool up_to_date(const Manifest& old, const Options& options, const std::vector<fs::path>& roots,
                const fs::path& out) {
    if (old.generator != generator_version || old.target != options.target ||
        old.module != options.module || old.options != options_digest(options)) {
        return false; // an older manifest without `options` regenerates once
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
    if (options.com && std::string_view(target->os) != "windows") {
        // COM is Windows-only (H9.3b): the Linux leg binds the same headers without --com.
        throw Failure("--com binds Windows COM interfaces: use a windows target profile");
    }
    if (!options.com_implement.empty() && !options.com) {
        throw Failure("--com-implement needs --com");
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

    std::map<std::string, std::vector<std::string>> implement;
    for (const std::string& spec : options.com_implement) {
        const size_t colon = spec.find(':');
        std::vector<std::string>& bases = implement[spec.substr(0, colon)];
        for (size_t at = colon; at != std::string::npos && at < spec.size();) {
            const size_t comma = std::min(spec.find(',', at + 1), spec.size());
            bases.push_back(spec.substr(at + 1, comma - at - 1));
            at = comma;
        }
    }
    Generator generator(*clang, *target, bound, overlay, options.com, std::move(implement),
                        options.strip_prefix, options.dylib_table);
    if (options.com) {
        for (const auto& [root, relative] : inclusions.inside) {
            const BoundedRead bytes = read_bounded(roots[root] / relative, header_max_bytes);
            if (bytes.status == BoundedRead::Ok) {
                generator.scan_midl_text(bytes.text);
            }
        }
    }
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
             << "options = " << toml_quote(options_digest(options)) << "\n"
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

std::optional<std::string> options_digest(const std::vector<std::string>& arguments,
                                          std::string& error) {
    std::vector<char*> argv;
    std::vector<std::string> copy = arguments;
    argv.reserve(copy.size());
    for (std::string& argument : copy) {
        argv.push_back(argument.data());
    }
    try {
        Options options = parse_options(static_cast<int>(argv.size()), argv.data());
        if (options.overlay) {
            const BoundedRead bytes = read_bounded(*options.overlay, overlay_max_bytes);
            if (bytes.status != BoundedRead::Ok) {
                throw Failure("--overlay is unreadable or too large");
            }
            options.overlay_digest = text_digest(bytes.text);
        }
        return options_digest(options);
    } catch (const Failure& failure) {
        error = failure.what();
        return std::nullopt;
    }
}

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
