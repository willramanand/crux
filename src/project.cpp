#include "project.hpp"

#include "noop.hpp"
#include "toml_include.hpp"

#include <fstream>

namespace crux::project {
namespace {
[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}
// Whether any entry occupies `path`. Unlike fs::exists this does not follow symlinks, so a
// dangling one counts. A status that cannot be read (say, a directory without search
// permission) is an error, never an answer: either answer would let migration skip sources or
// misreport a conflict.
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
// The pre-rename manifest (or lock) in a directory; two legacy generations at once conflict.
// Any entry counts, a dangling symlink included: it is a conflict to resolve, not an absence.
std::optional<fs::path> legacy_file(const fs::path& directory, bool lock) {
    std::optional<fs::path> found;
    for (const auto& format : legacy_formats) {
        auto path = directory / (lock ? format.lock : format.manifest);
        if (occupied(path)) {
            if (found) {
                fail("PKG0003", "multiple legacy " + std::string(lock ? "lockfiles" : "manifests") +
                                    " at " + directory.string() + "; keep one and migrate it");
            }
            found = std::move(path);
        }
    }
    return found;
}
// Migration's project boundary: a directory holding any manifest entry, a dangling symlink
// included, is its own project, so its sources are never migrated as the parent's.
bool has_manifest(const fs::path& directory) {
    return occupied(directory / "crux.toml") ||
           std::any_of(legacy_formats.begin(), legacy_formats.end(),
                       [&](const auto& format) { return occupied(directory / format.manifest); });
}
std::string text(const toml::table& table) {
    std::ostringstream out;
    out << table;
    return out.str() + '\n';
}
// Legacy manifest and lock inputs of a migration (prototype bound, unchanged; current metadata
// uses metadata_size_limit()).
constexpr size_t migrate_metadata_limit = size_t{1024} * 1024;
// Per-file bound of a migration read (kept from the prototype: migration rewrites legacy trees
// in place, so its bounds stay fixed independent of the compiler's source_size_limit()).
constexpr size_t migrate_file_limit = size_t{4} * 1024 * 1024;
// Sources one migration reads and holds (each at most migrate_file_limit) before writing any.
constexpr size_t migrate_source_limit = 10000;
// Total source bytes one migration holds in memory (twice, for edited sources) before writing.
constexpr size_t migrate_bytes_limit = size_t{256} * 1024 * 1024;
// `legacy`: a migration input, held to the unchanged prototype bound.
toml::table document(const fs::path& path, bool legacy = false) {
    if (!fs::is_regular_file(path)) {
        fail("PKG0002",
             "missing input: " + path.string() + "; prepare declared dependencies with crux fetch");
    }
    // The limit is enforced on the bytes read, not the stat size, which can understate a
    // growing file or a /proc-style file that reports 0.
    auto input = read_bounded(path, legacy ? migrate_metadata_limit : metadata_size_limit());
    if (input.status == BoundedRead::TooLarge) {
        fail("PKG0001", "manifest/lock input exceeds " +
                            (legacy ? std::string("the 1 MiB legacy migration limit")
                                    : metadata_size_limit_text()) +
                            ": " + path.string());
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
fs::path contained(const fs::path& root, const std::string& relative) {
    if (fs::path(relative).is_absolute()) {
        fail("PKG0001", "package source paths must be relative: " + relative);
    }
    auto path = fs::weakly_canonical(root / relative);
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
fs::path c_import_path(const fs::path& root, const std::string& relative, const std::string& where,
                       bool directory) {
    const fs::path given(relative);
    const bool parent =
        std::any_of(given.begin(), given.end(), [](const fs::path& part) { return part == ".."; });
    if (relative.empty() || given.is_absolute() || given.has_root_name() ||
        given.has_root_directory() || parent) {
        fail("PKG0001", where + " paths must be relative to the package root, without '..'");
    }
    std::error_code error;
    const auto path = fs::weakly_canonical(root / given, error);
    const auto inside = path.lexically_relative(root);
    if (error || inside.empty() || *inside.begin() == ".." || inside.is_absolute()) {
        fail("PKG0001", where + " path resolves outside the package root");
    }
    if (directory ? !fs::is_directory(path, error) : !fs::is_regular_file(path, error)) {
        fail("PKG0002", where + (directory ? " include is not a directory inside the package"
                                           : " header is not a file inside the package"));
    }
    return path;
}
// Slice 3 (D793): an include root `${NAME}` or `${NAME}/rel/dir` outside the package. Trust
// rule: the root manifest (D-C288) may name only directories the user's environment points at
// (an SDK variable such as VULKAN_SDK), never a literal absolute path; NAME is a C identifier,
// its value an absolute path, `rel` has no `..` / root, and the canonical result (links
// resolved) stays under the canonical value. Values are never echoed.
fs::path c_import_env_root(const std::string& text, const std::string& where) {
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
    const auto path = error ? fs::path{} : fs::weakly_canonical(base / relative, error);
    // An empty relative result = no lexical path (another drive / UNC root): outside too.
    const auto inside = path.lexically_relative(base);
    if (error || path.empty() || inside.empty() || *inside.begin() == "..") {
        fail("PKG0001", where + " ${" + name + "} sub-path resolves outside " + name);
    }
    if (!fs::is_directory(path, error)) {
        fail("PKG0002", where + " ${" + name + "} include is not a directory");
    }
    return path;
}
fs::path c_import_root(const fs::path& root, const std::string& text, const std::string& where) {
    return text.starts_with("${") ? c_import_env_root(text, where)
                                  : c_import_path(root, text, where, true);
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
                    import.includes.push_back(
                        c_import_root(root, text_of(item, where + " include"), where));
                }
            } else if (field.str() == "system_include") {
                const auto* list = list_of(entry, where + " system_include", max_c_import_includes);
                for (const auto& item : *list) {
                    import.system_includes.push_back(
                        c_import_root(root, text_of(item, where + " system_include"), where));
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
                if (segments.front() == "std" || segments.front() == "crux") {
                    fail("PKG0001", where + " module must not start with the reserved root " +
                                        segments.front());
                }
            } else {
                fail("PKG0001", where + " supports only the header, include, system_include, "
                                        "clang_builtins, define and module keys");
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
Package package_at(const fs::path& root, const fs::path& workspace,
                   const toml::table* replacement = nullptr, bool migration = false,
                   const std::string& migrated_extension = {}) {
    const auto legacy = legacy_file(root, false);
    if (!migration && legacy) {
        fail("PKG0003", "legacy or conflicting manifest at " + root.string() +
                            "; run crux migrate explicitly");
    }
    if (migration && legacy && occupied(root / "crux.toml")) {
        fail("PKG0003", "both old and new manifests exist: " + root.string());
    }
    auto data =
        replacement ? *replacement : document(migration && legacy ? *legacy : root / "crux.toml");
    for (const auto& [key, unused] : data) {
        (void)unused;
        if (key.str() != "package" && key.str() != "dependencies" && key.str() != "tool" &&
            key.str() != "native" && key.str() != "profile" && key.str() != "target" &&
            key.str() != "c-import" && key.str() != "features") {
            fail("PKG0901", "unsupported manifest section: " + std::string(key.str()) +
                                "; arbitrary hooks are not executed");
        }
    }
    Package package;
    // R6a.8 (D988): `[target.<alias>] libraries = ["user32"]`. Untrusted input: known target
    // names only, the one key, bare library names (valid_link_library: never a linker flag or a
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
                if (field.str() != "libraries") {
                    fail("PKG0001", where + " supports only the libraries key");
                }
                const auto* list = value.as_array();
                if (!list) {
                    fail("PKG0001", where + " libraries must be an array of library names");
                }
                if (list->size() > max_link_libraries) {
                    fail("PKG0001", where + " libraries holds at most " +
                                        std::to_string(max_link_libraries) + " names");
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
    const auto* declaration = data["package"].as_table();
    if (!declaration) {
        fail("PKG0001", "crux.toml requires [package]");
    }
    if (declaration->contains("build") || declaration->contains("hooks")) {
        fail("PKG0901", "ordinary packages cannot execute arbitrary build hooks");
    }
    package.root = fs::canonical(root);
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
                if (field.str() != "debug") {
                    fail("PKG0001", "[profile." + std::string(name.str()) +
                                        "] supports only the debug and sanitize keys");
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
                if (!text || !crux::valid_build_name(text->get())) {
                    fail("PKG0001", "[features] entries name features of this package "
                                    "(dependency features are not supported yet)");
                }
                entries.push_back(text->get());
            }
            (is_default ? package.default_features : package.features[std::string(name.str())]) =
                std::move(entries);
        }
        auto declared = [&](const std::vector<std::string>& entries) {
            for (const auto& entry : entries) {
                if (!package.features.contains(entry)) {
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
            std::vector<std::string> candidates{stem + ".cx"};
            for (const auto& format : legacy_formats) {
                if (migration) {
                    candidates.push_back(stem + std::string(format.extension));
                }
            }
            const auto found =
                std::find_if(candidates.begin(), candidates.end(),
                             [&](const auto& c) { return fs::is_regular_file(root / c); });
            if (found != candidates.end()) {
                entry = *found;
                break;
            }
        }
    }
    if (!migrated_extension.empty()) {
        auto selected = fs::path(entry);
        selected.replace_extension(migrated_extension);
        entry = selected.generic_string();
    }
    package.entry = contained(root, entry);
    // The same entry under the current or another legacy extension.
    bool counterpart = false;
    std::vector<std::string_view> extensions{".cx"};
    for (const auto& format : legacy_formats) {
        extensions.push_back(format.extension);
    }
    for (const auto extension : extensions) {
        auto other = package.entry;
        other.replace_extension(extension);
        counterpart = counterpart || (other != package.entry && fs::is_regular_file(other));
    }
    if (migration && occupied(package.entry) && counterpart) {
        fail("PKG0003", "duplicate old/new entry sources: " + package.entry.string());
    }
    if (!fs::is_regular_file(package.entry) && !(migration && counterpart)) {
        fail("PKG0002", "missing package entry: " + package.entry.string());
    }
    if (package.entry.extension() != ".cx" && !(migration && legacy_source(package.entry))) {
        fail("PKG0003", "package entries require .cx sources; run crux migrate explicitly");
    }
    if (data.contains("native")) {
        fail("PKG0901", "native recipes are being integrated; foreign-call/binding execution "
                        "remains unsupported");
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
            if (!valid_alias(alias) || !requirement) {
                fail("PKG0004", "dependency keys must be explicit source identifiers with a local "
                                "path table: " +
                                    alias);
            }
            for (const auto& [field, unused] : *requirement) {
                (void)unused;
                if (field.str() != "path" && field.str() != "version") {
                    fail("PKG0901", "only local/path sources with optional exact versions are "
                                    "supported; unsupported field: " +
                                        std::string(field.str()));
                }
            }
            auto path = required(*requirement, "path");
            auto version = (*requirement)["version"].value_or(std::string{});
            const auto selected = fs::weakly_canonical(root / path);
            if (!fs::is_directory(selected)) {
                fail("PKG0002", "local dependency is unavailable: " + selected.string());
            }
            package.requirements.emplace(alias, Dependency{selected, version});
            requirements.insert(
                alias, toml::table{{"path", portable(selected, root)}, {"version", version}});
        }
    }
    resolution.insert("dependencies", std::move(requirements));
    // R6a.8: only a package that names libraries changes its lock digest.
    if (!package.libraries.empty()) {
        toml::table targets;
        for (const auto& [name, names] : package.libraries) {
            toml::array list;
            for (const auto& library : names) {
                list.push_back(library);
            }
            targets.insert(name, toml::table{{"libraries", std::move(list)}});
        }
        resolution.insert("target", std::move(targets));
    }
    // Persisted in crux.lock: keep the legacy spelling so existing locks stay valid.
    package.declaration = lock_fingerprint(text(resolution));
    package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' +
                                         portable(package.root, workspace));
    return package;
}
toml::table locked_graph(const Graph& graph) {
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        nodes.push_back(toml::table{{"id", id},
                                    {"name", package.name},
                                    {"version", package.version},
                                    {"source", "path"},
                                    {"path", portable(package.root, graph.root)},
                                    {"declaration", package.declaration},
                                    {"dependencies", std::move(dependencies)}});
    }
    return toml::table{
        {"format_version", 1}, {"root", graph.entry}, {"packages", std::move(nodes)}};
}
// D791: a rewritten lock keeps the build-recorded `[[c_import]]` rows of the old one (checked
// again when the next build reads them).
toml::table with_c_import_rows(toml::table fresh, const toml::table& old) {
    if (const auto* rows = old.get("c_import")) {
        fresh.insert("c_import", *rows);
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
std::string migrate_visibility(const std::string& input) {
    std::string output;
    auto word = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    };
    for (size_t i = 0; i < input.size();) {
        const size_t start = i;
        if (input.compare(i, 2, "//") == 0) {
            const auto end = input.find('\n', i);
            i = end == std::string::npos ? input.size() : end;
        } else if (input.compare(i, 2, "/*") == 0) {
            const auto end = input.find("*/", i + 2);
            if (end == std::string::npos) {
                fail("PKG0003", "unterminated source comment; fix it before migration");
            }
            i = end + 2;
        } else if (input[i] == '"' || input[i] == '\'') {
            const char quote = input[i++];
            bool closed = false;
            while (i < input.size()) {
                if (input[i] == '\\') {
                    i += std::min(size_t{2}, input.size() - i);
                } else if (input[i++] == quote) {
                    closed = true;
                    break;
                }
            }
            if (!closed) {
                fail("PKG0003", "unterminated source literal; fix it before migration");
            }
        } else if (word(input[i])) {
            while (i < input.size() && word(input[i])) {
                ++i;
            }
            if (input.compare(start, i - start, "public") == 0) {
                output += "pub";
                continue;
            }
        } else {
            ++i;
        }
        output.append(input, start, i - start);
    }
    return output;
}
std::string migrate_module_paths(const std::string& input, const fs::path& path) {
    Source masked{path.string(), input, {}};
    for (size_t i = 0; i < input.size();) {
        if (input.compare(i, 2, "//") == 0) {
            const auto end = input.find('\n', i);
            i = end == std::string::npos ? input.size() : end;
        } else if (input.compare(i, 2, "/*") == 0) {
            const auto end = input.find("*/", i + 2);
            if (end == std::string::npos) {
                fail("PKG0003", "unterminated source comment before module migration");
            }
            i = end + 2;
        } else if (input[i] == '"' || input[i] == '\'') {
            const auto start = i;
            const char quote = input[i++];
            while (i < input.size()) {
                if (input[i] == '\\') {
                    i += std::min(size_t{2}, input.size() - i);
                } else if (input[i++] == quote) {
                    break;
                }
            }
            std::fill(masked.text.begin() + static_cast<std::ptrdiff_t>(start),
                      masked.text.begin() + static_cast<std::ptrdiff_t>(i), ' ');
        } else {
            ++i;
        }
    }
    std::vector<Token> tokens;
    try {
        tokens = lex(masked);
    } catch (const Stop&) {
        fail("PKG0003", "cannot safely tokenize source for migration: " + path.string() +
                            "; migrate unsupported syntax manually");
    }
    std::set<std::vector<std::string>> prefixes;
    std::set<size_t> declarations;
    std::map<size_t, size_t> replacements;
    auto separator = [](const Token& token) { return token.text == "." || token.text == "::"; };
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].text != "module" && tokens[i].text != "import") {
            continue;
        }
        const auto start = i;
        const bool imported = tokens[i].text == "import";
        size_t at = i + 1;
        std::vector<std::string> parts;
        if (tokens[at].kind != Token::Word) {
            fail("PKG0003", "invalid module/import path before migration: " + path.string());
        }
        parts.push_back(tokens[at++].text);
        while (at + 1 < tokens.size() && separator(tokens[at]) &&
               tokens[at + 1].kind == Token::Word) {
            if (tokens[at].text == ".") {
                replacements[tokens[at].span.start] = tokens[at].span.end;
            }
            parts.push_back(tokens[at + 1].text);
            at += 2;
        }
        auto alias = parts.back();
        if (tokens[at].text == "as" && at + 2 < tokens.size() &&
            tokens[at + 1].kind == Token::Word) {
            alias = tokens[at + 1].text;
            at += 2;
        }
        if (at >= tokens.size() || tokens[at].text != ";") {
            fail("PKG0003", "invalid module/import declaration before migration: " + path.string());
        }
        prefixes.insert(parts);
        if (imported) {
            prefixes.insert({alias});
        }
        for (size_t index = start; index <= at; ++index) {
            declarations.insert(index);
        }
        i = at;
    }
    std::set<std::string> shadowed;
    std::set<std::string> local_types;
    size_t parentheses = 0;
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (tokens[i].text == "(") {
            ++parentheses;
        } else if (tokens[i].text == ")" && parentheses) {
            --parentheses;
        }
        if ((tokens[i].text == "let" || tokens[i].text == "var") &&
            tokens[i + 1].kind == Token::Word) {
            shadowed.insert(tokens[i + 1].text);
        }
        if ((tokens[i].text == "struct" || tokens[i].text == "enum") &&
            tokens[i + 1].kind == Token::Word) {
            local_types.insert(tokens[i + 1].text);
        }
        if (parentheses && tokens[i].kind == Token::Word && tokens[i + 1].text == ":" && i &&
            (tokens[i - 1].text == "(" || tokens[i - 1].text == ",")) {
            shadowed.insert(tokens[i].text);
        }
    }
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (declarations.contains(i) || tokens[i].kind != Token::Word ||
            (i && (separator(tokens[i - 1]) || tokens[i - 1].text == "fn"))) {
            continue;
        }
        for (const auto& prefix : prefixes) {
            if (prefix.size() == 1 && local_types.contains(prefix.front())) {
                continue;
            }
            size_t at = i;
            std::vector<size_t> dots;
            bool match = true;
            for (size_t part = 0; part < prefix.size(); ++part) {
                if (at >= tokens.size() || tokens[at].text != prefix[part]) {
                    match = false;
                    break;
                }
                ++at;
                if (at + 1 >= tokens.size() || !separator(tokens[at]) ||
                    tokens[at + 1].kind != Token::Word) {
                    match = false;
                    break;
                }
                if (tokens[at].text == ".") {
                    dots.push_back(at);
                }
                ++at;
            }
            if (!match || dots.empty()) {
                continue;
            }
            if (shadowed.contains(prefix.front())) {
                fail("PKG0003", "ambiguous dotted qualification of shadowed name '" +
                                    prefix.front() + "' in " + path.string() +
                                    "; migrate that access explicitly before retrying");
            }
            for (auto dot : dots) {
                replacements[tokens[dot].span.start] = tokens[dot].span.end;
            }
        }
    }
    auto result = input;
    for (auto at = replacements.rbegin(); at != replacements.rend(); ++at) {
        result.replace(at->first, at->second - at->first, "::");
    }
    return result;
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
    enter(graph.entry);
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
    if (complete.size() != graph.packages.size()) {
        fail("PKG0001", "lock contains packages unreachable from its root");
    }
}
Graph fresh_graph(const fs::path& root, const toml::table* replacement = nullptr) {
    Graph graph;
    graph.root = root;
    std::map<fs::path, std::string> loaded;
    // Loads the package at `path` unless already loaded; returns its identity and whether it is
    // new (its requirements still to be walked).
    auto load = [&](const fs::path& path) -> std::pair<std::string, bool> {
        const auto canonical = fs::canonical(path);
        if (loaded.contains(canonical)) {
            return {loaded.at(canonical), false};
        }
        auto package = package_at(canonical, root, canonical == root ? replacement : nullptr);
        const auto id = package.id;
        loaded[canonical] = id;
        if (!graph.packages.emplace(id, package).second) {
            fail(
                "PKG0001",
                "distinct package sources produced a colliding identity; no aliasing is permitted");
        }
        return {id, true};
    };
    using Requirement = std::pair<const std::string, Dependency>;
    auto link = [&](const std::string& id, const Requirement& edge, const std::string& target) {
        const auto& [alias, requirement] = edge;
        if (!requirement.version.empty() &&
            graph.packages.at(target).version != requirement.version) {
            fail("PKG0006", "local dependency requires exact version " + requirement.version +
                                ": " + requirement.path.string());
        }
        graph.packages.at(id).dependencies.emplace(alias, target);
    };
    // Depth-first with an explicit stack (no native recursion), so a dependency chain may be as
    // long as the graph. A requirement whose target is new links once that target's walk ends,
    // as the recursive walk did.
    struct Frame {
        std::string id;
        std::map<std::string, Dependency>::const_iterator next;
        const Requirement* pending = nullptr;
        std::string pending_target;
    };
    graph.entry = load(root).first;
    std::vector<Frame> stack;
    stack.push_back(
        {graph.entry, graph.packages.at(graph.entry).requirements.begin(), nullptr, {}});
    while (!stack.empty()) {
        auto& frame = stack.back();
        if (frame.pending) {
            link(frame.id, *frame.pending, frame.pending_target);
            frame.pending = nullptr;
        }
        if (frame.next == graph.packages.at(frame.id).requirements.end()) {
            stack.pop_back();
            continue;
        }
        const auto& edge = *frame.next++;
        const auto [target, fresh] = load(edge.second.path);
        if (!fresh) {
            link(frame.id, edge, target);
            continue;
        }
        frame.pending = &edge;
        frame.pending_target = target;
        // Invalidates `frame`; the loop re-reads it.
        stack.push_back({target, graph.packages.at(target).requirements.begin(), nullptr, {}});
    }
    validate_cycle(graph);
    return graph;
}
// A lock recorded before a rename fingerprints the entry under a legacy extension; a package
// migrated since then still matches its recorded selection.
bool legacy_declaration(const fs::path& root, const fs::path& workspace,
                        const std::string& declaration) {
    return std::any_of(legacy_formats.begin(), legacy_formats.end(), [&](const auto& format) {
        return package_at(root, workspace, nullptr, true, std::string(format.extension))
                   .declaration == declaration;
    });
}
// One `[[packages]]` row of crux.lock, checked without touching the package it names.
struct LockedEntry {
    std::string id, name, version, declaration, path;
    fs::path selected; // weakly canonical root / path
    std::map<std::string, std::string> edges;
};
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
            selected = fs::weakly_canonical(root / recorded);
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
std::optional<Graph> locked_selection(const fs::path& root, const toml::table& data,
                                      bool migration = false) {
    const auto* nodes = data["packages"].as_array();
    // No count cap for current locks: the lock is bounded by metadata_size_limit() bytes (on
    // read and write), and the package graph it records has no size limit. Migration keeps its
    // prototype bound: a legacy lock was written by a tool that refused more than 128 packages.
    if (!nodes || nodes->empty()) {
        fail("PKG0007", "lock requires at least one package selection");
    }
    if (migration && nodes->size() > 128) {
        fail("PKG0007", "legacy lock requires 1..128 package selections");
    }
    for (const auto& [key, unused] : data) {
        (void)unused;
        if (key.str() != "format_version" && key.str() != "root" && key.str() != "packages" &&
            (migration || key.str() != "c_import")) {
            fail("PKG0007", "unsupported lock metadata must be migrated explicitly: " +
                                std::string(key.str()));
        }
    }
    const auto entry = required(data, "root");
    std::map<std::string, LockedEntry> entries;
    std::set<fs::path> paths;
    for (const auto& node : *nodes) {
        const auto* selection = node.as_table();
        if (!selection || (*selection)["source"].value_or(std::string{}) != "path") {
            fail("PKG0901", "only locked local/path sources are implemented");
        }
        static const std::set<std::string_view> fields = {
            "id", "name", "version", "source", "path", "declaration", "dependencies"};
        for (const auto& [key, unused] : *selection) {
            (void)unused;
            if (!fields.contains(key.str())) {
                fail("PKG0007",
                     "unsupported locked package metadata requires an explicit migration");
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
        row.path = required(*selection, "path");
        if (!row.id.starts_with("p_") || !lock_digest(std::string_view(row.id).substr(2))) {
            fail("PKG0007", "invalid locked package identity: " + row.id);
        }
        if (!lock_digest(row.declaration)) {
            fail("PKG0007", "invalid locked declaration digest: " + row.id);
        }
        row.selected = locked_path(root, row.path);
        if (!paths.insert(row.selected).second) {
            fail("PKG0007", "the lock duplicates one local package source");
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
    if (!entries.contains(entry) || entries.at(entry).selected != root) {
        fail("PKG0007", "lock root does not select the current project");
    }
    // Reachability over the lock alone (no package loaded yet).
    std::set<std::string> reached{entry};
    for (std::vector<std::string> work{entry}; !work.empty();) {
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
    graph.entry = entry;
    std::set<std::string> queued{entry};
    for (std::vector<std::string> work{entry}; !work.empty();) {
        const auto id = work.back();
        work.pop_back();
        const auto& row = entries.at(id);
        auto package = package_at(row.selected, root, nullptr, migration);
        if (migration && (row.declaration == package.declaration ||
                          legacy_declaration(row.selected, root, row.declaration))) {
            package.declaration = row.declaration;
        }
        if (package.id != id || package.name != row.name || package.version != row.version ||
            package.declaration != row.declaration ||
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
            if (target.selected != requirement.path ||
                (!requirement.version.empty() && target.version != requirement.version)) {
                return {};
            }
            if (queued.insert(edge->second).second) {
                work.push_back(edge->second);
            }
        }
        package.dependencies = row.edges;
        graph.packages.emplace(id, std::move(package));
    }
    validate_cycle(graph);
    // D791: `[[c_import]]` rows are build outputs (record_c_import_lock), not selections.
    auto selections = data;
    selections.erase("c_import");
    if (selections != locked_graph(graph)) {
        fail("PKG0007", "locked metadata is inconsistent with its declared selections");
    }
    graph.reused_lock = true;
    return graph;
}
} // namespace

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
        "null",     "unsafe", "interface", "impl", "const"};
    return !reserved.contains(value) && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    });
}
fs::path discover(const fs::path& start) {
    auto root = fs::absolute(start).lexically_normal();
    if (!fs::exists(root)) {
        fail("PKG0002", "requested manifest/directory does not exist: " + root.string());
    }
    if (fs::is_regular_file(root)) {
        const auto name = root.filename().string();
        if (name != "crux.toml" &&
            std::none_of(legacy_formats.begin(), legacy_formats.end(),
                         [&](const auto& format) { return format.manifest == name; })) {
            fail("PKG0001", "--manifest-path must name crux.toml or its containing directory");
        }
        root = root.parent_path();
    }
    for (;;) {
        if (legacy_file(root, false)) {
            fail("PKG0003", "legacy/conflicting project manifest at " + root.string() +
                                "; run crux migrate explicitly");
        }
        if (fs::is_regular_file(root / "crux.toml")) {
            return fs::canonical(root);
        }
        if (root == root.parent_path()) {
            fail("PKG0002", "no crux.toml found; create a project with crux new NAME");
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
    const auto package = package_at(root, root);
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
Graph resolve(const fs::path& root, bool locked, bool prepare) {
    const auto lock = root / "crux.lock";
    if (legacy_file(root, true)) {
        fail("PKG0003", "legacy/conflicting lockfile; run crux migrate explicitly");
    }
    if (fs::is_regular_file(lock)) {
        auto data = document(lock);
        if (data["format_version"].value_or(int64_t{0}) != 1) {
            fail("PKG0007", "unsupported lock format; preserve the lock and use a compatible "
                            "explicit migration");
        }
        if (auto graph = locked_selection(root, data)) {
            return *graph;
        }
        if (locked || !prepare) {
            fail("PKG0007", "lockfile is stale; run crux fetch without --locked to resolve the "
                            "declaration change");
        }
        auto graph = fresh_graph(root);
        write_metadata(lock, text(with_c_import_rows(locked_graph(graph), data)));
        return graph;
    }
    if (locked) {
        fail("PKG0007", "missing crux.lock; run crux fetch before using --locked");
    }
    auto graph = fresh_graph(root);
    if (!prepare && graph.packages.size() > 1) {
        fail("PKG0007", "dependencies are not prepared; run crux fetch explicitly before checking");
    }
    if (prepare) {
        write_metadata(lock, text(locked_graph(graph)));
    }
    return graph;
}
fs::path c_import_output(const fs::path& root, const CImport& import) {
    auto path = root / ".crux" / "c-import";
    for (const auto& segment : c_import_segments(import.module)) {
        path /= segment;
    }
    path += ".cx";
    return path;
}
std::string c_import_module_declaration(const CImport& import) {
    return import.module.substr(import.module.find("::") + 2);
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
    const auto lock = root / "crux.lock";
    if (!fs::is_regular_file(lock)) {
        return {};
    }
    return c_import_rows(document(lock));
}
void record_c_import_lock(const fs::path& root, const Package& package, const std::string& target,
                          const std::vector<CImportLock>& current, bool locked) {
    const auto lock = root / "crux.lock";
    if (!fs::is_regular_file(lock)) {
        if (locked) {
            fail("PKG0007", "missing crux.lock; run crux fetch before using --locked");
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
                message += "] has no crux.lock row for target ";
                message += target;
            } else if (found->generator != row.generator || found->headers != row.headers ||
                       found->output != row.output) {
                message += "] drifted from crux.lock (";
                message += found->generator != row.generator ? "generator"
                           : found->headers != row.headers   ? "headers"
                                                             : "output";
                message += ')';
            } else {
                continue;
            }
            message += "; run crux build without --locked to update the lock";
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
void attach_c_imports(Graph& graph) {
    auto& entry = graph.packages.at(graph.entry);
    for (const auto& [name, import] : entry.c_imports) {
        const auto alias = c_import_segments(import.module).front();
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
            fail("PKG0002", "[c-import." + name +
                                (vendored ? "] is not vendored; run crux bind-c --vendor"
                                          : "] is not generated yet; run crux build"));
        }
        if (!graph.packages.contains(id)) {
            Package synthetic;
            synthetic.id = id;
            synthetic.name = alias;
            synthetic.version = "0.0.0";
            synthetic.root =
                fs::canonical(entry.root / (vendored ? "vendor" : ".crux") / "c-import" / alias);
            synthetic.source_root = synthetic.root;
            graph.packages.emplace(id, std::move(synthetic));
        }
        graph.packages.at(graph.entry).dependencies.emplace(alias, id);
    }
}
void add_dependency(const fs::path& root, const std::string& alias, const fs::path& path,
                    bool locked) {
    if (!valid_alias(alias)) {
        fail("PKG0004", "dependency alias must be an explicit source identifier: " + alias);
    }
    const auto selected = fs::weakly_canonical(fs::absolute(path));
    if (!fs::is_directory(selected)) {
        fail("PKG0002", "local dependency is unavailable: " + selected.string());
    }
    auto manifest = document(root / "crux.toml");
    auto* dependencies = manifest["dependencies"].as_table();
    if (!dependencies) {
        manifest.insert("dependencies", toml::table{});
        dependencies = manifest["dependencies"].as_table();
    }
    if (const auto* existing = (*dependencies)[alias].as_table()) {
        const auto old_path = (*existing)["path"].value<std::string>();
        if (old_path && fs::weakly_canonical(root / *old_path) == selected) {
            resolve(root, locked, true);
            return;
        }
    }
    if (locked) {
        fail("PKG0007",
             "add would change dependency resolution under --locked; no files were modified");
    }
    if (legacy_file(root, true)) {
        fail("PKG0003",
             "legacy/conflicting lockfile; migrate it explicitly before adding dependencies");
    }
    if (fs::is_regular_file(root / "crux.lock") &&
        document(root / "crux.lock")["format_version"].value_or(int64_t{0}) != 1) {
        fail("PKG0007", "unsupported lock format; a compatible explicit migration is required");
    }
    dependencies->insert_or_assign(alias, toml::table{{"path", portable(selected, root)}});
    auto candidate = fresh_graph(root, &manifest);
    writable_metadata(root / "crux.toml");
    writable_metadata(root / "crux.lock");
    // Check both sizes before writing either, so a refusal leaves the pair consistent.
    const auto manifest_text = text(manifest);
    auto fresh_lock = locked_graph(candidate);
    if (fs::is_regular_file(root / "crux.lock")) {
        fresh_lock = with_c_import_rows(std::move(fresh_lock), document(root / "crux.lock"));
    }
    const auto lock_text = text(fresh_lock);
    check_metadata_size(root / "crux.toml", manifest_text);
    check_metadata_size(root / "crux.lock", lock_text);
    // Both are staged before either is published; lock first, so a failed second rename leaves
    // the user-authored manifest exactly as it was.
    write_changed({{root / "crux.lock", lock_text}, {root / "crux.toml", manifest_text}});
}
std::string source_plan(const Graph& graph) {
    toml::array nodes;
    for (const auto& [id, package] : graph.packages) {
        toml::table dependencies;
        for (const auto& [alias, target] : package.dependencies) {
            dependencies.insert(alias, target);
        }
        nodes.push_back(toml::table{{"id", id},
                                    {"name", package.name},
                                    {"version", package.version},
                                    {"root", package.root.generic_string()},
                                    {"source_root", portable(package.source_root, package.root)},
                                    {"entry", portable(package.entry, package.root)},
                                    {"dependencies", std::move(dependencies)}});
    }
    auto plan = text(toml::table{
        {"schema_version", 1}, {"entry_package", graph.entry}, {"packages", std::move(nodes)}});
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
        result +=
            "{\"id\":" + json_string(id) + ",\"name\":" + json_string(package.name) +
            ",\"version\":" + json_string(package.version) +
            ",\"source\":\"path\",\"path\":" + json_string(portable(package.root, graph.root)) +
            '}';
    }
    return result + ']';
}
void create(const fs::path& destination, bool library) {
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
    write_file(destination / "crux.toml", manifest);
    write_file(destination / entry, library ? "module lib;\n\npub fn value(): i32 { return 42; }\n"
                                            : "module main;\n\nfn main(): i32 { return 0; }\n");
    write_file(destination / ".gitignore", "/.crux/\n");
    resolve(fs::canonical(destination), false, true);
}
size_t migrate(const fs::path& root, MigrateFault fault) {
    auto directory = fs::canonical(root);
    for (auto parent = directory;; parent = parent.parent_path()) {
        if (has_manifest(parent)) {
            directory = parent;
            break;
        }
        if (parent == parent.parent_path()) {
            break;
        }
    }
    const auto old_manifest = legacy_file(directory, false),
               old_lock = legacy_file(directory, true);
    const auto new_manifest = directory / "crux.toml", new_lock = directory / "crux.lock";
    if ((old_manifest && occupied(new_manifest)) || (old_lock && occupied(new_lock))) {
        fail("PKG0003",
             "both legacy and Crux manifest/lock paths exist; resolve conflicts before migration");
    }
    const auto manifest_path = old_manifest.value_or(new_manifest);
    const auto lock_path = old_lock.value_or(new_lock);
    writable_metadata(manifest_path);
    writable_metadata(lock_path);
    std::optional<toml::table> manifest;
    std::string manifest_before, manifest_after, lock_before, lock_after;
    std::set<fs::path> sources;
    std::vector<fs::path> roots;
    if (fs::is_regular_file(manifest_path)) {
        manifest = document(manifest_path, true);
        manifest_before = read_file(manifest_path, migrate_metadata_limit);
        auto package = package_at(directory, directory, &*manifest, true);
        roots = {package.source_root, directory / "tests", directory / "examples"};
        if (fs::is_regular_file(package.entry)) {
            sources.insert(package.entry);
        }
        auto* declaration = (*manifest)["package"].as_table();
        const auto entry = (*declaration)["entry"].value<std::string>();
        if (entry && legacy_source(fs::path(*entry))) {
            auto converted = fs::path(*entry);
            converted.replace_extension(".cx");
            declaration->insert_or_assign("entry", converted.generic_string());
            manifest_after = text(*manifest);
        } else {
            manifest_after = manifest_before;
        }
    } else {
        if (occupied(lock_path)) {
            fail("PKG0007", "a lockfile without its manifest cannot be migrated safely");
        }
        roots = {directory};
    }
    std::set<std::string> ignored = {".git",          ".crux",       ".codex-attachments",
                                     "third_party",   "vendor",      "build",
                                     "build-release", "build-linux", "build-linux-release"};
    for (const auto& format : legacy_formats) {
        ignored.insert("." + fs::path(format.manifest).stem().string()); // legacy cache directory
    }
    for (const auto& source_root : roots) {
        if (!fs::is_directory(source_root)) {
            continue;
        }
        for (auto iterator = fs::recursive_directory_iterator(source_root);
             iterator != fs::recursive_directory_iterator(); ++iterator) {
            const auto& entry = *iterator;
            if (entry.is_directory() &&
                (entry.is_symlink() || ignored.contains(entry.path().filename().string()) ||
                 (entry.path() != directory && has_manifest(entry.path())))) {
                iterator.disable_recursion_pending();
                continue;
            }
            if (legacy_source(entry.path()) || entry.path().extension() == ".cx") {
                // Checked on the entry itself, before the followed file type: a dangling
                // symlink, or a Windows junction (not a symlink to the standard library), must
                // not be skipped as if absent. Only plain files and directories pass.
                const auto own = entry.symlink_status().type();
                if (entry.is_symlink()) {
                    fail("PKG0003", "symlinked source requires explicit manual migration: " +
                                        entry.path().string());
                }
                if (own != fs::file_type::regular && own != fs::file_type::directory) {
                    fail("PKG0003", "linked or special source requires explicit manual "
                                    "migration: " +
                                        entry.path().string());
                }
                if (own != fs::file_type::regular) {
                    continue;
                }
                sources.insert(entry.path());
                if (sources.size() > migrate_source_limit) {
                    fail("PKG0001", "migration found more than " +
                                        std::to_string(migrate_source_limit) +
                                        " source files (prototype limit); no files were changed");
                }
            }
        }
    }
    std::vector<std::pair<fs::path, fs::path>> moves;
    struct SourceEdit {
        fs::path path;
        std::string before, after;
    };
    std::vector<SourceEdit> edits;
    // Destinations compare case-folded: on a case-insensitive filesystem `A.crn` and `a.cx` name
    // one file, and a project must stay portable to such filesystems anyway.
    std::set<std::string> destinations;
    size_t total_bytes = 0;
    for (const auto& source : sources) {
        auto destination = source;
        const bool rename = legacy_source(source);
        if (rename) {
            destination.replace_extension(".cx");
        }
        contained(directory, portable(source, directory));
        contained(directory, portable(destination, directory));
        writable_metadata(source);
        auto folded = destination.generic_string();
        std::transform(folded.begin(), folded.end(), folded.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        if ((rename && occupied(destination)) || !destinations.insert(folded).second) {
            fail("PKG0003", "duplicate migrated source: " + destination.string());
        }
        if (rename) {
            moves.emplace_back(source, destination);
        }
        auto input = read_bounded(source, migrate_file_limit);
        if (input.status == BoundedRead::TooLarge) {
            fail("PKG0001", "source exceeds the 4 MiB source limit: " + source.string());
        }
        if (input.status != BoundedRead::Ok) {
            fail("PKG0003", "cannot read source: " + source.string());
        }
        total_bytes += input.text.size();
        if (total_bytes > migrate_bytes_limit) {
            fail("PKG0001", "migration sources exceed the 256 MiB total limit (prototype limit); "
                            "no files were changed");
        }
        const auto before = std::move(input.text);
        const auto after = migrate_module_paths(migrate_visibility(before), source);
        if (before != after) {
            edits.push_back({destination, before, after});
        }
    }
    if (fs::is_regular_file(lock_path)) {
        auto data = document(lock_path, true);
        lock_before = read_file(lock_path, migrate_metadata_limit);
        if (data["format_version"].value_or(int64_t{0}) != 1 || !data["packages"].is_array()) {
            fail("PKG0007", "unsupported legacy lock format; preserve it and use a compatible "
                            "explicit migration");
        }
        // Validate every selection, edge and root before mutating any project file.
        if (!locked_selection(directory, data, true)) {
            fail("PKG0007", "legacy lock is stale; migration will not re-resolve selections");
        }
        auto* nodes = data["packages"].as_array();
        for (auto& node : *nodes) {
            auto* selected = node.as_table();
            if (!selected || (*selected)["source"].value_or(std::string{}) != "path") {
                fail("PKG0007", "migration supports only the declared local-path lock format 1");
            }
            const auto selected_root = fs::canonical(directory / required(*selected, "path"));
            auto old_package = package_at(selected_root, directory, nullptr, true);
            auto new_package = package_at(selected_root, directory, nullptr, true, ".cx");
            if (required(*selected, "id") != old_package.id ||
                required(*selected, "name") != old_package.name ||
                required(*selected, "version") != old_package.version ||
                (required(*selected, "declaration") != old_package.declaration &&
                 !legacy_declaration(selected_root, directory,
                                     required(*selected, "declaration")))) {
                fail("PKG0007", "legacy lock selections do not match their declarations; migration "
                                "will not re-resolve them");
            }
            // Record every selection as it reads once migrated: a dependency still in a legacy
            // format is rejected (PKG0003) until its own `crux migrate`, after which it matches.
            selected->insert_or_assign("declaration", new_package.declaration);
        }
        lock_after = text(data);
    }
    if (old_manifest && fs::is_regular_file(*old_manifest)) {
        moves.emplace_back(*old_manifest, new_manifest);
    }
    if (old_lock && fs::is_regular_file(*old_lock)) {
        moves.emplace_back(*old_lock, new_lock);
    }
    // Rollback undoes only what this run did: each rewrite is recorded before it starts (so a
    // partial write is restored) and each rename once it completed. Paths are never chosen by
    // what happens to exist afterwards.
    size_t completed = 0;
    std::vector<std::pair<fs::path, const std::string*>> written;
    auto rewrite = [&](const fs::path& path, const std::string& before, const std::string& after) {
        written.emplace_back(path, &before);
        write_changed(path, after);
    };
    try {
        for (const auto& [from, to] : moves) {
            if (occupied(to)) {
                fail("PKG0003", "migration destination appeared during preflight: " + to.string());
            }
            fs::rename(from, to);
            ++completed;
        }
        if (manifest) {
            rewrite(new_manifest, manifest_before, manifest_after);
        }
        if (!lock_before.empty()) {
            rewrite(new_lock, lock_before, lock_after);
        }
        for (const auto& edit : edits) {
            rewrite(edit.path, edit.before, edit.after);
        }
        if (fault == MigrateFault::Restore) {
            fail("PKG0003", "injected migration fault");
        }
    } catch (...) {
        // Per-file moves are reversible; this is not a crash-atomic filesystem transaction.
        // Every step is attempted even when an earlier one fails, and failures are reported.
        const auto original = std::current_exception();
        // A file whose contents could not be restored is still renamed back, so it is reported
        // under the name it ends up with, not the one it had when the restore failed.
        std::vector<fs::path> unwritten;
        std::vector<std::string> unrestored;
        bool inject_restore_fault = fault == MigrateFault::Restore;
        for (auto step = written.rbegin(); step != written.rend(); ++step) {
            try {
                if (std::exchange(inject_restore_fault, false)) {
                    throw std::runtime_error("injected restore fault");
                }
                write_changed(step->first, *step->second);
            } catch (const std::exception&) {
                unwritten.push_back(step->first);
            }
        }
        while (completed) {
            const auto& [from, to] = moves[--completed];
            std::error_code error;
            fs::rename(to, from, error);
            if (error) {
                unrestored.push_back(to.string() + ": not renamed back; rename it to " +
                                     from.string());
            } else {
                std::replace(unwritten.begin(), unwritten.end(), to, from);
            }
        }
        for (const auto& path : unwritten) {
            unrestored.push_back(path.string() +
                                 ": contents not restored (it may hold the migrated text or be "
                                 "partly written); "
                                 "restore its original contents, e.g. from version control");
        }
        if (unrestored.empty()) {
            std::rethrow_exception(original);
        }
        std::string reason;
        try {
            std::rethrow_exception(original);
        } catch (const std::exception& error) {
            reason = error.what();
        } catch (...) {
            reason = "unknown error";
        }
        std::string list;
        for (const auto& item : unrestored) {
            list += (list.empty() ? "" : "; ") + item;
        }
        fail("PKG0003", "migration failed (" + reason +
                            ") and its rollback is incomplete; fix by hand: " + list);
    }
    return moves.size() + edits.size();
}
} // namespace crux::project
