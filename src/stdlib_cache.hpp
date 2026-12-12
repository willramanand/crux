#pragma once

// Phase 3A: global shared precompiled stdlib summary & object cache.
//
// Scope: ONLY `shipped_std` units (`unit.shipped_std == true`, never user/project units and never
// `<instances>` shards or whole-program CGUs).
//
// Location:
//   - Controlled by `CLYNX_STD_CACHE` (fallback `CRUX_STD_CACHE`):
//     - `"off"` / `"0"` / `"false"` -> disabled.
//     - Non-empty path -> use that directory.
//     - Unset/empty -> `%LOCALAPPDATA%/clynx/std-cache` on Windows,
//       `$XDG_CACHE_HOME/clynx/std-cache` (if absolute) or `$HOME/.cache/clynx/std-cache` on POSIX.
//       Never `%TEMP%` / `$TMPDIR`.
//   - Automatically disabled under `--no-incremental` or `--verify-incremental`.
//
// Security & integrity:
//   - Every persisted file is bounded in size, versioned with magic headers, and integrity-checked
//     (keyed MAC under the per-user cache secret + unkeyed BLAKE3 over object bytes) before trust.
//   - All counts are bounded against remaining bytes before any container `.reserve(...)`.
//   - All global cache I/O is best-effort and concurrent-writer safe (atomic temp + rename via
//     `publish_file`): any corruption, truncation, oversize file, symlink, or I/O contention falls
//     back cleanly to local compilation without failing the build.

#include "build_cache.hpp"
#include "codegen/reachability.hpp"
#include "hash.hpp"
#include "std_snapshot.hpp"
#include "summary.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
struct Program;
struct Partition;

constexpr size_t std_cache_max_obj_bytes = size_t{64} << 20;     // 64 MiB per stdlib object
constexpr size_t std_cache_max_meta_bytes = 512;                 // .sha integrity sidecar
constexpr size_t std_cache_max_callees_bytes = size_t{1} << 20;  // 1 MiB per O2 copy callees file
constexpr size_t std_cache_max_summary_bytes = size_t{32} << 20; // 32 MiB per summary/reach bundle
constexpr size_t std_cache_max_summary_units = 4096;
constexpr uint64_t std_cache_default_max_bytes = uint64_t{512} << 20; // 512 MiB total cache cap

// Resolves the global stdlib cache directory, or nullopt when disabled or unavailable.
std::optional<std::filesystem::path> resolve_stdlib_cache_dir(bool no_incremental,
                                                              bool verify_incremental);

// Resolves the total global stdlib cache size budget in bytes (`CLYNX_STD_CACHE_MAX_MIB`,
// fallback `CRUX_STD_CACHE_MAX_MIB`; `0` = unlimited, default 512 MiB).
uint64_t resolve_stdlib_cache_max_bytes();

// Returns true iff CGU `index` belongs strictly to `shipped_std` (a `shipped_std` unit CGU or a
// canonical pure-`shipped_std` `<std-instances>` shard; never entry, whole_program, user units, or
// user-dependent `<instances>` shards, and every provider / template / function unit is
// `shipped_std`).
bool is_std_cache_eligible(const Program& program, const Partition& cgus, size_t index);

// Integrity metadata companion for a cached stdlib object (`<key>.sha`).
struct StdObjectMeta {
    uint64_t size = 0;
    Digest blake3{};
};
std::string format_std_object_meta(const Digest& secret, const StdObjectMeta& meta);
std::optional<StdObjectMeta> parse_std_object_meta(const Digest& secret, std::string_view bytes);

// Integrity-checked O2 `cross_unit_inline` callees record for a `shipped_std` CGU.
std::string format_std_callees(const Digest& secret, const std::vector<std::string>& callees);
std::optional<std::vector<std::string>>
parse_std_callees(const Digest& secret, std::string_view bytes,
                  size_t max_bytes = std_cache_max_callees_bytes);

class StdlibCache {
  public:
    StdlibCache(std::optional<std::filesystem::path> root, const Digest& secret);

    [[nodiscard]] bool enabled() const {
        return enabled_;
    }
    [[nodiscard]] const std::filesystem::path& root() const {
        return root_;
    }

    // Domain-separated key for storing a stdlib CGU object in the global cache.
    [[nodiscard]] static Digest object_key(const Digest& secret, const Digest& cgu_key);
    // Domain-separated key for a project-independent stdlib summary context.
    [[nodiscard]] static Digest summary_context_key(const Digest& secret,
                                                    std::string_view std_context);

    [[nodiscard]] std::filesystem::path object_path(const Digest& cgu_key) const;
    [[nodiscard]] std::filesystem::path object_meta_path(const Digest& cgu_key) const;
    [[nodiscard]] std::filesystem::path callees_path(const Digest& base_key) const;
    [[nodiscard]] std::filesystem::path summary_path(const Digest& ctx_key) const;
    [[nodiscard]] std::filesystem::path reach_path(const Digest& ctx_key) const;
    [[nodiscard]] std::filesystem::path snapshot_path(const Digest& ctx_key) const;

    // Verifies integrity (MAC + size + BLAKE3) of the cached stdlib object for `cgu_key` in a
    // single streaming pass and atomically publishes an independent local copy into `local_dest`.
    // Returns the local `product_digest` + size on hit, nullopt on any miss/error.
    [[nodiscard]] std::optional<FileDigest>
    materialize_object(const Digest& cgu_key, const std::filesystem::path& local_dest,
                       uint64_t* bytes_streamed = nullptr) const;

    // Best-effort atomic publication of a freshly built `shipped_std` object into the global cache.
    void publish_object(const Digest& cgu_key, const std::filesystem::path& local_object,
                        uint64_t expected_size) const;

    // O2 `cross_unit_inline` callees lookup / publish for a `shipped_std` CGU's `base_key`.
    [[nodiscard]] std::optional<std::vector<std::string>> get_callees(const Digest& base_key) const;
    void publish_callees(const Digest& base_key, const std::vector<std::string>& callees) const;

    // Project-independent `shipped_std` module summary & reachability bundle load / merge-publish.
    [[nodiscard]] std::optional<SummaryFile> load_summaries(const Digest& ctx_key) const;
    [[nodiscard]] std::optional<SummaryReachMap> load_reach(const Digest& ctx_key) const;
    void publish_summaries(const Digest& ctx_key, const SummaryFile& fresh_std_units,
                           const SummaryReachMap& fresh_std_reach) const;

    // Phase 8A: MAC-verified binary checked-stdlib snapshot (`<root>/snapshot/<ctx_key>.cxmod`).
    [[nodiscard]] std::optional<StdSnapshot>
    load_snapshot(const Digest& ctx_key, const Digest& expected_context_digest) const;
    void publish_snapshot(const Digest& ctx_key, const Digest& context_digest,
                          const Program& program, const std::filesystem::path& std_root) const;

    // Evicts oldest-mtime cache entries under `<root>/gc.lock` until total size <= `max_bytes`
    // (`0` = unlimited, no-op).
    void trim_to_budget(uint64_t max_bytes) const;

  private:
    bool check_dir_safe(const std::filesystem::path& leaf) const;
    void trim_impl(uint64_t max_bytes, unsigned lock_wait_ms) const;
    void maybe_trim() const;

    std::filesystem::path root_;
    Digest secret_{};
    bool enabled_ = false;
    mutable std::atomic<uint64_t> written_bytes_{0};
};

// Collects project-independent summaries strictly for non-tainted `shipped_std` units.
// Under O2 `cross_unit_inline`, leaves out small copyable helpers (`copied_from`) so any caller
// project can cross-unit-inline them without triggering `SummaryStale`.
SummaryFile collect_std_summaries(const Program& program, const Partition& cgus,
                                  const std::vector<std::string>& inputs,
                                  const SummaryCopies* copies = nullptr);

// Collects reachability edges strictly for non-tainted `shipped_std` units, keyed by their
// project-independent `std_predict` digest.
SummaryReachMap collect_std_summary_reach(const Program& program, const BodySummaries& summaries,
                                          const SummaryReachMap* previous_local,
                                          const SummaryReachMap* previous_std);
} // namespace crux
