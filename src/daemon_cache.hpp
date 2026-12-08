#pragma once

// Phase 4A: Warm in-memory compiler caches for the resident daemon (`cruxc --daemon-serve`).
//
// All caches are disabled outside daemon mode (`daemon_is_server_process() == false`) so cold
// single-shot builds behave identically to before, and all caches are cleared on RSS pressure or
// daemon shutdown via `daemon_cache_evict_all()`.
//
// Components:
//   1. `DaemonLru<Key, Value>`: bounded LRU with both entry-count and byte-budget caps.
//   2. `ParsedModuleCache`: caches validated source text, line index, and an immutable serialized
//      AST (`ParsedAstBlob` via `frontend_cx::ast::Arena`) keyed by canonical path, verified by
//      `FileStatMeta` + 2-second racily-clean content fallback. Every lookup deserializes a fresh
//      `Module` so Request N can never corrupt Request N+1.
//   3. `WarmStatIndexCache` & `WarmSummaryCache`: keep parsed `StatIndex`, `SummaryFile`, and
//      `SummaryReachMap` warm in RAM keyed by `(path, secret)` + disk `FileStatMeta`.
//   4. `WarmProgramCache`: keeps recently checked & borrow-checked `Program` snapshots warm for
//      fast root-only rechecks (`forget_root_checking` + `recheck_root` + `check_borrows(...,
//      true)`) when only the entry module (`units[0]`) changed and all non-root files & probes
//      match.

#include "build_cache.hpp"
#include "codegen/reachability.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "summary.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux {

// Generic bounded LRU cache with both entry-count and byte-budget limits (not internally locked;
// callers hold a mutex when shared across threads).
template <typename Key, typename Value> class DaemonLru {
  public:
    DaemonLru(size_t max_entries, size_t max_bytes)
        : max_entries_(max_entries), max_bytes_(max_bytes) {}

    void put(const Key& key, Value value, size_t bytes) {
        if (max_entries_ == 0 || (max_bytes_ > 0 && bytes > max_bytes_)) {
            return;
        }
        if (const auto it = map_.find(key); it != map_.end()) {
            total_bytes_ -= it->second->bytes;
            order_.erase(it->second);
            map_.erase(it);
        }
        while (!order_.empty() && (order_.size() >= max_entries_ ||
                                   (max_bytes_ > 0 && total_bytes_ + bytes > max_bytes_))) {
            const auto& back = order_.back();
            total_bytes_ -= back.bytes;
            map_.erase(back.key);
            order_.pop_back();
        }
        order_.push_front(Node{key, std::move(value), bytes});
        map_.emplace(key, order_.begin());
        total_bytes_ += bytes;
    }

    Value* get(const Key& key) {
        const auto it = map_.find(key);
        if (it == map_.end()) {
            return nullptr;
        }
        order_.splice(order_.begin(), order_, it->second);
        return &it->second->value;
    }

    std::optional<Value> take(const Key& key) {
        const auto it = map_.find(key);
        if (it == map_.end()) {
            return std::nullopt;
        }
        Value out = std::move(it->second->value);
        total_bytes_ -= it->second->bytes;
        order_.erase(it->second);
        map_.erase(it);
        return out;
    }

    bool erase(const Key& key) {
        const auto it = map_.find(key);
        if (it == map_.end()) {
            return false;
        }
        total_bytes_ -= it->second->bytes;
        order_.erase(it->second);
        map_.erase(it);
        return true;
    }

    void clear() {
        order_.clear();
        map_.clear();
        total_bytes_ = 0;
    }

    [[nodiscard]] size_t size() const noexcept {
        return order_.size();
    }
    [[nodiscard]] size_t total_bytes() const noexcept {
        return total_bytes_;
    }

  private:
    // NOLINTNEXTLINE(bugprone-exception-escape): Value move may allocate on MSVC
    struct Node {
        Key key;
        Value value;
        size_t bytes = 0;
    };
    size_t max_entries_ = 0;
    size_t max_bytes_ = 0;
    size_t total_bytes_ = 0;
    std::list<Node> order_;
    std::unordered_map<Key, typename std::list<Node>::iterator> map_;
};

// Opaque immutable parsed AST representation (backed by `frontend_cx::ast::Arena` when linked).
struct ParsedAstBlob {
    virtual ~ParsedAstBlob() = default;
    [[nodiscard]] virtual size_t estimated_bytes() const noexcept = 0;
};

using ParsedAstEncodeHook = std::shared_ptr<const ParsedAstBlob> (*)(const Module& module);
using ParsedAstDecodeHook = bool (*)(const ParsedAstBlob& blob, size_t source_size, Module& out);

void set_parsed_ast_codec(ParsedAstEncodeHook encode, ParsedAstDecodeHook decode);
bool parsed_ast_codec_available() noexcept;

// --- 1. In-memory Parsed-Module Cache ---

void daemon_set_active_frontend(std::string_view frontend);

inline constexpr size_t parsed_module_cache_max_entries = 512;
inline constexpr size_t parsed_module_cache_max_bytes = size_t{256} << 20; // 256 MiB

struct ParsedModuleLookup {
    bool source_hit = false;
    bool ast_hit = false;
    std::optional<FileStatMeta> stat;
    std::string source_text;
    std::vector<uint32_t> line_starts;
    std::shared_ptr<const ParsedAstBlob> ast_blob;
    std::vector<Span> skip_spans;
};

// Checks the parsed-module cache for `canonical_path`.
// - If `FileStatMeta` matches and is outside the 2s racily-clean window: returns cached source text
//   and AST blob with zero file reads.
// - If inside the 2s racily-clean window: reads the file once, compares bytes to cached text, and
//   returns `source_hit = true` if identical (or returns the freshly read bytes in `source_text`
//   with `source_hit = false` so the caller avoids re-reading).
bool daemon_lookup_parsed_module(const std::filesystem::path& canonical_path, size_t source_limit,
                                 ParsedModuleLookup& out);

// Attempts to decode `ast_blob` into a fresh `Module` (returns false on any codec failure).
bool daemon_decode_parsed_module(const ParsedAstBlob& blob, size_t source_size, Module& out);

// Stores a cleanly parsed module (zero diagnostics/warnings) into the bounded LRU cache.
void daemon_store_parsed_module(const std::filesystem::path& canonical_path,
                                const FileStatMeta& stat, const Source& source,
                                const std::vector<Span>& skip_spans, const Module& module);

// --- 2. In-memory StatIndex Cache ---

bool daemon_lookup_stat_index(const std::filesystem::path& file, const Digest& secret,
                              std::unordered_map<std::string, StatIndexEntry>& out);
void daemon_store_stat_index(const std::filesystem::path& file, const Digest& secret,
                             const std::unordered_map<std::string, StatIndexEntry>& entries);

// --- 3. In-memory SummaryFile & SummaryReachMap Cache ---

std::optional<SummaryFile> daemon_lookup_summary_file(const std::filesystem::path& file,
                                                      const Digest& secret);
void daemon_store_summary_file(const std::filesystem::path& file, const Digest& secret,
                               const SummaryFile& summary);

std::optional<SummaryReachMap> daemon_lookup_summary_reach(const std::filesystem::path& file,
                                                           const Digest& secret);
void daemon_store_summary_reach(const std::filesystem::path& file, const Digest& secret,
                                const SummaryReachMap& reach);

// --- 4. In-memory Warm Checked Program Cache (Root & Any-Module Body Recheck Fast Path) ---

struct WarmUnitStamp {
    std::string canonical_path;
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    Digest compiled_raw_digest{};
    std::vector<std::tuple<std::string, FileStatMeta, Digest>> embedded_stats;
};

struct DirtyNonRootUnit {
    size_t unit_index = 0;
    FileStatMeta stat{};
    std::string source_text;
    Digest raw_digest{};
};

struct WarmProgramDiff {
    bool usable = false; // false => full miss (embed/shipped_std/probe/deleted/too-large)
    bool root_dirty = false;
    std::vector<DirtyNonRootUnit> dirty_non_root; // sorted by unit_index ascending
    // Clean non-root units whose mtime/ctime drifted with identical bytes (or exited racy window):
    // `(unit_index, refreshed_stat, stored_at_ns_before_read)` so warm cache can refresh stamp.
    std::vector<std::tuple<size_t, FileStatMeta, int64_t>> refreshed_stamps;
};

struct WarmProgramEntry {
    std::string context_key;
    std::unique_ptr<Source> root_source;
    bool root_stubbed = false; // true after root error scrub: forces root_dirty = true on next hit
    std::unique_ptr<Program> program;
    std::vector<WarmUnitStamp> non_root_stamps; // for units[1..N-1]
    std::vector<InputProbe> unique_probes;      // deduplicated from program->inputs_log
    std::vector<uint8_t> unit_had_skipped_bodies;
    // Invariant per-unit hashes for units[0..N-1] (keyed by `secret`).
    Digest secret{};
    std::vector<std::string> unit_inputs;
    std::vector<std::string> source_fingerprints;
    std::vector<std::pair<std::string, size_t>> interface_fingerprints;
    std::vector<Digest> source_digests;
    std::vector<std::string> interface_surface_hashes;
    StringUnorderedMap<std::vector<size_t>> units_by_module;
    std::optional<SummaryReachMap> cached_summary_reach;
    // Minimal BodySummaries holding `predict` digests for units with `f.summary_skipped`, so
    // reachability/instances can look up skipped bodies in `cached_summary_reach` on warm hits.
    std::unique_ptr<BodySummaries> cached_body_summaries;
    // Per-unit warnings captured during the check so warm hits emit identical warnings in unit
    // order.
    std::vector<std::vector<Diagnostic>> unit_warnings;
    std::vector<Diagnostic> extra_non_root_warnings;
};

// Takes ownership of a cached warm Program matching `context_key` (if present).
std::unique_ptr<WarmProgramEntry> daemon_take_warm_program(const std::string& context_key);

// Captures & verifies a single unit's file stamp (and embedded file stamps) against its compiled
// bytes to reject mid-build edits before storing into WarmProgramCache.
bool daemon_capture_single_warm_stamp(const Unit& unit, size_t source_limit, WarmUnitStamp& out);

// Captures & verifies non-root file stamps against the exact compiled Program bytes to reject
// mid-build edits before storing into WarmProgramCache.
bool daemon_capture_warm_non_root_stamps(const Program& program, size_t source_limit,
                                         std::vector<WarmUnitStamp>& out);

// Phase 7A: Validates all embedded files, shipped_std units, and filesystem probes, and classifies
// unit 0 (`root_dirty`) and every user non-root unit (`dirty_non_root`) as clean or dirty
// (respecting the 2s racily-clean guard with content byte verification fallback).
bool daemon_diff_warm_program(const WarmProgramEntry& entry, const Source& root_source,
                              size_t source_limit, size_t workers, WarmProgramDiff& diff);

// Validates that all non-root files, embedded files, and deduplicated filesystem probes still match
// the disk with zero dirty non-root units (legacy wrapper over `daemon_diff_warm_program`).
bool daemon_validate_warm_program(const WarmProgramEntry& entry, size_t source_limit,
                                  size_t workers);

// Stores (or returns) a clean WarmProgramEntry into the bounded LRU cache.
void daemon_store_warm_program(std::unique_ptr<WarmProgramEntry> entry);

// --- Cache management & stats ---

// Marks that the current daemon request hit at least one warm in-memory cache.
void daemon_note_cache_hit() noexcept;
bool daemon_consume_cache_hit() noexcept;

// Returns total cached entries across all in-memory daemon caches.
uint64_t daemon_cache_total_entries();

// Evicts all in-memory daemon caches (parsed modules, stat-index, summaries, warm programs,
// and LLVMTargetMachine pool via registered callback).
using DaemonExtraEvictHook = void (*)();
void daemon_register_extra_evict_hook(DaemonExtraEvictHook hook);
void daemon_cache_evict_all();

} // namespace crux
