#include "bind_c/bind_c.hpp"

#include "bind_c/libclang.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "target.hpp"

#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
    fs::path out;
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
        } else if (arg == "--out") {
            options.out = take();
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

// One generator run over a parsed translation unit.
class Generator {
  public:
    Generator(const LibClang& clang, const TargetDescription& target, std::vector<fs::path> bound)
        : clang_(clang), windows_(std::string_view(target.os) == "windows"),
          bound_(std::move(bound)) {}

    void collect(CXTranslationUnit unit) {
        clang_.clang_visitChildren(
            clang_.clang_getTranslationUnitCursor(unit),
            [](CXCursor cursor, CXCursor, CXClientData data) {
                static_cast<Generator*>(data)->top_level(cursor);
                return CXChildVisit_Continue;
            },
            this);
    }

    std::string render(const std::string& module, const std::string& header_name) {
        std::ostringstream out;
        // No generator version in the text: a version bump must not churn checked-in output
        // (the 9c manifest carries it).
        out << "// Generated by crux bind-c";
        if (ascii_c_identifier_path(header_name)) {
            out << " from " << header_name;
        }
        out << ". Do not edit.\nmodule " << module << ";\n";
        for (const std::string& item : items_) {
            out << "\n" << item;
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
        line += ascii_c_identifier(name) ? name : std::string("<non-ASCII name>");
        line += ": ";
        line += reason;
        skipped_.push_back(std::move(line));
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
            if (clang_.clang_isCursorDefinition(cursor)) {
                skip("union", name, "unions are bound by R6a.9b");
            }
            break;
        case CXCursor_EnumDecl:
            if (clang_.clang_isCursorDefinition(cursor)) {
                skip("enum", name, "enums are bound by R6a.9b");
            }
            break;
        case CXCursor_VarDecl:
            skip("variable", name, "C globals are bound by R6a.9b");
            break;
        default:
            break;
        }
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

    enum class Use { Value, Field };

    // Crux spelling of `type`, or nullopt with `reason` set. A pointer in a function signature
    // is nullable (`T*?`, D-C251): C may pass or return NULL and a Crux `T*` is never null.
    std::optional<std::string> map_type(CXType type, Use use, std::string& reason) {
        if (type.kind == CXType_Elaborated) {
            type = clang_.clang_Type_getNamedType(type);
        }
        if (const char* name = scalar(type.kind)) {
            return std::string(name);
        }
        switch (type.kind) {
        case CXType_Typedef: {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(type);
            const std::string name = spelling(declaration);
            // A pointer typedef used in a signature is nullable too (D-C251): `HANDLE?`.
            bool nullable = false;
            if (use == Use::Value) {
                const CXType canonical = clang_.clang_getCanonicalType(type);
                if (canonical.kind == CXType_Pointer) {
                    const int pointee =
                        clang_.clang_getCanonicalType(clang_.clang_getPointeeType(canonical)).kind;
                    nullable = pointee != CXType_FunctionProto && pointee != CXType_FunctionNoProto;
                }
            }
            if (const char* known = well_known(name)) {
                return std::string(known) + (nullable ? "?" : "");
            }
            if (const auto it = typedefs_.find(location(declaration)); it != typedefs_.end()) {
                if (it->second.empty()) {
                    reason = "uses typedef " + name + ", which is not bound";
                    return std::nullopt;
                }
                return it->second + (nullable ? "?" : "");
            }
            return map_type(clang_.clang_getCanonicalType(type), use, reason);
        }
        case CXType_Record: {
            const CXCursor definition =
                clang_.clang_getCursorDefinition(clang_.clang_getTypeDeclaration(type));
            if (definition.kind == CXCursor_StructDecl &&
                !clang_.clang_Cursor_isAnonymous(definition)) {
                // A struct used before its own top-level visit (pointer field, typedef first).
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
                reason = "function pointers are bound by R6a.9b";
                return std::nullopt;
            }
            std::string inner;
            if (canonical.kind == CXType_Void) {
                inner = "void";
            } else {
                const auto mapped = map_type(pointee, Use::Field, reason);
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
            if (use == Use::Field) {
                return pointer;
            }
            return pointer.starts_with("const ") ? "(" + pointer + ")?" : pointer + "?";
        }
        case CXType_ConstantArray: {
            if (use != Use::Field) {
                reason = "array by value outside a struct field";
                return std::nullopt;
            }
            const auto element =
                map_type(clang_.clang_getArrayElementType(type), Use::Field, reason);
            if (!element) {
                return std::nullopt;
            }
            return *element + "[" + std::to_string(clang_.clang_getArraySize(type)) + "]";
        }
        case CXType_Enum:
            reason = "enums are bound by R6a.9b";
            return std::nullopt;
        default:
            reason = "C type " + clang_type(type) + " has no Crux binding yet";
            return std::nullopt;
        }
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
        const CXType type = clang_.clang_getCursorType(cursor);
        if (type.kind != CXType_FunctionProto) {
            skip("function", name, "declared without a prototype");
            return;
        }
        if (clang_.clang_isFunctionTypeVariadic(type)) {
            skip("function", name, "variadic functions wait for H9.1a (D987)");
            return;
        }
        const int convention = clang_.clang_getFunctionTypeCallingConv(type);
        if (convention != CXCallingConv_C &&
            convention != (windows_ ? CXCallingConv_Win64 : CXCallingConv_X86_64SysV)) {
            skip("function", name, "calling convention is not the target's C convention");
            return;
        }
        std::string reason;
        std::ostringstream params;
        std::set<std::string> param_names;
        const int count = clang_.clang_getNumArgTypes(type);
        for (int i = 0; i < count; ++i) {
            const auto mapped = map_type(clang_.clang_getArgType(type, static_cast<unsigned>(i)),
                                         Use::Value, reason);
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
    }

    // `c struct` for a struct definition; `crux` is its Crux name (the typedef name for an
    // anonymous `typedef struct { .. } T;`).
    void record(CXCursor cursor, const std::string& c_name, const std::string& crux_source) {
        const Location where = location(cursor);
        if (records_.contains(where)) {
            return;
        }
        if (!ascii_c_identifier(crux_source)) {
            records_[where] = "";
            skip("struct", crux_source, "name is not an ASCII C identifier");
            return;
        }
        const std::string crux = crux_name(crux_source);
        // Registered first so a self-referential field (`struct Node* next`) resolves.
        records_[where] = crux;
        struct Fields {
            Generator* self;
            std::ostringstream body;
            std::string reason;
            std::set<std::string> names;
            bool ok = true;
        } fields{this, {}, {}, {}};
        clang_.clang_visitChildren(
            cursor,
            [](CXCursor child, CXCursor, CXClientData data) {
                auto& state = *static_cast<Fields*>(data);
                if (child.kind != CXCursor_FieldDecl) {
                    return CXChildVisit_Continue;
                }
                Generator& g = *state.self;
                if (g.clang_.clang_Cursor_isBitField(child)) {
                    state.reason = "bit-fields are bound by R6a.9b";
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                const std::string field = g.spelling(child);
                if (!ascii_c_identifier(field)) {
                    state.reason = "a field name is not an ASCII C identifier";
                    state.ok = false;
                    return CXChildVisit_Break;
                }
                const auto mapped =
                    g.map_type(g.clang_.clang_getCursorType(child), Use::Field, state.reason);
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
                state.body << "    pub " << name << ": " << *mapped << ";\n";
                return CXChildVisit_Continue;
            },
            &fields);
        if (fields.ok && fields.body.str().empty()) {
            fields.reason = "a struct without fields has no C layout";
            fields.ok = false;
        }
        if (!fields.ok) {
            records_[where] = "";
            skip("struct", c_name.empty() ? crux_source : c_name, fields.reason);
            return;
        }
        if (!claim(crux, "struct", crux_source)) {
            records_[where] = "";
            return;
        }
        items_.push_back("pub c struct " + crux + " {\n" + fields.body.str() + "}\n");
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
        CXType underlying = clang_.clang_getTypedefDeclUnderlyingType(cursor);
        if (underlying.kind == CXType_Elaborated) {
            underlying = clang_.clang_Type_getNamedType(underlying);
        }
        if (underlying.kind == CXType_Record) {
            const CXCursor declaration = clang_.clang_getTypeDeclaration(underlying);
            if (declaration.kind == CXCursor_StructDecl &&
                clang_.clang_Cursor_isAnonymous(declaration)) {
                // `typedef struct { .. } T;` -> `c struct T`.
                record(declaration, "", name);
                typedefs_[where] = records_[location(declaration)];
                return;
            }
            const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
            if (definition.kind == CXCursor_StructDecl && spelling(definition) == name) {
                // `typedef struct T T;`: same name, the struct item stands for both.
                record(definition, name, name);
                if (const std::string& crux = records_[location(definition)]; !crux.empty()) {
                    typedefs_[where] = crux;
                    return;
                }
            }
        }
        if (!ascii_c_identifier(name)) {
            typedefs_[where] = "";
            skip("typedef", name, "name is not an ASCII C identifier");
            return;
        }
        std::string reason;
        const auto mapped = map_type(underlying, Use::Field, reason);
        if (!mapped) {
            typedefs_[where] = "";
            skip("typedef", name, reason);
            return;
        }
        const std::string crux = crux_name(name);
        if (!claim(crux, "typedef", name)) {
            typedefs_[where] = "";
            return;
        }
        typedefs_[where] = crux;
        items_.push_back("pub type " + crux + " = " + *mapped + ";\n");
    }

    const LibClang& clang_;
    bool windows_;
    std::vector<fs::path> bound_;
    std::vector<std::string> items_;
    std::vector<std::string> skipped_;
    std::vector<std::string> collisions_;
    std::map<std::string, std::string> names_;
    std::map<Location, std::string> records_;
    std::map<Location, std::string> typedefs_;
    std::set<std::string> seen_functions_;
};

void usage(std::ostream& out) {
    out << "usage: crux bind-c --header FILE.h --module PATH --target PROFILE --out FILE.cx\n"
           "                   [--include DIR].. [--define NAME[=VALUE]].. [--sysroot DIR]\n"
           "  Every file the header opens must lie under the header's directory, an --include\n"
           "  directory or the sysroot (no default system include paths).\n";
}

int generate(const Options& options) {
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
    for (const std::string& define : options.defines) {
        arguments.push_back("-D" + define);
    }
    const fs::path out = fs::absolute(options.out, error);
    if (error || canonical_or_empty(out) == header || fs::is_directory(out, error)) {
        throw Failure("--out must name a new or existing file other than the header");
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
    CXIndex index = clang->clang_createIndex(0, 0);
    CXTranslationUnit unit = nullptr;
    const int code = clang->clang_parseTranslationUnit2(
        index, header_text.c_str(), argv.data(), static_cast<int>(argv.size()), nullptr, 0,
        CXTranslationUnit_SkipFunctionBodies, &unit);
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
    } inclusions{clang, &roots, {}};
    clang->clang_getInclusions(
        unit,
        [](CXFile file, CXSourceLocation*, unsigned, CXClientData data) {
            auto& state = *static_cast<Inclusions*>(data);
            const std::string name = text(*state.clang, state.clang->clang_getFileName(file));
            const fs::path path = canonical_or_empty(name);
            for (const fs::path& root : *state.roots) {
                if (!path.empty() && under(path, root)) {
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

    Generator generator(*clang, *target, bound);
    generator.collect(unit);
    if (!generator.collisions().empty()) {
        for (const std::string& line : generator.collisions()) {
            std::cerr << line << "\n";
        }
        throw Failure("Crux name collisions; nothing written");
    }
    const std::string output = generator.render(options.module, options.header.filename().string());
    std::ofstream file(out, std::ios::binary | std::ios::trunc);
    file << output;
    file.close();
    if (!file) {
        throw Failure("cannot write " + out.string());
    }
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
        return generate(options);
    } catch (const Failure& failure) {
        std::cerr << "error: bind-c: " << failure.what() << "\n";
        return 1;
    }
}
} // namespace crux::bind_c
