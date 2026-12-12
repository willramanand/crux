#include "project.hpp"

#include "git_source.hpp"
#include "noop.hpp"
#include "toml_include.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <limits>
#include <tuple>

namespace crux::project {
namespace {
[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}
// H5.5 security review: a manifest / lock key echoed in a diagnostic is untrusted text (a quoted
// TOML key may hold control bytes, terminal escapes or megabytes). Shown only when it is at most
// 64 bytes of printable ASCII; otherwise a fixed placeholder.
std::string shown_key(std::string_view key) {
    constexpr size_t max_shown = 64;
    const bool printable =
        std::all_of(key.begin(), key.end(), [](char c) { return c >= 0x20 && c < 0x7f; });
    if (key.empty() || key.size() > max_shown || !printable) {
        return "(key not shown: empty, over 64 bytes or not printable ASCII)";
    }
    return std::string(key);
}
void require_dependency_alias(const std::string& alias) {
    if (!valid_alias(alias)) {
        if (alias == "std") {
            fail("PKG0004", "dependency alias 'std' is reserved for the standard library");
        }
        fail("PKG0004",
             "dependency alias must be an explicit source identifier: " + shown_key(alias));
    }
}
// CI.2: a `library-dirs` entry (untrusted): `/`-separated segments of `[A-Za-z0-9_.+-]`, none
// empty, `.` / `..` or starting with `-`, at most max_library_dir_bytes in all. So never
// absolute, a drive (`C:`), UNC / `\` form, an alternate data stream or an escape by `..`.
bool valid_library_dir(std::string_view text) {
    if (text.empty() || text.size() > max_library_dir_bytes) {
        return false;
    }
    size_t start = 0;
    while (start <= text.size()) {
        const auto slash = text.find('/', start);
        const auto segment = text.substr(
            start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (segment.empty() || segment == "." || segment == ".." || segment.front() == '-' ||
            !std::all_of(segment.begin(), segment.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '_' || c == '.' || c == '+' || c == '-';
            })) {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}
// RF2.c PK.1: whether resolve may fetch a git dependency missing from the cache (set per resolve).
GitFetch git_fetch = GitFetch::unprepared;
// H5.3a slice 2: crux.lock format 2 adds per-package `features`. VG G3a (PK.2): format 3 adds
// `[[c_source]]` pins & license metadata.
constexpr int64_t lock_format_version = 3;
void check_lock_format(const toml::table& data, const fs::path& lock_file) {
    if (data["format_version"].value_or(int64_t{0}) != lock_format_version) {
        const std::string name = lock_file.filename().string();
        fail("PKG0007", name + " is not format 3 (earlier locks are no longer read); delete " +
                            name + " and run " + std::string(invoked_brand_cli()) + " fetch");
    }
}
// Whether any entry occupies `path`. Unlike fs::exists this does not follow symlinks, so a
// dangling one counts. A status that cannot be read (say, a directory without search
// permission) is an error, never an answer: either answer would let a source walk skip a
// package boundary.
bool occupied(const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (status.type() == fs::file_type::not_found) {
        return false;
    }
    if (error) {
        fail("PKG0003", "cannot inspect " + path.string() + "; check its permissions");
    }
    return true;
}
std::optional<fs::path> manifest_in(const fs::path& directory) {
    std::error_code err_clynx, err_crux;
    fs::path clynx = directory / "clynx.toml";
    fs::path crux = directory / "crux.toml";
    const bool has_clynx = fs::is_regular_file(clynx, err_clynx);
    const bool has_crux = fs::is_regular_file(crux, err_crux);
    if (has_clynx && has_crux) {
        fail("PKG0001", "found both clynx.toml and crux.toml in " + directory.string() +
                            "; remove crux.toml or finish migrating");
    }
    if (has_clynx) {
        return clynx;
    }
    if (has_crux) {
        return crux;
    }
    return std::nullopt;
}
// A directory holding a manifest entry, a dangling symlink included, is its own package.
bool has_manifest(const fs::path& directory) {
    return occupied(directory / "clynx.toml") || occupied(directory / "crux.toml");
}
fs::path required_manifest_in(const fs::path& directory) {
    if (auto found = manifest_in(directory)) {
        return *found;
    }
    return directory / "clynx.toml";
}
std::string text(const toml::table& table) {
    std::ostringstream out;
    out << table;
    return out.str() + '\n';
}
toml::table document(const fs::path& path) {
    if (!fs::is_regular_file(path)) {
        fail("PKG0002",
             "missing input: " + path.string() + "; prepare declared dependencies with crux fetch");
    }
    // The limit is enforced on the bytes read, not the stat size, which can understate a
    // growing file or a /proc-style file that reports 0.
    auto input = read_bounded(path, metadata_size_limit());
    if (input.status == BoundedRead::TooLarge) {
        fail("PKG0001",
             "manifest/lock input exceeds " + metadata_size_limit_text() + ": " + path.string());
    }
    if (input.status != BoundedRead::Ok) {
        fail("PKG0002", "cannot read input: " + path.string());
    }
    try {
        return toml::parse(input.text, path.string());
    } catch (const toml::parse_error& error) {
        fail("PKG0001",
             "invalid TOML in " + path.string() + ": " + std::string(error.description()));
    }
}
std::string required(const toml::table& table, const std::string& key) {
    auto value = table[key].value<std::string>();
    if (!value || value->empty()) {
        fail("PKG0001", "required nonempty string: " + key);
    }
    return *value;
}
std::string portable(const fs::path& path, const fs::path& root) {
    auto relative = path.lexically_relative(root);
    return relative.empty() ? path.generic_string() : relative.generic_string();
}
fs::path normalize_logical(const fs::path& p) {
    auto norm = fs::absolute(p).lexically_normal();
    while (norm.has_relative_path()) {
        const auto last = norm.filename();
        if (!last.empty() && last != ".") {
            break;
        }
        const auto parent = norm.parent_path();
        if (parent == norm || parent.empty()) {
            break;
        }
        norm = parent;
    }
    return norm;
}
fs::path contained(const fs::path& root, const std::string& relative) {
    if (fs::path(relative).is_absolute()) {
        fail("PKG0001", "package source paths must be relative: " + relative);
    }
    // A name the OS cannot inspect (a segment over NAME_MAX, say) is refused, never thrown.
    std::error_code error;
    auto path = fs::weakly_canonical(root / relative, error);
    if (error) {
        fail("PKG0001", "package source path cannot be resolved: " + relative);
    }
    auto at = path.begin();
    for (const auto& part : root) {
        if (at == path.end() || *at++ != part) {
            fail("PKG0001", "package source escapes its declared root: " + relative);
        }
    }
    return path;
}
// R6a.9e (D985): `[c-import.<name>]` is untrusted input. Names and module segments are ASCII
// identifiers that are not Crux reserved words; `std` / `crux` roots are reserved; paths are
// relative, without `..`, and their canonical form (symlinks resolved) stays inside the package
// root; counts and bytes are bounded. Values are never echoed (the table name is, once valid).
// ASCII lower case: cache paths compare case-insensitively on Windows / macOS file systems.
std::string c_import_folded(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
}
bool c_import_identifier(std::string_view text) {
    if (text.empty() || text.size() > 255 || reserved_word(text) ||
        !((text[0] >= 'a' && text[0] <= 'z') || (text[0] >= 'A' && text[0] <= 'Z') ||
          text[0] == '_')) {
        return false;
    }
    if (!std::all_of(text.begin(), text.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_';
        })) {
        return false;
    }
    // Segments become cache file names: a Windows device name (`nul.cx`, `com1.cx`) would
    // write to the device, not a file.
    static const std::set<std::string> devices = {
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    return !devices.contains(c_import_folded(text));
}
std::vector<std::string> c_import_segments(std::string_view path) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (true) {
        const size_t end = path.find("::", start);
        segments.emplace_back(
            path.substr(start, end == std::string_view::npos ? end : end - start));
        if (end == std::string_view::npos) {
            return segments;
        }
        start = end + 2;
    }
}
fs::path resolve_relative_manifest_path(const fs::path& root, const std::string& relative,
                                        const std::string& where, bool require_exists,
                                        bool directory, const std::string& abs_hint = {}) {
    const fs::path given(relative);
    const bool has_root =
        given.is_absolute() || given.has_root_name() || given.has_root_directory();
    if (!relative.empty() && has_root && !abs_hint.empty()) {
        fail("PKG0001", abs_hint);
    }
    const bool parent =
        std::any_of(given.begin(), given.end(), [](const fs::path& part) { return part == ".."; });
    if (relative.empty() || has_root || parent) {
        fail("PKG0001", where + " paths must be relative to the package root, without '..'");
    }
    std::error_code error;
    const auto path = fs::weakly_canonical(root / given, error);
    const auto inside = path.lexically_relative(root);
    if (error || inside.empty() || *inside.begin() == ".." || inside.is_absolute()) {
        fail("PKG0001", where + " path resolves outside the package root");
    }
    if (require_exists &&
        (directory ? !fs::is_directory(path, error) : !fs::is_regular_file(path, error))) {
        fail("PKG0002", where + (directory ? " include is not a directory inside the package"
                                           : " header is not a file inside the package"));
    }
    return path;
}
fs::path c_import_path(const fs::path& root, const std::string& relative, const std::string& where,
                       bool directory) {
    return resolve_relative_manifest_path(root, relative, where, true, directory);
}
// Slice 3 (D793): an include root `${NAME}` or `${NAME}/rel/dir` outside the package. Trust
// rule: the root manifest (D-C288) may name only directories the user's environment points at
// (an SDK variable such as VULKAN_SDK), never a literal absolute path; NAME is a C identifier,
// its value an absolute path, `rel` has no `..` / root, and the canonical result (links
// resolved) stays under the canonical value. Values are never echoed.
fs::path resolve_env_manifest_path(const std::string& text, const std::string& where,
                                   fs::path& base_out, bool require_exists) {
    const auto close = text.find('}');
    const auto name = close == std::string::npos ? std::string{} : text.substr(2, close - 2);
    const bool identifier = !name.empty() && name.size() <= 64 &&
                            !(name[0] >= '0' && name[0] <= '9') &&
                            std::all_of(name.begin(), name.end(), [](char c) {
                                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                       (c >= '0' && c <= '9') || c == '_';
                            });
    const auto rest = close == std::string::npos ? std::string{} : text.substr(close + 1);
    if (!identifier || (!rest.empty() && rest[0] != '/')) {
        fail("PKG0001", where + " environment roots are ${NAME} or ${NAME}/relative/dir with an "
                                "ASCII C identifier NAME");
    }
    const fs::path relative(rest.empty() ? std::string{} : rest.substr(1));
    if (relative.has_root_name() || relative.has_root_directory() ||
        std::any_of(relative.begin(), relative.end(),
                    [](const fs::path& part) { return part == ".."; })) {
        fail("PKG0001", where + " ${" + name + "} sub-path must be relative, without '..'");
    }
    const auto value = crux::environment_value(name.c_str());
    if (!value || value->empty()) {
        fail("PKG0002", where + " environment variable " + name + " is not set");
    }
    std::error_code error;
    const fs::path base_given(*value);
    if (!base_given.is_absolute()) {
        fail("PKG0001", where + " environment variable " + name + " must hold an absolute path");
    }
    const auto base = fs::weakly_canonical(base_given, error);
    const auto path =
        error ? fs::path{}
              : (relative.empty() ? base : fs::weakly_canonical(base / relative, error));
    // An empty relative result = no lexical path (another drive / UNC root): outside too.
    const auto inside = path.lexically_relative(base);
    if (error || path.empty() || inside.empty() || *inside.begin() == ".." ||
        inside.is_absolute()) {
        fail("PKG0001", where + " ${" + name + "} sub-path resolves outside " + name);
    }
    if (require_exists && !fs::is_directory(path, error)) {
        fail("PKG0002", where + " ${" + name + "} include is not a directory");
    }
    base_out = base;
    return path;
}
fs::path c_import_env_root(const std::string& text, const std::string& where, fs::path& base_out) {
    return resolve_env_manifest_path(text, where, base_out, true);
}
fs::path resolve_build_path(const fs::path& root, const std::string& raw, const std::string& where,
                            std::vector<fs::path>& env_bases) {
    if (!raw.starts_with("${")) {
        return resolve_relative_manifest_path(
            root, raw, where, false, true,
            where + " in crux.toml must be a relative path or ${ENV_VAR}/...; use --build-dir / "
                    "--copy-to or CRUX_BUILD_DIR for absolute paths");
    }
    fs::path base;
    auto path = resolve_env_manifest_path(raw, where, base, false);
    if (std::find(env_bases.begin(), env_bases.end(), base) == env_bases.end()) {
        env_bases.push_back(std::move(base));
    }
    return path;
}
void parse_build_table(const toml::table& data, const fs::path& canonical_root, Package& package) {
    if (!data.contains("build")) {
        return;
    }
    const auto* build = data["build"].as_table();
    if (!build) {
        fail("PKG0001", "[build] must be a table");
    }
    for (const auto& [field, value] : *build) {
        if (field.str() != "dir" && field.str() != "copy_to") {
            fail("PKG0001", "[build] supports only the dir and copy_to keys");
        }
        const std::string where = "[build] " + std::string(field.str());
        const auto* text = value.as_string();
        if (!text || text->get().empty() || text->get().size() > 4096) {
            fail("PKG0001", where + " must be a non-empty string (at most 4096 bytes)");
        }
        const std::string& raw = text->get();
        auto resolved = resolve_build_path(canonical_root, raw, where, package.build_env_bases);
        if (field.str() == "dir") {
            package.build_dir = raw;
            package.build_dir_path = std::move(resolved);
        } else {
            package.copy_to = raw;
            package.copy_to_path = std::move(resolved);
        }
    }
}
// `env_bases` collects the canonical `${NAME}` value of each env-rooted entry: bind-c confines
// the generation to it (not to the entry, which it would canonicalize to the same place).
fs::path c_import_root(const fs::path& root, const std::string& text, const std::string& where,
                       std::vector<fs::path>& env_bases) {
    if (!text.starts_with("${")) {
        return c_import_path(root, text, where, true);
    }
    fs::path base;
    auto path = c_import_env_root(text, where, base);
    if (std::find(env_bases.begin(), env_bases.end(), base) == env_bases.end()) {
        env_bases.push_back(std::move(base));
    }
    return path;
}
std::map<std::string, CImport> c_imports(const toml::node& node, const fs::path& root) {
    const auto* tables = node.as_table();
    if (!tables) {
        fail("PKG0001", "[c-import] must be a table of [c-import.<name>] tables");
    }
    if (tables->size() > max_c_imports) {
        fail("PKG0001", "[c-import] holds at most " + std::to_string(max_c_imports) + " tables");
    }
    size_t total = 0;
    const auto text_of = [&](const toml::node& value, const std::string& where) {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty()) {
            fail("PKG0001", where + " must be a non-empty string");
        }
        total += entry->get().size();
        if (total > max_c_import_total_bytes) {
            fail("PKG0001", "[c-import] strings exceed " +
                                std::to_string(max_c_import_total_bytes) + " bytes together");
        }
        return entry->get();
    };
    const auto list_of = [&](const toml::node& value, const std::string& where, size_t limit) {
        const auto* list = value.as_array();
        if (!list) {
            fail("PKG0001", where + " must be an array of strings");
        }
        if (list->size() > limit) {
            fail("PKG0001", where + " holds at most " + std::to_string(limit) + " entries");
        }
        return list;
    };
    std::map<std::string, CImport> result;
    std::set<std::string> modules;
    for (const auto& [key, value] : *tables) {
        const std::string name(key.str());
        if (!c_import_identifier(name)) {
            fail("PKG0001", "[c-import.*] names are ASCII identifiers that are not Crux "
                            "reserved words or device names");
        }
        const std::string where = "[c-import." + name + "]";
        const auto* table = value.as_table();
        if (!table) {
            fail("PKG0001", where + " must be a table");
        }
        CImport import;
        import.name = name;
        import.module = "c::" + name;
        bool has_header = false;
        for (const auto& [field, entry] : *table) {
            if (field.str() == "header") {
                import.header =
                    c_import_path(root, text_of(entry, where + " header"), where, false);
                has_header = true;
            } else if (field.str() == "include") {
                const auto* list = list_of(entry, where + " include", max_c_import_includes);
                for (const auto& item : *list) {
                    import.includes.push_back(c_import_root(root, text_of(item, where + " include"),
                                                            where, import.env_bases));
                }
            } else if (field.str() == "system_include") {
                const auto* list = list_of(entry, where + " system_include", max_c_import_includes);
                for (const auto& item : *list) {
                    import.system_includes.push_back(c_import_root(
                        root, text_of(item, where + " system_include"), where, import.env_bases));
                }
            } else if (field.str() == "clang_builtins") {
                const auto* flag = entry.as_boolean();
                if (!flag) {
                    fail("PKG0001", where + " clang_builtins must be true or false");
                }
                import.clang_builtins = flag->get();
            } else if (field.str() == "define") {
                const auto* list = list_of(entry, where + " define", max_c_import_defines);
                for (const auto& item : *list) {
                    const auto define = text_of(item, where + " define");
                    const auto equals = define.find('=');
                    const auto printable = std::all_of(define.begin(), define.end(),
                                                       [](char c) { return c >= ' ' && c <= '~'; });
                    const std::string_view macro = std::string_view(define).substr(0, equals);
                    if (define.size() > max_c_import_define_bytes || !printable || macro.empty() ||
                        (macro[0] >= '0' && macro[0] <= '9') ||
                        !std::all_of(macro.begin(), macro.end(), [](char c) {
                            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                   (c >= '0' && c <= '9') || c == '_';
                        })) {
                        fail("PKG0001", where +
                                            " define entries are NAME or NAME=VALUE: an "
                                            "ASCII C identifier, printable ASCII, at most " +
                                            std::to_string(max_c_import_define_bytes) + " bytes");
                    }
                    import.defines.push_back(define);
                }
            } else if (field.str() == "module") {
                import.module = text_of(entry, where + " module");
                const auto segments = c_import_segments(import.module);
                if (segments.size() < 2 ||
                    !std::all_of(segments.begin(), segments.end(), c_import_identifier)) {
                    fail("PKG0001", where + " module must be at least two identifiers joined "
                                            "by :: (like vk::raw)");
                }
                if (segments.front() == "std" || segments.front() == "crux" ||
                    segments.front() == "clynx") {
                    fail("PKG0001", where + " module must not start with the reserved root " +
                                        segments.front());
                }
            } else if (field.str() == "dylib_table") {
                // CI.3 (D-CI3-1): bind-c `--dylib-table` (it rejects Crux reserved names).
                import.dylib_table = text_of(entry, where + " dylib_table");
                if (import.dylib_table.size() > 255 || !c_import_identifier(import.dylib_table)) {
                    fail("PKG0001", where + " dylib_table must be an ASCII identifier of at "
                                            "most 255 bytes");
                }
            } else {
                fail("PKG0001", where + " supports only the header, include, system_include, "
                                        "clang_builtins, define, module and dylib_table keys");
            }
        }
        if (!has_header) {
            fail("PKG0001", where + " requires a header");
        }
        // Case-folded: `c::Demo` and `c::demo` would share one cache file on Windows.
        if (!modules.insert(c_import_folded(import.module)).second) {
            fail("PKG0001", where + " module is already used by another [c-import.*] table "
                                    "(module paths compare ignoring ASCII case)");
        }
        result.emplace(name, std::move(import));
    }
    return result;
}
std::map<std::string, CSource> c_sources_from_toml(const toml::node& node) {
    const auto* tables = node.as_table();
    if (!tables) {
        fail("PKG0001", "[c-source] must be a table of [c-source.<name>] tables");
    }
    if (tables->size() > max_c_sources) {
        fail("PKG0001", "[c-source] holds at most " + std::to_string(max_c_sources) + " tables");
    }
    size_t total = 0;
    const auto text_of = [&](const toml::node& value, const std::string& where) {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty()) {
            fail("PKG0001", where + " must be a non-empty string");
        }
        const auto& s = entry->get();
        if (s.find('\0') != std::string::npos || s.find('\n') != std::string::npos ||
            s.find('\r') != std::string::npos) {
            fail("PKG0001", where + " must not contain control characters");
        }
        total += s.size();
        if (total > max_c_source_total_bytes) {
            fail("PKG0001", "[c-source] strings exceed " +
                                std::to_string(max_c_source_total_bytes) + " bytes together");
        }
        return s;
    };
    const auto rel_path = [&](const std::string& raw, const std::string& where) {
        if (raw.front() == '-') {
            fail("PKG0001", where + " path must not start with '-'");
        }
        const fs::path p(raw);
        if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
            fail("PKG0001", where + " must be a relative path");
        }
        for (const auto& seg : p) {
            if (seg == "..") {
                fail("PKG0001", where + " must not contain '..'");
            }
        }
        return p;
    };
    std::map<std::string, CSource> result;
    for (const auto& [key, value] : *tables) {
        const std::string name(key.str());
        if (name.size() > 64 || !c_import_identifier(name)) {
            fail("PKG0001", "[c-source.*] names must be ASCII identifiers (<= 64 bytes)");
        }
        const std::string where = "[c-source." + name + "]";
        const auto* table = value.as_table();
        if (!table) {
            fail("PKG0001", where + " must be a table");
        }
        CSource cs;
        cs.name = name;
        for (const auto& [field, entry] : *table) {
            const auto k = field.str();
            if (k == "lang") {
                cs.lang = text_of(entry, where + " lang");
                if (cs.lang != "c" && cs.lang != "c++") {
                    fail("PKG0001", where + " lang must be \"c\" or \"c++\"");
                }
            } else if (k == "std") {
                cs.std_ver = text_of(entry, where + " std");
            } else if (k == "git") {
                cs.git = text_of(entry, where + " git");
                if (!valid_git_url(cs.git)) {
                    fail("PKG0001",
                         where + " git must be a valid https://, ssh://, or file:// URL");
                }
            } else if (k == "rev") {
                cs.rev = text_of(entry, where + " rev");
                if (!valid_git_rev(cs.rev)) {
                    fail("PKG0001", where + " rev must be a full 40- or 64-digit commit hash");
                }
            } else if (k == "path") {
                cs.path = rel_path(text_of(entry, where + " path"), where + " path");
            } else if (k == "subdir") {
                cs.subdir = rel_path(text_of(entry, where + " subdir"), where + " subdir");
            } else if (k == "files") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_files) {
                    fail("PKG0001", where + " files must be an array of at most " +
                                        std::to_string(max_c_source_files) + " paths");
                }
                for (const auto& item : *list) {
                    cs.files.push_back(rel_path(text_of(item, where + " files"), where + " files"));
                }
            } else if (k == "includes") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_includes) {
                    fail("PKG0001", where + " includes holds at most " +
                                        std::to_string(max_c_source_includes) + " dirs");
                }
                for (const auto& item : *list) {
                    cs.includes.push_back(
                        rel_path(text_of(item, where + " includes"), where + " includes"));
                }
            } else if (k == "headers") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_includes) {
                    fail("PKG0001", where + " headers holds at most " +
                                        std::to_string(max_c_source_includes) + " headers");
                }
                for (const auto& item : *list) {
                    cs.headers.push_back(
                        rel_path(text_of(item, where + " headers"), where + " headers"));
                }
            } else if (k == "defines") {
                const auto* defs = entry.as_table();
                if (!defs || defs->size() > max_c_source_defines) {
                    fail("PKG0001", where + " defines must be a table of at most " +
                                        std::to_string(max_c_source_defines) + " entries");
                }
                for (const auto& [dk, dv] : *defs) {
                    if (!valid_c_symbol(dk.str())) {
                        fail("PKG0001", where + " define key must be a valid C identifier");
                    }
                    const auto val = text_of(dv, where + " defines." + std::string(dk.str()));
                    const bool printable = std::all_of(val.begin(), val.end(),
                                                       [](char c) { return c >= ' ' && c <= '~'; });
                    if (val.size() > max_c_source_define_bytes || !printable) {
                        fail("PKG0001", where + " define value must be printable ASCII (<= " +
                                            std::to_string(max_c_source_define_bytes) + " bytes)");
                    }
                    cs.defines.emplace(std::string(dk.str()), val);
                }
            } else if (k == "module") {
                cs.module = text_of(entry, where + " module");
                const auto segs = c_import_segments(cs.module);
                if (segs.empty() || !std::all_of(segs.begin(), segs.end(), c_import_identifier) ||
                    segs.front() == "std" || segs.front() == "crux") {
                    fail("PKG0001", where + " module must be valid Crux identifier segments");
                }
            } else if (k == "license") {
                cs.license = text_of(entry, where + " license");
                if (cs.license.size() > 128) {
                    fail("PKG0001", where + " license exceeds 128 bytes");
                }
            } else if (k == "notice") {
                cs.notice = rel_path(text_of(entry, where + " notice"), where + " notice");
            } else if (k == "links") {
                const auto* ltbl = entry.as_table();
                if (!ltbl) {
                    fail("PKG0001",
                         where + " links must be a table by OS (windows/linux/macos/all)");
                }
                for (const auto& [os_key, os_val] : *ltbl) {
                    const auto os = os_key.str();
                    if (os != "windows" && os != "linux" && os != "macos" && os != "all") {
                        fail("PKG0001",
                             where + " links keys may only be windows, linux, macos, all");
                    }
                    const auto* list = os_val.as_array();
                    if (!list || list->size() > max_link_libraries) {
                        fail("PKG0001", where + " links." + std::string(os) +
                                            " must be an array of library names");
                    }
                    auto& libs = cs.links[std::string(os)];
                    for (const auto& lib_item : *list) {
                        const auto lib = text_of(lib_item, where + " links");
                        if (!valid_link_library(lib)) {
                            fail("PKG0001", where + " link library name is invalid");
                        }
                        libs.push_back(lib);
                    }
                }
            } else if (k == "feature") {
                cs.feature = text_of(entry, where + " feature");
                if (!crux::valid_build_name(cs.feature)) {
                    fail("PKG0001", where + " feature must be a valid feature identifier");
                }
            } else if (k == "symbol_prefix") {
                cs.symbol_prefix = text_of(entry, where + " symbol_prefix");
                if (cs.symbol_prefix.size() > 64 || !valid_c_symbol(cs.symbol_prefix)) {
                    fail("PKG0001", where + " symbol_prefix must be a valid C identifier (<= 64)");
                }
            } else {
                fail("PKG0001",
                     where + " supports only typed fields (raw compiler flags and unknown key '" +
                         shown_key(k) + "' are forbidden)");
            }
        }
        if (cs.git.empty() != cs.rev.empty()) {
            fail("PKG0001", where + " git and rev must be specified together");
        }
        if (!cs.git.empty() && !cs.path.empty()) {
            fail("PKG0001", where + " cannot specify both git and path");
        }
        if (cs.git.empty() && !cs.subdir.empty()) {
            fail("PKG0001", where + " subdir is only valid with git");
        }
        if (cs.files.empty()) {
            fail("PKG0001", where + " requires at least one entry in files");
        }
        if (!cs.std_ver.empty()) {
            if (cs.lang == "c" && cs.std_ver != "c99" && cs.std_ver != "c11" &&
                cs.std_ver != "c17" && cs.std_ver != "c23") {
                fail("PKG0001", where + " std for C must be one of c99, c11, c17, c23");
            }
            if (cs.lang == "c++" && cs.std_ver != "c++17" && cs.std_ver != "c++20") {
                fail("PKG0001", where + " std for C++ must be one of c++17, c++20");
            }
        }
        if (!cs.module.empty() && cs.headers.empty()) {
            fail("PKG0001", where + " module requires at least one header in headers");
        }
        result.emplace(name, std::move(cs));
    }
    return result;
}
struct GitDepSpec {
    std::string url, rev, tag, branch, version, subdir, package;
};
struct GitResolvedChoice {
    std::string rev;
    std::string subdir;
    bool has_subdir = false;
    std::string resolved_tag;
};
using GitResolverFn = std::function<std::optional<GitResolvedChoice>(
    const std::string& requirer_name, const std::string& alias, const GitDepSpec& spec)>;
fs::path locate_git_package(const fs::path& checkout, const std::string& package_name,
                            const std::string& url);

Package package_at(const fs::path& root, const fs::path& workspace,
                   const fs::path& logical_root = {}, const fs::path& workspace_logical = {},
                   const toml::table* replacement = nullptr,
                   const GitResolverFn* git_resolver = nullptr, bool resolve_dependencies = true) {
    auto data = replacement ? *replacement : document(required_manifest_in(root));
    for (const auto& [key, unused] : data) {
        (void)unused;
        if (key.str() != "package" && key.str() != "dependencies" && key.str() != "tool" &&
            key.str() != "native" && key.str() != "profile" && key.str() != "target" &&
            key.str() != "c-import" && key.str() != "c-source" && key.str() != "features" &&
            key.str() != "lib" && key.str() != "workspace" && key.str() != "build") { // D-B20
            fail("PKG0901", "unsupported manifest section: " + shown_key(key.str()) +
                                "; arbitrary hooks are not executed");
        }
    }
    Package package;
    parse_build_table(data, fs::canonical(root), package);
    // RF2.a2 (library-output.md): `[lib]`. Untrusted input: the three keys only, `kind` one of
    // two words, `name` a bounded file stem ([A-Za-z0-9_-], <= 64), `header` a contained `.h`
    // path; values are never echoed.
    if (data.contains("lib")) {
        const auto* lib = data["lib"].as_table();
        if (!lib) {
            fail("PKG0001", "[lib] must be a table");
        }
        for (const auto& [field, value] : *lib) {
            const auto* text = value.as_string();
            if (field.str() != "kind" && field.str() != "name" && field.str() != "header" &&
                field.str() != "deny-panic-from" && field.str() != "panic-allowlist") {
                fail("PKG0001",
                     "[lib] takes kind, name, header, deny-panic-from and panic-allowlist only");
            }
            if (field.str() == "deny-panic-from") {
                // F-040: untrusted input: bounded count, C identifiers only, never echoed.
                const auto* list = value.as_array();
                if (!list || list->size() > max_panic_entries) {
                    fail("PKG0001", "[lib] deny-panic-from must be an array of at most " +
                                        std::to_string(max_panic_entries) + " C symbols");
                }
                for (const auto& item : *list) {
                    const auto* symbol = item.as_string();
                    if (!symbol || !valid_c_symbol(symbol->get())) {
                        fail("PKG0001", "[lib] deny-panic-from entries are `export C fn` "
                                        "symbols (C identifiers, at most 255 characters)");
                    }
                    auto& entries = package.lib_deny_panic_from;
                    if (std::find(entries.begin(), entries.end(), symbol->get()) == entries.end()) {
                        entries.push_back(symbol->get());
                    }
                }
                continue;
            }
            if (!text) {
                fail("PKG0001", "[lib] " + std::string(field.str()) + " must be a string");
            }
            const std::string& v = text->get();
            if (field.str() == "kind") {
                if (v != "shared" && v != "static" && v != "reloadable") {
                    fail("PKG0001", "[lib] kind must be \"shared\", \"static\", or \"reloadable\"");
                }
                package.lib_kind = v;
            } else if (field.str() == "name") {
                const bool valid =
                    !v.empty() && v.size() <= 64 && std::all_of(v.begin(), v.end(), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_' || c == '-';
                    });
                if (!valid) {
                    fail("PKG0001", "[lib] name must be 1-64 letters, digits, '_' or '-'");
                }
                package.lib_name = v;
            } else if (field.str() == "panic-allowlist") {
                if (v.empty() || v.size() > 4096) {
                    fail("PKG0001", "[lib] panic-allowlist must be a relative file path");
                }
                package.lib_panic_allowlist = contained(root, v);
            } else {
                if (v.size() > 4096 || !v.ends_with(".h")) {
                    fail("PKG0001", "[lib] header must be a relative .h path");
                }
                package.lib_header = contained(root, v);
            }
        }
        if (package.lib_kind.empty()) {
            fail("PKG0001", "[lib] needs kind = \"shared\", \"static\", or \"reloadable\"");
        }
    }
    // R6a.8 (D988): `[target.<alias>] libraries = ["user32"]`. Untrusted input: known target
    // names only, the keys below, bare library names (valid_link_library: never a linker flag or a
    // path), at most max_link_libraries per target, no repeats. Values are never echoed.
    if (data.contains("target")) {
        const auto* targets = data["target"].as_table();
        if (!targets) {
            fail("PKG0001", "[target] must be a table of [target.<name>] tables");
        }
        std::string known;
        for (const auto& description : target_descriptions()) {
            known += (known.empty() ? "" : ", ") + std::string(description.name);
        }
        for (const auto& [name, node] : *targets) {
            if (!find_target(name.str())) {
                fail("PKG0001", "unknown target in [target.*]; targets are " + known);
            }
            const std::string where = "[target." + std::string(name.str()) + "]";
            const auto* table = node.as_table();
            if (!table) {
                fail("PKG0001", where + " must be a table");
            }
            for (const auto& [field, value] : *table) {
                if (field.str() == "cpu") {
                    // H5.2: a known CPU of that target; values are never echoed.
                    const auto* cpu = value.as_string();
                    const auto error =
                        cpu ? target_config_error(*find_target(name.str()), cpu->get(), {})
                            : std::string("must be a string");
                    if (!error.empty()) {
                        auto message = where;
                        message.append(" cpu: ").append(error);
                        fail("PKG0001", message);
                    }
                    package.cpus[std::string(name.str())] = cpu->get();
                    continue;
                }
                if (field.str() == "features") {
                    // H5.2: `+name` / `-name` changes of known features, bounded.
                    const auto* list = value.as_array();
                    if (!list || list->size() > max_target_feature_changes) {
                        fail("PKG0001", where + " features must be an array of at most " +
                                            std::to_string(max_target_feature_changes) +
                                            " `+name` / `-name` strings");
                    }
                    std::vector<std::string> changes;
                    for (const auto& entry : *list) {
                        const auto* change = entry.as_string();
                        if (!change) {
                            fail("PKG0001", where + " features holds `+name` / `-name` strings");
                        }
                        changes.push_back(change->get());
                    }
                    if (const auto error =
                            target_config_error(*find_target(name.str()), {}, changes);
                        !error.empty()) {
                        auto message = where;
                        message.append(" features: ").append(error);
                        fail("PKG0001", message);
                    }
                    package.target_features[std::string(name.str())] = std::move(changes);
                    continue;
                }
                if (field.str() == "library-dirs") {
                    // CI.2: package-relative directories, syntax only here (`check` passes
                    // before the library is built); resolve_link_inputs confines them.
                    const auto* list = value.as_array();
                    if (!list || list->size() > max_library_dirs) {
                        fail("PKG0001", where + " library-dirs must be an array of at most " +
                                            std::to_string(max_library_dirs) +
                                            " package-relative directories");
                    }
                    if (list->empty()) {
                        continue;
                    }
                    auto& dirs = package.library_dirs[std::string(name.str())];
                    for (size_t i = 0; i < list->size(); ++i) {
                        const auto* entry = (*list)[i].as_string();
                        const std::string at = where + " library-dirs[" + std::to_string(i) + "]";
                        if (!entry || !valid_library_dir(entry->get())) {
                            fail("PKG0001",
                                 at +
                                     " must be a package-relative directory: '/'-separated "
                                     "segments of ASCII letters, digits, '_', '.', '+' or '-', "
                                     "no '.' or '..' segment, not starting with '-', 1 to " +
                                     std::to_string(max_library_dir_bytes) + " bytes");
                        }
                        if (std::find(dirs.begin(), dirs.end(), entry->get()) != dirs.end()) {
                            fail("PKG0001", at + " repeats an earlier directory");
                        }
                        dirs.push_back(entry->get());
                    }
                    continue;
                }
                if (field.str() != "libraries") {
                    fail("PKG0001", where + " supports only the libraries, library-dirs, cpu and "
                                            "features keys");
                }
                const auto* list = value.as_array();
                if (!list) {
                    fail("PKG0001", where + " libraries must be an array of library names");
                }
                if (list->size() > max_link_libraries) {
                    fail("PKG0001", where + " libraries holds at most " +
                                        std::to_string(max_link_libraries) + " names");
                }
                if (list->empty()) {
                    continue; // HX1.7 (L313): names nothing -> no entry, lock digest unchanged
                }
                auto& names = package.libraries[std::string(name.str())];
                for (size_t i = 0; i < list->size(); ++i) {
                    const auto* entry = (*list)[i].as_string();
                    const std::string at = where + " libraries[" + std::to_string(i) + "]";
                    if (!entry || !valid_link_library(entry->get())) {
                        fail("PKG0001", at +
                                            " must be a bare library name: ASCII letters, "
                                            "digits, '_', '.', '+' or '-', 1 to " +
                                            std::to_string(max_link_library_name) +
                                            " bytes, not starting with '-' or '.'");
                    }
                    if (std::find(names.begin(), names.end(), entry->get()) != names.end()) {
                        fail("PKG0001", at + " repeats an earlier library");
                    }
                    names.push_back(entry->get());
                }
            }
        }
    }
    if (data.contains("c-import")) {
        // D-C288: only the root package builds c-imports (attach_c_imports / generate_c_imports
        // act on the entry); a dependency that declared one would fail later as an unresolved
        // import, so it is a config error here.
        if (fs::canonical(root) != fs::canonical(workspace)) {
            fail("PKG0001", "[c-import] is allowed only in the root package (slice 1); "
                            "dependency at " +
                                root.string() + " declares it");
        }
        package.c_imports = c_imports(*data["c-import"].node(), fs::canonical(root));
    }
    if (data.contains("c-source")) {
        package.c_sources = c_sources_from_toml(*data["c-source"].node());
    }
    const auto* declaration = data["package"].as_table();
    if (!declaration) {
        fail("PKG0001", "manifest requires [package]");
    }
    if (declaration->contains("build") || declaration->contains("hooks")) {
        fail("PKG0901", "ordinary packages cannot execute arbitrary build hooks");
    }
    package.root = fs::canonical(root);
    package.logical_root =
        logical_root.empty() ? normalize_logical(package.root) : normalize_logical(logical_root);
    const fs::path ws_logical = workspace_logical.empty() ? normalize_logical(workspace)
                                                          : normalize_logical(workspace_logical);
    package.name = required(*declaration, "name");
    package.version = required(*declaration, "version");
    if (!std::all_of(package.name.begin(), package.name.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        })) {
        fail("PKG0001", "package names use ASCII letters, digits, '_' or '-'; import aliases are "
                        "explicit dependency keys");
    }
    // H1.3a: `[profile.dev|release] debug = "none|lines|full"`. Untrusted input: only the two
    // profile names and the one key are accepted, the value is one of three fixed spellings (the
    // value itself is never echoed: the diagnostic names the profile only).
    if (data.contains("profile")) {
        const auto* profiles = data["profile"].as_table();
        if (!profiles) {
            fail("PKG0001", "[profile] must be a table of [profile.dev] / [profile.release]");
        }
        if (profiles->size() > crux::max_build_features) {
            fail("PKG0001", "[profile] declares more than " +
                                std::to_string(crux::max_build_features) + " profiles");
        }
        for (const auto& [name, node] : *profiles) {
            const bool dev = name.str() == "dev";
            if (!dev && name.str() != "release") {
                // H5.3a (D-H5.7): a custom profile names only what it inherits. The name and
                // value are never echoed.
                const auto* custom = node.as_table();
                const auto* inherits =
                    custom && custom->size() == 1 ? (*custom)["inherits"].as_string() : nullptr;
                if (!crux::valid_build_name(name.str()) || !inherits ||
                    (inherits->get() != "dev" && inherits->get() != "release")) {
                    fail("PKG0001", "a custom [profile.<name>] (name: lowercase ASCII letters, "
                                    "digits, '_' or '-', at most 64 bytes) takes exactly "
                                    "inherits = \"dev\" or \"release\"");
                }
                package.profile_inherits[std::string(name.str())] = inherits->get();
                continue;
            }
            const auto* profile = node.as_table();
            if (!profile) {
                fail("PKG0001", "[profile." + std::string(name.str()) + "] must be a table");
            }
            for (const auto& [field, value] : *profile) {
                if (field.str() == "sanitize") {
                    // H1.5 slice 5c (D515): a cruxc set name or `none`; value never echoed.
                    const auto* text = value.as_string();
                    const auto set = text ? sanitizer_set(text->get()) : std::nullopt;
                    if (!text || (!set && text->get() != "none")) {
                        fail("PKG0001", "[profile." + std::string(name.str()) +
                                            "] sanitize must be " + sanitizer_choices(true, true));
                    }
                    (dev ? package.sanitize_dev : package.sanitize_release) =
                        set ? *set : std::string("none");
                    continue;
                }
                if (field.str() == "opt-level") {
                    // P2 a6 (D-P2.35): the code generator's level; value never echoed.
                    const auto* number = value.as_integer();
                    if (!number || number->get() < 0 || number->get() > 3) {
                        fail("PKG0001", "[profile." + std::string(name.str()) +
                                            "] opt-level must be 0, 1, 2 or 3");
                    }
                    (dev ? package.opt_level_dev : package.opt_level_release) =
                        static_cast<int>(number->get());
                    continue;
                }
                if (field.str() == "lto") {
                    // R10.3: `"off"` or `"thin"`; value never echoed.
                    const auto* text = value.as_string();
                    if (!text || (text->get() != "off" && text->get() != "thin")) {
                        fail("PKG0001", "[profile." + std::string(name.str()) +
                                            "] lto must be \"off\" or \"thin\"");
                    }
                    (dev ? package.lto_dev : package.lto_release) = text->get();
                    continue;
                }
                if (field.str() != "debug") {
                    fail("PKG0001", "[profile." + std::string(name.str()) +
                                        "] supports only the debug, lto, opt-level and sanitize "
                                        "keys");
                }
                const auto* level = value.as_string();
                if (!level ||
                    (level->get() != "none" && level->get() != "lines" && level->get() != "full")) {
                    fail("PKG0001", "[profile." + std::string(name.str()) +
                                        "] debug must be \"none\", \"lines\" or \"full\"");
                }
                (dev ? package.debug_dev : package.debug_release) = level->get();
            }
        }
    }
    // H5.3a slice 1: `[features]` (spec 16 rule 4). Untrusted input: bounded counts
    // (D-H5.5), names checked by spelling, entries must name declared features; names and
    // values are never echoed.
    if (data.contains("features")) {
        const auto* table = data["features"].as_table();
        if (!table) {
            fail("PKG0001", "[features] must be a table of name = [features]");
        }
        if (table->size() > crux::max_build_features) {
            fail("PKG0001", "[features] declares more than " +
                                std::to_string(crux::max_build_features) + " features");
        }
        for (const auto& [name, node] : *table) {
            const auto* list = node.as_array();
            const bool is_default = name.str() == "default";
            if (!list || (!is_default && !crux::valid_build_name(name.str()))) {
                fail("PKG0001", "a [features] entry is name = [\"feature\", ..] with a name of "
                                "lowercase ASCII letters, digits, '_' or '-', at most 64 bytes");
            }
            if (list->size() > crux::max_build_features) {
                fail("PKG0001", "a [features] entry lists more than " +
                                    std::to_string(crux::max_build_features) + " features");
            }
            std::vector<std::string> entries;
            for (const auto& item : *list) {
                const auto* text = item.as_string();
                // H5.3a slice 2: `feature` of this package or `dep/feature` of a dependency
                // (one level; the dependency key and its feature are checked below / at
                // resolution).
                const auto slash = text ? text->get().find('/') : std::string::npos;
                if (!text || (slash == std::string::npos
                                  ? !crux::valid_build_name(text->get())
                                  : !valid_alias(text->get().substr(0, slash)) ||
                                        !crux::valid_build_name(text->get().substr(slash + 1)))) {
                    fail("PKG0001", "[features] entries are \"feature\" or \"dependency/feature\" "
                                    "(lowercase ASCII letters, digits, '_' or '-', at most 64 "
                                    "bytes)");
                }
                entries.push_back(text->get());
            }
            (is_default ? package.default_features : package.features[std::string(name.str())]) =
                std::move(entries);
        }
        auto declared = [&](const std::vector<std::string>& entries) {
            for (const auto& entry : entries) {
                if (entry.find('/') == std::string::npos && !package.features.contains(entry)) {
                    fail("PKG0001", "a [features] entry names a feature [features] does not "
                                    "declare");
                }
            }
        };
        declared(package.default_features);
        for (const auto& [unused, entries] : package.features) {
            declared(entries);
        }
    }
    package.source_root =
        contained(root, (*declaration)["source_root"].value_or(std::string{"src"}));
    std::string entry = (*declaration)["entry"].value_or(std::string{});
    if (entry.empty()) {
        entry = "src/lib.cx";
        for (const std::string stem : {"src/main", "src/lib"}) {
            if (fs::is_regular_file(root / (stem + ".cx"))) {
                entry = stem + ".cx";
                break;
            }
        }
    }
    package.entry = contained(root, entry);
    std::error_code entry_error;
    if (!fs::is_regular_file(package.entry, entry_error)) {
        fail("PKG0002", "missing package entry: " + package.entry.string());
    }
    if (package.entry.extension() != ".cx") {
        fail("PKG0003", "package entries require .cx sources");
    }
    if (data.contains("native")) {
        fail("PKG0901", "native recipes are being integrated; foreign-call/binding execution "
                        "remains unsupported");
    }
    if (!resolve_dependencies) {
        return package;
    }
    toml::table resolution{{"name", package.name},
                           {"version", package.version},
                           {"source_root", portable(package.source_root, root)},
                           {"entry", portable(package.entry, root)}};
    toml::table requirements;
    if (const auto* dependencies = data["dependencies"].as_table()) {
        for (const auto& [key, node] : *dependencies) {
            std::string alias{key.str()};
            const auto* requirement = node.as_table();
            require_dependency_alias(alias);
            if (!requirement) {
                fail("PKG0004", "dependency keys must be explicit source identifiers with a local "
                                "path table: " +
                                    shown_key(alias));
            }
            for (const auto& [field, unused] : *requirement) {
                (void)unused;
                if (field.str() != "path" && field.str() != "version" &&
                    field.str() != "features" && field.str() != "default_features" &&
                    field.str() != "git" && field.str() != "rev" && field.str() != "tag" &&
                    field.str() != "branch" && field.str() != "subdir" &&
                    field.str() != "package") {
                    fail("PKG0901", "only path and git sources are supported; unsupported field: " +
                                        shown_key(field.str()));
                }
            }
            Dependency dependency;
            toml::table locked;
            if (requirement->contains("git")) {
                // RF2.c PK.1 & G0.1: untrusted URL / ref selectors / monorepo selectors.
                if (requirement->contains("path")) {
                    fail("PKG0001",
                         "[dependencies] " + alias + " names both a path and a git source");
                }
                GitDepSpec spec;
                spec.url = required(*requirement, "git");
                if (!valid_git_url(spec.url)) {
                    fail("PKG0001", "[dependencies] " + alias +
                                        " git URL must use https://, ssh://, file://, or "
                                        "user@host:path, <= 2048 bytes of safe printable ASCII "
                                        "without spaces, '\\', brackets, or leading '-'");
                }
                if (const auto here = git_location(root);
                    here && !here->source->url.starts_with("file://") &&
                    spec.url.starts_with("file://")) {
                    fail("PKG0001", "[dependencies] " + alias +
                                        " inside a remote git package cannot depend on a file:// "
                                        "repository");
                }
                int ref_count = 0;
                if (requirement->contains("rev")) {
                    spec.rev = required(*requirement, "rev");
                    if (!valid_git_rev_spec(spec.rev)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " rev must be a 7- to 64-digit lower-case hex commit "
                                            "hash");
                    }
                    ++ref_count;
                }
                if (requirement->contains("tag")) {
                    spec.tag = required(*requirement, "tag");
                    if (!valid_git_ref(spec.tag)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " tag must be 1..256 bytes of safe printable ASCII "
                                            "without whitespace, '..', or leading '-'");
                    }
                    ++ref_count;
                }
                if (requirement->contains("branch")) {
                    spec.branch = required(*requirement, "branch");
                    if (!valid_git_ref(spec.branch)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " branch must be 1..256 bytes of safe printable ASCII "
                                            "without whitespace, '..', or leading '-'");
                    }
                    ++ref_count;
                }
                if (requirement->contains("version")) {
                    spec.version = required(*requirement, "version");
                    if (!valid_semver_req(spec.version)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " version must be a valid semver requirement "
                                            "(1..256 bytes, no '..', no leading '-', no control "
                                            "bytes)");
                    }
                    ++ref_count;
                }
                if (ref_count != 1) {
                    fail("PKG0001", "[dependencies] " + alias +
                                        " git dependency requires exactly one of rev, tag, "
                                        "branch, or version");
                }
                if (requirement->contains("subdir") && requirement->contains("package")) {
                    fail("PKG0001", "[dependencies] " + alias +
                                        " git dependency cannot specify both subdir and package");
                }
                if (requirement->contains("subdir")) {
                    spec.subdir = required(*requirement, "subdir");
                    if (!valid_git_subdir(spec.subdir)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " subdir must be a safe package-relative path (1..256 "
                                            "bytes, no '..', whitespace, '\\', ':', or leading "
                                            "'-')");
                    }
                }
                if (requirement->contains("package")) {
                    spec.package = required(*requirement, "package");
                    if (!valid_git_package_name(spec.package)) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " package must be a valid package name (1..256 bytes "
                                            "of [A-Za-z0-9_-], no '..' or leading '-')");
                    }
                }
                GitResolvedChoice chosen;
                if (git_resolver) {
                    auto resolved = (*git_resolver)(package.name, alias, spec);
                    if (!resolved) {
                        return package; // caller signalled stale lock
                    }
                    chosen = std::move(*resolved);
                } else {
                    if (!spec.rev.empty()) {
                        chosen.rev = git_resolve_short_rev(spec.url, spec.rev, git_fetch);
                    } else if (!spec.tag.empty()) {
                        chosen.rev = git_resolve_tag(spec.url, spec.tag, git_fetch);
                        chosen.resolved_tag = spec.tag;
                    } else if (!spec.branch.empty()) {
                        chosen.rev = git_resolve_branch(spec.url, spec.branch, git_fetch);
                    } else {
                        const auto tags = git_list_tags(spec.url, git_fetch);
                        const auto picked =
                            select_semver_tag(tags, {spec.version}, spec.package, spec.subdir);
                        if (!picked) {
                            fail("PKG0002", "no tag in " + spec.url +
                                                " matches version requirement '" + spec.version +
                                                "'");
                        }
                        chosen.rev = picked->rev;
                        chosen.resolved_tag = picked->tag;
                    }
                }
                const fs::path checkout = git_checkout(spec.url, chosen.rev, git_fetch);
                fs::path selected;
                std::string actual_subdir;
                if (chosen.has_subdir) {
                    selected =
                        chosen.subdir.empty() ? checkout : contained(checkout, chosen.subdir);
                    actual_subdir = chosen.subdir;
                } else if (!spec.subdir.empty()) {
                    selected = contained(checkout, spec.subdir);
                    std::error_code dir_err;
                    if (!fs::is_directory(selected, dir_err)) {
                        fail("PKG0002", "git dependency subdir '" + spec.subdir +
                                            "' does not exist in " + spec.url);
                    }
                    actual_subdir = spec.subdir;
                } else if (!spec.package.empty()) {
                    selected = locate_git_package(checkout, spec.package, spec.url);
                    actual_subdir =
                        selected == checkout ? std::string{} : portable(selected, checkout);
                } else {
                    selected = checkout;
                }
                dependency = Dependency{selected,    selected,      spec.version,       spec.url,
                                        chosen.rev,  actual_subdir, spec.rev,           spec.tag,
                                        spec.branch, spec.package,  chosen.resolved_tag};
                dependency.is_git_source = true;
                if (!spec.rev.empty() && valid_git_rev(spec.rev) && spec.subdir.empty() &&
                    spec.package.empty()) {
                    locked = toml::table{{"git", spec.url}, {"rev", spec.rev}, {"version", ""}};
                } else {
                    locked = toml::table{{"git", spec.url}};
                    if (!spec.rev.empty()) {
                        locked.insert("rev", spec.rev);
                    }
                    if (!spec.tag.empty()) {
                        locked.insert("tag", spec.tag);
                    }
                    if (!spec.branch.empty()) {
                        locked.insert("branch", spec.branch);
                    }
                    if (!spec.version.empty()) {
                        locked.insert("version", spec.version);
                    }
                    if (!spec.subdir.empty()) {
                        locked.insert("subdir", spec.subdir);
                    }
                    if (!spec.package.empty()) {
                        locked.insert("package", spec.package);
                    }
                }
            } else {
                for (const char* git_only : {"rev", "tag", "branch", "subdir", "package"}) {
                    if (requirement->contains(git_only)) {
                        fail("PKG0001", std::string("[dependencies] ") + alias + " " + git_only +
                                            " needs a git source");
                    }
                }
                auto version = (*requirement)["version"].value_or(std::string{});
                auto path = required(*requirement, "path");
                fs::path selected;
                fs::path logical_selected;
                const auto here = git_location(root);
                if (here) {
                    // A fetched package's path dependencies stay inside its checkout, at any
                    // depth: a package nested in the checkout (checkout/sub) is held to the
                    // checkout root, not to its own directory (which would break sibling
                    // packages) and not to nothing (which would let it climb out).
                    if (fs::path(path).is_absolute()) {
                        fail("PKG0001", "package source paths must be relative: " + path);
                    }
                    selected =
                        contained(here->checkout, (fs::path(here->subdir) / path).generic_string());
                    logical_selected = selected;
                }
                std::error_code selected_error;
                if (selected.empty()) {
                    const fs::path given(path);
                    if (given.is_absolute() || given.has_root_name() ||
                        given.has_root_directory()) {
                        selected = fs::weakly_canonical(given, selected_error);
                        logical_selected = selected;
                    } else {
                        logical_selected = normalize_logical(package.logical_root / given);
                        selected = fs::weakly_canonical(logical_selected, selected_error);
                        if (logical_selected.lexically_relative(package.logical_root).empty()) {
                            logical_selected = selected;
                        }
                    }
                }
                if (selected_error || !fs::is_directory(selected, selected_error)) {
                    fail("PKG0002", "local dependency is unavailable: " +
                                        (selected_error ? path : selected.string()));
                }
                dependency = Dependency{selected, logical_selected, version};
                // A target inside a fetched checkout is identified by the checkout, never by
                // where the cache happens to sit on this machine.
                if (const auto target = git_location(selected)) {
                    dependency.git = target->source->url;
                    dependency.rev = target->source->rev;
                    dependency.subdir = target->subdir;
                }
                const std::string locked_dep_path =
                    here ? portable(selected, root)
                         : portable(logical_selected, package.logical_root);
                locked = toml::table{{"path", locked_dep_path}, {"version", version}};
            }
            // H5.3a slice 2: `features = [..]` / `default_features = false` request features of
            // the dependency (untrusted: bounded count, names by spelling, never echoed; whether
            // the dependency declares them is checked at resolution). Only a requirement that
            // sets them adds them to the declaration digest.
            if (requirement->contains("features")) {
                const auto* list = (*requirement)["features"].as_array();
                if (!list || list->size() > crux::max_build_features) {
                    fail("PKG0001", "[dependencies] " + alias +
                                        " features must be an array of at most " +
                                        std::to_string(crux::max_build_features) + " names");
                }
                toml::array names;
                for (const auto& item : *list) {
                    const auto* name = item.as_string();
                    if (!name || !crux::valid_build_name(name->get())) {
                        fail("PKG0001", "[dependencies] " + alias +
                                            " features name features of that package "
                                            "(lowercase ASCII letters, digits, '_' or '-', at "
                                            "most 64 bytes)");
                    }
                    dependency.features.push_back(name->get());
                    names.push_back(name->get());
                }
                locked.insert("features", std::move(names));
            }
            if (requirement->contains("default_features")) {
                const auto flag = (*requirement)["default_features"].value<bool>();
                if (!flag) {
                    fail("PKG0001", "[dependencies] " + alias + " default_features is a boolean");
                }
                dependency.default_features = *flag;
                locked.insert("default_features", *flag);
            }
            package.requirements.emplace(alias, std::move(dependency));
            requirements.insert(alias, std::move(locked));
        }
    }
    // H5.3a slice 2: a `dep/feature` entry names a declared dependency key.
    auto dependency_keys = [&](const std::vector<std::string>& entries) {
        for (const auto& entry : entries) {
            if (const auto slash = entry.find('/');
                slash != std::string::npos &&
                !package.requirements.contains(entry.substr(0, slash))) {
                fail("PKG0001", "a [features] entry names a dependency [dependencies] does not "
                                "declare");
            }
        }
    };
    dependency_keys(package.default_features);
    for (const auto& [unused, entries] : package.features) {
        dependency_keys(entries);
    }
    if (!package.features.empty() || !package.default_features.empty()) {
        toml::table features;
        auto list = [](const std::vector<std::string>& names) {
            toml::array array;
            for (const auto& name : names) {
                array.push_back(name);
            }
            return array;
        };
        features.insert("default", list(package.default_features));
        for (const auto& [name, entries] : package.features) {
            features.insert(name, list(entries));
        }
        resolution.insert("features", std::move(features));
    }
    resolution.insert("dependencies", std::move(requirements));
    // R6a.8: only a package that names libraries changes its lock digest.
    // CI.2: and only a package that names library-dirs (keys absent otherwise, digests kept).
    if (!package.libraries.empty() || !package.library_dirs.empty()) {
        toml::table targets;
        const auto add = [&](const std::map<std::string, std::vector<std::string>>& by_target,
                             const char* key) {
            for (const auto& [name, entries] : by_target) {
                toml::array list;
                for (const auto& entry : entries) {
                    list.push_back(entry);
                }
                if (!targets.contains(name)) {
                    targets.insert(name, toml::table{});
                }
                targets[name].as_table()->insert(key, std::move(list));
            }
        };
        add(package.libraries, "libraries");
        add(package.library_dirs, "library-dirs");
        resolution.insert("target", std::move(targets));
    }
    // Persisted in crux.lock: keep the legacy spelling so existing locks stay valid.
    package.declaration = lock_fingerprint(text(resolution));
    // RF2.c PK.1: a git package's identity is its (url, rev) plus, for a package nested in the
    // checkout, its path inside it; never the cache location.
    if (const auto at = git_location(root)) {
        package.git = at->source->url;
        package.rev = at->source->rev;
        package.checksum = at->source->checksum;
        package.subdir = at->subdir;
        package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' + "git+" +
                                             package.git + '#' + package.rev +
                                             (package.subdir.empty() ? "" : "/" + package.subdir));
        return package;
    }
    package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' +
                                         portable(package.logical_root, ws_logical));
    return package;
}
toml::table locked_graph(const Graph& graph) {
    // H5.3a slice 2 (D-H5.6): format 2 records each package's default feature resolution (no
    // CLI choice); a package with none enabled has no `features` row.
    const auto features = resolve_features(graph, {});
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        toml::table row{{"id", id},
                        {"name", package.name},
                        {"version", package.version},
                        {"declaration", package.declaration},
                        {"dependencies", std::move(dependencies)}};
        if (package.git.empty()) {
            row.insert("source", "path");
            row.insert("path", portable(package.logical_root, graph.logical_root));
        } else {
            // RF2.c PK.1 & G0.1: the checksum pins the checkout's content (git_source.hpp).
            row.insert("source", "git");
            row.insert("git", package.git);
            row.insert("rev", package.rev);
            row.insert("checksum", package.checksum);
            if (!package.subdir.empty()) {
                row.insert("subdir", package.subdir);
            }
            if (package.git_tags.size() == 1) {
                row.insert("tag", package.git_tags.front());
            } else if (package.git_tags.size() > 1) {
                toml::array tags;
                for (const auto& t : package.git_tags) {
                    tags.push_back(t);
                }
                row.insert("tags", std::move(tags));
            }
            if (package.git_branches.size() == 1) {
                row.insert("branch", package.git_branches.front());
            } else if (package.git_branches.size() > 1) {
                toml::array branches;
                for (const auto& b : package.git_branches) {
                    branches.push_back(b);
                }
                row.insert("branches", std::move(branches));
            }
        }
        if (const auto found = features.find(id); found != features.end()) {
            toml::array names;
            for (const auto& name : found->second) {
                names.push_back(name);
            }
            row.insert("features", std::move(names));
        }
        nodes.push_back(std::move(row));
    }
    if (!graph.members.empty()) {
        // D-B20: a workspace lock names every member instead of one root.
        toml::array members;
        for (const auto& id : graph.members) {
            members.push_back(id);
        }
        return toml::table{{"format_version", lock_format_version},
                           {"members", std::move(members)},
                           {"packages", std::move(nodes)}};
    }
    return toml::table{{"format_version", lock_format_version},
                       {"root", graph.entry},
                       {"packages", std::move(nodes)}};
}
// The `id` of each `[[packages]]` row of a lock (untrusted: non-strings skipped; the lock is
// bounded by metadata_size_limit()).
std::set<std::string> lock_package_ids(const toml::table& data) {
    std::set<std::string> ids;
    if (const auto* nodes = data["packages"].as_array()) {
        for (const auto& node : *nodes) {
            const auto* row = node.as_table();
            const auto* id = row ? row->get("id") : nullptr;
            if (id && id->as_string()) {
                ids.insert(id->as_string()->get());
            }
        }
    }
    return ids;
}
// D791: a rewritten lock keeps the build-recorded `[[c_import]]` rows of the old one (checked
// again when the next build reads them).
toml::table with_c_import_rows(toml::table fresh, const toml::table& old) {
    if (const auto* rows = old.get("c_import")) {
        fresh.insert("c_import", *rows);
    }
    if (const auto* rows = old.get("c_source")) {
        fresh.insert("c_source", *rows);
    }
    if (const auto* rows = old.get("link_library")) {
        // CI.2 D-CI2-7: a row belongs to one package; a package the new lock no longer holds (a
        // removed member or dependency, a new version) takes its rows along. Malformed rows are
        // carried unchanged so the build's reader still reports them.
        const auto* list = rows->as_array();
        const bool tables = list && std::all_of(list->begin(), list->end(),
                                                [](const auto& node) { return node.is_table(); });
        if (!tables) {
            fresh.insert("link_library", *rows);
        } else {
            const auto ids = lock_package_ids(fresh);
            toml::array kept;
            for (const auto& node : *list) {
                const auto& row = *node.as_table();
                const auto* package = row.get("package");
                if (!package || !package->as_string() ||
                    ids.contains(package->as_string()->get())) {
                    kept.push_back(row);
                }
            }
            if (!kept.empty()) {
                fresh.insert("link_library", std::move(kept));
            }
        }
    }
    return fresh;
}
void writable_metadata(const fs::path& path) {
    if (fs::is_symlink(path) || (fs::is_regular_file(path) && fs::hard_link_count(path) > 1)) {
        fail("PKG0003",
             "linked project metadata requires an explicit manual update: " + path.string());
    }
    if (fs::exists(path) && !fs::is_regular_file(path)) {
        fail("PKG0003", "project metadata path is not a regular file: " + path.string());
    }
}
// Each changed file is written to `<name>.staged` beside its target and renamed over it, so an
// I/O failure never leaves a truncated file. Every file is staged before any is published: a
// failed write leaves all targets untouched and removes the staged copies. Files publish in the
// order given (callers put the lock before the manifest), each by an atomic rename.
void write_changed(const std::vector<std::pair<fs::path, std::string>>& files) {
    // Only staging files this call created are listed, so cleanup never removes a foreign entry.
    std::vector<std::pair<fs::path, fs::path>> staged;
    auto discard = [&](size_t from) {
        for (size_t i = from; i < staged.size(); ++i) {
            std::error_code ignored;
            fs::remove(staged[i].first, ignored);
        }
    };
    try {
        for (const auto& [path, value] : files) {
            writable_metadata(path);
            // Reading one byte past the expected size is enough to tell whether the file differs.
            const auto current = read_bounded(path, value.size());
            if (current.status == BoundedRead::Ok && current.text == value) {
                continue;
            }
            // A rename would replace a read-only file the in-place writer refused; keep refusing.
            if (fs::exists(path) && !std::ofstream(path, std::ios::binary | std::ios::app)) {
                throw std::runtime_error("cannot write " + path.string());
            }
            auto temporary = path;
            temporary += ".staged";
            stage_file(temporary, value, path);
            staged.emplace_back(temporary, path);
        }
    } catch (...) {
        discard(0);
        throw;
    }
    for (size_t i = 0; i < staged.size(); ++i) {
        try {
            publish_file(staged[i].first, staged[i].second);
        } catch (const std::exception& error) {
            discard(i + 1);
            if (i == 0) {
                throw;
            }
            // Earlier files are already replaced; say which, so the pair can be repaired.
            std::string replaced;
            for (size_t j = 0; j < i; ++j) {
                replaced += (j ? ", " : "") + staged[j].second.string();
            }
            throw std::runtime_error(std::string(error.what()) + "; already replaced: " + replaced +
                                     " (run `crux fetch` to re-resolve the lock)");
        }
    }
}
void write_changed(const fs::path& path, const std::string& value) {
    write_changed({{path, value}});
}
// Current manifest / lock: refuse to write what the next read would refuse.
void check_metadata_size(const fs::path& path, const std::string& value) {
    if (value.size() > metadata_size_limit()) {
        fail("PKG0001", "generated metadata (" + std::to_string(value.size()) + " bytes) exceeds " +
                            metadata_size_limit_text() + "; nothing was written: " + path.string());
    }
}
void write_metadata(const fs::path& path, const std::string& value) {
    check_metadata_size(path, value);
    write_changed(path, value);
}
// Depth-first with an explicit stack (no native recursion), so a dependency chain may be as long
// as the graph.
void validate_cycle(const Graph& graph) {
    std::set<std::string> active, complete;
    struct Frame {
        std::string id;
        std::map<std::string, std::string>::const_iterator next;
    };
    std::vector<Frame> chain;
    auto enter = [&](const std::string& id) {
        if (complete.contains(id)) {
            return;
        }
        const auto& package = graph.packages.at(id);
        if (active.contains(id)) {
            std::string paths;
            for (const auto& frame : chain) {
                paths += graph.packages.at(frame.id).root.string() + " -> ";
            }
            fail("PKG0005", "dependency cycle: " + paths + package.root.string());
        }
        active.insert(id);
        chain.push_back({id, package.dependencies.begin()});
    };
    // D-B20: a workspace graph is walked from every member.
    for (const auto& start :
         graph.members.empty() ? std::vector<std::string>{graph.entry} : graph.members) {
        if (!complete.contains(start)) {
            enter(start);
        }
        while (!chain.empty()) {
            auto& frame = chain.back();
            const auto& package = graph.packages.at(frame.id);
            if (frame.next == package.dependencies.end()) {
                active.erase(frame.id);
                complete.insert(frame.id);
                chain.pop_back();
                continue;
            }
            const auto target = (frame.next++)->second;
            if (!graph.packages.contains(target)) {
                fail("PKG0001", "lock refers to an unavailable package identity: " + target);
            }
            enter(target); // may invalidate `frame`; the loop re-reads it
        }
    }
    if (complete.size() != graph.packages.size()) {
        fail("PKG0001", "lock contains packages unreachable from its root");
    }
}
void insert_unique_sorted(std::vector<std::string>& items, const std::string& value) {
    if (value.empty()) {
        return;
    }
    const auto pos = std::lower_bound(items.begin(), items.end(), value);
    if (pos == items.end() || *pos != value) {
        items.insert(pos, value);
    }
}
bool valid_lock_checksum(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}
std::vector<std::string> read_lock_git_refs(const toml::table& row, const char* single_key,
                                            const char* multi_key, const char* fail_message) {
    std::vector<std::string> out;
    const bool has_single = row.contains(single_key);
    const bool has_multi = row.contains(multi_key);
    if (has_single && has_multi) {
        fail("PKG0007", fail_message);
    }
    if (has_single) {
        const auto* text = row[single_key].as_string();
        if (!text || !valid_git_ref(text->get())) {
            fail("PKG0007", fail_message);
        }
        out.push_back(text->get());
    } else if (has_multi) {
        const auto* list = row[multi_key].as_array();
        if (!list || list->empty() || list->size() > 1024) {
            fail("PKG0007", fail_message);
        }
        for (const auto& item : *list) {
            const auto* text = item.as_string();
            if (!text || !valid_git_ref(text->get())) {
                fail("PKG0007", fail_message);
            }
            insert_unique_sorted(out, text->get());
        }
        if (out.size() != list->size()) {
            fail("PKG0007", fail_message);
        }
    }
    return out;
}
void populate_git_package_selectors(Graph& graph) {
    for (auto& [unused, pkg] : graph.packages) {
        (void)unused;
        pkg.git_tags.clear();
        pkg.git_branches.clear();
    }
    for (const auto& [unused, pkg] : graph.packages) {
        (void)unused;
        for (const auto& [alias, dep] : pkg.requirements) {
            if (dep.git.empty()) {
                continue;
            }
            auto& target = graph.packages.at(pkg.dependencies.at(alias));
            insert_unique_sorted(target.git_tags, dep.git_tag);
            if (!dep.version.empty()) {
                insert_unique_sorted(target.git_tags, dep.resolved_tag);
            }
            insert_unique_sorted(target.git_branches, dep.git_branch);
        }
    }
}
struct GitKeepPin {
    std::string rev;
    std::string name;
    std::vector<std::string> tags;
    std::vector<std::string> branches;
};
struct GitRepoCache {
    std::map<std::pair<std::string, std::string>, std::string> tags;
    std::map<std::pair<std::string, std::string>, std::string> branches;
    std::map<std::string, std::vector<GitTagRef>> tag_lists;
    std::map<std::pair<std::string, std::string>, std::string> short_revs;
    const std::string& resolve_tag(const std::string& url, const std::string& tag) {
        const auto key = std::pair{url, tag};
        if (auto it = tags.find(key); it != tags.end()) {
            return it->second;
        }
        return tags.emplace(key, git_resolve_tag(url, tag, git_fetch)).first->second;
    }
    const std::string& resolve_branch(const std::string& url, const std::string& branch) {
        const auto key = std::pair{url, branch};
        if (auto it = branches.find(key); it != branches.end()) {
            return it->second;
        }
        return branches.emplace(key, git_resolve_branch(url, branch, git_fetch)).first->second;
    }
    const std::vector<GitTagRef>& list_tags(const std::string& url) {
        if (auto it = tag_lists.find(url); it != tag_lists.end()) {
            return it->second;
        }
        return tag_lists.emplace(url, git_list_tags(url, git_fetch)).first->second;
    }
    const std::string& resolve_short_rev(const std::string& url, const std::string& rev_spec) {
        const auto key = std::pair{url, rev_spec};
        if (auto it = short_revs.find(key); it != short_revs.end()) {
            return it->second;
        }
        return short_revs.emplace(key, git_resolve_short_rev(url, rev_spec, git_fetch))
            .first->second;
    }
};
std::string describe_git_constraint(const GitDepSpec& spec) {
    if (!spec.rev.empty()) {
        return "rev '" + spec.rev + "'";
    }
    if (!spec.tag.empty()) {
        return "tag '" + spec.tag + "'";
    }
    if (!spec.branch.empty()) {
        return "branch '" + spec.branch + "'";
    }
    return "version '" + spec.version + "'";
}
// `entries` (D-B20 workspaces): the member roots, walked in order into one graph (default: just
// `root`); `replaced` is the package whose manifest `replacement` stands for (default `root`).
Graph fresh_graph(
    const fs::path& root, const toml::table* replacement = nullptr,
    const std::vector<fs::path>& entries = {}, const fs::path& replaced = {},
    const fs::path& logical_root = {}, const std::vector<fs::path>& logical_entries = {},
    const std::map<std::pair<std::string, std::string>, GitKeepPin>* kept_pins = nullptr) {
    struct RecordedConstraint {
        fs::path requirer_root;
        std::string requirer;
        std::string alias;
        GitDepSpec spec;
        bool operator==(const RecordedConstraint& other) const {
            return requirer_root == other.requirer_root && requirer == other.requirer &&
                   alias == other.alias && spec.url == other.spec.url &&
                   spec.rev == other.spec.rev && spec.tag == other.spec.tag &&
                   spec.branch == other.spec.branch && spec.version == other.spec.version &&
                   spec.subdir == other.spec.subdir && spec.package == other.spec.package;
        }
    };
    struct GroupState {
        std::vector<RecordedConstraint> constraints;
        std::string chosen_rev;
        std::string chosen_tag;
        std::optional<GitKeepPin> kept_pin;
    };
    GitRepoCache repo_cache;
    std::map<std::pair<std::string, std::string>, GroupState> groups;
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> unified_keys;
    const auto canonical_key = [&](const std::string& url, const std::string& target) {
        std::pair<std::string, std::string> cur{url, target};
        for (auto it = unified_keys.find(cur); it != unified_keys.end() && it->second != cur;
             it = unified_keys.find(cur)) {
            cur = it->second;
        }
        return cur;
    };
    const auto raw_key_of = [](const GitDepSpec& spec) -> std::pair<std::string, std::string> {
        if (!spec.subdir.empty()) {
            return {spec.url, "subdir:" + spec.subdir};
        }
        if (!spec.package.empty()) {
            return {spec.url, "pkg:" + spec.package};
        }
        return {spec.url, ""};
    };
    const auto resolve_group = [&](const std::string& url, GroupState& group) {
        const RecordedConstraint* pinned_by = nullptr;
        std::string fixed_rev;
        std::string fixed_tag;
        for (const auto& c : group.constraints) {
            if (!c.spec.version.empty()) {
                continue;
            }
            std::string rev;
            std::string tag;
            if (!c.spec.rev.empty()) {
                rev = repo_cache.resolve_short_rev(url, c.spec.rev);
            } else if (!c.spec.tag.empty()) {
                rev = repo_cache.resolve_tag(url, c.spec.tag);
                tag = c.spec.tag;
            } else {
                rev = repo_cache.resolve_branch(url, c.spec.branch);
            }
            if (!pinned_by) {
                pinned_by = &c;
                fixed_rev = rev;
                fixed_tag = tag;
            } else if (rev != fixed_rev) {
                std::string msg = "conflicting git dependency for ";
                msg += url;
                msg += ": package '";
                msg += pinned_by->requirer;
                msg += "' (requires ";
                msg += describe_git_constraint(pinned_by->spec);
                msg += ") and package '";
                msg += c.requirer;
                msg += "' (requires ";
                msg += describe_git_constraint(c.spec);
                msg += ") resolve to different commits (";
                msg += fixed_rev;
                msg += " vs ";
                msg += rev;
                msg += ')';
                fail("PKG0001", msg);
            } else if (fixed_tag.empty() && !tag.empty()) {
                fixed_tag = tag;
            }
        }
        if (pinned_by) {
            std::vector<std::string> version_reqs;
            std::string pkg_name;
            std::string subdir_name;
            for (const auto& c : group.constraints) {
                if (pkg_name.empty() && !c.spec.package.empty()) {
                    pkg_name = c.spec.package;
                }
                if (subdir_name.empty() && !c.spec.subdir.empty()) {
                    subdir_name = std::string(git_subdir_basename(c.spec.subdir));
                }
                if (!c.spec.version.empty()) {
                    version_reqs.push_back(c.spec.version);
                }
            }
            std::string version_tag;
            if (!version_reqs.empty()) {
                const auto& tags = repo_cache.list_tags(url);
                std::string effective_pkg = pkg_name;
                bool use_pkg_only = !pkg_name.empty() && has_package_semver_tags(tags, pkg_name);
                if (pkg_name.empty() && !subdir_name.empty()) {
                    const bool sub_match =
                        (!fixed_tag.empty() &&
                         tag_matches_semver_reqs(fixed_tag, version_reqs, subdir_name, true)) ||
                        std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
                            return tag_matches_semver_reqs(item.tag, version_reqs, subdir_name,
                                                           true);
                        });
                    if (sub_match) {
                        effective_pkg = subdir_name;
                        use_pkg_only = true;
                    }
                }
                if (!fixed_tag.empty() &&
                    tag_matches_semver_reqs(fixed_tag, version_reqs, effective_pkg, use_pkg_only)) {
                    version_tag = fixed_tag;
                } else {
                    for (const auto& item : tags) {
                        if (item.rev == fixed_rev &&
                            tag_matches_semver_reqs(item.tag, version_reqs, effective_pkg,
                                                    use_pkg_only)) {
                            version_tag = item.tag;
                            break;
                        }
                    }
                    if (version_tag.empty()) {
                        const RecordedConstraint* bad = nullptr;
                        for (const auto& c : group.constraints) {
                            if (c.spec.version.empty()) {
                                continue;
                            }
                            const bool ok =
                                (!fixed_tag.empty() &&
                                 tag_matches_semver_reqs(fixed_tag, {c.spec.version}, effective_pkg,
                                                         use_pkg_only)) ||
                                std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
                                    return item.rev == fixed_rev &&
                                           tag_matches_semver_reqs(item.tag, {c.spec.version},
                                                                   effective_pkg, use_pkg_only);
                                });
                            if (!ok) {
                                bad = &c;
                                break;
                            }
                        }
                        if (!bad) {
                            for (const auto& c : group.constraints) {
                                if (!c.spec.version.empty()) {
                                    bad = &c;
                                    break;
                                }
                            }
                        }
                        fail("PKG0001", "conflicting git dependency for " + url + ": package '" +
                                            pinned_by->requirer + "' (requires " +
                                            describe_git_constraint(pinned_by->spec) +
                                            ") and package '" + bad->requirer + "' (requires " +
                                            describe_git_constraint(bad->spec) +
                                            ") cannot resolve to a single commit");
                    }
                }
            }
            group.chosen_rev = fixed_rev;
            group.chosen_tag = version_tag;
            return;
        }
        // Only version constraints in this group.
        std::vector<std::string> reqs;
        std::string pkg_name;
        std::string subdir_hint;
        for (const auto& c : group.constraints) {
            reqs.push_back(c.spec.version);
            if (pkg_name.empty() && !c.spec.package.empty()) {
                pkg_name = c.spec.package;
            }
            if (subdir_hint.empty() && !c.spec.subdir.empty()) {
                subdir_hint = c.spec.subdir;
            }
        }
        const auto& tags = repo_cache.list_tags(url);
        const auto picked = select_semver_tag(tags, reqs, pkg_name, subdir_hint);
        if (!picked) {
            if (group.constraints.size() == 1) {
                fail("PKG0002", "no tag in " + url + " matches version requirement '" + reqs[0] +
                                    "' (requested by package '" + group.constraints[0].requirer +
                                    "')");
            }
            for (size_t i = 1; i < group.constraints.size(); ++i) {
                std::vector<std::string> prefix(reqs.begin(),
                                                reqs.begin() + static_cast<std::ptrdiff_t>(i));
                if (select_semver_tag(tags, prefix, pkg_name, subdir_hint).has_value() &&
                    !select_semver_tag(
                         tags,
                         std::vector<std::string>(
                             reqs.begin(), reqs.begin() + static_cast<std::ptrdiff_t>(i + 1)),
                         pkg_name, subdir_hint)
                         .has_value()) {
                    size_t conflict_idx = 0;
                    for (size_t j = 0; j < i; ++j) {
                        if (!select_semver_tag(tags, {reqs[j], reqs[i]}, pkg_name, subdir_hint)
                                 .has_value()) {
                            conflict_idx = j;
                            break;
                        }
                    }
                    fail("PKG0001",
                         "conflicting version requirements for git dependency " + url +
                             ": package '" + group.constraints[conflict_idx].requirer + "' (" +
                             describe_git_constraint(group.constraints[conflict_idx].spec) +
                             ") and package '" + group.constraints[i].requirer + "' (" +
                             describe_git_constraint(group.constraints[i].spec) + ")");
                }
            }
            fail("PKG0001", "conflicting version requirements for git dependency " + url +
                                ": package '" + group.constraints.front().requirer + "' (" +
                                describe_git_constraint(group.constraints.front().spec) +
                                ") and package '" + group.constraints.back().requirer + "' (" +
                                describe_git_constraint(group.constraints.back().spec) + ")");
        }
        group.chosen_rev = picked->rev;
        group.chosen_tag = picked->tag;
    };
    const auto matches_kept_pin = [](const GitKeepPin& pin, const GitDepSpec& spec) {
        if (!spec.rev.empty()) {
            return pin.rev.starts_with(spec.rev);
        }
        if (!spec.tag.empty()) {
            return std::find(pin.tags.begin(), pin.tags.end(), spec.tag) != pin.tags.end();
        }
        if (!spec.branch.empty()) {
            return std::find(pin.branches.begin(), pin.branches.end(), spec.branch) !=
                   pin.branches.end();
        }
        if (!spec.package.empty()) {
            const bool pkg_only = has_package_semver_tags(pin.tags, spec.package);
            return std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
                return tag_matches_semver_reqs(t, {spec.version}, spec.package, pkg_only);
            });
        }
        const auto sub_base = git_subdir_basename(spec.subdir);
        if (!sub_base.empty() &&
            std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
                return tag_matches_semver_reqs(t, {spec.version}, sub_base, true);
            })) {
            return true;
        }
        return std::any_of(pin.tags.begin(), pin.tags.end(), [&](const std::string& t) {
            return tag_matches_semver_reqs(t, {spec.version}, pin.name, false);
        });
    };
    const auto try_kept_pin = [&](GroupState& group) -> bool {
        if (!group.kept_pin) {
            return false;
        }
        std::vector<std::string> version_reqs;
        std::string pkg_hint = group.kept_pin->name;
        std::string subdir_hint;
        bool has_pkg_selector = false;
        for (const auto& c : group.constraints) {
            if (!matches_kept_pin(*group.kept_pin, c.spec)) {
                group.kept_pin.reset();
                return false;
            }
            if (!c.spec.package.empty()) {
                pkg_hint = c.spec.package;
                has_pkg_selector = true;
            }
            if (subdir_hint.empty() && !c.spec.subdir.empty()) {
                subdir_hint = std::string(git_subdir_basename(c.spec.subdir));
            }
            if (!c.spec.version.empty()) {
                version_reqs.push_back(c.spec.version);
            }
        }
        std::string version_tag;
        if (!version_reqs.empty()) {
            const bool pkg_only = has_package_semver_tags(group.kept_pin->tags, pkg_hint);
            if (has_pkg_selector) {
                for (const auto& t : group.kept_pin->tags) {
                    if (tag_matches_semver_reqs(t, version_reqs, pkg_hint, pkg_only)) {
                        version_tag = t;
                        break;
                    }
                }
            } else {
                if (!subdir_hint.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, subdir_hint, true)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
                if (version_tag.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, "", false)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
                if (version_tag.empty()) {
                    for (const auto& t : group.kept_pin->tags) {
                        if (tag_matches_semver_reqs(t, version_reqs, pkg_hint, pkg_only)) {
                            version_tag = t;
                            break;
                        }
                    }
                }
            }
            if (version_tag.empty()) {
                group.kept_pin.reset();
                return false;
            }
        }
        group.chosen_rev = group.kept_pin->rev;
        group.chosen_tag = version_tag;
        return true;
    };
    const auto prune_inactive_constraints =
        [&](const Graph& graph, const std::string& partial_parent_id,
            const Dependency* partial_edge, const fs::path& partial_child_root) {
            for (;;) {
                std::set<fs::path> active_roots;
                std::set<std::string> visited;
                std::vector<std::string> queue;
                if (!graph.members.empty()) {
                    for (const auto& m : graph.members) {
                        if (visited.insert(m).second) {
                            queue.push_back(m);
                        }
                    }
                } else if (!graph.entry.empty()) {
                    visited.insert(graph.entry);
                    queue.push_back(graph.entry);
                }
                const auto git_edge_active = [&](const Dependency& dep) {
                    if (!dep.is_git_source) {
                        return true;
                    }
                    const GitDepSpec spec{
                        dep.git,        dep.git_rev_spec,
                        dep.git_tag,    dep.git_branch,
                        dep.version,    dep.git_package.empty() ? dep.subdir : std::string{},
                        dep.git_package};
                    const auto raw = raw_key_of(spec);
                    const auto key = canonical_key(raw.first, raw.second);
                    const auto git_it = groups.find(key);
                    return git_it != groups.end() && dep.rev == git_it->second.chosen_rev &&
                           (dep.version.empty() || dep.resolved_tag == git_it->second.chosen_tag);
                };
                while (!queue.empty()) {
                    const auto pkg_id = std::move(queue.back());
                    queue.pop_back();
                    const auto& pkg = graph.packages.at(pkg_id);
                    active_roots.insert(pkg.root);
                    for (const auto& [alias, dep] : pkg.requirements) {
                        const auto dep_it = pkg.dependencies.find(alias);
                        if (dep_it == pkg.dependencies.end() || !git_edge_active(dep)) {
                            continue;
                        }
                        if (visited.insert(dep_it->second).second) {
                            queue.push_back(dep_it->second);
                        }
                    }
                }
                if (!partial_child_root.empty() &&
                    (partial_parent_id.empty() ||
                     (visited.contains(partial_parent_id) &&
                      (!partial_edge || git_edge_active(*partial_edge))))) {
                    active_roots.insert(partial_child_root);
                }
                bool changed_choice = false;
                for (auto it = groups.begin(); it != groups.end();) {
                    auto& group = it->second;
                    const size_t before = group.constraints.size();
                    group.constraints.erase(
                        std::remove_if(group.constraints.begin(), group.constraints.end(),
                                       [&](const RecordedConstraint& rc) {
                                           return !active_roots.contains(rc.requirer_root);
                                       }),
                        group.constraints.end());
                    if (group.constraints.size() == before) {
                        ++it;
                        continue;
                    }
                    if (group.constraints.empty()) {
                        it = groups.erase(it);
                        continue;
                    }
                    const std::string prev_rev = group.chosen_rev;
                    const std::string prev_tag = group.chosen_tag;
                    const std::string url = group.constraints.front().spec.url;
                    group.chosen_rev.clear();
                    group.chosen_tag.clear();
                    group.kept_pin.reset();
                    if (kept_pins) {
                        const auto raw = raw_key_of(group.constraints.front().spec);
                        auto pin = kept_pins->find(raw);
                        if (pin == kept_pins->end() && it->first != raw) {
                            pin = kept_pins->find(it->first);
                        }
                        if (pin != kept_pins->end()) {
                            group.kept_pin = pin->second;
                        }
                    }
                    if (!try_kept_pin(group)) {
                        resolve_group(url, group);
                    }
                    if (group.chosen_rev != prev_rev || group.chosen_tag != prev_tag) {
                        changed_choice = true;
                    }
                    ++it;
                }
                if (!changed_choice) {
                    break;
                }
            }
        };

    const auto& replaced_root = replaced.empty() ? root : replaced;
    const std::vector<fs::path> default_entries{root};
    const std::vector<fs::path> default_logical{
        logical_root.empty() ? normalize_logical(root) : normalize_logical(logical_root)};
    const auto& entry_roots = entries.empty() ? default_entries : entries;
    const auto& entry_logicals = entries.empty() ? default_logical : logical_entries;

    for (unsigned pass = 0; pass < 32; ++pass) {
        bool need_restart = false;
        Graph graph;
        graph.root = root;
        graph.logical_root =
            logical_root.empty() ? normalize_logical(root) : normalize_logical(logical_root);
        std::map<fs::path, std::string> loaded;
        fs::path current_requirer_root;
        std::string partial_parent_id;
        const Dependency* partial_edge = nullptr;
        fs::path partial_child_root;

        const GitResolverFn resolver =
            [&](const std::string& requirer_name, const std::string& alias,
                const GitDepSpec& spec) -> std::optional<GitResolvedChoice> {
            if (need_restart) {
                return std::nullopt;
            }
            const auto raw = raw_key_of(spec);
            const auto key = canonical_key(raw.first, raw.second);
            auto& group = groups[key];
            const RecordedConstraint rc{current_requirer_root, requirer_name, alias, spec};
            if (group.chosen_rev.empty()) {
                group.constraints.push_back(rc);
                if (kept_pins) {
                    auto pin = kept_pins->find(raw);
                    if (pin == kept_pins->end() && key != raw) {
                        pin = kept_pins->find(key);
                    }
                    if (pin != kept_pins->end()) {
                        group.kept_pin = pin->second;
                        if (try_kept_pin(group)) {
                            return GitResolvedChoice{group.chosen_rev,
                                                     {},
                                                     false,
                                                     spec.version.empty() ? std::string{}
                                                                          : group.chosen_tag};
                        }
                    }
                }
                group.kept_pin.reset();
                resolve_group(spec.url, group);
                return GitResolvedChoice{group.chosen_rev,
                                         {},
                                         false,
                                         spec.version.empty() ? std::string{} : group.chosen_tag};
            }
            if (std::find(group.constraints.begin(), group.constraints.end(), rc) ==
                group.constraints.end()) {
                group.constraints.push_back(rc);
                const std::string prev_rev = group.chosen_rev;
                const std::string prev_tag = group.chosen_tag;
                if (!try_kept_pin(group)) {
                    resolve_group(spec.url, group);
                }
                if (group.chosen_rev != prev_rev || group.chosen_tag != prev_tag) {
                    need_restart = true;
                    return std::nullopt;
                }
            }
            return GitResolvedChoice{group.chosen_rev,
                                     {},
                                     false,
                                     spec.version.empty() ? std::string{} : group.chosen_tag};
        };

        auto load = [&](const fs::path& path,
                        const fs::path& pkg_logical) -> std::pair<std::string, bool> {
            const auto canonical = fs::canonical(path);
            if (loaded.contains(canonical)) {
                return {loaded.at(canonical), false};
            }
            const auto eff_logical =
                pkg_logical.empty() ? normalize_logical(canonical) : normalize_logical(pkg_logical);
            current_requirer_root = canonical;
            auto package =
                package_at(canonical, root, eff_logical, graph.logical_root,
                           canonical == replaced_root ? replacement : nullptr, &resolver);
            if (need_restart) {
                partial_child_root = canonical;
                return {{}, false};
            }
            const auto id = package.id;
            loaded[canonical] = id;
            if (!graph.packages.emplace(id, package).second) {
                fail("PKG0001",
                     "distinct package sources produced a colliding identity; no aliasing is "
                     "permitted");
            }
            return {id, true};
        };
        using Requirement = std::pair<const std::string, Dependency>;
        auto link = [&](const std::string& id, const Requirement& edge, const std::string& target) {
            const auto& [alias, requirement] = edge;
            if (requirement.git.empty() && !requirement.version.empty() &&
                graph.packages.at(target).version != requirement.version) {
                fail("PKG0006", "local dependency requires exact version " + requirement.version +
                                    ": " + requirement.path.string());
            }
            graph.packages.at(id).dependencies.emplace(alias, target);
        };
        struct Frame {
            std::string id;
            std::map<std::string, Dependency>::const_iterator next;
        };
        std::vector<Frame> stack;
        for (size_t i = 0; i < entry_roots.size(); ++i) {
            const auto& member = entry_roots[i];
            const auto member_logical =
                i < entry_logicals.size() ? entry_logicals[i] : normalize_logical(member);
            const auto [id, member_fresh] = load(member, member_logical);
            if (need_restart) {
                break;
            }
            if (!entries.empty()) {
                graph.members.push_back(id);
            }
            if (graph.entry.empty()) {
                graph.entry = id;
            }
            if (member_fresh) {
                stack.push_back({id, graph.packages.at(id).requirements.begin()});
            }
            while (!stack.empty()) {
                auto& frame = stack.back();
                if (frame.next == graph.packages.at(frame.id).requirements.end()) {
                    stack.pop_back();
                    continue;
                }
                const auto& edge = *frame.next++;
                const auto [target, fresh] = load(edge.second.path, edge.second.logical_path);
                if (need_restart) {
                    partial_parent_id = frame.id;
                    partial_edge = &edge.second;
                    break;
                }
                link(frame.id, edge, target);
                if (fresh) {
                    stack.push_back({target, graph.packages.at(target).requirements.begin()});
                }
            }
            if (need_restart) {
                break;
            }
        }
        if (need_restart) {
            prune_inactive_constraints(graph, partial_parent_id, partial_edge, partial_child_root);
            continue;
        }
        // Phase 1: unify distinct selector forms (e.g., `subdir = "packages/weft"` vs
        // `package = "weft"`) across all non-nested git edges sharing `(git, actual_subdir)`
        // before checking nested checkout path dependencies or final commit equality.
        const auto spec_of_dep = [](const Dependency& dep) {
            GitDepSpec spec{dep.git,        dep.git_rev_spec,
                            dep.git_tag,    dep.git_branch,
                            dep.version,    dep.git_package.empty() ? dep.subdir : std::string{},
                            dep.git_package};
            if (!dep.is_git_source) {
                spec.rev = dep.rev;
            }
            return spec;
        };
        struct NonNestedRef {
            std::pair<std::string, std::string> key;
            std::string rev;
            std::string resolved_tag;
        };
        std::map<std::pair<std::string, std::string>, NonNestedRef> non_nested_by_actual;
        for (const auto& [pkg_id, pkg] : graph.packages) {
            (void)pkg_id;
            for (const auto& [alias, dep] : pkg.requirements) {
                (void)alias;
                if (dep.git.empty() || !dep.is_git_source) {
                    continue;
                }
                const auto raw = raw_key_of(spec_of_dep(dep));
                const auto key = canonical_key(raw.first, raw.second);
                const auto actual = std::pair{dep.git, dep.subdir};
                auto it = non_nested_by_actual.find(actual);
                if (it == non_nested_by_actual.end()) {
                    non_nested_by_actual.emplace(actual,
                                                 NonNestedRef{key, dep.rev, dep.resolved_tag});
                    continue;
                }
                const auto target_key = canonical_key(it->second.key.first, it->second.key.second);
                if (target_key == key) {
                    continue;
                }
                auto& dst = groups[target_key];
                auto& src = groups[key];
                for (const auto& c : src.constraints) {
                    if (std::find(dst.constraints.begin(), dst.constraints.end(), c) ==
                        dst.constraints.end()) {
                        dst.constraints.push_back(c);
                    }
                }
                unified_keys[key] = target_key;
                groups.erase(key);
                const std::string prev_dst_tag = dst.chosen_tag;
                if (!try_kept_pin(dst)) {
                    resolve_group(dep.git, dst);
                }
                if (dst.chosen_rev != it->second.rev || dst.chosen_rev != dep.rev ||
                    dst.chosen_tag != prev_dst_tag ||
                    (!it->second.resolved_tag.empty() &&
                     dst.chosen_tag != it->second.resolved_tag) ||
                    (!dep.version.empty() && dep.resolved_tag != dst.chosen_tag)) {
                    need_restart = true;
                }
            }
        }
        if (!need_restart) {
            for (const auto& [pkg_id, pkg] : graph.packages) {
                (void)pkg_id;
                for (const auto& [alias, dep] : pkg.requirements) {
                    (void)alias;
                    if (dep.git.empty() || !dep.is_git_source) {
                        continue;
                    }
                    const auto raw = raw_key_of(spec_of_dep(dep));
                    const auto key = canonical_key(raw.first, raw.second);
                    const auto group_it = groups.find(key);
                    if (group_it == groups.end() || dep.rev != group_it->second.chosen_rev ||
                        (!dep.version.empty() && dep.resolved_tag != group_it->second.chosen_tag)) {
                        need_restart = true;
                        break;
                    }
                }
                if (need_restart) {
                    break;
                }
            }
        }
        if (need_restart) {
            prune_inactive_constraints(graph, {}, nullptr, {});
            continue;
        }
        // Phase 2: all non-nested edges sharing `(git, actual_subdir)` have converged; reject any
        // conflicting commits across all git edges (including nested checkout path dependencies).
        struct EdgeRef {
            std::string rev;
            std::string requirer;
            std::string desc;
            bool is_nested_path = false;
            std::string nested_requirer;
            std::string nested_desc;
        };
        std::map<std::pair<std::string, std::string>, EdgeRef> by_actual;
        for (const auto& [pkg_id, pkg] : graph.packages) {
            (void)pkg_id;
            for (const auto& [alias, dep] : pkg.requirements) {
                (void)alias;
                if (dep.git.empty()) {
                    continue;
                }
                const bool is_nested_path = !dep.is_git_source;
                const std::string desc =
                    is_nested_path
                        ? ("path dependency inside git checkout at rev '" + dep.rev + "'")
                        : describe_git_constraint(spec_of_dep(dep));
                const auto actual = std::pair{dep.git, dep.subdir};
                auto it = by_actual.find(actual);
                if (it == by_actual.end()) {
                    by_actual.emplace(actual, EdgeRef{dep.rev, pkg.name, desc, is_nested_path,
                                                      is_nested_path ? pkg.name : std::string{},
                                                      is_nested_path ? desc : std::string{}});
                    continue;
                }
                if (dep.rev != it->second.rev) {
                    const std::string& other_req = !it->second.nested_requirer.empty()
                                                       ? it->second.nested_requirer
                                                       : it->second.requirer;
                    const std::string& other_desc =
                        !it->second.nested_desc.empty() ? it->second.nested_desc : it->second.desc;
                    std::string msg = "conflicting git dependency for ";
                    msg += dep.git;
                    msg += ": package '";
                    msg += other_req;
                    msg += "' (requires ";
                    msg += other_desc;
                    msg += ") and package '";
                    msg += pkg.name;
                    msg += "' (requires ";
                    msg += desc;
                    msg += ") resolve to different commits (";
                    msg += it->second.rev;
                    msg += " vs ";
                    msg += dep.rev;
                    msg += ')';
                    fail("PKG0001", msg);
                }
                if (is_nested_path) {
                    if (it->second.nested_requirer.empty()) {
                        it->second.nested_requirer = pkg.name;
                        it->second.nested_desc = desc;
                    }
                } else if (it->second.is_nested_path) {
                    it->second.requirer = pkg.name;
                    it->second.desc = desc;
                    it->second.is_nested_path = false;
                }
            }
        }
        populate_git_package_selectors(graph);
        validate_cycle(graph);
        return graph;
    }
    fail("PKG0001", "git dependency constraint resolution did not converge");
}
// One `[[packages]]` row of crux.lock, checked without touching the package it names.
struct LockedEntry {
    std::string id, name, version, declaration, path;
    std::string git, rev, checksum, subdir; // RF2.c PK.1 & G0.1
    std::vector<std::string> git_tags, git_branches;
    fs::path selected;         // weakly canonical root / path (git rows: empty until loaded)
    fs::path logical_selected; // un-dereferenced logical path for non-git path rows
    std::map<std::string, std::string> edges;
};
// RF2.c PK.1: a locked `subdir` (the package's directory inside its git checkout) is a plain
// relative path of printable-ASCII segments: no `..`, `.`, empty segment, separator other than
// '/', or drive colon, so it cannot name anything outside the checkout.
bool locked_subdir(std::string_view text) {
    if (text.empty() || text.size() > 1024) {
        return false;
    }
    for (size_t start = 0; start <= text.size();) {
        auto end = text.find('/', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const auto part = text.substr(start, end - start);
        if (part.empty() || part == "." || part == ".." ||
            std::any_of(part.begin(), part.end(), [](char c) {
                const auto byte = static_cast<unsigned char>(c);
                return byte <= 0x20 || byte >= 0x7f || c == '\\' || c == ':';
            })) {
            return false;
        }
        start = end + 1;
    }
    return true;
}
// `lock_fingerprint` spelling: two unpadded lowercase hex FNV-64 values (2..32 digits).
bool lock_digest(std::string_view value) {
    return value.size() >= 2 && value.size() <= 32 &&
           std::all_of(value.begin(), value.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool same_root_name(const fs::path& left, const fs::path& right) {
#ifdef _WIN32
    // Drive letters and UNC server names are case-insensitive (`c:` is the project's `C:`), and
    // `//server` is the same root as `\\server`: fold case and separators before comparing.
    const auto& a = left.native();
    const auto& b = right.native();
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](auto x, auto y) {
               const auto fold = [](auto c) {
                   if (c == '/') {
                       return static_cast<decltype(c)>('\\');
                   }
                   return c >= 'A' && c <= 'Z' ? static_cast<decltype(c)>(c - 'A' + 'a') : c;
               };
               return fold(x) == fold(y);
           });
#else
    return left == right;
#endif
}
// Audit #13 (D-C1): a recorded path is relative to the project (`..` allowed: sibling path
// dependencies are legal), or absolute only on another root name (lexically_relative has no
// spelling for it, so `portable` writes it absolute). No NUL bytes, never empty. Returns the
// selected directory; a path the OS cannot represent or resolve is PKG0007, never a throw.
fs::path locked_path(const fs::path& root, const std::string& path) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        fail("PKG0007", "invalid locked package path");
    }
    bool allowed = false;
    std::optional<fs::path> selected;
    try {
        const fs::path recorded(path);
        allowed =
            !recorded.has_root_path() ||
            (recorded.is_absolute() && !same_root_name(recorded.root_name(), root.root_name()));
        if (allowed) {
            const fs::path target =
                recorded.has_root_path() ? recorded : normalize_logical(root / recorded);
            selected = fs::weakly_canonical(target);
        }
    } catch (const std::system_error&) {
        // fs::filesystem_error (invalid name characters, too long) and path conversion errors.
        fail("PKG0007", "invalid locked package path");
    }
    if (!allowed) {
        fail("PKG0007", "locked package paths must be relative to the project: " + path);
    }
    return *selected;
}
// Audit #13: every lock entry is validated (fields, digests, paths) and reached from the root
// over the lock's own edges before any package is loaded. Loading then walks from the root and
// opens a package only when a loaded manifest declares its path, so a lock can never make the
// tool read a directory the manifests do not name; any mismatch is a stale lock.
// `members` (D-B20): the canonical member roots of the workspace at `root`, in manifest order
// (empty: a single package at `root`). A lock of the other shape, or naming other members, is
// stale.
std::optional<Graph> locked_selection(const fs::path& root, const toml::table& data,
                                      const std::vector<fs::path>& members = {},
                                      const fs::path& logical_root = {}, bool locked = false,
                                      bool offline = false) {
    const fs::path eff_logical_root =
        logical_root.empty() ? normalize_logical(root) : normalize_logical(logical_root);
    const auto* nodes = data["packages"].as_array();
    // No count cap for current locks: the lock is bounded by metadata_size_limit() bytes (on
    // read and write), and the package graph it records has no size limit.
    if (!nodes || nodes->empty()) {
        fail("PKG0007", "lock requires at least one package selection");
    }
    for (const auto& [key, unused] : data) {
        (void)unused;
        if (key.str() != "format_version" && key.str() != "root" && key.str() != "members" &&
            key.str() != "packages" && key.str() != "c_import" && key.str() != "c_source" &&
            key.str() != "link_library") {
            fail("PKG0007", "unsupported lock metadata: " + shown_key(key.str()));
        }
    }
    std::vector<std::string> roots;
    if (members.empty()) {
        if (data.contains("members")) {
            return {};
        }
        roots.push_back(required(data, "root"));
    } else {
        if (data.contains("root")) {
            return {};
        }
        const auto* listed = data["members"].as_array();
        if (!listed) {
            fail("PKG0007", "lock members must be an array of package identities");
        }
        for (const auto& node : *listed) {
            const auto id = node.value<std::string>();
            if (!id) {
                fail("PKG0007", "lock members must be an array of package identities");
            }
            roots.push_back(*id);
        }
        if (roots.size() != members.size()) {
            return {};
        }
    }
    const auto& entry = roots.front();
    std::map<std::string, LockedEntry> entries;
    std::set<fs::path> paths;
    std::set<std::tuple<std::string, std::string, std::string>> git_sources;
    for (const auto& node : *nodes) {
        const auto* selection = node.as_table();
        const auto source =
            selection ? (*selection)["source"].value_or(std::string{}) : std::string{};
        if (source != "path" && source != "git") {
            fail("PKG0901", "only locked path and git sources are implemented");
        }
        const bool from_git = source == "git";
        static const std::set<std::string_view> path_fields = {
            "id", "name", "version", "source", "path", "declaration", "dependencies", "features"};
        static const std::set<std::string_view> git_fields = {
            "id",     "name",     "version",     "source",       "git",
            "rev",    "checksum", "declaration", "dependencies", "features",
            "subdir", "tag",      "tags",        "branch",       "branches"};
        for (const auto& [key, unused] : *selection) {
            (void)unused;
            if (!(from_git ? git_fields : path_fields).contains(key.str())) {
                fail("PKG0007", "unsupported locked package metadata");
            }
        }
        // H5.3a slice 2 trust boundary (a checked-in lock may be hostile): `features` is a
        // bounded array of feature-name spellings; the value is never echoed. Whether it matches
        // the manifests' resolution is the locked_graph comparison below.
        if (selection->contains("features")) {
            const auto* names = (*selection)["features"].as_array();
            if (!names || names->size() > crux::max_build_features ||
                !std::all_of(names->begin(), names->end(), [](const toml::node& name) {
                    const auto* text = name.as_string();
                    return text && crux::valid_build_name(text->get());
                })) {
                fail("PKG0007", "locked package features must be an array of at most " +
                                    std::to_string(crux::max_build_features) + " feature names");
            }
        }
        // Filled in place: a moved LockedEntry would instantiate its implicit move constructor,
        // which can throw under MSVC (std::map's move constructor allocates a head node).
        const auto id = required(*selection, "id");
        const auto [slot, inserted] = entries.try_emplace(id);
        if (!inserted) {
            fail("PKG0007", "duplicate locked package identity");
        }
        auto& row = slot->second;
        row.id = id;
        row.name = required(*selection, "name");
        row.version = required(*selection, "version");
        row.declaration = required(*selection, "declaration");
        if (from_git) {
            // RF2.c PK.1 trust boundary: a checked-in lock may be hostile. The URL / rev pass
            // the manifest's checks and the checksum is a BLAKE3 hex digest; nothing is fetched
            // until a loaded manifest declares this (url, rev) (the load walk below).
            row.git = required(*selection, "git");
            row.rev = required(*selection, "rev");
            row.checksum = required(*selection, "checksum");
            if (!valid_git_url(row.git) || !valid_git_rev(row.rev) ||
                !valid_lock_checksum(row.checksum)) {
                fail("PKG0007", "invalid locked git source: " + shown_key(row.id));
            }
            // `subdir`: a package nested in a multi-package repository (absent at its root).
            if (selection->contains("subdir")) {
                row.subdir = required(*selection, "subdir");
                if (!locked_subdir(row.subdir)) {
                    fail("PKG0007", "invalid locked git subdirectory: " + shown_key(row.id));
                }
            }
            const std::string tag_err = "invalid locked git tag: " + shown_key(row.id);
            row.git_tags = read_lock_git_refs(*selection, "tag", "tags", tag_err.c_str());
            const std::string branch_err = "invalid locked git branch: " + shown_key(row.id);
            row.git_branches =
                read_lock_git_refs(*selection, "branch", "branches", branch_err.c_str());
            if (!git_sources.insert({row.git, row.rev, row.subdir}).second) {
                fail("PKG0007", "the lock duplicates one git package source");
            }
        } else {
            row.path = required(*selection, "path");
        }
        if (!row.id.starts_with("p_") || !lock_digest(std::string_view(row.id).substr(2))) {
            fail("PKG0007", "invalid locked package identity: " + shown_key(row.id));
        }
        if (!lock_digest(row.declaration)) {
            fail("PKG0007", "invalid locked declaration digest: " + shown_key(row.id));
        }
        if (!from_git) {
            row.selected = locked_path(eff_logical_root, row.path);
            if (!paths.insert(row.selected).second) {
                fail("PKG0007", "the lock duplicates one local package source");
            }
            try {
                const fs::path recorded(row.path);
                if (recorded.has_root_path()) {
                    row.logical_selected = row.selected;
                } else {
                    row.logical_selected = normalize_logical(eff_logical_root / recorded);
                    if (row.logical_selected.lexically_relative(eff_logical_root).empty()) {
                        row.logical_selected = row.selected;
                    }
                }
            } catch (const std::system_error&) {
                fail("PKG0007", "invalid locked package path");
            }
        }
        const auto* dependencies = (*selection)["dependencies"].as_table();
        if (!dependencies) {
            fail("PKG0007", "locked dependency edges must be a table");
        }
        for (const auto& [alias, target] : *dependencies) {
            auto selected = target.value<std::string>();
            if (!valid_alias(std::string(alias.str())) || !selected) {
                fail("PKG0007", "invalid locked dependency edge");
            }
            row.edges.emplace(alias.str(), *selected);
        }
    }
    for (size_t k = 0; k < roots.size(); ++k) {
        const auto& selects = members.empty() ? root : members[k];
        if (!entries.contains(roots[k]) || !entries.at(roots[k]).git.empty() ||
            entries.at(roots[k]).selected != selects) {
            if (!members.empty()) {
                return {}; // the workspace's member list changed since the lock was written
            }
            fail("PKG0007", "lock root does not select the current project");
        }
    }
    // Reachability over the lock alone (no package loaded yet).
    std::set<std::string> reached(roots.begin(), roots.end());
    for (std::vector<std::string> work = roots; !work.empty();) {
        const auto id = work.back();
        work.pop_back();
        for (const auto& [alias, target] : entries.at(id).edges) {
            (void)alias;
            if (!entries.contains(target)) {
                fail("PKG0007", "lock refers to an unavailable package identity: " + target);
            }
            if (reached.insert(target).second) {
                work.push_back(target);
            }
        }
    }
    if (reached.size() != entries.size()) {
        for (const auto& [id, unused] : entries) {
            (void)unused;
            if (!reached.contains(id)) {
                fail("PKG0007", "lock contains a package unreachable from its root: " + id);
            }
        }
    }
    Graph graph;
    graph.root = root;
    graph.logical_root = eff_logical_root;
    graph.entry = entry;
    if (!members.empty()) {
        graph.members = roots;
    }
    std::set<std::string> queued(roots.begin(), roots.end());
    for (std::vector<std::string> work = roots; !work.empty();) {
        const auto id = work.back();
        work.pop_back();
        auto& row = entries.at(id);
        if (!row.git.empty()) {
            // RF2.c PK.1: the checkout's content must be what the lock pins, checked before any
            // file of it (its manifest included) is read.
            const auto checkout = git_checkout(row.git, row.rev, git_fetch);
            if (git_origin(checkout)->checksum != row.checksum) {
                fail("PKG0007", "git dependency content does not match its crux.lock checksum: " +
                                    row.git + " " + row.rev);
            }
            row.selected = row.subdir.empty() ? checkout : contained(checkout, row.subdir);
            row.logical_selected = row.selected;
            std::error_code missing;
            if (!fs::is_directory(row.selected, missing)) {
                fail("PKG0007",
                     "locked git subdirectory is not in the checkout: " + shown_key(row.id));
            }
        }
        bool stale = false;
        const GitResolverFn resolver =
            [&](const std::string&, const std::string& alias,
                const GitDepSpec& spec) -> std::optional<GitResolvedChoice> {
            const auto edge = row.edges.find(alias);
            if (edge == row.edges.end()) {
                stale = true;
                return std::nullopt;
            }
            const auto& target = entries.at(edge->second);
            const auto has_tag = [&](const std::string& t) {
                return std::find(target.git_tags.begin(), target.git_tags.end(), t) !=
                       target.git_tags.end();
            };
            const auto has_branch = [&](const std::string& b) {
                return std::find(target.git_branches.begin(), target.git_branches.end(), b) !=
                       target.git_branches.end();
            };
            std::string matched_version_tag;
            if (!spec.version.empty()) {
                const std::string& pkg_hint = spec.package.empty() ? target.name : spec.package;
                const bool pkg_only = has_package_semver_tags(target.git_tags, pkg_hint);
                if (!spec.package.empty()) {
                    for (const auto& t : target.git_tags) {
                        if (tag_matches_semver_reqs(t, {spec.version}, pkg_hint, pkg_only)) {
                            matched_version_tag = t;
                            break;
                        }
                    }
                } else {
                    const auto sub_base = git_subdir_basename(spec.subdir);
                    if (!sub_base.empty()) {
                        for (const auto& t : target.git_tags) {
                            if (tag_matches_semver_reqs(t, {spec.version}, sub_base, true)) {
                                matched_version_tag = t;
                                break;
                            }
                        }
                    }
                    if (matched_version_tag.empty()) {
                        for (const auto& t : target.git_tags) {
                            if (tag_matches_semver_reqs(t, {spec.version}, "", false)) {
                                matched_version_tag = t;
                                break;
                            }
                        }
                    }
                    if (matched_version_tag.empty()) {
                        for (const auto& t : target.git_tags) {
                            if (tag_matches_semver_reqs(t, {spec.version}, pkg_hint, pkg_only)) {
                                matched_version_tag = t;
                                break;
                            }
                        }
                    }
                }
            }
            if (target.git != spec.url || (spec.package.empty() && target.subdir != spec.subdir) ||
                (!spec.rev.empty() && !target.rev.starts_with(spec.rev)) ||
                (!spec.tag.empty() && !has_tag(spec.tag)) ||
                (!spec.branch.empty() && !has_branch(spec.branch)) ||
                (!spec.version.empty() && matched_version_tag.empty()) ||
                (!spec.package.empty() && target.name != spec.package)) {
                stale = true;
                return std::nullopt;
            }
            return GitResolvedChoice{target.rev, target.subdir, true, matched_version_tag};
        };
        auto package = package_at(row.selected, root, row.logical_selected, eff_logical_root,
                                  nullptr, &resolver);
        if (stale || package.id != id || package.name != row.name ||
            package.version != row.version || package.declaration != row.declaration ||
            package.requirements.size() != row.edges.size()) {
            return {};
        }
        for (const auto& [alias, requirement] : package.requirements) {
            const auto edge = row.edges.find(alias);
            if (edge == row.edges.end()) {
                return {};
            }
            const auto& target = entries.at(edge->second);
            // Checked before the target loads: only declared paths are ever opened.
            const bool same_source = requirement.git.empty()
                                         ? target.git.empty() && target.selected == requirement.path
                                         : target.git == requirement.git &&
                                               target.rev == requirement.rev &&
                                               target.subdir == requirement.subdir;
            if (!same_source || (requirement.git.empty() && !requirement.version.empty() &&
                                 target.version != requirement.version)) {
                return {};
            }
            if (queued.insert(edge->second).second) {
                work.push_back(edge->second);
            }
        }
        package.dependencies = row.edges;
        graph.packages.emplace(id, std::move(package));
    }
    std::set<std::string> has_package_selector;
    for (const auto& [pkg_id, pkg] : graph.packages) {
        (void)pkg_id;
        for (const auto& [alias, dep] : pkg.requirements) {
            if (!dep.git.empty() && !dep.git_package.empty()) {
                has_package_selector.insert(pkg.dependencies.at(alias));
            }
        }
    }
    for (auto& [pkg_id, pkg] : graph.packages) {
        (void)pkg_id;
        for (auto& [alias, dep] : pkg.requirements) {
            if (!dep.is_git_source || dep.version.empty() || !dep.git_package.empty()) {
                continue;
            }
            const auto& target_id = pkg.dependencies.at(alias);
            const auto& target_entry = entries.at(target_id);
            const bool use_pkg = has_package_selector.contains(target_id);
            if (use_pkg && !has_package_semver_tags(target_entry.git_tags, target_entry.name)) {
                continue;
            }
            const std::string_view pkg_hint =
                use_pkg ? std::string_view(target_entry.name) : std::string_view{};
            if (tag_matches_semver_reqs(dep.resolved_tag, {dep.version}, pkg_hint, use_pkg)) {
                continue;
            }
            const auto sub_base = git_subdir_basename(dep.subdir);
            if (!use_pkg && !sub_base.empty() &&
                tag_matches_semver_reqs(dep.resolved_tag, {dep.version}, sub_base, true)) {
                continue;
            }
            std::string matched_tag;
            if (!use_pkg && !sub_base.empty()) {
                for (const auto& t : target_entry.git_tags) {
                    if (tag_matches_semver_reqs(t, {dep.version}, sub_base, true)) {
                        matched_tag = t;
                        break;
                    }
                }
            }
            if (matched_tag.empty()) {
                for (const auto& t : target_entry.git_tags) {
                    if (tag_matches_semver_reqs(t, {dep.version}, pkg_hint, use_pkg)) {
                        matched_tag = t;
                        break;
                    }
                }
            }
            if (matched_tag.empty()) {
                return {};
            }
            dep.resolved_tag = std::move(matched_tag);
        }
    }
    populate_git_package_selectors(graph);
    validate_cycle(graph);
    // D791 / VG G3a: `[[c_import]]` and `[[c_source]]` rows are build outputs, not selections.
    auto selections = data;
    selections.erase("c_import");
    selections.erase("c_source");
    selections.erase("link_library"); // CI.2
    if (selections != locked_graph(graph)) {
        fail("PKG0007", "locked metadata is inconsistent with its declared selections");
    }
    if (locked && !offline) {
        std::map<std::pair<std::string, std::string>, std::string> checked_tags;
        for (const auto& [pkg_id, pkg] : graph.packages) {
            (void)pkg_id;
            for (const auto& [alias, req] : pkg.requirements) {
                if (req.git.empty()) {
                    continue;
                }
                const auto& target = graph.packages.at(pkg.dependencies.at(alias));
                const std::string tag_name = !req.git_tag.empty()   ? req.git_tag
                                             : !req.version.empty() ? req.resolved_tag
                                                                    : std::string{};
                if (tag_name.empty()) {
                    continue;
                }
                const auto key = std::pair{req.git, tag_name};
                auto it = checked_tags.find(key);
                if (it == checked_tags.end()) {
                    std::string remote_rev;
                    try {
                        remote_rev = git_resolve_tag(req.git, tag_name, GitFetch::allowed);
                    } catch (const Error& err) {
                        if (err.code == "PKG0002") {
                            fail("PKG0007", "git tag '" + tag_name + "' for " + req.git +
                                                " no longer resolves to locked rev " + target.rev +
                                                "; run " + std::string(invoked_brand_cli()) +
                                                " update");
                        }
                        throw;
                    }
                    it = checked_tags.emplace(key, std::move(remote_rev)).first;
                }
                if (it->second != target.rev) {
                    fail("PKG0007", "git tag '" + tag_name + "' for " + req.git + " moved from " +
                                        target.rev + " to " + it->second + "; run " +
                                        std::string(invoked_brand_cli()) + " update to refresh " +
                                        lock_path(graph.root).filename().string());
                }
            }
        }
    }
    graph.reused_lock = true;
    return graph;
}
} // namespace

FeatureSets resolve_features(const Graph& graph, const FeatureRequest& root) {
    // H5.3a slice 2 (spec 16 rule 4): per package the union of what every dependent asks for
    // (its requirement's `features`, plus `default` unless that requirement sets
    // `default_features = false`) and the root request, closed over `[features]` entries
    // (`dep/feature` enables a feature of that dependency). Sets keep cyclic tables finite;
    // each (package, feature) is visited once, so the walk is O(feature edges).
    std::map<std::string, std::set<std::string>> enabled;
    std::set<std::string> defaults;
    std::vector<std::pair<std::string, std::string>> work;
    const auto enable = [&](const std::string& id, const std::string& name, const char* asked) {
        const auto& package = graph.packages.at(id);
        if (!package.features.contains(name)) {
            std::string message = asked;
            message += " feature '";
            message += name; // spelling checked at parse (valid_build_name)
            message += "' that package ";
            message += package.name;
            message += " does not declare in [features]";
            fail("PKG0001", message);
        }
        if (enabled[id].insert(name).second) {
            work.emplace_back(id, name);
        }
    };
    const auto request_defaults = [&](const std::string& id) {
        if (defaults.insert(id).second) {
            for (const auto& name : graph.packages.at(id).default_features) {
                work.emplace_back(id, "\x01" + name); // resolved below like an entry
            }
        }
    };
    const auto& entry = graph.packages.at(graph.entry);
    for (const auto& name : root.features) {
        enable(graph.entry, name, "--features names a");
    }
    if (root.all) {
        for (const auto& [name, unused] : entry.features) {
            enable(graph.entry, name, "--all-features names a");
        }
    }
    if (root.defaults) {
        request_defaults(graph.entry);
    }
    for (const auto& [id, package] : graph.packages) {
        for (const auto& [alias, requirement] : package.requirements) {
            const auto target = package.dependencies.find(alias);
            if (target == package.dependencies.end()) {
                continue;
            }
            for (const auto& name : requirement.features) {
                enable(target->second, name, "a [dependencies] entry requests a");
            }
            if (requirement.default_features) {
                request_defaults(target->second);
            }
        }
    }
    // An entry of a feature (or of `default`, marked \x01) of package `id`: a local feature or
    // `dep/feature` through the package's dependency key.
    const auto entry_of = [&](const std::string& id, const std::string& text) {
        const auto& package = graph.packages.at(id);
        if (const auto slash = text.find('/'); slash != std::string::npos) {
            const auto dependency = package.dependencies.at(text.substr(0, slash));
            enable(dependency, text.substr(slash + 1), "a [features] entry names a");
        } else {
            enable(id, text, "a [features] entry names a");
        }
    };
    while (!work.empty()) {
        auto [id, name] = std::move(work.back());
        work.pop_back();
        if (name.starts_with('\x01')) {
            entry_of(id, name.substr(1));
            continue;
        }
        for (const auto& text : graph.packages.at(id).features.at(name)) {
            entry_of(id, text);
        }
    }
    FeatureSets result;
    for (const auto& [id, names] : enabled) {
        result[id].assign(names.begin(), names.end());
    }
    return result;
}

bool valid_alias(const std::string& value) {
    if (value.empty() || !((value[0] >= 'a' && value[0] <= 'z') ||
                           (value[0] >= 'A' && value[0] <= 'Z') || value[0] == '_')) {
        return false;
    }
    static const std::set<std::string> reserved = {
        "module",   "import", "as",        "fn",   "struct", "enum",  "let",
        "var",      "return", "if",        "else", "while",  "for",   "break",
        "continue", "move",   "own",       "new",  "drop",   "defer", "discard",
        "try",      "fails",  "match",     "pub",  "public", "true",  "false",
        "null",     "unsafe", "interface", "impl", "const",  "std"};
    return !reserved.contains(value) && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    });
}
std::optional<fs::path> find_manifest_file(const fs::path& directory) {
    return manifest_in(directory);
}
bool is_clynx_project(const fs::path& directory) {
    const auto found = manifest_in(directory);
    return found && found->filename() == "clynx.toml";
}
std::string state_dir_name(const fs::path& root) {
    return is_clynx_project(root) ? ".clynx" : ".crux";
}
fs::path lock_path(const fs::path& scope_root) {
    return scope_root / (is_clynx_project(scope_root) ? "clynx.lock" : "crux.lock");
}
fs::path discover(const fs::path& start, fs::path* logical_out) {
    auto root = normalize_logical(start);
    if (!fs::exists(root)) {
        fail("PKG0002", "requested manifest/directory does not exist: " + root.string());
    }
    if (fs::is_regular_file(root)) {
        const auto name = root.filename().string();
        if (name != "clynx.toml" && name != "crux.toml") {
            fail("PKG0001",
                 "--manifest-path must name clynx.toml, crux.toml, or their containing directory");
        }
        root = root.parent_path();
    }
    for (;;) {
        if (manifest_in(root)) {
            if (logical_out) {
                *logical_out = root;
            }
            return fs::canonical(root);
        }
        if (root == root.parent_path()) {
            fail("PKG0002", "no clynx.toml or crux.toml found; create a project with " +
                                std::string(invoked_brand_cli()) + " new NAME");
        }
        root = root.parent_path();
    }
}
namespace {
// Tool and dependency trees a source walk never enters (hidden directories are skipped too).
const std::set<std::string>& unowned_directories() {
    static const std::set<std::string> names = {
        "third_party", "vendor", "build", "build-release", "build-linux", "build-linux-release"};
    return names;
}
// Regular .cx files under `directory`, in sorted order. Links are neither followed nor
// formatted (a rename would replace the link), and `package_root`, when given, keeps the walk
// inside that package: a nested directory with its own manifest is another package.
void collect_sources(const fs::path& directory, const fs::path* package_root,
                     std::set<fs::path>& sources) {
    if (!fs::is_directory(directory)) {
        return;
    }
    for (auto iterator = fs::recursive_directory_iterator(directory);
         iterator != fs::recursive_directory_iterator(); ++iterator) {
        const auto& entry = *iterator;
        const auto own = entry.symlink_status().type();
        if (own == fs::file_type::directory) {
            const auto name = entry.path().filename().string();
            if (name.starts_with('.') || unowned_directories().contains(name) ||
                (package_root && entry.path() != *package_root && has_manifest(entry.path()))) {
                iterator.disable_recursion_pending();
            }
            continue;
        }
        if (own == fs::file_type::regular && entry.path().extension() == ".cx") {
            sources.insert(entry.path().lexically_normal());
        }
    }
}
} // namespace
std::vector<fs::path> package_sources(const fs::path& root) {
    const auto package = package_at(root, root, {}, {}, nullptr, nullptr, false);
    std::set<fs::path> sources;
    for (const auto& directory : {package.source_root, root / "tests", root / "examples"}) {
        collect_sources(directory, &root, sources);
    }
    if (fs::is_regular_file(package.entry) && package.entry.extension() == ".cx") {
        sources.insert(package.entry.lexically_normal());
    }
    return {sources.begin(), sources.end()};
}
std::vector<fs::path> module_sources(const Package& package) {
    std::set<fs::path> sources;
    collect_sources(package.source_root, &package.root, sources);
    // A source root that is the package root also holds the tests and examples, which are
    // programs of their own, not modules of the package.
    if (fs::is_directory(package.source_root) &&
        fs::equivalent(package.source_root, package.root)) {
        for (const auto& name : {"tests", "examples"}) {
            const auto skipped = (package.root / name).lexically_normal();
            std::erase_if(sources, [&](const fs::path& file) {
                return std::mismatch(skipped.begin(), skipped.end(), file.begin(), file.end())
                           .first == skipped.end();
            });
        }
    }
    return {sources.begin(), sources.end()};
}
std::vector<fs::path> directory_sources(const fs::path& directory) {
    std::set<fs::path> sources;
    collect_sources(directory, nullptr, sources);
    return {sources.begin(), sources.end()};
}
namespace {
// D-B20 workspaces: `[workspace] members = ["dir", ..]` in a root manifest (with or without its
// own `[package]`) shares one crux.lock at the workspace root across the members.
struct Workspace {
    fs::path root;                 // canonical; holds crux.lock
    std::vector<fs::path> members; // canonical member roots, the root package (if any) first
    bool virtual_root = false;     // no `[package]` at the root
};
// The `[workspace]` of the manifest in `directory`, checked: only `members`, each a relative
// directory inside the root (`contained`: no absolute path, no escape through `..` or links)
// holding a crux.toml without its own `[workspace]`, no repeats. Values are never echoed.
std::optional<Workspace> workspace_at(const fs::path& directory) {
    const auto manifest = manifest_in(directory);
    if (!manifest) {
        return std::nullopt;
    }
    const auto data = document(*manifest);
    if (!data.contains("workspace")) {
        return std::nullopt;
    }
    const auto* table = data["workspace"].as_table();
    if (!table) {
        fail("PKG0001", "[workspace] must be a table");
    }
    for (const auto& [key, unused] : *table) {
        (void)unused;
        if (key.str() != "members") {
            fail("PKG0001", "unsupported [workspace] key: " + shown_key(key.str()));
        }
    }
    const auto* listed = (*table)["members"].as_array();
    if (!listed) {
        fail("PKG0001", "[workspace] members must be an array of relative package directories");
    }
    Workspace workspace;
    workspace.root = fs::canonical(directory);
    workspace.virtual_root = !data.contains("package");
    if (!workspace.virtual_root) {
        workspace.members.push_back(workspace.root);
    }
    std::set<fs::path> seen(workspace.members.begin(), workspace.members.end());
    for (size_t k = 0; k < listed->size(); ++k) {
        const auto relative = (*listed)[k].value<std::string>();
        const auto where = "[workspace] member " + std::to_string(k + 1);
        if (!relative || relative->empty()) {
            fail("PKG0001", where + " must be a relative package directory");
        }
        auto member = contained(workspace.root, *relative);
        const auto member_manifest = manifest_in(member);
        if (!member_manifest) {
            fail("PKG0002", where + " has no clynx.toml or crux.toml");
        }
        member = fs::canonical(member);
        if (!seen.insert(member).second) {
            fail("PKG0001", where + " repeats a member or names the workspace root");
        }
        if (document(*member_manifest).contains("workspace")) {
            fail("PKG0001", where + " declares its own [workspace]; workspaces do not nest");
        }
        workspace.members.push_back(member);
    }
    if (workspace.members.empty()) {
        fail("PKG0001", "a [workspace] without its own [package] needs at least one member");
    }
    return workspace;
}
fs::path locate_git_package(const fs::path& checkout, const std::string& package_name,
                            const std::string& url) {
    std::vector<fs::path> matches;
    const auto check_manifest = [&](const fs::path& dir, const fs::path& manifest) {
        const auto data = document(manifest);
        if (const auto* pkg = data["package"].as_table()) {
            const auto name = (*pkg)["name"].value<std::string>();
            if (name && *name == package_name) {
                matches.push_back(fs::canonical(dir));
            }
        }
    };
    const auto root_manifest = manifest_in(checkout);
    if (root_manifest && document(*root_manifest).contains("workspace")) {
        const auto ws = workspace_at(checkout);
        for (const auto& member : ws->members) {
            if (const auto m = manifest_in(member)) {
                check_manifest(member, *m);
            }
        }
    } else {
        struct Entry {
            fs::path dir;
            unsigned depth;
        };
        std::vector<Entry> work{{checkout, 0}};
        size_t seen_manifests = 0;
        while (!work.empty()) {
            auto [dir, depth] = std::move(work.back());
            work.pop_back();
            if (const auto m = manifest_in(dir)) {
                if (++seen_manifests > 256) {
                    std::string msg = "git repository ";
                    msg += url;
                    msg += " exceeds 256 package manifests while searching for '";
                    msg += package_name;
                    msg += '\'';
                    fail("PKG0001", msg);
                }
                check_manifest(dir, *m);
            }
            if (depth >= 8) {
                continue;
            }
            std::error_code ec;
            std::vector<fs::path> children;
            for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator();
                 it.increment(ec)) {
                const auto st = it->symlink_status(ec);
                if (ec || st.type() != fs::file_type::directory) {
                    continue;
                }
                const auto name = it->path().filename().string();
                if (name.starts_with('.') || unowned_directories().contains(name) ||
                    name == "tests" || name == "examples") {
                    continue;
                }
                children.push_back(it->path());
            }
            std::sort(children.rbegin(), children.rend());
            for (auto& child : children) {
                work.push_back({std::move(child), depth + 1});
            }
        }
    }
    if (matches.empty()) {
        fail("PKG0001",
             "git repository " + url + " contains no package named '" + package_name + "'");
    }
    if (matches.size() > 1) {
        fail("PKG0001",
             "git repository " + url + " contains multiple packages named '" + package_name + "'");
    }
    return matches.front();
}
std::map<std::pair<std::string, std::string>, GitKeepPin>
extract_lock_pins(const toml::table& lock_data, const fs::path& scope_root,
                  const fs::path& scope_logical_root, const fs::path& root,
                  const std::string& exclude_alias = {}, std::string* excluded_rev_out = nullptr) {
    std::map<std::pair<std::string, std::string>, GitKeepPin> pins;
    const auto* rows = lock_data["packages"].as_array();
    if (!rows) {
        return pins;
    }
    std::optional<std::pair<std::string, std::string>> excluded_source;
    std::map<std::string, const toml::table*> by_id;
    for (const auto& node : *rows) {
        if (const auto* row = node.as_table()) {
            if (const auto id = (*row)["id"].value<std::string>()) {
                by_id.emplace(*id, row);
            }
        }
    }
    if (!exclude_alias.empty()) {
        const auto root_rel = portable(normalize_logical(root), scope_logical_root);
        for (const auto& node : *rows) {
            const auto* row = node.as_table();
            if (!row ||
                (*row)["source"].value<std::string>() != std::optional<std::string>("path")) {
                continue;
            }
            const auto p = (*row)["path"].value<std::string>();
            if (!p || (*p != root_rel && !(root == scope_root && *p == "."))) {
                continue;
            }
            if (const auto* deps = (*row)["dependencies"].as_table()) {
                if (const auto target_id = (*deps)[exclude_alias].value<std::string>()) {
                    if (auto it = by_id.find(*target_id); it != by_id.end()) {
                        const auto g = (*it->second)["git"].value<std::string>();
                        const auto r = (*it->second)["rev"].value<std::string>();
                        const auto s = (*it->second)["subdir"].value<std::string>().value_or("");
                        if (g && r) {
                            excluded_source = std::pair{*g, s};
                            if (excluded_rev_out) {
                                *excluded_rev_out = *r;
                            }
                        }
                    }
                }
            }
        }
    }
    std::set<std::pair<std::string, std::string>> dup_pkg_keys;
    for (const auto& node : *rows) {
        const auto* row = node.as_table();
        if (!row || (*row)["source"].value<std::string>() != std::optional<std::string>("git")) {
            continue;
        }
        const auto git = (*row)["git"].value<std::string>();
        const auto rev = (*row)["rev"].value<std::string>();
        const auto name = (*row)["name"].value<std::string>().value_or("");
        const auto subdir = (*row)["subdir"].value<std::string>().value_or("");
        if (!git || !rev || !valid_git_url(*git) || !valid_git_rev(*rev) ||
            (!subdir.empty() && !locked_subdir(subdir))) {
            continue;
        }
        if (excluded_source && *excluded_source == std::pair{*git, subdir}) {
            continue;
        }
        std::vector<std::string> tags;
        std::vector<std::string> branches;
        try {
            tags = read_lock_git_refs(*row, "tag", "tags", "invalid locked git tag");
            branches = read_lock_git_refs(*row, "branch", "branches", "invalid locked git branch");
        } catch (const Error&) {
            continue;
        }
        GitKeepPin pin{*rev, name, std::move(tags), std::move(branches)};
        pins[{*git, subdir.empty() ? std::string{} : "subdir:" + subdir}] = pin;
        if (!name.empty()) {
            const auto pk = std::pair{*git, "pkg:" + name};
            if (pins.contains(pk)) {
                dup_pkg_keys.insert(pk);
            } else {
                pins.emplace(pk, pin);
            }
        }
    }
    for (const auto& pk : dup_pkg_keys) {
        pins.erase(pk);
    }
    return pins;
}
// The workspace the package at `root` belongs to: its own `[workspace]`, else the nearest
// ancestor manifest with a `[workspace]`, when that one lists it (an unlisted package stays
// standalone, with its own lock). An ancestor manifest that is broken (bad TOML, a bad
// `[workspace]`) fails only a package it may list; for any other package it is someone else's
// file (PK.1 review): see `broken_ancestor`.
enum class BrokenAncestor { may_list, not_a_workspace, lists_others };
BrokenAncestor broken_ancestor(const fs::path& ancestor, const fs::path& root) {
    const auto manifest = manifest_in(ancestor);
    if (!manifest) {
        return BrokenAncestor::not_a_workspace;
    }
    toml::table data;
    try {
        data = document(*manifest);
    } catch (const Error&) {
        // Unparsable: only a file that mentions a workspace could have been meant as one.
        const auto input = read_bounded(*manifest, metadata_size_limit());
        return input.status == BoundedRead::Ok && input.text.find("workspace") == std::string::npos
                   ? BrokenAncestor::not_a_workspace
                   : BrokenAncestor::may_list;
    }
    const auto* listed = data["workspace"]["members"].as_array();
    if (!listed) {
        return BrokenAncestor::may_list; // no member list to read
    }
    for (const auto& item : *listed) {
        const auto relative = item.value<std::string>();
        std::error_code error;
        if (!relative || (!relative->empty() &&
                          fs::weakly_canonical(ancestor / *relative, error) == root && !error)) {
            return BrokenAncestor::may_list;
        }
    }
    return BrokenAncestor::lists_others;
}
std::optional<Workspace> workspace_of(const fs::path& root) {
    if (auto own = workspace_at(root)) {
        return own;
    }
    for (auto at = root.parent_path();; at = at.parent_path()) {
        std::optional<Workspace> found;
        try {
            found = workspace_at(at);
        } catch (const Error&) {
            switch (broken_ancestor(at, root)) {
            case BrokenAncestor::may_list:
                throw;
            case BrokenAncestor::lists_others:
                return std::nullopt; // the nearest workspace decides, as for a valid one
            case BrokenAncestor::not_a_workspace:
                break;
            }
        }
        if (found) {
            const auto& members = found->members;
            if (std::find(members.begin(), members.end(), root) != members.end()) {
                return found;
            }
            return std::nullopt;
        }
        if (!at.has_relative_path() || at == at.parent_path()) {
            return std::nullopt;
        }
    }
}
// Where the lock lives and which member roots it covers (none outside a workspace).
struct LockScope {
    std::optional<Workspace> workspace;
    fs::path root;
    fs::path logical_root;
    std::vector<fs::path> members;
    std::vector<fs::path> logical_members;
};
LockScope lock_scope(const fs::path& root, const fs::path& logical_root = {}) {
    LockScope scope{workspace_of(root), root, {}, {}, {}};
    const fs::path eff_logical =
        logical_root.empty() ? normalize_logical(root) : normalize_logical(logical_root);
    if (!scope.workspace) {
        scope.logical_root = eff_logical;
        return scope;
    }
    scope.root = scope.workspace->root;
    scope.members = scope.workspace->members;
    fs::path ws_logical = normalize_logical(scope.root);
    if (scope.root == root) {
        ws_logical = eff_logical;
    } else if (eff_logical != normalize_logical(root)) {
        size_t steps = 0;
        for (fs::path p = root; p != scope.root && p != p.parent_path(); p = p.parent_path()) {
            ++steps;
        }
        fs::path candidate = eff_logical;
        for (size_t s = 0; s < steps && candidate != candidate.parent_path(); ++s) {
            candidate = candidate.parent_path();
        }
        std::error_code ec;
        if (fs::canonical(candidate, ec) == scope.root && !ec) {
            ws_logical = normalize_logical(candidate);
        }
    }
    scope.logical_root = ws_logical;
    for (const auto& m : scope.members) {
        const auto rel = m.lexically_relative(scope.root);
        scope.logical_members.push_back(rel.empty() ? normalize_logical(m)
                                                    : normalize_logical(ws_logical / rel));
    }
    return scope;
}
// The graph one command sees: in a workspace, the member at `root` as entry and only what it
// reaches (other members are not built); at a virtual root, the whole workspace (fetch only).
// Narrows `graph` in place (Graph is copy-only: see project.hpp).
void member_view(Graph& graph, const fs::path& root, const LockScope& scope) {
    if (!scope.workspace) {
        return;
    }
    const auto& members = scope.members;
    const auto at = std::find(members.begin(), members.end(), root);
    if (at == members.end()) {
        graph.virtual_root = true;
        return;
    }
    graph.entry = graph.members.at(static_cast<size_t>(at - members.begin()));
    std::set<std::string> reached{graph.entry};
    for (std::vector<std::string> work{graph.entry}; !work.empty();) {
        const auto id = work.back();
        work.pop_back();
        for (const auto& [alias, target] : graph.packages.at(id).dependencies) {
            (void)alias;
            if (reached.insert(target).second) {
                work.push_back(target);
            }
        }
    }
    std::erase_if(graph.packages, [&](const auto& item) { return !reached.contains(item.first); });
}
void refuse_virtual_root(const LockScope& scope, const fs::path& root, const char* command) {
    if (scope.workspace && scope.workspace->virtual_root && root == scope.workspace->root) {
        const std::string mname =
            manifest_in(root) ? manifest_in(root)->filename().string() : std::string("clynx.toml");
        fail("PKG0001", std::string(command) +
                            " needs a package; run it in a workspace member (--manifest-path "
                            "MEMBER/" +
                            mname + ")");
    }
}
} // namespace

bool virtual_workspace_root(const fs::path& root) {
    const auto workspace = workspace_of(root);
    return workspace && workspace->virtual_root && root == workspace->root;
}
std::optional<fs::path> configured_build_dir(const fs::path& root) {
    const auto canonical_root = fs::canonical(root);
    const auto manifest = manifest_in(canonical_root);
    if (!manifest) {
        return std::nullopt;
    }
    const auto data = document(*manifest);
    Package package;
    parse_build_table(data, canonical_root, package);
    if (package.build_dir_path.empty()) {
        return std::nullopt;
    }
    return package.build_dir_path;
}
Graph resolve(const fs::path& root, bool locked, bool prepare, bool offline,
              const fs::path& logical_root) {
    git_fetch = !prepare ? GitFetch::unprepared : offline ? GitFetch::offline : GitFetch::allowed;
    const auto scope = lock_scope(root, logical_root);
    const auto lock = lock_path(scope.root);
    if (is_clynx_project(scope.root) && !fs::is_regular_file(lock) &&
        fs::is_regular_file(scope.root / "crux.lock") && (locked || !prepare)) {
        fail("PKG0007", "missing clynx.lock (legacy crux.lock found); run clynx migrate or "
                        "clynx fetch");
    }
    if (fs::is_regular_file(lock)) {
        auto data = document(lock);
        check_lock_format(data, lock);
        if (auto graph = locked_selection(scope.root, data, scope.members, scope.logical_root,
                                          locked, offline)) {
            member_view(*graph, root, scope);
            return *graph;
        }
        if (locked || !prepare) {
            fail("PKG0007", "lockfile is stale; run " + std::string(invoked_brand_cli()) +
                                " fetch without --locked to resolve the declaration change");
        }
        const auto kept_pins = extract_lock_pins(data, scope.root, scope.logical_root, root);
        auto graph = fresh_graph(scope.root, nullptr, scope.members, {}, scope.logical_root,
                                 scope.logical_members, &kept_pins);
        write_metadata(lock, text(with_c_import_rows(locked_graph(graph), data)));
        member_view(graph, root, scope);
        return graph;
    }
    if (locked) {
        fail("PKG0007", "missing " + lock.filename().string() + "; run " +
                            std::string(invoked_brand_cli()) + " fetch before using --locked");
    }
    auto graph = fresh_graph(scope.root, nullptr, scope.members, {}, scope.logical_root,
                             scope.logical_members);
    if (!prepare && graph.packages.size() > 1) {
        fail("PKG0007", "dependencies are not prepared; run " + std::string(invoked_brand_cli()) +
                            " fetch explicitly before checking");
    }
    if (prepare) {
        write_metadata(lock, text(locked_graph(graph)));
    }
    member_view(graph, root, scope);
    return graph;
}
fs::path c_import_output(const fs::path& root, const CImport& import) {
    auto path = root / state_dir_name(root) / "c-import";
    const auto segments = c_import_segments(import.module);
    for (const auto& segment : segments) {
        path /= segment;
    }
    if (segments.size() == 1) {
        path /= "lib";
    }
    path += ".cx";
    return path;
}
std::string c_import_module_declaration(const CImport& import) {
    const auto pos = import.module.find("::");
    return pos == std::string::npos ? import.module : import.module.substr(pos + 2);
}
fs::path c_import_vendored(const fs::path& root, const CImport& import) {
    auto path = root / "vendor" / "c-import";
    for (const auto& segment : c_import_segments(import.module)) {
        path /= segment;
    }
    path += ".cx";
    return path;
}
bool c_import_is_vendored(const fs::path& root, const CImport& import) {
    std::error_code error;
    return fs::is_directory(root / "vendor" / "c-import" / c_import_segments(import.module).front(),
                            error);
}
namespace {
constexpr std::string_view c_import_lock_key = "c_import";
bool lower_hex64(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}
// D791 trust boundary: crux.lock is checked in and may be hand edited or hostile.
std::vector<CImportLock> c_import_rows(const toml::table& data) {
    std::vector<CImportLock> rows;
    const auto* node = data.get(c_import_lock_key);
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list) {
        fail("PKG0007", "crux.lock c_import must be an array of tables");
    }
    if (list->size() > max_c_import_lock_entries) {
        fail("PKG0007", "crux.lock holds at most " + std::to_string(max_c_import_lock_entries) +
                            " c_import rows");
    }
    std::set<std::pair<std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i) {
        const auto bad = [&](const char* what) {
            std::string message = "crux.lock c_import row ";
            message += std::to_string(i + 1);
            message += ": ";
            message += what;
            fail("PKG0007", message);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 5) {
            bad("must be a table of name, target, generator, headers and output");
        }
        CImportLock entry;
        const auto text = [&](const char* key) {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string) {
                bad("name, target, headers and output must be strings");
            }
            return string->get();
        };
        entry.name = text("name");
        entry.target = text("target");
        entry.headers = text("headers");
        entry.output = text("output");
        const auto* generator = row->get("generator");
        if (!generator || !generator->as_integer() || generator->as_integer()->get() < 1 ||
            generator->as_integer()->get() > (int64_t{1} << 31)) {
            bad("generator must be a positive integer");
        }
        entry.generator = generator->as_integer()->get();
        if (!c_import_identifier(entry.name)) {
            bad("name must be a c-import table name");
        }
        if (entry.target.empty() || entry.target.size() > max_c_import_target_bytes ||
            !std::all_of(entry.target.begin(), entry.target.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
            })) {
            bad("target must be a target name");
        }
        if (!lower_hex64(entry.headers) || !lower_hex64(entry.output)) {
            bad("headers and output must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.name, entry.target).second) {
            bad("repeats a name and target");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}
} // namespace
std::vector<CImportLock> read_c_import_lock(const fs::path& root) {
    const auto lock = lock_path(lock_scope(root).root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        return {};
    }
    return c_import_rows(document(lock));
}
void record_c_import_lock(const fs::path& root, const Package& package, const std::string& target,
                          const std::vector<CImportLock>& current, bool locked) {
    const auto lock = lock_path(lock_scope(root).root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        if (locked) {
            fail("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(invoked_brand_cli()) + " fetch before using --locked");
        }
        return; // resolve writes the lock first; nothing to record into
    }
    auto data = document(lock);
    const auto old = c_import_rows(data);
    if (locked) {
        for (const auto& row : current) {
            const auto found = std::find_if(old.begin(), old.end(), [&](const CImportLock& o) {
                return o.name == row.name && o.target == row.target;
            });
            std::string message = "[c-import.";
            message += row.name;
            if (found == old.end()) {
                message += "] has no " + lock.filename().string() + " row for target ";
                message += target;
            } else if (!row.stale.empty() && !row.vendored) {
                // CI.1: a cache table whose `[c-import]` config changed since the last build
                // (`check --locked` reads the cached output and never runs bind-c).
                message += "] drifted from " + lock.filename().string() + " (" + row.stale +
                           "): its [c-import] options changed since the last build; run " +
                           std::string(invoked_brand_cli()) + " build";
                fail("PKG0007", message);
            } else if (!row.stale.empty()) {
                // CI.1: the vendored output was bound from other header bytes or other
                // options; only re-vendoring makes the output, its manifest and the lock agree.
                message += "] drifted from " + lock.filename().string() + " (" + row.stale +
                           (row.stale == "options"
                                ? "): its [c-import] options changed since it was vendored"
                                : "): a header changed since it was vendored") +
                           "; run " + std::string(invoked_brand_cli()) + " bind-c --vendor";
                fail("PKG0007", message);
            } else if (found->generator != row.generator || found->headers != row.headers ||
                       found->output != row.output) {
                message += "] drifted from " + lock.filename().string() + " (";
                message += found->generator != row.generator ? "generator"
                           : found->headers != row.headers   ? "headers"
                                                             : "output";
                message += ')';
            } else {
                continue;
            }
            message += "; run " + std::string(invoked_brand_cli()) +
                       " build without --locked to update the lock";
            fail("PKG0007", message);
        }
        return;
    }
    std::vector<CImportLock> rows;
    for (const auto& row : old) {
        if (row.target != target && package.c_imports.contains(row.name)) {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), current.begin(), current.end());
    std::sort(rows.begin(), rows.end(), [](const CImportLock& a, const CImportLock& b) {
        return std::tie(a.name, a.target) < std::tie(b.name, b.target);
    });
    data.erase(c_import_lock_key);
    if (!rows.empty()) {
        toml::array list;
        for (const auto& row : rows) {
            list.push_back(toml::table{{"name", row.name},
                                       {"target", row.target},
                                       {"generator", row.generator},
                                       {"headers", row.headers},
                                       {"output", row.output}});
        }
        data.insert(c_import_lock_key, std::move(list));
    }
    write_metadata(lock, text(data));
}
void attach_c_imports(Graph& graph, const std::vector<CImport>& extra) {
    auto& entry = graph.packages.at(graph.entry);
    std::vector<const CImport*> all;
    for (const auto& [unused_name, import] : entry.c_imports) {
        (void)unused_name;
        all.push_back(&import);
    }
    for (const auto& import : extra) {
        all.push_back(&import);
    }
    for (const auto* import_ptr : all) {
        const auto& import = *import_ptr;
        const auto& name = import.name;
        const auto segments = c_import_segments(import.module);
        const auto& alias = segments.front();
        const auto id = "c_import_" + alias;
        if (const auto found = entry.dependencies.find(alias);
            found != entry.dependencies.end() && found->second != id) {
            std::string message = "[c-import.";
            message += name;
            message += "] module root '";
            message += alias;
            message += "' is also the alias of [dependencies] ";
            message += alias;
            fail("PKG0001", message);
        }
        // D792: a vendored module root reads every table under it from vendor/c-import.
        const bool vendored = c_import_is_vendored(entry.root, import);
        const auto output =
            vendored ? c_import_vendored(entry.root, import) : c_import_output(entry.root, import);
        std::error_code error;
        if (!fs::is_regular_file(output, error)) {
            fail("PKG0002",
                 "[c-import." + name +
                     (vendored ? "] is not vendored; run " + std::string(invoked_brand_cli()) +
                                     " bind-c --vendor"
                               : "] is not generated yet; run " + std::string(invoked_brand_cli()) +
                                     " build"));
        }
        if (!graph.packages.contains(id)) {
            Package synthetic;
            synthetic.id = id;
            synthetic.name = alias;
            synthetic.version = "0.0.0";
            const auto state_dir = state_dir_name(entry.root);
            synthetic.root = fs::canonical(
                entry.root / (vendored ? std::string("vendor") : state_dir) / "c-import" / alias);
            synthetic.logical_root = synthetic.root;
            synthetic.source_root = synthetic.root;
            if (segments.size() == 1) {
                synthetic.entry = fs::canonical(output);
            }
            graph.packages.emplace(id, std::move(synthetic));
        } else if (segments.size() == 1) {
            graph.packages.at(id).entry = fs::canonical(output);
        }
        graph.packages.at(graph.entry).dependencies.emplace(alias, id);
    }
}
std::vector<CSourceLock> read_c_source_lock(const fs::path& root) {
    const auto lock = lock_path(lock_scope(root).root);
    std::vector<CSourceLock> rows;
    if (!fs::is_regular_file(lock)) {
        return rows;
    }
    const auto data = document(lock);
    const auto* node = data.get("c_source");
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > max_c_source_lock_entries) {
        fail("PKG0007", "crux.lock c_source must be a bounded array of tables");
    }
    for (size_t i = 0; i < list->size(); ++i) {
        const auto* row = list->get(i)->as_table();
        if (!row) {
            fail("PKG0007", "crux.lock c_source entry must be a table");
        }
        const auto str_field = [&](const char* k, bool required_nonempty) -> std::string {
            const auto* v = row->get(k);
            if (!v) {
                if (required_nonempty) {
                    fail("PKG0007", "crux.lock c_source missing required field");
                }
                return {};
            }
            const auto* s = v->as_string();
            if (!s || s->get().size() > 2048 || (required_nonempty && s->get().empty())) {
                fail("PKG0007", "crux.lock c_source field must be a bounded string");
            }
            return s->get();
        };
        CSourceLock entry;
        entry.name = str_field("name", true);
        entry.source = str_field("source", true);
        entry.git = str_field("git", false);
        entry.rev = str_field("rev", false);
        entry.checksum = str_field("checksum", false);
        entry.license = str_field("license", false);
        entry.notice = str_field("notice", false);
        if (!c_import_identifier(entry.name) || (entry.source != "git" && entry.source != "path")) {
            fail("PKG0007", "crux.lock c_source entry has invalid name or source");
        }
        if (entry.source == "git" && (!lower_hex64(entry.checksum) || !valid_git_url(entry.git) ||
                                      !valid_git_rev(entry.rev))) {
            fail("PKG0007", "crux.lock c_source git entry has invalid checksum, url, or rev");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}
void record_c_source_lock(const fs::path& root, const std::vector<CSourceLock>& current,
                          bool locked) {
    const auto lock = lock_path(lock_scope(root).root);
    if (!fs::is_regular_file(lock)) {
        if (locked && !current.empty()) {
            fail("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(invoked_brand_cli()) + " fetch before using --locked");
        }
        return;
    }
    const auto old = read_c_source_lock(root);
    if (locked) {
        for (const auto& row : current) {
            const auto found = std::find_if(
                old.begin(), old.end(), [&](const CSourceLock& o) { return o.name == row.name; });
            if (found == old.end() || found->source != row.source || found->git != row.git ||
                found->rev != row.rev || found->checksum != row.checksum) {
                fail("PKG0007", "[c-source." + row.name + "] drifted from " +
                                    lock.filename().string() + "; run without --locked to update");
            }
        }
        return;
    }
    auto data = document(lock);
    data.erase("c_source");
    if (!current.empty()) {
        toml::array list;
        for (const auto& row : current) {
            toml::table t{{"name", row.name}, {"source", row.source}};
            if (!row.git.empty()) {
                t.insert("git", row.git);
                t.insert("rev", row.rev);
                t.insert("checksum", row.checksum);
            }
            if (!row.license.empty()) {
                t.insert("license", row.license);
            }
            if (!row.notice.empty()) {
                t.insert("notice", row.notice);
            }
            list.push_back(std::move(t));
        }
        data.insert("c_source", std::move(list));
    }
    write_metadata(lock, text(data));
}
namespace {
// CI.2: `path` lies at or below `root` component-wise (both canonical: same spelling, links,
// junctions and 8.3 short names already resolved by the OS final-path query).
bool inside_root(const fs::path& root, const fs::path& path) {
    auto at = path.begin();
    for (const auto& part : root) {
        if (at == path.end() || *at++ != part) {
            return false;
        }
    }
    return true;
}
uint16_t read_le16(const unsigned char* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}
uint32_t read_le32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}
bool read_exact_at(std::istream& in, uint64_t offset, void* dst, size_t len, uint64_t limit) {
    if (offset > limit || len > limit - offset ||
        offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        return false;
    }
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in) {
        return false;
    }
    in.read(static_cast<char*>(dst), static_cast<std::streamsize>(len));
    return !in.bad() && !in.fail() && static_cast<size_t>(in.gcount()) == len;
}
// Matches an import symbol name (with `__imp_` already stripped) against UCRT / vcruntime
// dynamic-CRT runtime exports. Win32 API and user DLL symbols (`CreateFileW`, `GetLastError`,
// `foo`) never match.
bool matches_crt_symbol(std::string_view s) {
    if (s.starts_with("__acrt_") || s.starts_with("__vcrt_") || s.starts_with("__stdio_common_") ||
        s.starts_with("__conio_common_") || s.starts_with("__C_specific_handler") ||
        s.starts_with("__Cxx") || s.starts_with("_Cxx") || s.starts_with("__std_exception_") ||
        s.starts_with("__std_type_info_") || s == "__std_terminate" || s.starts_with("__p___") ||
        s.starts_with("__p__") || s.starts_with("___lc_") || s.starts_with("___mb_cur_max") ||
        s.starts_with("__scrt_") || s.starts_with("__telemetry_main_")) {
        return true;
    }
    static constexpr std::string_view crt_symbols[] = {
        "_CreateFrameInfo",
        "_Exit",
        "_FindAndUnlinkFrame",
        "_IsExceptionObjectToBeDestroyed",
        "__AdjustPointer",
        "__BuildCatchObject",
        "__BuildCatchObjectHelper",
        "__DestructExceptionObject",
        "__FrameUnwindFilter",
        "__NLG_Dispatch2",
        "__NLG_Return2",
        "__RTCastToVoid",
        "__RTDynamicCast",
        "__RTtypeid",
        "__TypeMatch",
        "__current_exception",
        "__current_exception_context",
        "__doserrno",
        "__intrinsic_setjmp",
        "__intrinsic_setjmpex",
        "__iob_func",
        "__processing_throw",
        "__pxcptinfoptrs",
        "__report_gsfailure",
        "__setusermatherr",
        "__sys_errlist",
        "__sys_nerr",
        "__threadhandle",
        "__threadid",
        "__uncaught_exception",
        "__uncaught_exceptions",
        "_access",
        "_access_s",
        "_aligned_free",
        "_aligned_malloc",
        "_aligned_msize",
        "_aligned_offset_malloc",
        "_aligned_offset_realloc",
        "_aligned_offset_recalloc",
        "_aligned_realloc",
        "_aligned_recalloc",
        "_assert",
        "_atoi64",
        "_beginthread",
        "_beginthreadex",
        "_byteswap_uint64",
        "_byteswap_ulong",
        "_byteswap_ushort",
        "_c_exit",
        "_callnewh",
        "_calloc_base",
        "_cexit",
        "_chdir",
        "_chmod",
        "_chsize",
        "_chsize_s",
        "_clearfp",
        "_close",
        "_commit",
        "_configure_narrow_argv",
        "_configure_wide_argv",
        "_control87",
        "_controlfp",
        "_controlfp_s",
        "_copysign",
        "_copysignf",
        "_create_locale",
        "_crt_at_quick_exit",
        "_crt_atexit",
        "_dup",
        "_dup2",
        "_endthread",
        "_endthreadex",
        "_eof",
        "_errno",
        "_execute_onexit_table",
        "_exit",
        "_expand",
        "_expand_base",
        "_fdopen",
        "_fileno",
        "_finite",
        "_finitef",
        "_fpclass",
        "_fpclassf",
        "_fpreset",
        "_free_base",
        "_free_locale",
        "_fseeki64",
        "_fsopen",
        "_fstat",
        "_fstat32",
        "_fstat32i64",
        "_fstat64",
        "_fstat64i32",
        "_ftelli64",
        "_fullpath",
        "_get_doserrno",
        "_get_errno",
        "_get_initial_narrow_environment",
        "_get_initial_wide_environment",
        "_get_narrow_winmain_command_line",
        "_get_osfhandle",
        "_get_purecall_handler",
        "_get_wide_winmain_command_line",
        "_getcwd",
        "_gmtime32",
        "_gmtime64",
        "_hypot",
        "_hypotf",
        "_initialize_narrow_environment",
        "_initialize_onexit_table",
        "_initialize_wide_environment",
        "_initterm",
        "_initterm_e",
        "_invalid_parameter",
        "_invalid_parameter_noinfo",
        "_invalid_parameter_noinfo_noreturn",
        "_invoke_watson",
        "_isatty",
        "_isnan",
        "_isnanf",
        "_local_unwind",
        "_localtime32",
        "_localtime64",
        "_lock_file",
        "_lock_locales",
        "_lrotl",
        "_lrotr",
        "_lseek",
        "_lseeki64",
        "_malloc_base",
        "_mkdir",
        "_mktime32",
        "_mktime64",
        "_msize",
        "_msize_base",
        "_open",
        "_open_osfhandle",
        "_pclose",
        "_popen",
        "_purecall",
        "_putenv",
        "_putenv_s",
        "_query_new_handler",
        "_query_new_mode",
        "_read",
        "_realloc_base",
        "_recalloc",
        "_recalloc_base",
        "_register_onexit_function",
        "_rmdir",
        "_rotl",
        "_rotl64",
        "_rotr",
        "_rotr64",
        "_set_controlfp",
        "_set_doserrno",
        "_set_errno",
        "_set_new_handler",
        "_set_new_mode",
        "_set_purecall_handler",
        "_set_se_translator",
        "_setjmp",
        "_setjmpex",
        "_snprintf",
        "_snwprintf",
        "_sopen",
        "_sopen_s",
        "_stat",
        "_stat32",
        "_stat32i64",
        "_stat64",
        "_stat64i32",
        "_strdup",
        "_strerror",
        "_stricmp",
        "_strnicmp",
        "_time32",
        "_time64",
        "_unlink",
        "_unlock_file",
        "_unlock_locales",
        "_vsnprintf",
        "_vsnwprintf",
        "_waccess",
        "_waccess_s",
        "_wassert",
        "_wchdir",
        "_wchmod",
        "_wcsdup",
        "_wcserror",
        "_wcserror_s",
        "_wcsicmp",
        "_wcsnicmp",
        "_wfdopen",
        "_wfsopen",
        "_wfullpath",
        "_wgetcwd",
        "_wgetenv",
        "_wgetenv_s",
        "_wmkdir",
        "_wopen",
        "_wperror",
        "_wpopen",
        "_wputenv",
        "_wputenv_s",
        "_write",
        "_wrmdir",
        "_wsetlocale",
        "_wsopen",
        "_wsopen_s",
        "_wstat",
        "_wstat32",
        "_wstat32i64",
        "_wstat64",
        "_wstat64i32",
        "_wsystem",
        "_wtof",
        "_wtoi",
        "_wtoi64",
        "_wtol",
        "_wtoll",
        "_wunlink",
        "abort",
        "abs",
        "acos",
        "acosf",
        "acosh",
        "acoshf",
        "asin",
        "asinf",
        "asinh",
        "asinhf",
        "at_quick_exit",
        "atan",
        "atan2",
        "atan2f",
        "atanf",
        "atanh",
        "atanhf",
        "atexit",
        "atof",
        "atoi",
        "atol",
        "atoll",
        "bsearch",
        "bsearch_s",
        "call_once",
        "calloc",
        "cbrt",
        "cbrtf",
        "ceil",
        "ceilf",
        "clearerr",
        "clearerr_s",
        "clock",
        "cnd_broadcast",
        "cnd_destroy",
        "cnd_init",
        "cnd_signal",
        "cnd_wait",
        "copysign",
        "copysignf",
        "cos",
        "cosf",
        "cosh",
        "coshf",
        "difftime",
        "div",
        "erf",
        "erfc",
        "erfcf",
        "erff",
        "exit",
        "exp",
        "exp2",
        "exp2f",
        "expf",
        "expm1",
        "expm1f",
        "fabs",
        "fabsf",
        "fclose",
        "fdim",
        "fdimf",
        "feof",
        "ferror",
        "fflush",
        "fgetc",
        "fgetpos",
        "fgets",
        "fgetwc",
        "fgetws",
        "floor",
        "floorf",
        "fma",
        "fmaf",
        "fmax",
        "fmaxf",
        "fmin",
        "fminf",
        "fmod",
        "fmodf",
        "fopen",
        "fopen_s",
        "fprintf",
        "fputc",
        "fputs",
        "fputwc",
        "fputws",
        "fread",
        "fread_s",
        "free",
        "freopen",
        "freopen_s",
        "frexp",
        "fscanf",
        "fseek",
        "fsetpos",
        "ftell",
        "fwprintf",
        "fwrite",
        "getc",
        "getchar",
        "getenv",
        "getenv_s",
        "gets",
        "gets_s",
        "getwc",
        "getwchar",
        "gmtime",
        "hypot",
        "hypotf",
        "ilogb",
        "ilogbf",
        "imaxabs",
        "imaxdiv",
        "isalnum",
        "isalpha",
        "isblank",
        "iscntrl",
        "isdigit",
        "isgraph",
        "islower",
        "isprint",
        "ispunct",
        "isspace",
        "isupper",
        "iswalnum",
        "iswalpha",
        "iswblank",
        "iswcntrl",
        "iswdigit",
        "iswgraph",
        "iswlower",
        "iswprint",
        "iswpunct",
        "iswspace",
        "iswupper",
        "iswxdigit",
        "isxdigit",
        "labs",
        "ldexp",
        "ldiv",
        "lgamma",
        "lgammaf",
        "llabs",
        "lldiv",
        "llrint",
        "llrintf",
        "llround",
        "llroundf",
        "localeconv",
        "localtime",
        "log",
        "log10",
        "log10f",
        "log1p",
        "log1pf",
        "log2",
        "log2f",
        "logb",
        "logbf",
        "logf",
        "longjmp",
        "lround",
        "lroundf",
        "malloc",
        "mblen",
        "mbrlen",
        "mbrtoc16",
        "mbrtoc32",
        "mbrtowc",
        "mbsrtowcs",
        "mbtowc",
        "memchr",
        "memcmp",
        "memcpy",
        "memcpy_s",
        "memmove",
        "memmove_s",
        "memset",
        "mktime",
        "modf",
        "modff",
        "mtx_destroy",
        "mtx_init",
        "mtx_lock",
        "mtx_trylock",
        "mtx_unlock",
        "nan",
        "nanf",
        "nearbyint",
        "nearbyintf",
        "nextafter",
        "nextafterf",
        "nexttoward",
        "nexttowardf",
        "perror",
        "pow",
        "powf",
        "printf",
        "putc",
        "putchar",
        "puts",
        "putwc",
        "putwchar",
        "qsort",
        "qsort_s",
        "quick_exit",
        "raise",
        "rand",
        "rand_s",
        "realloc",
        "remainder",
        "remainderf",
        "remove",
        "remquo",
        "remquof",
        "rename",
        "rewind",
        "rint",
        "rintf",
        "round",
        "roundf",
        "scalbln",
        "scalblnf",
        "scalbn",
        "scalbnf",
        "scanf",
        "set_terminate",
        "setbuf",
        "setjmp",
        "setlocale",
        "setvbuf",
        "signal",
        "sin",
        "sinf",
        "sinh",
        "sinhf",
        "snprintf",
        "sprintf",
        "sqrt",
        "sqrtf",
        "srand",
        "sscanf",
        "strcat",
        "strcat_s",
        "strchr",
        "strcmp",
        "strcoll",
        "strcpy",
        "strcpy_s",
        "strcspn",
        "strerror",
        "strerror_s",
        "strftime",
        "strlen",
        "strncat",
        "strncat_s",
        "strncmp",
        "strncpy",
        "strncpy_s",
        "strnlen",
        "strpbrk",
        "strrchr",
        "strspn",
        "strstr",
        "strtod",
        "strtof",
        "strtoimax",
        "strtok",
        "strtok_s",
        "strtol",
        "strtold",
        "strtoll",
        "strtoul",
        "strtoull",
        "strtoumax",
        "strxfrm",
        "swprintf",
        "system",
        "tan",
        "tanf",
        "tanh",
        "tanhf",
        "terminate",
        "tgamma",
        "tgammaf",
        "thrd_create",
        "thrd_current",
        "thrd_detach",
        "thrd_equal",
        "thrd_exit",
        "thrd_join",
        "thrd_yield",
        "time",
        "tmpfile",
        "tmpfile_s",
        "tmpnam",
        "tmpnam_s",
        "tolower",
        "toupper",
        "towlower",
        "towupper",
        "trunc",
        "truncf",
        "tss_create",
        "tss_delete",
        "tss_get",
        "tss_set",
        "unexpected",
        "ungetc",
        "ungetwc",
        "vfprintf",
        "vfwprintf",
        "vprintf",
        "vsnprintf",
        "vsprintf",
        "vswprintf",
        "vwprintf",
        "wcrtomb",
        "wcscat",
        "wcscat_s",
        "wcschr",
        "wcscmp",
        "wcscoll",
        "wcscpy",
        "wcscpy_s",
        "wcscspn",
        "wcsftime",
        "wcslen",
        "wcsncat",
        "wcsncat_s",
        "wcsncmp",
        "wcsncpy",
        "wcsncpy_s",
        "wcsnlen",
        "wcspbrk",
        "wcsrchr",
        "wcsrtombs",
        "wcsspn",
        "wcsstr",
        "wcstod",
        "wcstof",
        "wcstoimax",
        "wcstok",
        "wcstok_s",
        "wcstol",
        "wcstold",
        "wcstoll",
        "wcstombs",
        "wcstombs_s",
        "wcstoul",
        "wcstoull",
        "wcstoumax",
        "wcsxfrm",
        "wctomb",
        "wmemcpy_s",
        "wmemmove_s",
        "wprintf",
    };
    static_assert(std::is_sorted(std::begin(crt_symbols), std::end(crt_symbols)));
    return std::binary_search(std::begin(crt_symbols), std::end(crt_symbols), s);
}
bool is_dynamic_crt_import(std::string_view name, uint16_t machine) {
    constexpr std::string_view imp_prefix = "__imp_";
    if (!name.starts_with(imp_prefix)) {
        return false;
    }
    name.remove_prefix(imp_prefix.size());
    if (matches_crt_symbol(name)) {
        return true;
    }
    // I386 cdecl prefixes one extra leading `_` (`__imp__malloc`).
    if (machine == 0x014CU && name.starts_with('_')) {
        return matches_crt_symbol(name.substr(1));
    }
    return false;
}
// Scans one COFF archive member `[member_start, member_start + sz)` for an undefined external
// (`IMAGE_SYM_UNDEFINED`) symbol referencing a dynamic UCRT/vcruntime `__imp_` import. Skips
// `IMPORT_OBJECT_HEADER` import-library entries (`Machine == 0, Version == 0`) cleanly.
bool scan_coff_member_dynamic_crt(std::istream& in, uint64_t member_start, uint64_t sz,
                                  uint64_t file_size, bool& malformed) {
    if (sz < 20ULL || sz > file_size - member_start) {
        malformed = true;
        return false;
    }
    unsigned char hdr[56]{};
    if (!read_exact_at(in, member_start, hdr, 20U, file_size)) {
        malformed = true;
        return false;
    }
    const uint16_t sig1 = read_le16(hdr + 0);
    const uint16_t sig2 = read_le16(hdr + 2);
    bool bigobj = false;
    uint16_t machine = 0;
    uint32_t num_sections = 0;
    uint32_t sym_offset = 0;
    uint32_t num_symbols = 0;
    uint64_t header_and_sections = 0;
    if (sig1 == 0U && sig2 == 0xFFFFU) {
        const uint16_t version = read_le16(hdr + 4);
        if (version < 2U || sz < 56ULL) {
            // Short import header (`IMPORT_OBJECT_HEADER`, Version == 0) or non-BigObj: skip.
            return false;
        }
        if (!read_exact_at(in, member_start + 20ULL, hdr + 20, 36U, file_size)) {
            malformed = true;
            return false;
        }
        static constexpr unsigned char bigobj_clsid[16] = {0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA,
                                                           0xA9, 0x4B, 0xAF, 0x20, 0xFA, 0xF6,
                                                           0x6A, 0xA4, 0xDC, 0xB8};
        if (!std::equal(std::begin(bigobj_clsid), std::end(bigobj_clsid), hdr + 12)) {
            return false;
        }
        bigobj = true;
        machine = read_le16(hdr + 6);
        num_sections = read_le32(hdr + 44);
        sym_offset = read_le32(hdr + 48);
        num_symbols = read_le32(hdr + 52);
        header_and_sections = 56ULL + static_cast<uint64_t>(num_sections) * 40ULL;
    } else {
        machine = sig1;
        num_sections = sig2;
        sym_offset = read_le32(hdr + 8);
        num_symbols = read_le32(hdr + 12);
        const uint16_t opt_header_size = read_le16(hdr + 16);
        header_and_sections = 20ULL + static_cast<uint64_t>(opt_header_size) +
                              static_cast<uint64_t>(num_sections) * 40ULL;
    }
    if (machine != 0x8664U /*AMD64*/ && machine != 0xAA64U /*ARM64*/ &&
        machine != 0x014CU /*I386*/) {
        return false;
    }
    if (header_and_sections > sz) {
        malformed = true;
        return false;
    }
    if (sym_offset == 0U || num_symbols == 0U) {
        return false;
    }
    const uint64_t sym_stride = bigobj ? 20ULL : 18ULL;
    if (sym_offset > sz || num_symbols > (sz - sym_offset) / sym_stride) {
        malformed = true;
        return false;
    }
    const uint64_t str_offset =
        static_cast<uint64_t>(sym_offset) + static_cast<uint64_t>(num_symbols) * sym_stride;
    bool has_str_table = false;
    uint32_t str_size = 0;
    if (str_offset < sz) {
        if (str_offset + 4ULL > sz) {
            malformed = true;
            return false;
        }
        unsigned char sz_bytes[4]{};
        if (!read_exact_at(in, member_start + str_offset, sz_bytes, 4U, file_size)) {
            malformed = true;
            return false;
        }
        str_size = read_le32(sz_bytes);
        if (str_size < 4U || str_size > sz - str_offset) {
            malformed = true;
            return false;
        }
        has_str_table = true;
    }
    constexpr uint32_t max_inmem_strtab = 16U << 20;
    bool str_loaded = false;
    std::string str_table;
    std::string long_buf;
    auto lookup_str = [&](uint32_t off, std::string_view& out) -> bool {
        if (!has_str_table || off < 4U || off >= str_size) {
            malformed = true;
            return false;
        }
        if (str_size <= max_inmem_strtab) {
            if (!str_loaded) {
                str_table.resize(str_size);
                if (!read_exact_at(in, member_start + str_offset, str_table.data(), str_size,
                                   file_size)) {
                    malformed = true;
                    return false;
                }
                str_loaded = true;
            }
            const size_t nul = str_table.find('\0', off);
            if (nul == std::string::npos) {
                malformed = true;
                return false;
            }
            out = std::string_view(str_table).substr(off, nul - off);
            return true;
        }
        const size_t chunk = static_cast<size_t>(std::min<uint32_t>(256U, str_size - off));
        long_buf.resize(chunk);
        if (!read_exact_at(in, member_start + str_offset + off, long_buf.data(), chunk,
                           file_size)) {
            malformed = true;
            return false;
        }
        const size_t nul = long_buf.find('\0');
        out = nul == std::string::npos ? std::string_view{}
                                       : std::string_view(long_buf).substr(0, nul);
        return true;
    };
    constexpr uint32_t batch_cap = 4096U;
    std::vector<unsigned char> sym_buf(static_cast<size_t>(batch_cap) *
                                       static_cast<size_t>(sym_stride));
    for (uint32_t i = 0; i < num_symbols;) {
        const uint32_t count = std::min(batch_cap, num_symbols - i);
        const size_t bytes_needed = static_cast<size_t>(count) * static_cast<size_t>(sym_stride);
        if (!read_exact_at(in, member_start + sym_offset + static_cast<uint64_t>(i) * sym_stride,
                           sym_buf.data(), bytes_needed, file_size)) {
            malformed = true;
            return false;
        }
        uint32_t j = 0;
        while (j < count) {
            const unsigned char* rec =
                sym_buf.data() + static_cast<size_t>(j) * static_cast<size_t>(sym_stride);
            const uint32_t n_zeros = read_le32(rec + 0);
            const uint32_t n_str_off = read_le32(rec + 4);
            const uint32_t value = read_le32(rec + 8);
            const int32_t sec_num =
                bigobj ? static_cast<int32_t>(read_le32(rec + 12))
                       : static_cast<int32_t>(static_cast<int16_t>(read_le16(rec + 12)));
            const uint8_t sclass = bigobj ? rec[18] : rec[16];
            const uint8_t naux = bigobj ? rec[19] : rec[17];
            const uint32_t step = 1U + static_cast<uint32_t>(naux);
            if (step > num_symbols - (i + j)) {
                malformed = true;
                return false;
            }
            // IMAGE_SYM_CLASS_EXTERNAL == 2; IMAGE_SYM_UNDEFINED (sec_num == 0 && value == 0).
            if (sclass == 2U && sec_num == 0 && value == 0U) {
                std::string_view sym_name;
                if (n_zeros != 0U) {
                    const std::string_view short_name(reinterpret_cast<const char*>(rec), 8);
                    const size_t nul = short_name.find('\0');
                    sym_name =
                        nul == std::string_view::npos ? short_name : short_name.substr(0, nul);
                } else if (!lookup_str(n_str_off, sym_name)) {
                    return false;
                }
                if (is_dynamic_crt_import(sym_name, machine)) {
                    return true;
                }
            }
            j += step;
        }
        i += j;
    }
    return false;
}
// Walks a COFF `!<arch>\n` archive bounded by `file_size`, returning true if any COFF object
// member contains an undefined `__imp_` reference to a UCRT/vcruntime symbol. Any malformed
// header, size, offset or string table cleanly stops scanning without crashing.
bool scan_coff_archive_dynamic_crt(std::istream& in, uint64_t file_size) {
    if (file_size < 8ULL) {
        return false;
    }
    char magic[8]{};
    if (!read_exact_at(in, 0ULL, magic, sizeof(magic), file_size) ||
        std::string_view(magic, sizeof(magic)) != "!<arch>\n") {
        return false;
    }
    uint64_t pos = 8ULL;
    while (pos < file_size) {
        if (file_size - pos < 60ULL) {
            return false;
        }
        char hdr[60]{};
        if (!read_exact_at(in, pos, hdr, sizeof(hdr), file_size) || hdr[58] != '`' ||
            hdr[59] != '\n') {
            return false;
        }
        std::string_view name(hdr, 16);
        while (!name.empty() && name.back() == ' ') {
            name.remove_suffix(1);
        }
        std::string_view sz_text(hdr + 48, 10);
        while (!sz_text.empty() && sz_text.back() == ' ') {
            sz_text.remove_suffix(1);
        }
        while (!sz_text.empty() && sz_text.front() == ' ') {
            sz_text.remove_prefix(1);
        }
        if (sz_text.empty()) {
            return false;
        }
        uint64_t sz = 0;
        const auto [ptr, ec] = std::from_chars(sz_text.data(), sz_text.data() + sz_text.size(), sz);
        if (ec != std::errc{} || ptr != sz_text.data() + sz_text.size()) {
            return false;
        }
        pos += 60ULL;
        if (sz > file_size - pos) {
            return false;
        }
        const uint64_t member_start = pos;
        pos += sz;
        if ((sz & 1ULL) != 0ULL && pos < file_size) {
            ++pos;
        }
        if (name == "/" || name == "//" || name == "/<ECSYMBOLS>/" || name == "/SYM64/") {
            continue;
        }
        if (name.starts_with("#1/")) {
            return false;
        }
        bool malformed = false;
        if (scan_coff_member_dynamic_crt(in, member_start, sz, file_size, malformed)) {
            return true;
        }
        if (malformed) {
            return false;
        }
    }
    return false;
}
// BLAKE3 of at most `limit` bytes; nullopt when unreadable or longer (it may grow while read).
// `dynamic_crt` (COFF): true when the bytes hold a `/DEFAULTLIB:msvcrt[d]` directive (built /MD,
// matched ASCII case-insensitively across read chunks) OR when a COFF `!<arch>\n` object member
// holds an undefined (`IMAGE_SYM_UNDEFINED`) reference to an `__imp_` UCRT/vcruntime symbol.
std::optional<std::string> bounded_file_digest(const fs::path& file, uintmax_t limit,
                                               bool* dynamic_crt = nullptr) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    Hasher hasher;
    std::vector<char> buffer(size_t{1} << 16);
    uintmax_t total = 0;
    std::string window; // the previous chunk's tail + this chunk, lower-cased
    constexpr size_t carry = 32;
    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto got = static_cast<size_t>(in.gcount());
        total += got;
        if (total > limit) {
            return std::nullopt;
        }
        hasher.update(buffer.data(), got);
        if (dynamic_crt && !*dynamic_crt) {
            window.append(buffer.data(), got);
            std::transform(window.begin(), window.end(), window.begin(), [](char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            });
            *dynamic_crt = window.find("defaultlib:msvcrt") != std::string::npos ||
                           window.find("defaultlib:\"msvcrt") != std::string::npos;
            window.erase(0, window.size() > carry ? window.size() - carry : 0);
        }
    }
    if (in.bad()) {
        return std::nullopt;
    }
    if (dynamic_crt && !*dynamic_crt) {
        in.clear();
        in.seekg(0, std::ios::beg);
        if (in) {
            *dynamic_crt = scan_coff_archive_dynamic_crt(in, static_cast<uint64_t>(total));
        }
    }
    return hasher.hex_digest();
}
// CI.2 review (no-op cost): the dynamic-CRT scan result per library digest, so an unchanged
// library (digest from the stat index) is never re-read. Lines `<64 hex> <0|1>`, newest first,
// at most 256. Advisory only (it picks a warning, never a link input or a lock row): a damaged
// or unreadable file is ignored, a failed write is not an error.
constexpr size_t max_link_crt_entries = 256;
constexpr std::string_view link_crt_header = "crux-link-crt-2\n";
std::vector<std::pair<std::string, bool>> read_link_crt(const fs::path& file) {
    std::vector<std::pair<std::string, bool>> rows;
    const auto read = read_bounded(file, link_crt_header.size() + max_link_crt_entries * 67);
    if (read.status != BoundedRead::Ok || !read.text.starts_with(link_crt_header)) {
        return rows;
    }
    std::string_view rest = std::string_view(read.text).substr(link_crt_header.size());
    while (!rest.empty() && rows.size() < max_link_crt_entries) {
        if (rest.size() < 67 || rest[64] != ' ' || (rest[65] != '0' && rest[65] != '1') ||
            rest[66] != '\n' || !lower_hex64(rest.substr(0, 64))) {
            return {};
        }
        rows.emplace_back(std::string(rest.substr(0, 64)), rest[65] == '1');
        rest.remove_prefix(67);
    }
    return rows;
}
void write_link_crt(const fs::path& file, const std::vector<std::pair<std::string, bool>>& rows) {
    std::string text(link_crt_header);
    for (size_t i = 0; i < rows.size() && i < max_link_crt_entries; ++i) {
        text += rows[i].first + (rows[i].second ? " 1\n" : " 0\n");
    }
    try {
        replace_file(file, text);
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): advisory cache
    }
}
constexpr std::string_view link_library_lock_key = "link_library";
// D-CI2-7: one row per (target, owning package, name).
struct LinkLibraryLock {
    std::string target, package, name, digest;
};
// Untrusted lock rows: bounded count, exactly four keys, validated spellings, `package` one of
// the lock's own package ids; PKG0007 names the row index, never its bytes.
std::vector<LinkLibraryLock> link_library_rows(const toml::table& data) {
    std::vector<LinkLibraryLock> rows;
    const auto* node = data.get(link_library_lock_key);
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > max_link_library_lock_entries) {
        fail("PKG0007", "crux.lock link_library must be an array of at most " +
                            std::to_string(max_link_library_lock_entries) + " tables");
    }
    const auto packages = lock_package_ids(data);
    std::set<std::tuple<std::string, std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i) {
        const auto bad = [&](const char* what) {
            fail("PKG0007", "crux.lock link_library row " + std::to_string(i + 1) + ": " + what);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 4) {
            bad("must be a table of target, package, name and digest");
        }
        const auto text = [&](const char* key) {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string) {
                bad("target, package, name and digest must be strings");
            }
            return string->get();
        };
        LinkLibraryLock entry{text("target"), text("package"), text("name"), text("digest")};
        if (!find_target(entry.target)) {
            bad("target must be a known target name");
        }
        // Package ids are `p_` + hex (lock_fingerprint); the bound comes before the lookup.
        if (entry.package.size() > 64 || !packages.contains(entry.package)) {
            bad("package must be the id of a package in the lock");
        }
        if (!valid_link_library(entry.name)) {
            bad("name must be a bare library name");
        }
        if (!lower_hex64(entry.digest)) {
            bad("digest must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.target, entry.package, entry.name).second) {
            bad("repeats a target, package and name");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}
} // namespace
LinkInputs resolve_link_inputs(const Graph& graph, const TargetDescription& target,
                               const fs::path& cache_root) {
    LinkInputs out;
    const bool windows = std::string_view(target.os) == "windows";
    const std::string target_name(target.name);
    // CI.2 review (no-op cost): with a cache root, an unchanged library's digest comes from a
    // MAC'd stat index (device, file id, size, mtime, ctime; 2 s racily-clean guard; bypassed
    // by --verify-incremental / CRUX_INTERNAL_NO_STAT_CACHE, like cruxc's own) and its CRT scan
    // from link-libraries-crt.v2 keyed by that digest: a no-op build reads no library bytes.
    std::optional<StatIndex> index;
    std::vector<std::pair<std::string, bool>> crt_rows;
    bool crt_dirty = false;
    const auto crt_file = cache_root / "link-libraries-crt.v2";
    if (!cache_root.empty()) {
        index.emplace(cache_secret(), cache_root / "link-libraries.stat-index.v1");
        if (windows) {
            crt_rows = read_link_crt(crt_file);
        }
    }
    const auto digest_of = [&](const fs::path& file, bool& dynamic_crt) {
        if (!index) {
            return bounded_file_digest(file, max_project_library_bytes,
                                       windows ? &dynamic_crt : nullptr);
        }
        auto digest = index->raw_fingerprint_of(file, max_project_library_bytes);
        if (!digest || !windows) {
            return digest;
        }
        const auto known = std::find_if(crt_rows.begin(), crt_rows.end(),
                                        [&](const auto& row) { return row.first == *digest; });
        if (known != crt_rows.end()) {
            dynamic_crt = known->second;
            return digest;
        }
        // A new digest: scan once (the scan's own digest wins if the file changed meanwhile).
        digest = bounded_file_digest(file, max_project_library_bytes, &dynamic_crt);
        if (digest) {
            crt_rows.insert(crt_rows.begin(), {*digest, dynamic_crt});
            crt_rows.resize(std::min(crt_rows.size(), max_link_crt_entries));
            crt_dirty = true;
        }
        return digest;
    };
    // A library-dirs candidate: false when absent; an error other than "not found" (EACCES, a
    // dangling parent) is PKG0001, never a silent fall back to a system library.
    const auto present = [](const fs::path& candidate, const std::string& at) {
        std::error_code error;
        const auto status = fs::symlink_status(candidate, error);
        if (error && status.type() != fs::file_type::not_found) {
            fail("PKG0001", at + " cannot be resolved (a library-dirs entry cannot be queried)");
        }
        return fs::exists(status);
    };
    // A name used by several packages must resolve the same way in each (one system library, or
    // one canonical file): the linker sees one `name` per link.
    // A conflict is refused, naming both uses by package and index, never the value.
    struct Use {
        std::string at;
        std::optional<fs::path> file; // nullopt: a system library
    };
    std::map<std::string, Use> uses;
    // True: `name` already resolved the same way (skip); fails on a different resolution.
    const auto seen = [&](const std::string& name, const std::string& at,
                          const std::optional<fs::path>& file) {
        const auto found = uses.find(name);
        if (found == uses.end()) {
            uses.emplace(name, Use{at, file});
            return false;
        }
        if (found->second.file != file) {
            fail("PKG0001", at + " and " + found->second.at +
                                " name the same library but resolve it differently (" +
                                (file && found->second.file ? "two different files"
                                                            : "a library-dirs file and a system "
                                                              "library") +
                                "); rename one of them");
        }
        return true;
    };
    for (const auto& [id, package] : graph.packages) {
        (void)id;
        const auto names = package.libraries.find(target_name);
        if (names == package.libraries.end()) {
            continue;
        }
        const std::string where = "package " + package.name + " [target." + target_name + "]";
        // Confined directories, in manifest order (none: every name is a system library).
        std::vector<fs::path> dirs;
        if (const auto listed = package.library_dirs.find(target_name);
            listed != package.library_dirs.end()) {
            std::error_code error;
            const auto root = fs::canonical(package.root, error);
            if (error) {
                fail("PKG0001", where + " package root cannot be resolved");
            }
            for (size_t i = 0; i < listed->second.size(); ++i) {
                const std::string at = where + " library-dirs[" + std::to_string(i) + "]";
                const auto& relative = listed->second[i];
                if (!valid_library_dir(relative)) { // re-checked: the parse is the only producer
                    fail("PKG0001", at + " is not a package-relative directory");
                }
                const auto dir = fs::canonical(root / fs::path(relative), error);
                if (error || !fs::is_directory(dir, error)) {
                    fail("PKG0001", at + " is not an existing directory (build the library "
                                         "first, or fix the path)");
                }
                if (!inside_root(root, dir)) {
                    fail("PKG0001", at + " resolves outside the package root (a link or "
                                         "junction leaves it)");
                }
                dirs.push_back(dir);
            }
            for (size_t n = 0; n < names->second.size(); ++n) {
                const auto& name = names->second[n];
                const std::string at = where + " libraries[" + std::to_string(n) + "]";
                std::optional<fs::path> found;
                for (const auto& dir : dirs) {
                    const auto candidate = dir / (windows ? name + ".lib" : "lib" + name + ".a");
                    if (present(candidate, at)) {
                        found = candidate;
                        break;
                    }
                    if (!windows) {
                        // D-CI2-2: a shared library linked by path records that path as its
                        // run-time name; only static archives come from library-dirs here.
                        for (const char* suffix : {".so", ".dylib"}) {
                            if (present(dir / ("lib" + name + suffix), at)) {
                                fail("PKG0001", at + " finds only a shared library in "
                                                     "library-dirs; link a static archive "
                                                     "(lib<name>.a) or load it with std::dylib");
                            }
                        }
                    }
                }
                if (!found) {
                    if (!seen(name, at, std::nullopt)) {
                        out.system.push_back(name);
                    }
                    continue;
                }
                const auto file = fs::canonical(*found, error);
                if (error) {
                    fail("PKG0001", at + " cannot be resolved (a dangling link or unreadable "
                                         "path)");
                }
                if (!inside_root(root, file)) {
                    fail("PKG0001", at + " resolves outside the package root (a link or "
                                         "junction leaves it)");
                }
                if (seen(name, at, file)) {
                    continue; // the same file, already digested
                }
                const auto status = fs::status(file, error);
                if (error || !fs::is_regular_file(status)) {
                    fail("PKG0001", at + " is not a regular file");
                }
                const auto size = fs::file_size(file, error);
                if (error || size > max_project_library_bytes) {
                    fail("PKG0001", at + " exceeds " +
                                        std::to_string(max_project_library_bytes >> 20) +
                                        " MiB or cannot be read");
                }
                bool dynamic_crt = false;
                const auto digest = digest_of(file, dynamic_crt);
                if (!digest) {
                    fail("PKG0001", at + " exceeds " +
                                        std::to_string(max_project_library_bytes >> 20) +
                                        " MiB or cannot be read");
                }
                out.files.push_back({name, file, *digest, dynamic_crt});
            }
            continue;
        }
        for (size_t n = 0; n < names->second.size(); ++n) {
            const auto& name = names->second[n];
            if (!seen(name, where + " libraries[" + std::to_string(n) + "]", std::nullopt)) {
                out.system.push_back(name);
            }
        }
    }
    if (out.system.size() + out.files.size() > max_link_libraries) {
        fail("PKG0001", "the package graph names more than " + std::to_string(max_link_libraries) +
                            " libraries for target " + target_name);
    }
    if (index) {
        index->save(); // best effort
    }
    if (crt_dirty) {
        write_link_crt(crt_file, crt_rows);
    }
    return out;
}
void record_link_library_lock(const fs::path& root, const Graph& graph, const std::string& target,
                              const std::vector<ProjectLibrary>& current, bool locked) {
    const auto scope = lock_scope(root);
    const auto lock = lock_path(scope.root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        if (locked && !current.empty()) {
            fail("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(invoked_brand_cli()) + " fetch before using --locked");
        }
        return;
    }
    auto data = document(lock);
    const auto old = link_library_rows(data);
    // D-CI2-7: rows are keyed by owning package. `package` of the graph names `name` in
    // `[target.<t>] libraries`.
    const auto names = [&](const std::string& package, const std::string& t,
                           const std::string& name) {
        const auto entry = graph.packages.find(package);
        if (entry == graph.packages.end()) {
            return false;
        }
        const auto& libs = entry->second.libraries;
        const auto found = libs.find(t);
        return found != libs.end() &&
               std::find(found->second.begin(), found->second.end(), name) != found->second.end();
    };
    const auto resolved_to_file = [&](const LinkLibraryLock& row) {
        return std::any_of(current.begin(), current.end(),
                           [&](const ProjectLibrary& file) { return file.name == row.name; });
    };
    // This build's rows: one per graph package naming a resolved file (resolve_link_inputs
    // already refused a name two packages resolve differently, so each owner links this file).
    std::vector<LinkLibraryLock> fresh;
    for (const auto& file : current) {
        for (const auto& [id, package] : graph.packages) {
            (void)package;
            if (names(id, target, file.name)) {
                fresh.push_back({target, id, file.name, file.digest});
            }
        }
    }
    if (locked) {
        // A row of this target a graph package still names but no library-dirs holds now: the
        // file vanished and the name would silently link a system library (or fail at the
        // linker). An unlocked build drops such a row (the package now links a system library).
        for (const auto& row : old) {
            if (row.target == target && names(row.package, target, row.name) &&
                !resolved_to_file(row)) {
                fail("PKG0007", "[target." + target + "] libraries " + row.name +
                                    " is locked to a library-dirs file (" +
                                    lock.filename().string() +
                                    ") but no library-dirs holds it now; build the library, or "
                                    "run " +
                                    std::string(invoked_brand_cli()) +
                                    " build without --locked to update the lock");
            }
        }
        for (const auto& row : fresh) {
            const auto found = std::find_if(old.begin(), old.end(), [&](const LinkLibraryLock& o) {
                return o.target == target && o.package == row.package && o.name == row.name;
            });
            if (found == old.end() || found->digest != row.digest) {
                fail("PKG0007",
                     "[target." + target + "] libraries " + row.name +
                         (found == old.end() ? " has no " + lock.filename().string() + " row"
                                             : " drifted from " + lock.filename().string() +
                                                   " (digest): the library file changed") +
                         "; run " + std::string(invoked_brand_cli()) +
                         " build without --locked to update the lock");
            }
        }
        return;
    }
    // The build owns exactly the rows of its graph's packages: those of this target are replaced
    // by `fresh`; those of other targets stay while the package still names the library there.
    // Rows of packages outside the graph (another workspace member's, D-B20; the reader already
    // refused ids the lock does not hold, and a lock rewrite prunes them) stay untouched.
    std::vector<LinkLibraryLock> rows;
    for (const auto& row : old) {
        if (!graph.packages.contains(row.package) ||
            (row.target != target && names(row.package, row.target, row.name))) {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), fresh.begin(), fresh.end());
    std::sort(rows.begin(), rows.end(), [](const LinkLibraryLock& a, const LinkLibraryLock& b) {
        return std::tie(a.target, a.package, a.name) < std::tie(b.target, b.package, b.name);
    });
    if (rows.size() > max_link_library_lock_entries) {
        fail("PKG0001", "more than " + std::to_string(max_link_library_lock_entries) +
                            " project libraries to lock");
    }
    toml::array list;
    for (const auto& row : rows) {
        list.push_back(toml::table{{"target", row.target},
                                   {"package", row.package},
                                   {"name", row.name},
                                   {"digest", row.digest}});
    }
    auto updated = data;
    updated.erase(link_library_lock_key);
    if (!list.empty()) {
        updated.insert(link_library_lock_key, std::move(list));
    }
    if (updated != data) {
        write_metadata(lock, text(updated)); // unchanged rows: the lock file is not rewritten
    }
}
std::string toml_basic_string(std::string_view text) {
    std::string out = "\"";
    for (char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\b') {
            out += "\\b";
        } else if (ch == '\f') {
            out += "\\f";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f) {
            static constexpr char hex[] = "0123456789ABCDEF";
            out += "\\u00";
            out.push_back(hex[(c >> 4) & 0xf]);
            out.push_back(hex[c & 0xf]);
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}
std::string format_inline_dependency(const toml::table& entry) {
    std::string out = "{ ";
    bool first = true;
    const auto append_str = [&](std::string_view key) {
        if (const auto val = entry[key].value<std::string>()) {
            if (!first) {
                out += ", ";
            }
            first = false;
            out += std::string(key) + " = " + toml_basic_string(*val);
        }
    };
    if (entry.contains("path")) {
        append_str("path");
    } else {
        append_str("git");
        append_str("rev");
        append_str("tag");
        append_str("branch");
        append_str("version");
        append_str("subdir");
        append_str("package");
    }
    out += " }";
    return out;
}
std::string update_manifest_dependency(const fs::path& manifest_path, const std::string& alias,
                                       const toml::table& entry) {
    const auto raw_read = read_bounded(manifest_path, metadata_size_limit());
    if (raw_read.status != BoundedRead::Ok) {
        fail("PKG0002", "cannot read package manifest: " + manifest_path.string());
    }
    const std::string& raw = raw_read.text;
    const auto skip_inline_ws = [&](size_t pos) {
        while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t')) {
            ++pos;
        }
        return pos;
    };
    const auto line_end_from = [&](size_t pos) {
        while (pos < raw.size() && raw[pos] != '\n' && raw[pos] != '\r') {
            ++pos;
        }
        return pos;
    };
    const auto skip_line_break = [&](size_t pos) {
        if (pos < raw.size() && raw[pos] == '\r') {
            ++pos;
        }
        if (pos < raw.size() && raw[pos] == '\n') {
            ++pos;
        }
        return pos;
    };
    const auto skip_ws_and_comments = [&](size_t pos) {
        while (pos < raw.size()) {
            const char c = raw[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else if (c == '#') {
                pos = skip_line_break(line_end_from(pos));
            } else {
                break;
            }
        }
        return pos;
    };
    const auto skip_string = [&](size_t pos) {
        if (pos + 2 < raw.size() && raw.compare(pos, 3, "\"\"\"") == 0) {
            pos += 3;
            while (pos < raw.size()) {
                if (raw[pos] == '\\' && pos + 1 < raw.size()) {
                    pos += 2;
                    continue;
                }
                if (raw.compare(pos, 3, "\"\"\"") == 0) {
                    pos += 3;
                    for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '"';
                         ++extra, ++pos) {}
                    return pos;
                }
                ++pos;
            }
            return raw.size();
        }
        if (pos + 2 < raw.size() && raw.compare(pos, 3, "'''") == 0) {
            pos += 3;
            const auto close = raw.find("'''", pos);
            if (close == std::string::npos) {
                return raw.size();
            }
            pos = close + 3;
            for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '\''; ++extra, ++pos) {
            }
            return pos;
        }
        const char quote = raw[pos++];
        while (pos < raw.size()) {
            if (quote == '"' && raw[pos] == '\\' && pos + 1 < raw.size()) {
                pos += 2;
                continue;
            }
            if (raw[pos] == quote) {
                return pos + 1;
            }
            ++pos;
        }
        return raw.size();
    };
    const auto parse_key_part = [&](size_t& pos) -> std::optional<std::string> {
        pos = skip_inline_ws(pos);
        if (pos >= raw.size()) {
            return std::nullopt;
        }
        if (raw[pos] == '"') {
            std::string key;
            ++pos;
            while (pos < raw.size() && raw[pos] != '"') {
                if (raw[pos] == '\\' && pos + 1 < raw.size()) {
                    const char esc = raw[++pos];
                    if (esc == 'n') {
                        key.push_back('\n');
                    } else if (esc == 'r') {
                        key.push_back('\r');
                    } else if (esc == 't') {
                        key.push_back('\t');
                    } else {
                        key.push_back(esc);
                    }
                    ++pos;
                } else {
                    key.push_back(raw[pos++]);
                }
            }
            if (pos >= raw.size() || raw[pos] != '"') {
                return std::nullopt;
            }
            ++pos;
            return key;
        }
        if (raw[pos] == '\'') {
            ++pos;
            const auto close = raw.find('\'', pos);
            if (close == std::string::npos) {
                return std::nullopt;
            }
            std::string key = raw.substr(pos, close - pos);
            pos = close + 1;
            return key;
        }
        const size_t start = pos;
        while (pos < raw.size()) {
            const char c = raw[pos];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '_' || c == '-') {
                ++pos;
            } else {
                break;
            }
        }
        if (pos == start) {
            return std::nullopt;
        }
        return raw.substr(start, pos - start);
    };
    const auto parse_dotted_key = [&](size_t& pos,
                                      char stop_char) -> std::optional<std::vector<std::string>> {
        std::vector<std::string> parts;
        for (;;) {
            auto part = parse_key_part(pos);
            if (!part) {
                return std::nullopt;
            }
            parts.push_back(std::move(*part));
            pos = skip_inline_ws(pos);
            if (pos < raw.size() && raw[pos] == '.') {
                ++pos;
                continue;
            }
            if (pos < raw.size() && raw[pos] == stop_char) {
                return parts;
            }
            return std::nullopt;
        }
    };

    bool at_root = true;
    bool in_deps = false;
    bool found_deps = false;
    size_t last_dep_line_end = 0;
    std::optional<std::pair<size_t, size_t>> matched_span;

    for (size_t pos = skip_ws_and_comments(0); pos < raw.size(); pos = skip_ws_and_comments(pos)) {
        if (raw[pos] == '[') {
            at_root = false;
            const bool is_array = pos + 1 < raw.size() && raw[pos + 1] == '[';
            size_t k = pos + (is_array ? 2 : 1);
            const auto parts = parse_dotted_key(k, ']');
            const size_t line_end = line_end_from(k);
            const size_t after_nl = skip_line_break(line_end);
            if (!is_array && parts && parts->size() == 1 && (*parts)[0] == "dependencies") {
                in_deps = true;
                found_deps = true;
                last_dep_line_end = line_end;
            } else {
                if (parts && parts->size() >= 2 && (*parts)[0] == "dependencies" &&
                    (*parts)[1] == alias) {
                    fail("PKG0001", "cannot update [dependencies." + alias +
                                        "] subtable; use an inline table under [dependencies]");
                }
                in_deps = false;
            }
            pos = after_nl;
            continue;
        }

        const size_t stmt_start = pos;
        size_t k = pos;
        const auto parts = parse_dotted_key(k, '=');
        if (!parts) {
            pos = skip_line_break(line_end_from(pos));
            continue;
        }
        ++k; // skip '='
        k = skip_inline_ws(k);
        int brace_depth = 0;
        int bracket_depth = 0;
        size_t value_end = k;
        while (k < raw.size()) {
            const char c = raw[k];
            if (c == '"' || c == '\'') {
                k = skip_string(k);
                value_end = k;
                continue;
            }
            if (c == '{') {
                ++brace_depth;
                ++k;
                value_end = k;
                continue;
            }
            if (c == '}' && brace_depth > 0) {
                --brace_depth;
                ++k;
                value_end = k;
                continue;
            }
            if (c == '[') {
                ++bracket_depth;
                ++k;
                value_end = k;
                continue;
            }
            if (c == ']' && bracket_depth > 0) {
                --bracket_depth;
                ++k;
                value_end = k;
                continue;
            }
            if (c == '#') {
                if (brace_depth > 0 || bracket_depth > 0) {
                    k = skip_line_break(line_end_from(k));
                    continue;
                }
                break;
            }
            if (c == '\r' || c == '\n') {
                if (brace_depth > 0 || bracket_depth > 0) {
                    ++k;
                    continue;
                }
                break;
            }
            ++k;
            if (c != ' ' && c != '\t') {
                value_end = k;
            }
        }
        const size_t line_end = line_end_from(k);
        const size_t after_nl = skip_line_break(line_end);
        if (at_root && parts->size() >= 2 && (*parts)[0] == "dependencies" &&
            (*parts)[1] == alias) {
            fail("PKG0001", "cannot update dotted key dependencies." + alias +
                                "; use an inline table under [dependencies]");
        }
        if (in_deps) {
            last_dep_line_end = line_end;
            if ((*parts)[0] == alias) {
                if (parts->size() > 1) {
                    fail("PKG0001", "cannot update dotted dependency key " + alias +
                                        ".*; use an inline table under [dependencies]");
                }
                matched_span = {stmt_start, value_end};
            }
        }
        pos = after_nl;
    }

    const std::string nl = raw.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    const std::string formatted = alias + " = " + format_inline_dependency(entry);
    std::string updated;
    if (matched_span) {
        updated = raw.substr(0, matched_span->first) + formatted + raw.substr(matched_span->second);
    } else if (found_deps) {
        updated = raw.substr(0, last_dep_line_end) + nl + formatted + raw.substr(last_dep_line_end);
    } else {
        updated = raw;
        if (!updated.empty() && updated.back() != '\n') {
            updated += nl;
        }
        if (!updated.empty() && !updated.ends_with("\n\n") && !updated.ends_with("\r\n\r\n")) {
            updated += nl;
        }
        updated += "[dependencies]" + nl + formatted + nl;
    }
    try {
        (void)toml::parse(updated);
    } catch (const toml::parse_error&) {
        fail("PKG0001", "cannot update manifest dependencies without corrupting TOML structure");
    }
    return updated;
}
void add_dependency(const fs::path& root, const std::string& alias, const AddSource& source,
                    bool locked, bool offline, const fs::path& logical_root) {
    require_dependency_alias(alias);
    const fs::path eff_logical_root =
        logical_root.empty() ? normalize_logical(root) : normalize_logical(logical_root);
    const auto scope = lock_scope(root, eff_logical_root);
    refuse_virtual_root(scope, root, "add");
    const auto lock = lock_path(scope.root);
    const auto manifest_path = required_manifest_in(root);
    const bool from_git = !source.git.empty();
    const int git_selectors = (!source.rev.empty() ? 1 : 0) + (!source.tag.empty() ? 1 : 0) +
                              (!source.branch.empty() ? 1 : 0) + (!source.version.empty() ? 1 : 0);
    if (from_git == !source.path.empty()) {
        fail("PKG0001", "add requires an alias and either --path DIRECTORY or --git URL "
                        "[--rev H | --tag T | --branch B | --version V]");
    }
    if (from_git && git_selectors != 1) {
        fail("PKG0001", "add --git requires exactly one of --rev, --tag, --branch, or --version");
    }
    if (from_git && !source.subdir.empty() && !source.package.empty()) {
        fail("PKG0001", "add --git cannot combine --subdir and --package");
    }
    if (!from_git && (git_selectors != 0 || !source.subdir.empty() || !source.package.empty())) {
        fail("PKG0001", "add --rev, --tag, --branch, --version, --subdir, and --package require "
                        "--git");
    }
    fs::path selected;
    toml::table entry;
    if (from_git) {
        // Untrusted URL / selectors: the same checks as a manifest row, before anything is written.
        if (!valid_git_url(source.git)) {
            fail("PKG0001", "add --git takes an https://, ssh://, file://, or user@host:path "
                            "URL (<= 2048 bytes)");
        }
        entry = toml::table{{"git", source.git}};
        if (!source.rev.empty()) {
            if (!valid_git_rev_spec(source.rev)) {
                fail("PKG0001", "add --rev takes a 7- to 64-digit lower-case hex commit hash");
            }
            entry.insert("rev", source.rev);
        } else if (!source.tag.empty()) {
            if (!valid_git_ref(source.tag)) {
                fail("PKG0001", "add --tag takes 1..256 bytes of safe printable ASCII without "
                                "whitespace, '..', or leading '-'");
            }
            entry.insert("tag", source.tag);
        } else if (!source.branch.empty()) {
            if (!valid_git_ref(source.branch)) {
                fail("PKG0001", "add --branch takes 1..256 bytes of safe printable ASCII without "
                                "whitespace, '..', or leading '-'");
            }
            entry.insert("branch", source.branch);
        } else {
            if (!valid_semver_req(source.version)) {
                fail("PKG0001", "add --version takes a valid semver requirement (1..256 bytes)");
            }
            entry.insert("version", source.version);
        }
        if (!source.subdir.empty()) {
            if (!valid_git_subdir(source.subdir)) {
                fail("PKG0001", "add --subdir takes a safe relative path (1..256 bytes)");
            }
            entry.insert("subdir", source.subdir);
        } else if (!source.package.empty()) {
            if (!valid_git_package_name(source.package)) {
                fail("PKG0001", "add --package takes a valid package name (1..256 bytes)");
            }
            entry.insert("package", source.package);
        }
    } else {
        const fs::path logical_selected = normalize_logical(source.path);
        selected = fs::weakly_canonical(logical_selected);
        if (!fs::is_directory(selected)) {
            fail("PKG0002", "local dependency is unavailable: " + selected.string());
        }
        const std::string dep_path = logical_selected.lexically_relative(eff_logical_root).empty()
                                         ? portable(selected, root)
                                         : portable(logical_selected, eff_logical_root);
        entry = toml::table{{"path", dep_path}};
    }
    auto manifest = document(manifest_path);
    auto* dependencies = manifest["dependencies"].as_table();
    if (!dependencies) {
        manifest.insert("dependencies", toml::table{});
        dependencies = manifest["dependencies"].as_table();
    }
    if (const auto* existing = (*dependencies)[alias].as_table()) {
        const auto old_path = (*existing)["path"].value<std::string>();
        const auto old_git = (*existing)["git"].value<std::string>();
        const auto old_rev = (*existing)["rev"].value<std::string>().value_or("");
        const auto old_tag = (*existing)["tag"].value<std::string>().value_or("");
        const auto old_branch = (*existing)["branch"].value<std::string>().value_or("");
        const auto old_version = (*existing)["version"].value<std::string>().value_or("");
        const auto old_subdir = (*existing)["subdir"].value<std::string>().value_or("");
        const auto old_package = (*existing)["package"].value<std::string>().value_or("");
        const auto old_resolved = [&]() -> fs::path {
            if (!old_path) {
                return {};
            }
            const fs::path given(*old_path);
            return fs::weakly_canonical(given.is_absolute() || given.has_root_name() ||
                                                given.has_root_directory()
                                            ? given
                                            : normalize_logical(eff_logical_root / given));
        };
        const bool same = from_git
                              ? !old_path && old_git == source.git && old_rev == source.rev &&
                                    old_tag == source.tag && old_branch == source.branch &&
                                    old_version == source.version && old_subdir == source.subdir &&
                                    old_package == source.package
                              : !old_git && old_path && old_resolved() == selected;
        if (same) {
            resolve(root, locked, true, offline, eff_logical_root);
            return;
        }
    }
    if (locked) {
        fail("PKG0007",
             "add would change dependency resolution under --locked; no files were modified");
    }
    std::optional<toml::table> existing_lock;
    if (fs::is_regular_file(lock)) {
        existing_lock = document(lock);
        check_lock_format(*existing_lock, lock);
    }
    std::map<std::pair<std::string, std::string>, GitKeepPin> kept_pins;
    if (existing_lock) {
        kept_pins = extract_lock_pins(*existing_lock, scope.root, scope.logical_root, root, alias);
    }
    const auto manifest_text = update_manifest_dependency(manifest_path, alias, entry);
    dependencies->insert_or_assign(alias, entry);
    git_fetch = offline ? GitFetch::offline : GitFetch::allowed;
    auto candidate = fresh_graph(scope.root, &manifest, scope.members, root, scope.logical_root,
                                 scope.logical_members, existing_lock ? &kept_pins : nullptr);
    writable_metadata(manifest_path);
    writable_metadata(lock);
    // Check both sizes before writing either, so a refusal leaves the pair consistent.
    auto fresh_lock = locked_graph(candidate);
    if (existing_lock) {
        fresh_lock = with_c_import_rows(std::move(fresh_lock), *existing_lock);
    }
    const auto lock_text = text(fresh_lock);
    check_metadata_size(manifest_path, manifest_text);
    check_metadata_size(lock, lock_text);
    // Both are staged before either is published; lock first, so a failed second rename leaves
    // the user-authored manifest exactly as it was.
    write_changed({{lock, lock_text}, {manifest_path, manifest_text}});
}
Graph update(const fs::path& root, const std::string& alias, bool offline,
             const fs::path& logical_root) {
    git_fetch = offline ? GitFetch::offline : GitFetch::allowed;
    const auto scope = lock_scope(root, logical_root);
    const auto lock = lock_path(scope.root);
    std::optional<toml::table> old;
    std::map<std::pair<std::string, std::string>, std::string> pinned;
    std::map<std::tuple<std::string, std::string, std::string>, std::string> old_tags;
    if (fs::is_regular_file(lock)) {
        old = document(lock);
        check_lock_format(*old, lock);
        // The old lock is untrusted: validate every row strictly before using any pin or warning
        // text, and never echo untrusted values or open paths from it.
        const auto* rows = (*old)["packages"].as_array();
        if (!rows) {
            fail("PKG0007", "invalid locked packages metadata");
        }
        for (const auto& node : *rows) {
            const auto* row = node.as_table();
            if (!row) {
                fail("PKG0007", "invalid locked package entry");
            }
            const auto source = (*row)["source"].value<std::string>();
            if (!source || (*source != "path" && *source != "git")) {
                fail("PKG0007", "invalid locked package source");
            }
            if (*source != "git") {
                continue;
            }
            const auto git = (*row)["git"].value<std::string>();
            const auto rev = (*row)["rev"].value<std::string>();
            const auto sum = (*row)["checksum"].value<std::string>();
            if (!git || !rev || !sum || !valid_git_url(*git) || !valid_git_rev(*rev) ||
                !valid_lock_checksum(*sum)) {
                fail("PKG0007", "invalid locked git source");
            }
            std::string sub;
            if (row->contains("subdir")) {
                const auto parsed_sub = (*row)["subdir"].value<std::string>();
                if (!parsed_sub || !locked_subdir(*parsed_sub)) {
                    fail("PKG0007", "invalid locked git subdirectory");
                }
                sub = *parsed_sub;
            }
            const auto tags = read_lock_git_refs(*row, "tag", "tags", "invalid locked git tag");
            (void)read_lock_git_refs(*row, "branch", "branches", "invalid locked git branch");
            pinned.emplace(std::pair{*git, *rev}, *sum);
            for (const auto& t : tags) {
                old_tags.emplace(std::tuple{*git, sub, t}, *rev);
            }
        }
    }
    std::map<std::pair<std::string, std::string>, GitKeepPin> kept_pins;
    if (!alias.empty()) {
        refuse_virtual_root(scope, root, "update ALIAS");
        const auto manifest = document(required_manifest_in(root));
        const auto* entry = manifest["dependencies"][alias].as_table();
        if (!valid_alias(alias) || !entry) {
            fail("PKG0001", "update names no dependency of the root package: " + shown_key(alias));
        }
        std::string locked_rev;
        if (old) {
            kept_pins =
                extract_lock_pins(*old, scope.root, scope.logical_root, root, alias, &locked_rev);
        }
        const auto url = (*entry)["git"].value<std::string>();
        if (url && !offline) {
            const auto manifest_rev = (*entry)["rev"].value<std::string>().value_or("");
            const std::string& discard_rev =
                valid_git_rev(manifest_rev) ? manifest_rev : locked_rev;
            if (!discard_rev.empty()) {
                discard_git_checkout(*url, discard_rev);
            }
        }
    }
    auto graph = fresh_graph(scope.root, nullptr, scope.members, {}, scope.logical_root,
                             scope.logical_members, (!alias.empty() && old) ? &kept_pins : nullptr);
    if (old) {
        for (const auto& [id, package] : graph.packages) {
            (void)id;
            const auto found = pinned.find({package.git, package.rev});
            if (!package.git.empty() && found != pinned.end() &&
                found->second != package.checksum) {
                fail("PKG0007", "git dependency content changed under its locked rev (history "
                                "rewritten or cache tampered); crux.lock was not changed: " +
                                    package.git + " " + package.rev);
            }
            if (!package.git.empty()) {
                for (const auto& tag : package.git_tags) {
                    if (const auto prev = old_tags.find({package.git, package.subdir, tag});
                        prev != old_tags.end() && prev->second != package.rev) {
                        graph.warnings.push_back("git tag '" + tag + "' for " + package.git +
                                                 " moved from " + prev->second + " to " +
                                                 package.rev);
                    }
                }
            }
        }
    }
    auto fresh = locked_graph(graph);
    if (old) {
        fresh = with_c_import_rows(std::move(fresh), *old);
    }
    write_metadata(lock, text(fresh));
    auto warnings = std::move(graph.warnings);
    member_view(graph, root, scope);
    graph.warnings = std::move(warnings);
    return graph;
}
std::string source_plan(const Graph& graph) {
    return source_plan(graph, resolve_features(graph, {}), {});
}
std::string source_plan(const Graph& graph, const FeatureSets& features,
                        const std::vector<std::string>& profiles) {
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        // H5.3a slice 2: each package's conditions see its own feature set (cruxc E0804 checks
        // names against `declared_features`).
        toml::array declared, enabled;
        for (const auto& [name, unused] : package.features) {
            declared.push_back(name);
        }
        if (const auto found = features.find(id); found != features.end()) {
            for (const auto& name : found->second) {
                enabled.push_back(name);
            }
        }
        nodes.push_back(toml::table{{"id", id},
                                    {"name", package.name},
                                    {"version", package.version},
                                    {"root", package.root.generic_string()},
                                    {"source_root", portable(package.source_root, package.root)},
                                    {"entry", portable(package.entry, package.root)},
                                    {"dependencies", std::move(dependencies)},
                                    {"declared_features", std::move(declared)},
                                    {"features", std::move(enabled)}});
    }
    toml::table data{
        {"schema_version", 2}, {"entry_package", graph.entry}, {"packages", std::move(nodes)}};
    if (!profiles.empty()) {
        toml::array chain;
        for (const auto& name : profiles) {
            chain.push_back(name);
        }
        data.insert("profiles", std::move(chain));
    }
    auto plan = text(data);
    // cruxc reads the plan under the same bound: refuse here rather than hand it an unreadable one.
    if (plan.size() > metadata_size_limit()) {
        fail("PKG0001", "compiler source plan (" + std::to_string(plan.size()) +
                            " bytes) exceeds " + metadata_size_limit_text());
    }
    return plan;
}
std::string graph_json(const Graph& graph) {
    std::string result = "[";
    for (const auto& [id, package] : graph.packages) {
        if (result.size() > 1) {
            result += ',';
        }
        const std::string pkg_path = !package.logical_root.empty() && !graph.logical_root.empty()
                                         ? portable(package.logical_root, graph.logical_root)
                                         : portable(package.root, graph.root);
        result += "{\"id\":" + json_string(id) + ",\"name\":" + json_string(package.name) +
                  ",\"version\":" + json_string(package.version) +
                  ",\"source\":\"path\",\"path\":" + json_string(pkg_path) + '}';
    }
    return result + ']';
}
void create(const fs::path& destination, bool library, bool clynx_mode) {
    if (fs::exists(destination)) {
        fail("PKG0003", "new project destination already exists: " + destination.string());
    }
    const auto name = destination.filename().string();
    if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        })) {
        fail("PKG0001", "new project requires a directory name");
    }
    const auto entry = library ? "src/lib.cx" : "src/main.cx";
    const auto manifest = text(toml::table{
        {"package", toml::table{{"name", name}, {"version", "0.1.0"}, {"entry", entry}}}});
    write_file(destination / (clynx_mode ? "clynx.toml" : "crux.toml"), manifest);
    write_file(destination / entry, library ? "module lib;\n\npub fn value(): i32 { return 42; }\n"
                                            : "module main;\n\nfn main(): i32 { return 0; }\n");
    write_file(destination / ".gitignore", clynx_mode ? "/.clynx/\n" : "/.crux/\n");
    resolve(fs::canonical(destination), false, true);
}

MigrationReport migrate(const fs::path& root, bool dry_run) {
    const auto scope = lock_scope(root);
    MigrationReport report;
    report.root = scope.root;
    report.dry_run = dry_run;

    std::vector<fs::path> directories{scope.root};
    for (const auto& member : scope.members) {
        if (std::find(directories.begin(), directories.end(), member) == directories.end()) {
            directories.push_back(member);
        }
    }

    const auto migrate_gitignore = [&](const fs::path& dir) {
        const auto gi = dir / ".gitignore";
        std::error_code ec;
        if (!fs::is_regular_file(gi, ec)) {
            return;
        }
        auto read = read_bounded(gi, metadata_size_limit());
        if (read.status != BoundedRead::Ok) {
            return;
        }
        std::string updated = read.text;
        bool changed = false;
        for (const auto& [from_pat, to_pat] :
             {std::pair<std::string_view, std::string_view>{"/.crux/", "/.clynx/"},
              std::pair<std::string_view, std::string_view>{".crux/", ".clynx/"},
              std::pair<std::string_view, std::string_view>{"/.crux", "/.clynx"}}) {
            size_t pos = 0;
            while ((pos = updated.find(from_pat, pos)) != std::string::npos) {
                // Only replace the line/token if it isn't already `.clynx` or `.crux-fmt.toml`
                if (updated.compare(pos, from_pat.size(), from_pat) == 0 &&
                    (pos + from_pat.size() >= updated.size() ||
                     updated[pos + from_pat.size()] == '\n' ||
                     updated[pos + from_pat.size()] == '\r' ||
                     updated[pos + from_pat.size()] == ' ' ||
                     updated[pos + from_pat.size()] == '\t')) {
                    updated.replace(pos, from_pat.size(), to_pat);
                    pos += to_pat.size();
                    changed = true;
                } else {
                    pos += from_pat.size();
                }
            }
        }
        if (changed) {
            if (!dry_run) {
                write_file(gi, updated);
            }
            report.steps.push_back({"update_gitignore", gi.string(), gi.string(),
                                    "updated .gitignore /.crux -> /.clynx"});
        }
    };

    const auto rename_entry = [&](const std::string& kind, const fs::path& src, const fs::path& dst,
                                  const std::string& note) {
        if (!dry_run) {
            std::error_code ec;
            fs::rename(src, dst, ec);
            if (ec) {
                fail("PKG0003",
                     "cannot rename " + src.string() + " to " + dst.string() + ": " + ec.message());
            }
        }
        report.steps.push_back({kind, src.string(), dst.string(), note});
    };

    for (const auto& dir : directories) {
        std::error_code ec;
        const auto legacy_manifest = dir / "crux.toml";
        const auto new_manifest = dir / "clynx.toml";
        const bool has_legacy_manifest = fs::is_regular_file(legacy_manifest, ec);
        const bool has_new_manifest = fs::is_regular_file(new_manifest, ec);
        if (has_legacy_manifest && has_new_manifest) {
            fail("PKG0001", "both clynx.toml and crux.toml exist in " + dir.string() +
                                "; remove crux.toml or resolve before migrating");
        }
        if (has_legacy_manifest) {
            rename_entry("rename_manifest", legacy_manifest, new_manifest,
                         "crux.toml -> clynx.toml");
        }

        const auto legacy_lock = dir / "crux.lock";
        const auto new_lock = dir / "clynx.lock";
        const bool has_legacy_lock = fs::is_regular_file(legacy_lock, ec);
        const bool has_new_lock = fs::is_regular_file(new_lock, ec);
        if (has_legacy_lock && has_new_lock) {
            report.warnings.push_back("skipped lock rename in " + dir.string() +
                                      ": both crux.lock and clynx.lock exist");
        } else if (has_legacy_lock) {
            rename_entry("rename_lock", legacy_lock, new_lock, "crux.lock -> clynx.lock");
        }

        const auto legacy_state = dir / ".crux";
        const auto new_state = dir / ".clynx";
        const bool has_legacy_state = fs::exists(legacy_state, ec);
        const bool has_new_state = fs::exists(new_state, ec);
        if (has_legacy_state && has_new_state) {
            report.warnings.push_back("skipped state dir rename in " + dir.string() +
                                      ": both .crux and .clynx exist");
        } else if (has_legacy_state) {
            rename_entry("rename_state_dir", legacy_state, new_state, ".crux -> .clynx");
        }

        migrate_gitignore(dir);
    }
    return report;
}
} // namespace crux::project
