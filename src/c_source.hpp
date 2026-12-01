#pragma once

#include "git_source.hpp"
#include "project.hpp"
#include "target.hpp"

#include <string>
#include <vector>

namespace crux::project {

// VG G3a/G3b (PK.2 / PK.2b): host C / C++ `[c-source.<name>]` compilation, bounded depfile
// parsing, object cache (`crux-cobj-1`), static archiving, dedup/clash detection, and `[c-import]`
// binding bridge.
inline constexpr size_t max_c_source_depfile_bytes = size_t{1024} * 1024;
inline constexpr size_t max_c_source_depfile_deps = 4096;
inline constexpr unsigned c_source_compile_timeout_ms = 120000;

struct CSourceBuildResult {
    std::vector<fs::path> archives;
    std::vector<std::string> link_libraries;
    std::vector<CImport> synthetic_c_imports;
    std::vector<CSourceLock> lock_rows;
    std::vector<std::string> input_digests; // "<archive>:<sha/blake3>" + source/dep inputs
    bool used_cpp = false;
};

// Validates and parses a Makefile `.d` depfile under untrusted-input bounds: rejects oversized or
// cyclic/escaping paths (any `..`, any path outside `source_base` and allowed system include
// roots). Exposed cleanly so tests can exercise hostile depfiles directly too.
std::vector<fs::path> parse_c_source_depfile(std::string_view content, const fs::path& source_base,
                                             const std::vector<fs::path>& system_roots);

// Fetches git `[c-source]` entries (when `fetch != GitFetch::unprepared`), verifies / compiles /
// caches objects into `<cache_dir>/c-source/<name>` (or `<root>/.crux/c-source/<name>` when
// `cache_dir` is null/empty) when `compile == true`, checks cross-graph dedup/clash rules, prepares
// synthetic `[c-import]` specs for any entry declaring `headers`, and collects target-specific
// `links` + static archives.
CSourceBuildResult prepare_c_sources(const Graph& graph, const FeatureSets& feature_sets,
                                     const TargetDescription& target, const std::string& profile,
                                     int opt_level, const std::string& debug_level, GitFetch fetch,
                                     bool compile, const fs::path* cache_dir = nullptr);

} // namespace crux::project
