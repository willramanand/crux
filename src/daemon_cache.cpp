#include "daemon_cache.hpp"

#include "codegen/pool.hpp"
#include "daemon.hpp"

#include <atomic>
#include <chrono>
#include <mutex>

namespace crux {
namespace fs = std::filesystem;

namespace {

int64_t wall_now_ns() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

bool stat_outside_racy_window(const FileStatMeta& st, int64_t ref_ns) {
    if (st.file_id_lo == 0 && st.file_id_hi == 0) {
        return false;
    }
    if (st.mtime_ns <= 0 || st.mtime_ns > ref_ns ||
        (ref_ns - st.mtime_ns) <= stat_index_racily_clean_ns) {
        return false;
    }
    if (st.ctime_ns > 0 &&
        (st.ctime_ns > ref_ns || (ref_ns - st.ctime_ns) <= stat_index_racily_clean_ns)) {
        return false;
    }
    return true;
}

std::string cache_key_with_secret(const fs::path& file, const Digest& secret) {
    std::string key = file.generic_string();
    key.push_back('\0');
    key.append(reinterpret_cast<const char*>(secret.data()), secret.size());
    return key;
}

size_t estimate_stat_index_bytes(const std::unordered_map<std::string, StatIndexEntry>& entries) {
    size_t total = 64;
    for (const auto& [k, v] : entries) {
        total += k.size() + v.path.size() + sizeof(StatIndexEntry) + 64;
    }
    return total;
}

size_t estimate_summary_bytes(const SummaryFile& file) {
    size_t total = 64;
    for (const auto& u : file.units) {
        total += sizeof(UnitSummary) + u.deps.size() * sizeof(Digest);
        for (const auto& f : u.functions) {
            total += sizeof(SummaryFunction) + f.name.size() + f.replaces.size() / 8 + 16;
        }
    }
    return total;
}

size_t estimate_reach_bytes(const SummaryReachMap& map) {
    size_t total = 64;
    for (const auto& [uk, fns] : map.units) {
        total += uk.size() + 64;
        for (const auto& [fk, fr] : fns) {
            total += fk.size() + fr.link_name.size() + sizeof(SummaryFunctionReach) + 64;
            for (const auto& c : fr.callees) {
                total += c.size() + 24;
            }
            for (const auto& t : fr.nominal_types) {
                total += t.size() + 24;
            }
        }
    }
    return total;
}

size_t estimate_warm_program_bytes(const WarmProgramEntry& entry) {
    size_t total = sizeof(WarmProgramEntry) + 4096;
    if (entry.program) {
        for (const auto& u : entry.program->units) {
            // Heuristic: checked AST + tables are roughly ~12x source size.
            total += u->source ? (u->source->text.size() * 12 + 4096) : 4096;
        }
    }
    return total;
}

struct CachedParsedModule {
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    std::string source_text;
    std::vector<uint32_t> line_starts;
    std::vector<Span> skip_spans;
    std::shared_ptr<const ParsedAstBlob> ast_blob;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates on MSVC
struct CachedStatIndex {
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    std::unordered_map<std::string, StatIndexEntry> entries;
};

struct CachedSummaryFile {
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    SummaryFile summary;
};

// NOLINTNEXTLINE(bugprone-exception-escape): SummaryReachMap move allocates on MSVC
struct CachedSummaryReach {
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    SummaryReachMap reach;
};

struct CacheState {
    std::mutex parsed_mu;
    std::string active_frontend = "cxx";
    DaemonLru<std::string, CachedParsedModule> parsed{parsed_module_cache_max_entries,
                                                      parsed_module_cache_max_bytes};

    std::mutex stat_mu;
    DaemonLru<std::string, CachedStatIndex> stat_indices{16, size_t{64} << 20};

    std::mutex summary_mu;
    DaemonLru<std::string, CachedSummaryFile> summaries{32, size_t{64} << 20};
    DaemonLru<std::string, CachedSummaryReach> reaches{32, size_t{64} << 20};

    std::mutex program_mu;
    // Keep up to 4 recent checked programs (e.g. O0 + O2, or two active projects), capped at 384
    // MiB.
    DaemonLru<std::string, std::unique_ptr<WarmProgramEntry>> programs{4, size_t{384} << 20};

    std::mutex hooks_mu;
    std::vector<DaemonExtraEvictHook> extra_evict_hooks;
};

std::atomic<ParsedAstEncodeHook> g_encode_hook{nullptr};
std::atomic<ParsedAstDecodeHook> g_decode_hook{nullptr};
std::atomic<bool> g_request_hit{false};

CacheState& state() {
    static CacheState instance;
    return instance;
}

} // namespace

void set_parsed_ast_codec(ParsedAstEncodeHook encode, ParsedAstDecodeHook decode) {
    g_encode_hook.store(encode, std::memory_order_release);
    g_decode_hook.store(decode, std::memory_order_release);
}

bool parsed_ast_codec_available() noexcept {
    return g_encode_hook.load(std::memory_order_acquire) != nullptr &&
           g_decode_hook.load(std::memory_order_acquire) != nullptr;
}

// --- 1. Parsed-Module Cache ---

void daemon_set_active_frontend(std::string_view frontend) {
    const std::lock_guard<std::mutex> lock(state().parsed_mu);
    state().active_frontend.assign(frontend.empty() ? "cxx" : frontend);
}

namespace {
bool stat_cache_trustworthy(const FileStatMeta& st, int64_t now_ns) {
    return (st.file_id_lo != 0 || st.file_id_hi != 0) && stat_outside_racy_window(st, now_ns);
}
} // namespace

bool daemon_lookup_parsed_module(const fs::path& canonical_path, size_t source_limit,
                                 ParsedModuleLookup& out) {
    out = ParsedModuleLookup{};
    if (!daemon_is_server_process()) {
        return false;
    }
    const auto cur_stat = query_file_stat(canonical_path);
    if (!cur_stat) {
        return false;
    }
    out.stat = *cur_stat;
    // Always enforce `source_limit` even on cache hit (a lowered limit must still trigger
    // TooLarge).
    if (cur_stat->size > source_limit) {
        return false;
    }
    std::string key;

    CachedParsedModule snapshot;
    bool found = false;
    bool stat_exact = false;
    {
        const std::lock_guard<std::mutex> lock(state().parsed_mu);
        key = state().active_frontend + '\n' + canonical_path.generic_string();
        if (auto* entry = state().parsed.get(key)) {
            if (entry->stat == *cur_stat) {
                snapshot = *entry;
                found = true;
                stat_exact = true;
            } else if (entry->stat.size == cur_stat->size) {
                // Same size with updated mtime/ctime (e.g., rewritten identical file): verify bytes
                // once below so unchanged files still reuse the cached parsed AST.
                snapshot = *entry;
                found = true;
                stat_exact = false;
            }
        }
    }
    if (!found) {
        return false;
    }

    const int64_t now_ns = wall_now_ns();
    if (stat_exact && stat_outside_racy_window(*cur_stat, snapshot.stored_at_ns) &&
        stat_outside_racy_window(*cur_stat, now_ns)) {
        out.source_hit = true;
        out.ast_hit = snapshot.ast_blob != nullptr;
        out.source_text = std::move(snapshot.source_text);
        out.line_starts = std::move(snapshot.line_starts);
        out.skip_spans = std::move(snapshot.skip_spans);
        out.ast_blob = std::move(snapshot.ast_blob);
        daemon_note_cache_hit();
        return true;
    }

    // Inside the 2-second racily-clean window (at store time or lookup time) or mtime-touched with
    // same size: read once from OS page cache and compare bytes.
    auto read = read_bounded(canonical_path, source_limit);
    const auto st_after_read = query_file_stat(canonical_path);
    if (read.status != BoundedRead::Ok) {
        return false;
    }
    if (read.text == snapshot.source_text) {
        if (st_after_read && *st_after_read == *cur_stat) {
            const std::lock_guard<std::mutex> lock(state().parsed_mu);
            if (auto* entry = state().parsed.get(key)) {
                if (entry->source_text == read.text) {
                    entry->stat = *cur_stat;
                    entry->stored_at_ns = now_ns;
                }
            }
        }
        out.source_hit = true;
        out.ast_hit = snapshot.ast_blob != nullptr;
        out.source_text = std::move(read.text);
        out.line_starts = std::move(snapshot.line_starts);
        out.skip_spans = std::move(snapshot.skip_spans);
        out.ast_blob = std::move(snapshot.ast_blob);
        daemon_note_cache_hit();
        return true;
    }
    // File changed within the same mtime tick: return freshly read bytes so caller doesn't re-read.
    out.source_hit = false;
    out.ast_hit = false;
    out.source_text = std::move(read.text);
    return false;
}

bool daemon_decode_parsed_module(const ParsedAstBlob& blob, size_t source_size, Module& out) {
    const auto decode = g_decode_hook.load(std::memory_order_acquire);
    if (!decode) {
        return false;
    }
    return decode(blob, source_size, out);
}

void daemon_store_parsed_module(const fs::path& canonical_path, const FileStatMeta& stat,
                                const Source& source, const std::vector<Span>& skip_spans,
                                const Module& module) {
    if (!daemon_is_server_process() || !source.diagnostics.empty() || !source.warnings.empty()) {
        return;
    }
    // Verify the file was not modified concurrently between pre-read stat and store.
    const auto st_after = query_file_stat(canonical_path);
    if (!st_after || *st_after != stat || stat.size != source.text.size()) {
        return;
    }
    const int64_t stored_ns = wall_now_ns();
    auto has_user_annotations = [](const Module& m) {
        for (const auto& s : m.structures) {
            if (!s.user_annotations.empty() || s.meta_annotation_targets != 0) {
                return true;
            }
            for (const auto& fl : s.fields) {
                if (!fl.user_annotations.empty()) {
                    return true;
                }
            }
        }
        for (const auto& e : m.enumerations) {
            if (!e.user_annotations.empty()) {
                return true;
            }
            for (const auto& v : e.variants) {
                if (!v.user_annotations.empty()) {
                    return true;
                }
                for (const auto& fl : v.fields) {
                    if (!fl.user_annotations.empty()) {
                        return true;
                    }
                }
            }
        }
        for (const auto& f : m.functions) {
            if (!f.user_annotations.empty()) {
                return true;
            }
        }
        for (const auto& g : m.globals) {
            if (!g.user_annotations.empty() || g.meta_annotation_targets != 0) {
                return true;
            }
        }
        return false;
    };
    std::shared_ptr<const ParsedAstBlob> blob;
    if (!has_user_annotations(module)) {
        if (const auto encode = g_encode_hook.load(std::memory_order_acquire)) {
            blob = encode(module);
        }
    }
    CachedParsedModule entry;
    entry.stat = stat;
    entry.stored_at_ns = stored_ns;
    entry.source_text = source.text;
    entry.line_starts = source.line_starts;
    entry.skip_spans = skip_spans;
    entry.ast_blob = std::move(blob);
    const size_t bytes = entry.source_text.size() + entry.line_starts.size() * sizeof(uint32_t) +
                         entry.skip_spans.size() * sizeof(Span) +
                         (entry.ast_blob ? entry.ast_blob->estimated_bytes() : 0) + 128;
    const std::lock_guard<std::mutex> lock(state().parsed_mu);
    const std::string key = state().active_frontend + '\n' + canonical_path.generic_string();
    state().parsed.put(key, std::move(entry), bytes);
}

// --- 2. Warm StatIndex Cache ---

bool daemon_lookup_stat_index(const fs::path& file, const Digest& secret,
                              std::unordered_map<std::string, StatIndexEntry>& out) {
    if (!daemon_is_server_process()) {
        return false;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return false;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().stat_mu);
    if (auto* entry = state().stat_indices.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            out = entry->entries;
            daemon_note_cache_hit();
            return true;
        }
    }
    return false;
}

void daemon_store_stat_index(const fs::path& file, const Digest& secret,
                             const std::unordered_map<std::string, StatIndexEntry>& entries) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat) {
        return;
    }
    CachedStatIndex item{*cur_stat, wall_now_ns(), entries};
    const size_t bytes = estimate_stat_index_bytes(item.entries);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().stat_mu);
    state().stat_indices.put(key, std::move(item), bytes);
}

// --- 3. Warm Summary & Reach Cache ---

std::optional<SummaryFile> daemon_lookup_summary_file(const fs::path& file, const Digest& secret) {
    if (!daemon_is_server_process()) {
        return std::nullopt;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return std::nullopt;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    if (auto* entry = state().summaries.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            daemon_note_cache_hit();
            return entry->summary;
        }
    }
    return std::nullopt;
}

void daemon_store_summary_file(const fs::path& file, const Digest& secret,
                               const SummaryFile& summary) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat) {
        return;
    }
    CachedSummaryFile item{*cur_stat, wall_now_ns(), summary};
    const size_t bytes = estimate_summary_bytes(item.summary);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    state().summaries.put(key, std::move(item), bytes);
}

std::optional<SummaryReachMap> daemon_lookup_summary_reach(const fs::path& file,
                                                           const Digest& secret) {
    if (!daemon_is_server_process()) {
        return std::nullopt;
    }
    const int64_t now_ns = wall_now_ns();
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat || !stat_cache_trustworthy(*cur_stat, now_ns)) {
        return std::nullopt;
    }
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    if (auto* entry = state().reaches.get(key)) {
        if (entry->stat == *cur_stat && stat_cache_trustworthy(*cur_stat, entry->stored_at_ns)) {
            daemon_note_cache_hit();
            return entry->reach;
        }
    }
    return std::nullopt;
}

void daemon_store_summary_reach(const fs::path& file, const Digest& secret,
                                const SummaryReachMap& reach) {
    if (!daemon_is_server_process()) {
        return;
    }
    const auto cur_stat = query_file_stat(file);
    if (!cur_stat) {
        return;
    }
    CachedSummaryReach item{*cur_stat, wall_now_ns(), reach};
    const size_t bytes = estimate_reach_bytes(item.reach);
    const std::string key = cache_key_with_secret(file, secret);
    const std::lock_guard<std::mutex> lock(state().summary_mu);
    state().reaches.put(key, std::move(item), bytes);
}

// --- 4. Warm Checked Program Cache ---

std::unique_ptr<WarmProgramEntry> daemon_take_warm_program(const std::string& context_key) {
    if (!daemon_is_server_process()) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(state().program_mu);
    if (auto taken = state().programs.take(context_key)) {
        return std::move(*taken);
    }
    return nullptr;
}

bool daemon_capture_single_warm_stamp(const Unit& u, size_t source_limit, WarmUnitStamp& stamp) {
    stamp = WarmUnitStamp{};
    if (!u.source) {
        return false;
    }
    const int64_t now_ns = wall_now_ns();
    const fs::path upath(u.source->path);
    const auto st = query_file_stat(upath);
    if (!st || st->size != u.source->text.size()) {
        return false;
    }
    const Digest compiled_digest = hash_bytes(u.source->text);
    // Reject mid-build edits (B1): unless we captured `read_stat` before reading AND it still
    // matches `st` AND `st` is safely outside the 2s mtime/ctime racy window, re-read disk
    // bytes right now and confirm both content digest and post-read stat match!
    const bool fast_verified =
        u.read_stat && *u.read_stat == *st && stat_outside_racy_window(*st, now_ns);
    if (!fast_verified) {
        const auto disk = read_bounded(upath, source_limit);
        const auto st_after = query_file_stat(upath);
        if (disk.status != BoundedRead::Ok || !st_after || *st_after != *st ||
            hash_bytes(disk.text) != compiled_digest) {
            return false;
        }
    }
    stamp.canonical_path = u.source->path;
    stamp.stat = *st;
    stamp.stored_at_ns = now_ns;
    stamp.compiled_raw_digest = compiled_digest;
    for (const auto& emb : u.embedded) {
        const fs::path epath(emb.path);
        const auto est = query_file_stat(epath);
        if (!est || est->size != emb.bytes.size()) {
            return false;
        }
        const Digest emb_digest = hash_bytes(emb.bytes);
        const auto disk = read_bounded(epath, embed_size_limit());
        const auto est_after = query_file_stat(epath);
        if (disk.status != BoundedRead::Ok || !est_after || *est_after != *est ||
            hash_bytes(disk.text) != emb_digest) {
            return false;
        }
        stamp.embedded_stats.emplace_back(emb.path, *est, emb_digest);
    }
    return true;
}

bool daemon_capture_warm_non_root_stamps(const Program& program, size_t source_limit,
                                         std::vector<WarmUnitStamp>& out) {
    out.clear();
    if (program.units.size() < 2) {
        return false;
    }
    out.reserve(program.units.size() - 1);
    for (size_t i = 1; i < program.units.size(); ++i) {
        WarmUnitStamp stamp;
        if (!daemon_capture_single_warm_stamp(*program.units[i], source_limit, stamp)) {
            out.clear();
            return false;
        }
        out.push_back(std::move(stamp));
    }
    return true;
}

bool daemon_diff_warm_program(const WarmProgramEntry& entry, const Source& root_source,
                              size_t source_limit, size_t workers, WarmProgramDiff& diff) {
    diff = WarmProgramDiff{};
    if (!entry.program || entry.program->units.size() < 2 ||
        entry.non_root_stamps.size() + 1 != entry.program->units.size()) {
        return false;
    }
    if (!entry.program->units[0]->embedded.empty()) {
        return false;
    }
    diff.root_dirty = entry.root_stubbed || !entry.root_source ||
                      entry.root_source->path != root_source.path ||
                      entry.root_source->text != root_source.text;

    const int64_t now_ns = wall_now_ns();
    const size_t unit_count = entry.non_root_stamps.size();
    std::atomic<bool> ok{true};
    std::vector<std::optional<DirtyNonRootUnit>> dirty_slots(unit_count);
    std::vector<std::optional<std::pair<FileStatMeta, int64_t>>> refreshed_slots(unit_count);

    // Validate all non-root source files and embedded files (stat + 2s racily-clean content check).
    // Embedded file drift or shipped_std drift or deleted/too-large file => full miss (`ok =
    // false`). User non-root source content change => classified as dirty in `dirty_slots[idx]`.
    const auto check_unit = [&](size_t idx) {
        if (!ok.load(std::memory_order_relaxed)) {
            return false;
        }
        const auto& stamp = entry.non_root_stamps[idx];
        const auto& unit = *entry.program->units[idx + 1];
        if (!unit.source) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        // Embedded files must all remain identical; any change forces a full miss.
        if (stamp.embedded_stats.size() != unit.embedded.size()) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        for (size_t e = 0; e < stamp.embedded_stats.size(); ++e) {
            const auto& [epath, estat, edigest] = stamp.embedded_stats[e];
            const auto cur_estat = query_file_stat(fs::path(epath));
            if (!cur_estat || *cur_estat != estat) {
                ok.store(false, std::memory_order_relaxed);
                return false;
            }
            if (!stat_outside_racy_window(*cur_estat, stamp.stored_at_ns) ||
                !stat_outside_racy_window(*cur_estat, now_ns)) {
                const auto read = read_bounded(fs::path(epath), embed_size_limit());
                if (read.status != BoundedRead::Ok || hash_bytes(read.text) != edigest ||
                    read.text != unit.embedded[e].bytes) {
                    ok.store(false, std::memory_order_relaxed);
                    return false;
                }
            }
        }

        const fs::path upath(stamp.canonical_path);
        const auto cur_stat = query_file_stat(upath);
        if (!cur_stat || cur_stat->size > source_limit) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        if (*cur_stat == stamp.stat && stat_outside_racy_window(*cur_stat, stamp.stored_at_ns) &&
            stat_outside_racy_window(*cur_stat, now_ns)) {
            return true; // clean with zero file reads!
        }

        // Either stat drifted (edit or touch) or inside 2s racily-clean window: read once.
        const int64_t read_start_ns = wall_now_ns();
        auto read = read_bounded(upath, source_limit);
        const auto post_stat = query_file_stat(upath);
        if (read.status != BoundedRead::Ok) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        const Digest raw_digest = hash_bytes(read.text);
        if (raw_digest == stamp.compiled_raw_digest && read.text == unit.source->text) {
            // Bytes unchanged (touch or racily-clean match): refresh stat + stored_at_ns so this
            // clean file can re-enter the zero-read stat fast path once outside the 2s window.
            if (post_stat && *post_stat == *cur_stat &&
                (*cur_stat != stamp.stat ||
                 !stat_outside_racy_window(*cur_stat, stamp.stored_at_ns))) {
                refreshed_slots[idx] = std::pair<FileStatMeta, int64_t>{*cur_stat, read_start_ns};
            }
            return true;
        }
        // Content changed! Shipped stdlib edits always force a full miss.
        if (unit.shipped_std) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        DirtyNonRootUnit dirty;
        dirty.unit_index = idx + 1;
        dirty.stat = (post_stat && *post_stat == *cur_stat) ? *cur_stat : FileStatMeta{};
        dirty.source_text = std::move(read.text);
        dirty.raw_digest = raw_digest;
        dirty_slots[idx] = std::move(dirty);
        return true;
    };

    if (unit_count >= 16 && workers > 1) {
        const auto escaped = run_pool(std::min(workers, unit_count), unit_count, check_unit);
        for (const auto& e : escaped) {
            if (e) {
                return false;
            }
        }
    } else {
        for (size_t i = 0; i < unit_count; ++i) {
            if (!check_unit(i)) {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed)) {
        return false;
    }

    // Validate all deduplicated filesystem probes (imports, negative lookups, dir listings).
    const size_t probe_count = entry.unique_probes.size();
    const auto check_probe = [&](size_t idx) {
        if (!ok.load(std::memory_order_relaxed)) {
            return false;
        }
        const auto& probe = entry.unique_probes[idx];
        if (evaluate_probe(probe) != probe.result) {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        return true;
    };
    if (probe_count >= 32 && workers > 1) {
        const auto escaped = run_pool(std::min(workers, probe_count), probe_count, check_probe);
        for (const auto& e : escaped) {
            if (e) {
                return false;
            }
        }
    } else {
        for (size_t i = 0; i < probe_count; ++i) {
            if (!check_probe(i)) {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed)) {
        return false;
    }

    for (size_t idx = 0; idx < unit_count; ++idx) {
        if (dirty_slots[idx]) {
            diff.dirty_non_root.push_back(std::move(*dirty_slots[idx]));
        } else if (refreshed_slots[idx]) {
            diff.refreshed_stamps.emplace_back(idx + 1, refreshed_slots[idx]->first,
                                               refreshed_slots[idx]->second);
        }
    }
    diff.usable = true;
    return true;
}

bool daemon_validate_warm_program(const WarmProgramEntry& entry, size_t source_limit,
                                  size_t workers) {
    Source dummy_root;
    if (entry.root_source) {
        dummy_root.path = entry.root_source->path;
        dummy_root.text = entry.root_source->text;
    }
    WarmProgramDiff diff;
    return daemon_diff_warm_program(entry, dummy_root, source_limit, workers, diff) &&
           diff.dirty_non_root.empty();
}

void daemon_store_warm_program(std::unique_ptr<WarmProgramEntry> entry) {
    if (!daemon_is_server_process() || !entry || !entry->program || entry->context_key.empty()) {
        return;
    }
    const size_t bytes = estimate_warm_program_bytes(*entry);
    const std::string key = entry->context_key;
    const std::lock_guard<std::mutex> lock(state().program_mu);
    state().programs.put(key, std::move(entry), bytes);
}

// --- Management & stats ---

void daemon_note_cache_hit() noexcept {
    g_request_hit.store(true, std::memory_order_relaxed);
}

bool daemon_consume_cache_hit() noexcept {
    return g_request_hit.exchange(false, std::memory_order_acq_rel);
}

uint64_t daemon_cache_total_entries() {
    uint64_t total = 0;
    {
        const std::lock_guard<std::mutex> lock(state().parsed_mu);
        total += state().parsed.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().stat_mu);
        total += state().stat_indices.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().summary_mu);
        total += state().summaries.size() + state().reaches.size();
    }
    {
        const std::lock_guard<std::mutex> lock(state().program_mu);
        total += state().programs.size();
    }
    return total;
}

void daemon_register_extra_evict_hook(DaemonExtraEvictHook hook) {
    if (!hook) {
        return;
    }
    const std::lock_guard<std::mutex> lock(state().hooks_mu);
    state().extra_evict_hooks.push_back(hook);
}

void daemon_cache_evict_all() {
    {
        const std::lock_guard<std::mutex> lock(state().parsed_mu);
        state().parsed.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().stat_mu);
        state().stat_indices.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().summary_mu);
        state().summaries.clear();
        state().reaches.clear();
    }
    {
        const std::lock_guard<std::mutex> lock(state().program_mu);
        state().programs.clear();
    }
    std::vector<DaemonExtraEvictHook> hooks;
    {
        const std::lock_guard<std::mutex> lock(state().hooks_mu);
        hooks = state().extra_evict_hooks;
    }
    for (const auto hook : hooks) {
        hook();
    }
}

} // namespace crux
