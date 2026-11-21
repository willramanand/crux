#pragma once

#include "crux.hpp"

#include <array>
#include <string_view>

namespace crux::project {
namespace fs = std::filesystem;
struct Error : std::runtime_error {
    std::string code;
    Error(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
struct Dependency {
    fs::path path;
    std::string version;
};
struct Package {
    std::string id, name, version, declaration;
    fs::path root, source_root, entry;
    std::map<std::string, Dependency> requirements;
    std::map<std::string, std::string> dependencies;
    // H1.3a: `[profile.dev]` / `[profile.release]` `debug` (none|lines|full; empty = unset).
    // Only the root package's profiles apply (like Cargo); not a resolution input (lock unchanged).
    std::string debug_dev, debug_release;
    // H1.5 slice 5c: `sanitize` (a cruxc set name, normalized, or `none`; empty = unset).
    std::string sanitize_dev, sanitize_release;
    Package() = default;
    Package(const Package&) = default;
    Package& operator=(const Package&) = default;
};
struct Graph {
    fs::path root;
    std::string entry;
    std::map<std::string, Package> packages;
    bool reused_lock = false;
    Graph() = default;
    Graph(const Graph&) = default;
    Graph& operator=(const Graph&) = default;
};
// Pre-rename project formats (Cairn, then the interim name before Crux). Only `crux migrate`
// reads them; every other command diagnoses them as legacy metadata (docs/TOOLCHAIN.md).
struct LegacyFormat {
    std::string_view manifest, lock, extension;
};
inline constexpr std::array<LegacyFormat, 2> legacy_formats{{
    {"cairn.toml", "cairn.lock", ".crn"},
    {"coval.toml", "coval.lock", ".coval"}, // rename-crux:keep
}};
inline bool legacy_source(const fs::path& path) {
    const auto extension = path.extension().string();
    return std::any_of(legacy_formats.begin(), legacy_formats.end(),
                       [&](const LegacyFormat& format) { return format.extension == extension; });
}
bool valid_alias(const std::string& text);
fs::path discover(const fs::path& start);
// crux fmt inputs: the package's .cx sources (source root, tests/, examples/, the entry; not
// nested packages), and every .cx file under a directory. Sorted, without links, hidden
// directories or vendor/third_party/build trees.
std::vector<fs::path> package_sources(const fs::path& root);
std::vector<fs::path> directory_sources(const fs::path& directory);
Graph resolve(const fs::path& root, bool locked, bool prepare);
void add_dependency(const fs::path& root, const std::string& alias, const fs::path& path,
                    bool locked);
std::string source_plan(const Graph& graph);
std::string graph_json(const Graph& graph);
void create(const fs::path& destination, bool library);
// Test-only fault injection (CRUX_INTERNAL_MIGRATE_FAULT=restore, read by the CLI): the run fails
// once every rename and rewrite is done, and the first rollback restore then fails, so the
// incomplete-rollback report is testable in every build type. It deliberately discards one
// file's original contents (that file keeps the migrated text), so never set it on real
// projects. Any other value injects nothing.
enum class MigrateFault { None, Restore };
size_t migrate(const fs::path& root, MigrateFault fault = MigrateFault::None);
// H1.6 (D85): `log` with each `crux-frame` line of a panic trace rewritten through
// llvm-symbolizer against `executable`; unchanged (and `warning` set) when it cannot.
std::string symbolize_log(const fs::path& executable, const std::string& log, std::string& warning);
} // namespace crux::project
