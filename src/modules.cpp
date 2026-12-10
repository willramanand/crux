#include "codegen/link.hpp"
#include "codegen/pool.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "daemon_cache.hpp"
#include "memory_ops.hpp"
#include "progress.hpp"
#include "stage_timer.hpp"
#include "std_snapshot.hpp"
#include "utf8.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <set>
#include <stdexcept>
#include <utility>

namespace crux {
namespace fs = std::filesystem;
namespace {
std::string import_spelling(const std::string& path) {
    std::string result;
    for (char c : path) {
        if (c == '.') {
            result += "::";
        } else {
            result += c;
        }
    }
    return result;
}
} // namespace

// SO.2 D939: `pub(std)` is the shipped std's own visibility.
void refuse_std_only(const Unit& unit) {
    if (!unit.shipped_std && !unit.module.std_only.empty()) {
        unit.source->fail("E0111", "pub(std) is reserved for the shipped std; use pub",
                          unit.module.std_only.begin()->second);
    }
}

namespace {
LoadWalkHook load_walk_hook = nullptr;
thread_local std::optional<std::pair<std::string, std::string>> load_walk_dump;
constexpr uint32_t no_index = 0xffffffff;
constexpr uint32_t walk_not_run = 3; // LoadWalkHook: no frontend session on this thread

class Loader final : public LoadHost {
    Source& entry;
    fs::path root;
    Program program;
    const SourcePlan* source_plan;
    std::map<std::string, size_t> names;
    std::set<size_t> active, complete;
    const SourceProvider* sources = nullptr;
    // P2 b4 slice 2: bodies an import's module summary lets the loader leave unlexed.
    const BodySkips* body_skips = nullptr;
    // Phase 8A: verified binary precompiled `shipped_std` snapshot (`std.cxmod`).
    const StdSnapshot* std_snapshot = nullptr;
    int64_t snapshot_now_ns = 0;
    std::shared_ptr<StdSnapshotHydration> snapshot_hydration;
    static bool same_spans(const std::vector<Span>& a, const std::vector<Span>& b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].start != b[i].start || a[i].end != b[i].end) {
                return false;
            }
        }
        return true;
    }
    // Lexes + parses an imported file, its summarized bodies left lazy when it can; any
    // surprise there (a diagnostic, an unconsumed skip) falls back to the full parse.
    // Touches only `source` and `module` (and body_skips' locked key cache): the prefetch
    // workers run it in parallel.
    void lex_and_parse(Source& source, Module& module,
                       std::vector<Span>* used_skips = nullptr) const {
        if (used_skips) {
            used_skips->clear();
        }
        if (body_skips) {
            const auto spans = body_skips->skips(source);
            if (!spans.empty()) {
                const size_t diagnostics = source.diagnostics.size();
                const size_t warnings = source.warnings.size();
                bool taken = false;
                try {
                    StageScope lex_scope("load_modules.lex");
                    auto tokens = lex_skipping(source, spans);
                    lex_scope.stop();
                    if (tokens) {
                        StageScope parse_scope("load_modules.parse");
                        module = parse(source, *tokens);
                        parse_scope.stop();
                        const auto lazy =
                            std::ranges::count_if(module.functions, [](const Function& f) {
                                return f.lazy_body.end != 0;
                            });
                        taken = source.diagnostics.size() == diagnostics &&
                                source.warnings.size() == warnings &&
                                static_cast<size_t>(lazy) == spans.size();
                    }
                } catch (const Stop&) {
                    taken = false; // a syntax error the full parse below reports
                }
                if (taken) {
                    if (used_skips) {
                        *used_skips = spans;
                    }
                    return;
                }
                source.diagnostics.resize(diagnostics);
                source.warnings.resize(warnings);
                module = Module{};
            }
        }
        StageScope lex_scope("load_modules.lex");
        auto tokens = lex(source);
        lex_scope.stop();
        StageScope parse_scope("load_modules.parse");
        module = parse(source, tokens);
        parse_scope.stop();
    }
    // load_program_partial (D245): an import that stops in the module it loads (a syntax error
    // there, an error reported in that unit) is dropped like any failed import, not fatal.
    bool partial = false;
    // P2 b3 (D-P2.40): parallel load. Before the import walk, waves of frontend worker threads
    // read, validate, lex and parse every file the imports may name (paths guessed without
    // probing or logging), and answer the walk's filesystem probes for those paths. The walk
    // stays serial and unchanged: where it resolved a path a worker already answered it takes
    // that answer (or that parse) instead of asking the filesystem (or parsing) itself, so the
    // diagnostics, the inputs log and the unit order are exactly the serial load's. A guess the
    // walk never resolves is dropped unused. Overlays (LSP) and partial loads stay serial.
    struct Candidate {
        fs::path path;
        std::string package; // package whose module root resolves the file's own imports
        bool is_std = false; // true only for `std` / `std.*` guesses under `std_root()`
    };
    struct Fetched {
        Candidate candidate;
        std::error_code exists_error, regular_error, canonical_error, weak_error;
        bool exists = false, regular = false, parsed = false, stopped = false;
        bool answered = false; // fetch() returned: a task that threw or never ran stays false
        fs::path canonical, weak;
        std::optional<bool> entry_equivalent; // canonical vs the package's entry file
        std::optional<FileStatMeta> read_stat;
        std::unique_ptr<Source> source;
        Module module;
        bool from_snapshot = false;
        bool snapshot_stale = false;
        std::vector<Span> inactive_spans;
        StdSnapshotUnitFixups fixups;
    };
    template <typename T> struct Answer {
        T value{};
        std::error_code error;
    };
    std::map<fs::path, Answer<bool>> exists_memo, regular_memo;
    std::map<fs::path, Answer<fs::path>> canonical_memo, weak_memo;
    std::map<std::pair<fs::path, fs::path>, bool> equivalent_memo;
    struct Parsed {
        std::unique_ptr<Source> source;
        Module module;
        std::optional<FileStatMeta> read_stat;
        bool stopped = false; // validate / lex / parse threw Stop (diagnostics in source)
        bool from_snapshot = false;
        std::vector<Span> inactive_spans;
        StdSnapshotUnitFixups fixups;
    };
    std::map<std::string, Parsed> prefetched; // by canonical path, until the walk takes it
    std::map<std::string, FileIdentity> entry_identities; // package id -> its entry file's
    std::map<std::string, FileStatMeta> entry_stats;      // package id -> its entry file's stat
    // The paths request() + load() may resolve `name` to from a unit of `package` (local file,
    // dependency file or entry, std file); extra guesses only cost a probe.
    void guess(const std::string& package, const std::string& name,
               std::vector<Candidate>& out) const {
        const auto relative = [](std::string logical) {
            std::replace(logical.begin(), logical.end(), '.', '/');
            return logical + ".cx";
        };
        if (!source_plan) {
            out.push_back({root / relative(name), package});
        } else {
            const auto& owner = source_plan->packages.at(package);
            out.push_back({owner.source_root / relative(name), package});
            const auto dot = name.find('.');
            if (auto found = owner.dependencies.find(name.substr(0, dot));
                found != owner.dependencies.end()) {
                const auto& target = source_plan->packages.at(found->second);
                if (dot == std::string::npos) {
                    if (!target.entry.empty()) {
                        out.push_back({target.entry, found->second});
                    }
                } else {
                    out.push_back(
                        {target.source_root / relative(name.substr(dot + 1)), found->second});
                }
            }
        }
        if ((name == "std" || name.starts_with("std.")) && !std_root().empty()) {
            out.push_back({std_root() / relative(name), package, true});
        }
    }
    void guess_imports(const Module& module, const std::string& package,
                       std::vector<Candidate>& out) const {
        for (const auto& import : module.imports) {
            if (import.path == Type::string_view_path || import.path == Type::cstr_path ||
                import.path == Type::wstr_path) {
                continue;
            }
            guess(package, import.path, out);
            if (const auto dot = import.path.find_last_of('.'); dot != std::string::npos) {
                guess(package, import.path.substr(0, dot), out); // `import m::Item;`
            }
        }
    }
    bool try_decode_snapshot_unit(const fs::path& canonical, Source& out_src, Module& out_mod,
                                  std::vector<Span>& out_inactive,
                                  StdSnapshotUnitFixups& out_fixups, FileStatMeta& out_stat,
                                  bool& stale_on_disk) const {
        if (!std_snapshot || std_root().empty() || !within_root(canonical, std_root())) {
            return false;
        }
        const fs::path rel = canonical.lexically_relative(std_root());
        if (rel.empty() || *rel.begin() == "..") {
            return false;
        }
        const auto snap_idx = std_snapshot->find_rel_path(rel.generic_string());
        if (!snap_idx) {
            return false;
        }
        if (!verify_std_snapshot_unit_fresh(std_snapshot->units[*snap_idx], canonical,
                                            snapshot_now_ns, out_stat)) {
            stale_on_disk = true;
            return false;
        }
        if (!std_snapshot->decode_unit(*snap_idx, canonical, out_src, out_mod, out_inactive,
                                       out_fixups)) {
            stale_on_disk = true;
            return false;
        }
        return true;
    }
    // One guess, on a worker: only `fetched` and the file's own Source / Module are written.
    // The filesystem calls serialize on Windows (4 threads ran a 1M wave as fast as 32), so each
    // answer costs one call where it can: one status for exists + regular, the canonical path's
    // weakly_canonical is itself (canonical is idempotent), the entry's identity is read once.
    void fetch(Fetched& fetched) const {
        const auto& path = fetched.candidate.path;
        // Test hook (P2 b6): CRUX_INTERNAL_PREFETCH_FAULT=<file name> throws from this guess's
        // task, so test_prefetch_fault_refetches shows the walk asks the filesystem itself.
        static const auto fault = environment_value("CRUX_INTERNAL_PREFETCH_FAULT");
        if (fault && path.filename().string() == *fault) {
            throw std::runtime_error("CRUX_INTERNAL_PREFETCH_FAULT");
        }
        if (fetched.candidate.is_std && std_snapshot && !std_root().empty() &&
            within_root(path, std_root())) {
            const fs::path rel = path.lexically_relative(std_root());
            if (!rel.empty() && *rel.begin() != "..") {
                if (const auto snap_idx = std_snapshot->find_rel_path(rel.generic_string())) {
                    const auto& snap_entry = std_snapshot->units[*snap_idx];
                    const fs::path canonical =
                        (std_root() / fs::path(snap_entry.rel_path)).make_preferred();
                    auto snap_src = std::make_unique<Source>();
                    FileStatMeta snap_stat{};
                    if (verify_std_snapshot_unit_fresh(snap_entry, canonical, snapshot_now_ns,
                                                       snap_stat) &&
                        std_snapshot->decode_unit(*snap_idx, canonical, *snap_src, fetched.module,
                                                  fetched.inactive_spans, fetched.fixups)) {
                        fetched.exists = true;
                        fetched.regular = true;
                        fetched.canonical = canonical;
                        fetched.weak = canonical;
                        if (const auto found_st = entry_stats.find(fetched.candidate.package);
                            found_st != entry_stats.end() &&
                            (snap_stat.file_id_lo != 0 || snap_stat.file_id_hi != 0) &&
                            (found_st->second.file_id_lo != 0 ||
                             found_st->second.file_id_hi != 0) &&
                            (snap_stat.dev != found_st->second.dev ||
                             snap_stat.file_id_lo != found_st->second.file_id_lo ||
                             snap_stat.file_id_hi != found_st->second.file_id_hi)) {
                            fetched.entry_equivalent = false;
                        } else if (const auto found_id =
                                       entry_identities.find(fetched.candidate.package);
                                   found_id != entry_identities.end()) {
                            if (const auto identity = file_identity(fetched.canonical)) {
                                fetched.entry_equivalent = *identity == found_id->second;
                            }
                        }
                        fetched.source = std::move(snap_src);
                        fetched.read_stat = snap_stat;
                        fetched.from_snapshot = true;
                        fetched.parsed = true;
                        return;
                    }
                    fetched.snapshot_stale = true;
                }
            }
        }
        const auto status = fs::status(path, fetched.exists_error);
        fetched.exists = fs::exists(status);
        if (fs::status_known(status)) {
            fetched.exists_error.clear(); // as fs::exists(path, error): a missing file is no error
        }
        if (fetched.exists_error || !fetched.exists) {
            return;
        }
        fetched.regular = fs::is_regular_file(status);
        if (!fetched.regular) {
            return;
        }
        fetched.canonical = fs::canonical(path, fetched.canonical_error);
        if (fetched.canonical_error) {
            return;
        }
        fetched.weak = fetched.canonical;
        if (const auto found = entry_identities.find(fetched.candidate.package);
            found != entry_identities.end()) {
            if (const auto identity = file_identity(fetched.canonical)) {
                fetched.entry_equivalent = *identity == found->second;
            }
        }
        if (fetched.candidate.is_std && std_snapshot) {
            auto snap_src = std::make_unique<Source>();
            FileStatMeta snap_stat{};
            if (try_decode_snapshot_unit(fetched.canonical, *snap_src, fetched.module,
                                         fetched.inactive_spans, fetched.fixups, snap_stat,
                                         fetched.snapshot_stale)) {
                fetched.source = std::move(snap_src);
                fetched.read_stat = snap_stat;
                fetched.from_snapshot = true;
                fetched.parsed = true;
                return;
            }
        }
        ParsedModuleLookup cached;
        const bool source_cached =
            daemon_lookup_parsed_module(fetched.canonical, source_size_limit(), cached);
        fetched.read_stat = cached.stat;
        if (source_cached) {
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(cached.source_text), {}});
            fetched.source->line_starts = std::move(cached.line_starts);
            fetched.source->indexed_size = fetched.source->text.size();
            const std::vector<Span> wanted_skips =
                body_skips ? body_skips->skips(*fetched.source) : std::vector<Span>{};
            if (cached.ast_hit && cached.ast_blob &&
                (cached.skip_spans.empty() || same_spans(cached.skip_spans, wanted_skips)) &&
                daemon_decode_parsed_module(*cached.ast_blob, fetched.source->text.size(),
                                            fetched.module)) {
                fetched.parsed = true;
                return;
            }
        } else if (!cached.source_text.empty()) {
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(cached.source_text), {}});
        } else {
            auto read = read_bounded(fetched.canonical, source_size_limit());
            if (read.status != BoundedRead::Ok) {
                return; // the walk reads it again and reports
            }
            fetched.source = std::make_unique<Source>(
                Source{fetched.canonical.string(), std::move(read.text), {}});
        }
        std::vector<Span> used_skips;
        try {
            if (!source_cached) {
                fetched.source->validate();
            }
            lex_and_parse(*fetched.source, fetched.module, &used_skips);
        } catch (const Stop&) {
            fetched.stopped = true;
        }
        if (!fetched.stopped && cached.stat) {
            daemon_store_parsed_module(fetched.canonical, *cached.stat, *fetched.source, used_skips,
                                       fetched.module);
        }
        fetched.parsed = true;
    }
    // Main thread, after a wave: the answers into the memos, the parses into `prefetched`.
    void keep(Fetched& fetched) {
        const auto& path = fetched.candidate.path;
        exists_memo.try_emplace(path, Answer<bool>{fetched.exists, fetched.exists_error});
        if (fetched.exists_error || !fetched.exists) {
            return;
        }
        regular_memo.try_emplace(path, Answer<bool>{fetched.regular, fetched.regular_error});
        if (fetched.regular_error || !fetched.regular) {
            return;
        }
        canonical_memo.try_emplace(path,
                                   Answer<fs::path>{fetched.canonical, fetched.canonical_error});
        if (fetched.canonical_error) {
            return;
        }
        weak_memo.try_emplace(fetched.canonical,
                              Answer<fs::path>{fetched.weak, fetched.weak_error});
        if (fetched.entry_equivalent) {
            equivalent_memo.try_emplace(
                {fetched.canonical, source_plan->packages.at(fetched.candidate.package).entry},
                *fetched.entry_equivalent);
        }
        if (fetched.snapshot_stale && snapshot_hydration) {
            snapshot_hydration->any_stale_on_disk = true;
        }
        if (!fetched.parsed) {
            if (fetched.source) {
                release(*fetched.source); // the worker threw mid-parse
            }
            return;
        }
        if (prefetched.contains(fetched.source->path)) {
            release(*fetched.source); // a second guess of one file (case variant)
            return;
        }
        auto key = fetched.source->path;
        prefetched.emplace(std::move(key),
                           Parsed{std::move(fetched.source), std::move(fetched.module),
                                  fetched.read_stat, fetched.stopped, fetched.from_snapshot,
                                  std::move(fetched.inactive_spans), std::move(fetched.fixups)});
    }
    void release(const Source& source) const {
        if (body_skips) {
            body_skips->forget(source);
        }
    }
    void prefetch() {
        if (sources || partial) {
            return;
        }
        size_t workers = frontend_workers(SIZE_MAX);
        if (workers <= 1) {
            return;
        }
        StageScope scope("load_modules.prefetch");
        (void)std_root(); // its one-time init on this thread, not raced by the workers
        if (source_plan) {
            for (const auto& [id, package] : source_plan->packages) {
                std::error_code error;
                if (!package.entry.empty() && fs::is_regular_file(package.entry, error)) {
                    if (const auto identity = file_identity(package.entry)) {
                        entry_identities.emplace(id, *identity);
                    }
                    if (const auto st = query_file_stat(package.entry)) {
                        entry_stats.emplace(id, *st);
                    }
                }
            }
        }
        static const auto fault = environment_value("CRUX_INTERNAL_PREFETCH_FAULT");
        std::set<fs::path> seen;
        std::set<fs::path> missing_dirs;
        std::vector<Candidate> wave;
        const auto definitely_absent_by_dir = [&](const fs::path& candidate_path) -> bool {
            // Keep long/edge paths and fault-hooked filenames on the direct fs::status path so
            // OS filename errors and CRUX_INTERNAL_PREFETCH_FAULT behave identically.
            if (candidate_path.native().size() >= 240) {
                return false;
            }
            const fs::path file = candidate_path.filename();
            if (file.empty() || file.native().size() >= 200) {
                return false;
            }
            if (fault && file.string() == *fault) {
                return false;
            }
            const fs::path parent = candidate_path.parent_path();
            if (parent.empty()) {
                return false;
            }
            if (missing_dirs.contains(parent)) {
                return true;
            }
            auto [it, fresh] = listings.try_emplace(parent);
            Listing& listing = it->second;
            if (fresh) {
                std::error_code ec;
                fs::directory_iterator dit(parent, ec);
                if (ec) {
                    std::error_code st_ec;
                    const auto st = fs::status(parent, st_ec);
                    if (fs::status_known(st) && !fs::exists(st)) {
                        listings.erase(it);
                        missing_dirs.insert(parent);
                        return true;
                    }
                    listing.failed = true;
                } else {
                    for (const fs::directory_iterator end; !ec && dit != end; dit.increment(ec)) {
                        listing.names.insert(dit->path().filename());
                    }
                    listing.failed = static_cast<bool>(ec);
                }
            }
            return !listing.failed && !listing.names.contains(file);
        };
        const auto enqueue_snapshot_deps = [&](const fs::path& seed_path,
                                               const std::string& package) {
            if (!std_snapshot || std_root().empty() || !within_root(seed_path, std_root())) {
                return;
            }
            const fs::path rel = seed_path.lexically_relative(std_root());
            if (rel.empty() || *rel.begin() == "..") {
                return;
            }
            const auto seed_idx = std_snapshot->find_rel_path(rel.generic_string());
            if (!seed_idx) {
                return;
            }
            std::vector<size_t> stack{*seed_idx};
            while (!stack.empty()) {
                const size_t cur = stack.back();
                stack.pop_back();
                for (const auto& dep_mod : std_snapshot->units[cur].dep_modules) {
                    const auto dep_idx = std_snapshot->find_module(dep_mod);
                    if (!dep_idx) {
                        continue;
                    }
                    const fs::path dep_path = std_root() / std_snapshot->units[*dep_idx].rel_path;
                    if (seen.insert(dep_path).second) {
                        wave.push_back({dep_path, package, true});
                        stack.push_back(*dep_idx);
                    }
                }
            }
        };
        const auto queue = [&](const Module& module, const std::string& package) {
            std::vector<Candidate> found;
            guess_imports(module, package, found);
            for (auto& candidate : found) {
                const fs::path cand_path = candidate.path;
                const std::string cand_pkg = candidate.package;
                if (seen.insert(cand_path).second) {
                    wave.push_back(std::move(candidate));
                    enqueue_snapshot_deps(cand_path, cand_pkg);
                }
            }
        };
        queue(program.units[0]->module, program.units[0]->package_id);
        while (!wave.empty()) {
            poll_cancellation();
            std::vector<Fetched> fetched;
            fetched.reserve(wave.size());
            for (auto& cand : wave) {
                if (definitely_absent_by_dir(cand.path)) {
                    exists_memo.try_emplace(cand.path, Answer<bool>{false, {}});
                    continue;
                }
                fetched.emplace_back();
                fetched.back().candidate = std::move(cand);
            }
            wave.clear();
            if (fetched.empty()) {
                continue;
            }
            // A task that throws (out of memory) leaves its guess unanswered, and run_pool skips
            // the indexes after it: `answered` marks the guesses that really finished, and keep()
            // memoizes only those, so the walk asks the filesystem about the rest.
            if (fetched.size() == 1) {
                try {
                    fetch(fetched[0]);
                    fetched[0].answered = true;
                } catch (...) { // NOLINT(bugprone-empty-catch): leave answered=false so the
                                // walk refetches on the main thread.
                }
            } else {
                (void)run_frontend_pool(std::min(workers, fetched.size()), fetched.size(),
                                        [&](size_t i) {
                                            fetch(fetched[i]);
                                            fetched[i].answered = true;
                                            return true;
                                        });
            }
            for (auto& item : fetched) {
                if (!item.answered) {
                    if (item.source) {
                        release(*item.source); // the worker threw mid-parse
                    }
                    continue;
                }
                if (item.parsed && !item.stopped) {
                    queue(item.module, item.candidate.package);
                }
                keep(item);
            }
        }
    }
    std::optional<Parsed> take_prefetched(const fs::path& path) {
        const auto found = prefetched.find(path.string());
        if (found == prefetched.end()) {
            return std::nullopt;
        }
        Parsed parsed = std::move(found->second);
        prefetched.erase(found);
        return parsed;
    }
    // The walk's filesystem questions, answered from the memos the prefetch filled.
    bool exists_of(const fs::path& path, std::error_code& error) {
        if (const auto found = exists_memo.find(path); found != exists_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::exists(path, error);
    }
    bool regular_of(const fs::path& path, std::error_code& error) {
        if (const auto found = regular_memo.find(path); found != regular_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::is_regular_file(path, error);
    }
    bool equivalent_of(const fs::path& a, const fs::path& b) {
        if (const auto found = equivalent_memo.find({a, b}); found != equivalent_memo.end()) {
            return found->second;
        }
        return fs::equivalent(a, b); // throws, like before, on failure
    }
    fs::path canonical_of(const fs::path& path, std::error_code& error) {
        if (const auto found = canonical_memo.find(path); found != canonical_memo.end()) {
            error = found->second.error;
            return found->second.value;
        }
        return fs::canonical(path, error);
    }

  public:
    ~Loader() override {
        for (const auto& [path, parsed] : prefetched) {
            release(*parsed.source);
        }
    }
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;
    Loader(Loader&&) = delete;
    Loader& operator=(Loader&&) = delete;

  private:
    // Open editor documents take precedence over disk; without a provider only disk is used.
    const std::string* overlay(const fs::path& path) const {
        return sources ? sources->text(path) : nullptr;
    }
    bool within_root(const fs::path& path, const fs::path& allowed_root) const {
        auto r = allowed_root.begin(), p = path.begin();
        for (; r != allowed_root.end(); ++r, ++p) {
            if (p == path.end() || *r != *p) {
                return false;
            }
        }
        return true;
    }
    // L4 (D642, D-C231): the root a unit's `@build::embed` paths must stay inside: its
    // package's root in a project build, the shipped std root for std, else the module root.
    fs::path embed_root(const Unit& unit) const {
        if (unit.shipped_std && !std_root().empty()) {
            return std_root();
        }
        if (source_plan && !unit.package_id.empty()) {
            return source_plan->packages.at(unit.package_id).root;
        }
        return root;
    }
    // A Windows device name (`CON`, `nul.txt`, `COM1`, `LPT¹`, `CONIN$`): opens the device, not
    // a file, in any directory. Refused on every host so a package means the same everywhere.
    static bool device_name(std::string_view component) {
        auto stem = component.substr(0, component.find('.'));
        while (!stem.empty() && stem.back() == ' ') {
            stem.remove_suffix(1);
        }
        std::string upper;
        for (char c : stem) {
            upper += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }
        static constexpr std::array<std::string_view, 6> fixed = {"CON", "PRN",    "AUX",
                                                                  "NUL", "CONIN$", "CONOUT$"};
        if (std::find(fixed.begin(), fixed.end(), upper) != fixed.end()) {
            return true;
        }
        if (upper.size() < 4 || (!upper.starts_with("COM") && !upper.starts_with("LPT"))) {
            return false;
        }
        const auto digit = std::string_view(upper).substr(3);
        return (digit.size() == 1 && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" ||
               digit == "\xC2\xB2" || digit == "\xC2\xB3";
    }
    // L4: reads every `@build::embed` file of `unit` into its literal (each failure is its own
    // diagnostic). Trust boundary: the written path is untrusted package input. It must be a
    // relative `/` path of plain components (no root, drive, stream or device name); `..` is
    // allowed (`../assets/x` from src/) because the canonical form (every `..`, symlink,
    // junction and reparse point resolved) must lie inside embed_root, which catches every
    // escape; it must be a regular file within embed_size_limit; embed_text checks UTF-8.
    void resolve_embeds(Unit& unit) {
        AstArenaScope arena_scope(ensure_arena(unit.module).get());
        auto& source = *unit.source;
        for (const auto& site : unit.module.embeds) {
            auto& e = *site.node;
            if (!e.embed_pending) {
                continue;
            }
            const bool resolved = recover(source, [&] {
                if (e.literal == Expr::Literal::DirEntries) {
                    embed_dir(unit, e);
                } else {
                    embed_file(unit, e);
                }
            });
            if (!resolved) {
                e.embed_pending = false; // reported; checked on as empty content
                e.text.clear();
                e.args.clear();
            }
        }
    }
    static void validate_embed_path(Source& source, const std::string& spelled,
                                    const std::string& written, Span span) {
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, span);
        };
        if (written.empty()) {
            refuse("the path is empty");
        }
        for (const char c : written) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7f) {
                refuse("control character in the path");
            }
            if (c == '\\') {
                refuse("use '/' separators ('\\' is not portable)");
            }
            if (c == ':') {
                refuse("':' (drive, stream or device syntax) is not allowed");
            }
        }
        if (written.front() == '/') {
            refuse("absolute path; embed paths are relative to the source file");
        }
        size_t at = 0;
        while (at <= written.size()) {
            const size_t end = std::min(written.find('/', at), written.size());
            const auto component = std::string_view(written).substr(at, end - at);
            if (component.empty()) {
                refuse("empty path component");
            }
            if (component != "." && component != ".." &&
                (component.back() == '.' || component.back() == ' ')) {
                refuse("a component ends with '.' or a space");
            }
            if (device_name(component)) {
                refuse("'" + std::string(component) + "' is a reserved device name");
            }
            at = end + 1;
        }
    }
    void embed_file(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled =
            e.literal == Expr::Literal::Bytes ? "@build::embed" : "@build::embed_text";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        validate_embed_path(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(embed_root(unit), error);
        if (error) {
            source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
        }
        const auto joined = fs::path(source.path).parent_path() /
                            fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()),
                                                   written.size()));
        const auto path = fs::canonical(joined, error);
        if (error) {
            // A missing target outside the root is an escape, not "not found": the package root
            // bound holds before existence, so a path cannot probe files outside it.
            std::error_code lexical;
            const auto weak = fs::weakly_canonical(joined, lexical);
            if (!lexical && !within_root(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find file '" + written + "' for " + spelled, e.span);
        }
        note(InputProbe::Canonical, joined, probe_path_bytes(path));
        if (!within_root(path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool regular = fs::is_regular_file(path, error);
        note(InputProbe::Regular, path, regular && !error);
        if (error || !regular) {
            source.fail("E0891", "'" + written + "' is not a regular file (" + spelled + ")",
                        e.span);
        }
        internal_race_hook("CRUX_INTERNAL_EMBED_RACE");
        // HX1.7 (L1346 / L1348, D-C331): the read re-checks the opened handle, so a link
        // swapped in after the checks above is refused, and so is a hard link.
        auto read = read_bounded_confined(path, embed_size_limit(), allowed);
        if (read.status == BoundedRead::Outside) {
            refuse("it resolves outside the package root (a link swapped in after the check)");
        }
        if (read.status == BoundedRead::HardLink) {
            refuse("the file has more than one name (hard link)");
        }
        if (read.status == BoundedRead::TooLarge) {
            source.fail("E0892",
                        "'" + written + "' exceeds the embed limit of " +
                            std::to_string(embed_size_limit()) + " bytes (" + spelled + ")",
                        e.span);
        }
        if (read.status != BoundedRead::Ok) {
            source.fail("E0891", "cannot read '" + written + "' (" + spelled + ")", e.span);
        }
        if (e.literal == Expr::Literal::Text) {
            const auto validation = crux_utf8_validate(
                reinterpret_cast<const unsigned char*>(read.text.data()), read.text.size());
            if (!validation.valid) {
                source.fail("E0894",
                            "'" + written + "' is not valid UTF-8 (byte " +
                                std::to_string(validation.error_offset) +
                                "); use @build::embed for bytes",
                            e.span);
            }
        }
        unit.embedded.push_back({path.string(), read.text});
        e.text = std::move(read.text);
        e.embed_pending = false;
    }
    void embed_dir(Unit& unit, Expr& e) {
        auto& source = *unit.source;
        const std::string written = e.text;
        const std::string spelled = "@build::embed_dir";
        const auto refuse = [&](const std::string& why) {
            source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
        };
        validate_embed_path(source, spelled, written, e.span);
        std::error_code error;
        const auto allowed = fs::canonical(embed_root(unit), error);
        if (error) {
            source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
        }
        const auto joined = fs::path(source.path).parent_path() /
                            fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()),
                                                   written.size()));
        const auto dir_path = fs::canonical(joined, error);
        if (error) {
            std::error_code lexical;
            const auto weak = fs::weakly_canonical(joined, lexical);
            if (!lexical && !within_root(weak, allowed)) {
                refuse("it resolves outside the package root");
            }
            source.fail("E0891", "cannot find directory '" + written + "' for " + spelled, e.span);
        }
        note(InputProbe::Canonical, joined, probe_path_bytes(dir_path));
        if (!within_root(dir_path, allowed)) {
            refuse("it resolves outside the package root (symlink or junction escape)");
        }
        const bool is_dir = fs::is_directory(dir_path, error);
        note(InputProbe::Directory, dir_path, is_dir && !error);
        if (error || !is_dir) {
            source.fail("E0891", "'" + written + "' is not a directory (" + spelled + ")", e.span);
        }
        struct CollectedEntry {
            std::string rel_path;
            std::string canon_path;
            std::string bytes;
        };
        std::set<std::string> visited_dirs;
        visited_dirs.insert(probe_path_bytes(dir_path));
        std::vector<CollectedEntry> collected;
        size_t total_bytes = 0;
        const size_t max_files = embed_dir_file_limit();
        const size_t max_total = embed_dir_size_limit();
        const size_t max_file = embed_size_limit();
        const auto msg_spelled = [&](const auto&... parts) {
            std::string out;
            (out.append(parts), ...);
            out.append(" (");
            out.append(spelled);
            out.push_back(')');
            return out;
        };
        auto walk = [&](auto& self, const fs::path& cur_dir,
                        const std::string& rel_prefix) -> void {
            note(InputProbe::DirListing, cur_dir, directory_listing_probe(cur_dir));
            std::error_code dir_ec;
            fs::directory_iterator it(cur_dir, dir_ec);
            if (dir_ec) {
                source.fail("E0891", "cannot read directory '" + written + "' (" + spelled + ")",
                            e.span);
            }
            std::vector<std::pair<std::string, fs::path>> children;
            for (; it != fs::directory_iterator(); it.increment(dir_ec)) {
                if (dir_ec) {
                    source.fail("E0891", msg_spelled("cannot read directory '", written, "'"),
                                e.span);
                }
                const auto entry_path = it->path();
                const std::string name = probe_path_bytes(entry_path.filename());
                const auto utf8 = crux_utf8_validate(
                    reinterpret_cast<const unsigned char*>(name.data()), name.size());
                if (!utf8.valid) {
                    refuse("entry filename is not valid UTF-8");
                }
                for (const char c : name) {
                    const auto byte = static_cast<unsigned char>(c);
                    if (byte < 0x20 || byte == 0x7f || c == '/') {
                        refuse("invalid character in entry filename '" + name + "'");
                    }
                }
                children.emplace_back(name, entry_path);
            }
            std::sort(children.begin(), children.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& [name, entry_path] : children) {
                const std::string rel = rel_prefix + name;
                std::error_code ce;
                const auto canon = fs::canonical(entry_path, ce);
                note(InputProbe::Canonical, entry_path,
                     ce ? std::string("!") : probe_path_bytes(canon));
                if (ce) {
                    source.fail("E0891", msg_spelled("cannot resolve '", rel, "'"), e.span);
                }
                if (!within_root(canon, allowed)) {
                    refuse("'" + rel +
                           "' resolves outside the package root (symlink or junction escape)");
                }
                std::error_code st_ec;
                const bool child_dir = fs::is_directory(canon, st_ec);
                if (!st_ec && child_dir) {
                    const std::string key = probe_path_bytes(canon);
                    if (!visited_dirs.insert(key).second) {
                        refuse("symlink cycle at '" + rel + "'");
                    }
                    self(self, canon, rel + "/");
                    continue;
                }
                const bool child_reg = fs::is_regular_file(canon, st_ec);
                if (st_ec || !child_reg) {
                    source.fail("E0891",
                                msg_spelled("'", rel, "' is not a regular file or directory"),
                                e.span);
                }
                if (collected.size() >= max_files) {
                    source.fail("E0892",
                                msg_spelled("'", written, "' exceeds the embed_dir file limit of ",
                                            std::to_string(max_files), " files"),
                                e.span);
                }
                auto read = read_bounded_confined(canon, max_file, allowed);
                if (read.status == BoundedRead::Outside) {
                    refuse("'" + rel +
                           "' resolves outside the package root (a link swapped in after the "
                           "check)");
                }
                if (read.status == BoundedRead::HardLink) {
                    refuse("'" + rel + "' has more than one name (hard link)");
                }
                if (read.status == BoundedRead::TooLarge) {
                    source.fail("E0892",
                                msg_spelled("'", rel, "' exceeds the embed limit of ",
                                            std::to_string(max_file), " bytes"),
                                e.span);
                }
                if (read.status != BoundedRead::Ok) {
                    source.fail("E0891", msg_spelled("cannot read '", rel, "'"), e.span);
                }
                if (read.text.size() > max_total - total_bytes) {
                    source.fail("E0892",
                                msg_spelled("'", written, "' exceeds the embed_dir limit of ",
                                            std::to_string(max_total), " bytes"),
                                e.span);
                }
                total_bytes += read.text.size();
                collected.push_back({rel, canon.string(), std::move(read.text)});
            }
        };
        walk(walk, dir_path, "");
        std::sort(collected.begin(), collected.end(),
                  [](const auto& a, const auto& b) { return a.rel_path < b.rel_path; });
        e.args.clear();
        e.args.reserve(collected.size() * 2);
        for (auto& item : collected) {
            unit.embedded.push_back({item.canon_path, item.bytes});
            auto path_expr = make_expr();
            path_expr->kind = Expr::Integer;
            path_expr->literal = Expr::Literal::Text;
            path_expr->text = std::move(item.rel_path);
            path_expr->span = e.span;
            auto bytes_expr = make_expr();
            bytes_expr->kind = Expr::Integer;
            bytes_expr->literal = Expr::Literal::Bytes;
            bytes_expr->text = std::move(item.bytes);
            bytes_expr->span = e.span;
            e.args.push_back(std::move(path_expr));
            e.args.push_back(std::move(bytes_expr));
        }
        e.text.clear();
        e.embed_pending = false;
    }
    struct Request {
        std::string package_id, logical_name, key;
        fs::path module_root, path, allowed_root;
        bool package_entry = false;
    };
    Request request(Unit& unit, const Import& import, const std::string& name) {
        Request result;
        result.package_id = unit.package_id;
        result.logical_name = name;
        result.module_root = root;
        if (source_plan) {
            const auto& owner = source_plan->packages.at(unit.package_id);
            result.module_root = owner.source_root;
            const auto dot = name.find('.');
            const auto alias = name.substr(0, dot);
            auto local = name;
            std::replace(local.begin(), local.end(), '.', '/');
            // The LSP workspace entry (partial load) imports every local module by its logical
            // name: a local module spelled like a dependency alias is that local module, not
            // the dependency, or it would never be indexed.
            auto found = owner.dependencies.find(alias);
            // One probe of the local path per import: a second one would log a duplicate
            // inputs_log entry that every reuse check (analysis_session.cpp) answers again.
            std::optional<bool> local_exists;
            const auto local_probe = [&] {
                if (!local_exists) {
                    local_exists = probe(unit, import, result.module_root / (local + ".cx"));
                }
                return *local_exists;
            };
            if (found != owner.dependencies.end() && partial && unit.source == &entry &&
                local_probe()) {
                found = owner.dependencies.end();
            }
            if (found != owner.dependencies.end()) {
                if (local_probe() || names.contains(unit.package_id + '.' + name)) {
                    unit.source->fail(
                        "E0113", "dependency alias conflicts with a local module: '" + alias + "'",
                        import.span);
                }
                result.package_id = found->second;
                const auto& target = source_plan->packages.at(result.package_id);
                result.module_root = target.source_root;
                result.package_entry = dot == std::string::npos;
                if (result.package_entry) {
                    result.path = target.entry;
                } else {
                    result.logical_name = name.substr(dot + 1);
                }
            }
        }
        result.key = source_plan ? result.package_id +
                                       (result.package_entry ? "#entry" : "." + result.logical_name)
                                 : name;
        if (!result.package_entry) {
            auto relative = result.logical_name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.path = result.module_root / (relative + ".cx");
        }
        result.allowed_root = result.package_entry
                                  ? source_plan->packages.at(result.package_id).root
                                  : result.module_root;
        // D549 (lead override) + D554: `std` is a reserved root. A `std.*` module always comes from
        // the shipped stdlib/; a local file at that path would shadow it (supply-chain confusion),
        // so it is E0116 instead of a silent override. Inside stdlib/ the two paths coincide.
        if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
            const bool inside_std = !std_root().empty() && within_root(result.path, std_root());
            if (!inside_std && probe(unit, import, result.path)) {
                unit.source->fail("E0116",
                                  "local module '" + import_spelling(import.path) +
                                      "' is under the reserved root 'std'; the shipped std cannot "
                                      "be shadowed - rename the local module",
                                  import.span);
            }
        }
        if (!result.package_entry && (name == "std" || name.starts_with("std.")) &&
            !std_root().empty()) {
            auto relative = name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.module_root = result.allowed_root = std_root();
            result.path = result.module_root / (relative + ".cx");
            result.logical_name = name;
            result.key = "std#" + name;
        }
        return result;
    }
    // A shipped std file checked as the root unit (`cruxc check stdlib/std/...`, an editor open
    // on stdlib/) has the std privileges its imported copy has (D556 primitive retypes). The
    // canonical path decides, so a user file that only declares `module std.x` gets none;
    // canonicalizing resolves symlinks and, on Windows, the real case of every existing component.
    // The logged probe puts the answer in the inputs log, so a retargeted link or junction
    // invalidates a reused analysis instead of keeping a stale privilege decision.
    bool shipped_std_entry(const std::string& name) {
        if (std_root().empty() || (name != "std" && !name.starts_with("std."))) {
            return false;
        }
        std::error_code error;
        const auto path = weakly_canonical(fs::path(entry.path), error);
        return !error && within_root(path, std_root());
    }
    static const fs::path& std_root() {
        static const fs::path root = [] {
            std::error_code error;
            const fs::path configured{CRUX_STDLIB_DIR};
            auto canonical = fs::weakly_canonical(configured, error);
            return error || !fs::is_directory(canonical, error) ? fs::path{} : canonical;
        }();
        return root;
    }
    // Logged is_regular_file / equivalent (they throw on failure, like the unlogged calls did).
    // An open editor document counts as a regular file even before it is saved.
    bool entry_file(const fs::path& path) {
        bool result = overlay(path) != nullptr;
        if (!result) {
            // P2 b3: one answer per package entry (asked once per load), not one per call.
            if (const auto found = regular_memo.find(path); found != regular_memo.end()) {
                result = found->second.value;
            } else {
                result = fs::is_regular_file(path); // throws, like before, on failure
                regular_memo.emplace(path, Answer<bool>{result, {}});
            }
        }
        note(InputProbe::Regular, path, result);
        return result;
    }
    bool equivalent(const fs::path& a, const fs::path& b) {
        // Unsaved documents have no file identity: compare their resolved paths instead.
        const bool result = sources && !(fs::exists(a) && fs::exists(b))
                                ? fs::weakly_canonical(a) == fs::weakly_canonical(b)
                                : equivalent_of(a, b);
        note(InputProbe::Equivalent, a, result, b);
        return result;
    }
    // Filesystem probes on import-derived paths never throw: a name the host cannot represent
    // (too long, invalid) is a diagnosis at the import, not an internal compiler error.
    [[noreturn]] static void unusable(Unit& unit, const Import& import,
                                      const std::error_code& error) {
        if (error == std::errc::filename_too_long) {
            unit.source->fail("E0002",
                              "module import '" + import_spelling(import.path) +
                                  "' names a path longer than the host allows",
                              import.span);
        }
        unit.source->fail("E0110",
                          "cannot resolve module import '" + import_spelling(import.path) +
                              "': " + error.message(),
                          import.span);
    }
    // P1c 15 (D42): every filesystem answer the program depends on goes to
    // Program::inputs_log, negative ones included, so the no-op fast path can replay it.
    void note(InputProbe::Kind kind, const fs::path& path, std::string result,
              const fs::path& other = {}) {
        program.inputs_log.push_back({kind, probe_path_bytes(path),
                                      other.empty() ? std::string() : probe_path_bytes(other),
                                      std::move(result)});
    }
    void note(InputProbe::Kind kind, const fs::path& path, bool result,
              const fs::path& other = {}) {
        note(kind, path, std::string(result ? "1" : "0"), other);
    }
    static std::optional<Unit::DiskStamp> disk_stamp(const fs::path& path) {
        std::error_code error;
        Unit::DiskStamp stamp;
        stamp.size = fs::file_size(path, error);
        if (!error) {
            stamp.time = fs::last_write_time(path, error);
        }
        return error ? std::nullopt : std::optional{stamp};
    }
    // SO.1 (D-B3): on a case-insensitive filesystem (Windows, macOS default) `std/time/Duration.cx`
    // exists when `std/time/duration.cx` does, so the symbol import `std::time::Duration` would
    // pick the leaf module file. A module file counts only when its name matches exactly.
    // PF1.d (P-010): every OS runs the check; Linux mounts can fold case too (WSL DrvFs `/mnt/c`,
    // ext4 casefold, FAT / exFAT, SMB). It runs only after a probe hit, so misses cost nothing.
    // A parent the process can traverse but not list (Linux `--x` dir) keeps the probe hit:
    // the case check needs the listing, and refusing a file the OS just opened by name would
    // break imports that worked before the check ran on every OS.
    // P2 b2: one listing per directory per load (a package directory of n modules was listed
    // n times); the tree is read once per build, like every other probe here.
    struct Listing {
        std::set<fs::path> names;
        bool failed = false;
    };
    std::map<fs::path, Listing> listings;
    bool exact_case(const fs::path& path) {
        auto [found, fresh] = listings.try_emplace(path.parent_path());
        Listing& listing = found->second;
        if (fresh) {
            std::error_code error;
            fs::directory_iterator it(path.parent_path(), error);
            for (const fs::directory_iterator end; !error && it != end; it.increment(error)) {
                listing.names.insert(it->path().filename());
            }
            listing.failed = static_cast<bool>(error);
        }
        return listing.failed || listing.names.contains(path.filename());
    }
    // Exists + exact case; an unusable path leaves `error` set (nothing logged then).
    bool probe_path(const fs::path& path, std::error_code& error) {
        bool found = overlay(path) || exists_of(path, error);
        if (error) {
            return false;
        }
        if (found && !overlay(path)) {
            found = exact_case(path);
        }
        note(InputProbe::Exists, path, found);
        return found;
    }
    bool probe(Unit& unit, const Import& import, const fs::path& path) {
        std::error_code error;
        const bool found = probe_path(path, error);
        if (error) {
            unusable(unit, import, error);
        }
        return found;
    }
    bool available(Unit& unit, const Import& import, const Request& requested) {
        return names.contains(requested.key) ||
               (!requested.path.empty() && probe(unit, import, requested.path));
    }
    // Loader::load's file part (shared with the Crux load walk's host, D-P3.60): `path` must
    // be a regular file whose canonical form (written back to `path`) lies within
    // `allowed_root`; it is read within the source size limit, validated, lexed, parsed and
    // target-selected into a new unit (`dependency`). Anything else is the failure it reports
    // (Unusable leaves `error` set). A diagnostic in the loaded file is a Stop; a read failure
    // other than the size or file kind throws runtime_error.
    enum class Opened { Ok, Missing, Unusable, Outside, TooLarge, NotRegular };
    Opened open_unit(fs::path& path, const fs::path& allowed_root, bool shipped_std,
                     const std::string& package_id, size_t& dependency, std::error_code& error) {
        const auto* open = overlay(path);
        bool regular = open != nullptr;
        if (!regular) {
            regular = probe_path(path, error);
            if (error) {
                return Opened::Unusable;
            }
            regular = regular && regular_of(path, error);
        }
        if (!error) {
            note(InputProbe::Regular, path, regular);
        }
        if (!regular) {
            return error ? Opened::Unusable : Opened::Missing;
        }
        const auto requested_path = path;
        // An open document need not exist on disk yet: it resolves lexically.
        path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                                : canonical_of(path, error);
        if (error) {
            return Opened::Unusable;
        }
        note(InputProbe::Canonical, requested_path, probe_path_bytes(path));
        if (!within_root(path, allowed_root)) {
            return Opened::Outside;
        }
        // Overlay text gets the same size bound as a disk read.
        if (const auto* resolved = overlay(path)) {
            open = resolved;
        }
        // P2 b3: a file the prefetch parsed is taken as is (the same read, validate, lex and
        // parse ran on a worker); anything else is read and parsed here.
        auto hit = open ? std::nullopt : take_prefetched(path);
        // Never hydrate a non-`shipped_std` import from `std.cxmod`.
        if (hit && hit->from_snapshot && !shipped_std) {
            hit.reset();
        }
        // Phase 8A: also check `std.cxmod` directly here (covers `-j 1` where prefetch is off).
        if (!hit && !open && shipped_std && std_snapshot) {
            auto snap_src = std::make_unique<Source>();
            Module snap_mod;
            std::vector<Span> snap_inactive;
            StdSnapshotUnitFixups snap_fixups;
            FileStatMeta snap_stat{};
            bool snap_stale = false;
            if (try_decode_snapshot_unit(path, *snap_src, snap_mod, snap_inactive, snap_fixups,
                                         snap_stat, snap_stale)) {
                hit.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat, false, true,
                                   std::move(snap_inactive), std::move(snap_fixups)});
            } else if (snap_stale && snapshot_hydration) {
                snapshot_hydration->any_stale_on_disk = true;
            }
        }
        ParsedModuleLookup cached;
        bool source_cached = false;
        StageScope read_scope("load_modules.read");
        const auto before = !open && sources ? disk_stamp(path) : std::nullopt;
        BoundedRead read{BoundedRead::Ok, {}};
        if (!hit) {
            if (open) {
                read = open->size() > source_size_limit() ? BoundedRead{BoundedRead::TooLarge, {}}
                                                          : BoundedRead{BoundedRead::Ok, *open};
            } else {
                source_cached = daemon_lookup_parsed_module(path, source_size_limit(), cached);
                if (source_cached || !cached.source_text.empty()) {
                    read = BoundedRead{BoundedRead::Ok, std::move(cached.source_text)};
                } else {
                    read = read_bounded(path, source_size_limit());
                }
            }
        }
        const auto after = before ? disk_stamp(path) : std::nullopt;
        read_scope.stop();
        if (read.status == BoundedRead::TooLarge) {
            return Opened::TooLarge;
        }
        if (read.status == BoundedRead::NotRegular) {
            return Opened::NotRegular;
        }
        if (read.status != BoundedRead::Ok) {
            throw std::runtime_error("cannot read " + path.string());
        }
        auto loaded = std::make_unique<Unit>();
        loaded->shipped_std = shipped_std;
        loaded->storage =
            hit ? std::move(hit->source)
                : std::make_unique<Source>(Source{path.string(), std::move(read.text), {}});
        if (!hit && source_cached) {
            loaded->storage->line_starts = std::move(cached.line_starts);
            loaded->storage->indexed_size = loaded->storage->text.size();
        }
        loaded->source = loaded->storage.get();
        loaded->read_stat = hit ? hit->read_stat : cached.stat;
        if (before && after && before->size == after->size && before->time == after->time &&
            after->size == loaded->source->text.size()) {
            loaded->disk_stamp = after;
        }
        dependency = program.units.size();
        program.units.push_back(std::move(loaded));
        auto& target = *program.units[dependency];
        progress::advance(&target.source->path);
        if (hit) {
            target.module = std::move(hit->module);
            if (hit->from_snapshot && shipped_std && snapshot_hydration) {
                target.inactive_spans = std::move(hit->inactive_spans);
                target.snapshot_hydrated = true;
                if (snapshot_hydration->unit_fixups.size() <= dependency) {
                    snapshot_hydration->unit_fixups.resize(dependency + 1);
                }
                snapshot_hydration->unit_fixups[dependency] = std::move(hit->fixups);
                return Opened::Ok;
            }
            adopt_failures(*target.source); // numbered on the worker; renumber in walk order
            if (hit->stopped) {
                throw Stop{};
            }
        } else {
            bool decoded = false;
            if (source_cached && cached.ast_hit && cached.ast_blob) {
                const std::vector<Span> wanted_skips =
                    body_skips ? body_skips->skips(*target.source) : std::vector<Span>{};
                if (cached.skip_spans.empty() || same_spans(cached.skip_spans, wanted_skips)) {
                    decoded = daemon_decode_parsed_module(
                        *cached.ast_blob, target.source->text.size(), target.module);
                }
            }
            if (!decoded) {
                if (!source_cached) {
                    target.source->validate();
                }
                std::vector<Span> used_skips;
                lex_and_parse(*target.source, target.module, &used_skips);
                if (!open && cached.stat && target.source->diagnostics.empty()) {
                    daemon_store_parsed_module(path, *cached.stat, *target.source, used_skips,
                                               target.module);
                }
            }
        }
        if (!target.source->diagnostics.empty()) {
            throw Stop{};
        }
        refuse_std_only(target);
        std::optional<BuildConfig> package_build;
        select_target(*target.source, target.module,
                      program.build.for_package(package_id, package_build), target.inactive_spans);
        return Opened::Ok;
    }
    size_t load(Unit& unit, const Import& import, const Request& requested) {
        if (names.contains(requested.key)) {
            return names.at(requested.key);
        }
        auto path = requested.path;
        if (requested.package_entry && path.empty()) {
            unit.source->fail(
                "E0901",
                "this dependency has no Crux entry module; prepare supported bindings explicitly",
                import.span);
        }
        std::error_code error;
        size_t dependency = 0;
        switch (open_unit(path, requested.allowed_root, requested.key.starts_with("std#"),
                          requested.package_id, dependency, error)) {
        case Opened::Ok:
            break;
        case Opened::Missing:
            unit.source->fail("E0110",
                              "cannot find module or symbol import '" +
                                  import_spelling(import.path) + "' under " +
                                  requested.module_root.string(),
                              import.span);
        case Opened::Unusable:
            unusable(unit, import, error);
        case Opened::Outside:
            unit.source->fail("E0114", "module resolves outside the declared module root",
                              import.span);
        case Opened::TooLarge:
            unit.source->fail("E0002",
                              "imported module '" + import_spelling(import.path) + "' exceeds " +
                                  source_size_limit_text(),
                              import.span);
        case Opened::NotRegular:
            unit.source->fail("E0110",
                              "module import '" + import_spelling(import.path) +
                                  "' does not resolve to a regular file",
                              import.span);
        }
        auto& target = *program.units[dependency];
        if (!requested.package_entry && target.module.name != requested.logical_name) {
            unit.source->fail("E0112",
                              "import '" + import_spelling(import.path) +
                                  "' resolved to a file declaring module '" +
                                  import_spelling(target.module.name) + "'",
                              import.span);
        }
        target.package_id = requested.package_id;
        if (source_plan && !target.shipped_std) {
            // D782: shipped std keeps its own names (all under `std.`; a user package `std`
            // declaring the same path stops at E0112), so the std paths the compiler names
            // match in package builds too.
            target.module.name = requested.package_id + '.' + target.module.name;
        }
        if (names.contains(target.module.name) && names.at(target.module.name) != dependency) {
            unit.source->fail("E0112", "two source files declare the same package/module identity",
                              import.span);
        }
        names[requested.key] = dependency;
        names[target.module.name] = dependency;
        if (source_plan) {
            const auto& package = source_plan->packages.at(requested.package_id);
            if (!package.entry.empty() && entry_file(package.entry) &&
                equivalent(path, package.entry)) {
                names[requested.package_id + "#entry"] = dependency;
            }
        }
        return dependency;
    }
    Unit::ImportedSymbol symbol(Unit& unit, const Import& import, size_t dependency,
                                const std::string& name) {
        const auto& target = program.units[dependency]->module;
        std::optional<Unit::ImportedSymbol> result;
        auto find = [&](const auto& declarations, Unit::ImportedSymbol::Kind kind) {
            for (const auto& declaration : declarations) {
                if (declaration.name == name) {
                    if (!declaration.public_symbol) {
                        unit.source->fail("E0111",
                                          "imported symbol '" + import_spelling(import.path) +
                                              "' is private; expose it with pub",
                                          import.span);
                    }
                    result = Unit::ImportedSymbol{kind,        dependency,
                                                  name,        declaration.span,
                                                  import.span, import.public_symbol};
                }
            }
        };
        find(target.structures, Unit::ImportedSymbol::Structure);
        find(target.enumerations, Unit::ImportedSymbol::Enumeration);
        find(target.functions, Unit::ImportedSymbol::Function);
        find(target.constants, Unit::ImportedSymbol::Constant);
        find(target.aliases, Unit::ImportedSymbol::Alias);
        find(target.interfaces, Unit::ImportedSymbol::Interface); // D733: `import std::ops::Add;`
        if (result && !unit.shipped_std && target.is_std_only(name)) {
            unit.source->fail("E0111",
                              "imported symbol '" + import_spelling(import.path) +
                                  "' is std-internal (pub(std)); use the public std API",
                              import.span);
        }
        if (result && target.is_pkg_only(name) && !same_package(unit, *program.units[dependency])) {
            unit.source->fail("E0111",
                              "imported symbol '" + import_spelling(import.path) +
                                  "' is package-internal (pub(pkg)) in another package",
                              import.span);
        } else if (result && import.public_symbol && target.is_pkg_only(name)) {
            // A re-export would hand the item to other packages.
            unit.source->fail("E0111",
                              "'" + import_spelling(import.path) +
                                  "' is pub(pkg); a pub import cannot re-export it",
                              import.span);
        }
        if (!result) {
            // HX1.4 (H4.3): `import m::TICKS;` binds a `static` (not an `extern C` global).
            for (const auto& global : target.globals) {
                if (!global.is_static || global.name != name) {
                    continue;
                }
                if (!global.public_symbol) {
                    unit.source->fail("E0111",
                                      "imported symbol '" + import_spelling(import.path) +
                                          "' is private; expose it with pub",
                                      import.span);
                }
                result = Unit::ImportedSymbol{
                    Unit::ImportedSymbol::Static, dependency, name, global.span, import.span,
                    import.public_symbol};
            }
        }
        if (!result) {
            // R5.3d: a `pub import` of the dependency re-exports the defining declaration itself
            // (same unit + name, never a copy); follow() visited the dependency first.
            const auto& bound = program.units[dependency]->imported_symbols;
            if (auto found = bound.find(name); found != bound.end()) {
                if (!found->second.reexported) {
                    unit.source->fail("E0110",
                                      "module '" + target.name + "' imports '" + name +
                                          "' without re-exporting it; only 'pub import' "
                                          "re-exports",
                                      import.span);
                }
                result = found->second;
                result->import_span = import.span;
                result->reexported = import.public_symbol;
            }
        }
        if (!result && is_atomic_module(target.name) && is_atomic_fence(name)) {
            // H4.2b (D867): `import std::atomic::fence;` binds the compiler-provided fence (no
            // declaration in std/atomic.cx; the checker's atomic_fence takes the bare call).
            // Unify with the `@runtime::builtin` bodiless declarations (D-C296) once they land.
            result = Unit::ImportedSymbol{Unit::ImportedSymbol::Function,
                                          dependency,
                                          name,
                                          import.span,
                                          import.span,
                                          import.public_symbol};
        }
        if (!result) {
            unit.source->fail("E0110",
                              "module '" + target.name + "' declares no symbol '" + name +
                                  "'; imports do not re-export other imports",
                              import.span);
        }
        return *result;
    }
    // One module being visited: the names it introduced so far and its next import. The map is
    // boxed so moving a frame (stack growth) cannot throw.
    using Introduced = std::map<std::string, std::pair<Span, std::string>>;
    struct Frame {
        size_t index;
        std::unique_ptr<Introduced> introduced;
        size_t next = 0;
    };
    Frame enter(size_t index) {
        auto& unit = *program.units[index];
        active.insert(index);
        Frame frame{index, std::make_unique<Introduced>(), 0};
        auto declarations = [&](const auto& members) {
            for (const auto& declaration : members) {
                frame.introduced->emplace(
                    declaration.name,
                    std::pair{declaration.span, "declaration '" + declaration.name + "'"});
            }
        };
        declarations(unit.module.functions);
        declarations(unit.module.enumerations);
        declarations(unit.module.structures);
        declarations(unit.module.constants);
        declarations(unit.module.aliases);
        return frame;
    }
    // Depth-first over the import graph with an explicit stack, not native recursion: an import
    // chain may be as long as the program, so its length is not limited.
    // One import of `unit`: resolve, load and record it, then queue the dependency's visit.
    // Returns true when the import must be retried once the dependency's visit completes (a
    // symbol the dependency only re-exports through `pub import`, R5.3d).
    bool follow(Unit& unit, const Import& import, Introduced& introduced,
                std::vector<Frame>& stack) {
        if (auto previous = introduced.find(import.alias); previous != introduced.end()) {
            Diagnostic diagnostic{"E0101",
                                  "import '" + import_spelling(import.path) +
                                      "' introduces conflicting name '" + import.alias +
                                      "'; use 'as Alias' or a qualified name",
                                  import.span, unit.source->locate(import.span)};
            diagnostic.related.push_back({unit.source->locate(previous->second.first),
                                          "conflicts with " + previous->second.second});
            unit.source->fail(std::move(diagnostic));
        }
        introduced.emplace(import.alias,
                           std::pair{import.span, "import '" + import_spelling(import.path) + "'"});
        if (import.path == Type::string_view_path) {
            // D780: `std::string::StringView` names the lang item in the leaf (auto-loaded by
            // the name), without loading std::string itself.
            unit.builtin_types[import.alias] = Type::string_view_name;
            return false;
        }
        if (import.path == Type::cstr_path || import.path == Type::wstr_path) {
            // SA.5 (D785): `std::ffi::CStr` / `WStr` name the lang items in the leaf
            // std::ffi::cstr (auto-loaded by the name), without loading std::ffi itself.
            unit.builtin_types[import.alias] =
                import.path == Type::cstr_path ? Type::cstr_name : Type::wstr_name;
            return false;
        }
        auto selected = request(unit, import, import.path);
        std::string member;
        if (!selected.package_entry && !available(unit, import, selected)) {
            const auto dot = import.path.find_last_of('.');
            if (dot != std::string::npos) {
                auto parent = request(unit, import, import.path.substr(0, dot));
                if (available(unit, import, parent) || parent.package_entry) {
                    member = import.path.substr(dot + 1);
                    selected = std::move(parent);
                }
            }
        }
        const size_t dependency = load(unit, import, selected);
        if (active.contains(dependency)) {
            unit.source->fail("E0901",
                              "cyclic module imports are not implemented: '" +
                                  import_spelling(import.path) + "'",
                              import.span);
        }
        if (member.empty() && import.public_symbol) {
            unit.source->fail("E0901",
                              "re-exporting module '" + import_spelling(import.path) +
                                  "' is not implemented; re-export its items with "
                                  "'pub import path::Item;'",
                              import.span);
        }
        if (!member.empty() && !complete.contains(dependency)) {
            const auto& imports = program.units[dependency]->module.imports;
            if (std::any_of(imports.begin(), imports.end(),
                            [&](const Import& candidate) { return candidate.alias == member; })) {
                // The dependency binds `member` by an import: resolve its imports first.
                introduced.erase(import.alias);
                stack.push_back(enter(dependency));
                return true;
            }
        }
        if (member.empty()) {
            unit.imports[import.alias] = dependency;
            if (auto existing = unit.import_paths.find(import.path);
                existing != unit.import_paths.end() && existing->second != dependency) {
                unit.source->fail("E0112", "one imported module path selects two identities",
                                  import.span);
            }
            unit.import_paths[import.path] = dependency;
        } else {
            auto imported = symbol(unit, import, dependency, member);
            unit.imported_symbols.emplace(import.alias, imported);
            unit.symbol_paths.emplace(import.path, std::move(imported));
        }
        if (!complete.contains(dependency)) {
            stack.push_back(enter(dependency));
        }
        return false;
    }
    // A failed import leaves only its diagnostic (D201): the unit it loaded and the names
    // resolving to it go, so later imports of that module load it afresh.
    // An import that failed on a conflicting name never set it: the earlier import keeps it
    // (D223 first stays).
    void forget(Unit& unit, const Import& import, size_t loaded, bool alias_taken) {
        if (!alias_taken) {
            unit.imports.erase(import.alias);
        }
        std::erase_if(names, [&](const auto& entry) { return entry.second >= loaded; });
        program.units.erase(program.units.begin() + static_cast<ptrdiff_t>(loaded),
                            program.units.end());
        if (snapshot_hydration && snapshot_hydration->unit_fixups.size() > program.units.size()) {
            snapshot_hydration->unit_fixups.resize(program.units.size());
        }
    }
    void visit(size_t root_index) {
        if (complete.contains(root_index)) {
            return;
        }
        std::vector<Frame> stack;
        stack.push_back(enter(root_index));
        while (!stack.empty()) {
            poll_cancellation(); // each module step (D212)
            auto& frame = stack.back();
            auto& unit = *program.units[frame.index];
            if (frame.next == unit.module.imports.size()) {
                resolve_embeds(unit);
                active.erase(frame.index);
                complete.insert(frame.index);
                program.order.push_back(frame.index);
                stack.pop_back();
                continue;
            }
            const auto& import = unit.module.imports[frame.next++];
            // One recovery per import (D201); `frame` may move when follow() queues a visit.
            const size_t loaded = program.units.size();
            const bool alias_taken = unit.imports.contains(import.alias);
            const size_t frame_index = stack.size() - 1;
            bool followed = false, deferred = false;
            try {
                followed = recover(*unit.source, [&] {
                    deferred = follow(unit, import, *frame.introduced, stack);
                });
            } catch (const Stop&) {
                if (!partial) {
                    throw;
                }
            }
            if (!followed) {
                forget(unit, import, loaded, alias_taken);
            } else if (deferred) {
                --stack[frame_index].next; // retried after the dependency's visit
            }
        }
    }

  public:
    void skip_bodies(const BodySkips* skips) {
        body_skips = skips;
    }
    void use_std_snapshot(const StdSnapshot* snap) {
        std_snapshot = snap;
        if (snap) {
            snapshot_now_ns = std_snapshot_now_ns();
            snapshot_hydration = std::make_shared<StdSnapshotHydration>();
        }
    }
    Loader(Source& entry, Module module, const fs::path& root, const SourcePlan* plan,
           const BuildConfig& build, const SourceProvider* provider = nullptr)
        : entry(entry), root(fs::canonical(root)), source_plan(plan), sources(provider) {
        program.build = build;
        program.target = build.target;
        note(InputProbe::Canonical, root, probe_path_bytes(this->root));
        auto unit = std::make_unique<Unit>();
        unit->source = &entry;
        unit->module = std::move(module);
        std::optional<BuildConfig> package_build;
        select_target(entry, unit->module,
                      program.build.for_package(plan ? plan->entry_package : std::string_view{},
                                                package_build),
                      unit->inactive_spans);
        unit->shipped_std = shipped_std_entry(unit->module.name);
        refuse_std_only(*unit);
        if (source_plan) {
            const auto& package = source_plan->packages.at(source_plan->entry_package);
            if (package.entry.empty() || !entry_file(package.entry) ||
                !equivalent(package.entry, fs::path(entry.path))) {
                entry.fail("E0005",
                           "source input does not match the explicitly resolved entry package",
                           {0, 0});
            }
            unit->package_id = source_plan->entry_package;
            unit->module.name = unit->package_id + '.' + unit->module.name;
            names[unit->package_id + "#entry"] = 0;
        }
        names[unit->module.name] = 0;
        program.units.push_back(std::move(unit));
    }
    // The path panics print for `unit`: relative to its module root with `/` separators, so a
    // binary does not embed the build machine's directories. Units of another package are
    // `<package label>/<path>` (name, name@version or identity). A source outside its root (a
    // package entry file) keeps its name.
    fs::path weakly_canonical(const fs::path& path, std::error_code& error) {
        fs::path result;
        if (const auto found = weak_memo.find(path); found != weak_memo.end()) {
            result = found->second.value;
            error = found->second.error;
        } else {
            result = fs::weakly_canonical(path, error);
            weak_memo.emplace(path, Answer<fs::path>{result, error}); // package roots repeat
        }
        note(InputProbe::WeaklyCanonical, path,
             error ? std::string("!") : probe_path_bytes(result));
        return result;
    }
    std::string runtime_path(const Unit& unit) {
        fs::path base = root;
        std::string prefix;
        if (source_plan) {
            base = source_plan->packages.at(unit.package_id).source_root;
            if (unit.package_id != source_plan->entry_package) {
                prefix = source_plan->packages.at(unit.package_id).label + '/';
            }
        }
        std::error_code error;
        const auto path = weakly_canonical(fs::path(unit.source->path), error);
        fs::path relative;
        if (!error) {
            relative = path.lexically_relative(weakly_canonical(base, error));
        }
        if (error || relative.empty() || *relative.begin() == "..") {
            relative = fs::path(unit.source->path).filename();
        }
        return prefix + relative.generic_string();
    }
    // Every unit's diagnostics, once, in report order (D202). Loaded units start empty.
    void merge(size_t entry_start) {
        std::vector<std::pair<const Source*, size_t>> loaded;
        loaded.reserve(program.units.size());
        for (const auto& unit : program.units) {
            loaded.emplace_back(unit->source, 0);
        }
        merge_diagnostics(entry, entry_start, loaded);
    }
    // D779 hint: an open file of an unloaded sealed-method module answers before the disk
    // file (no load). Captured on every exit, a partial load (Stop) included.
    void capture_std_overlays() {
        if (std_root().empty()) {
            return;
        }
        for (const auto module : sealed_method_modules) {
            if (std::ranges::any_of(
                    program.units, [&](const auto& unit) { return unit->module.name == module; })) {
                continue;
            }
            std::string relative(module);
            std::replace(relative.begin(), relative.end(), '.', '/');
            if (const auto* text = overlay(std_root() / (relative + ".cx"))) {
                program.std_overlays.emplace(module, *text);
            }
        }
    }
    // P3.3b (D-P3.60): the Crux load walk's host. Its roots (LoadFacts::roots) and the plan's
    // package ids in map order; every index the walk sends is checked against them.
    std::vector<fs::path> walk_roots;
    std::vector<std::string> walk_packages;
    fs::path walk_path(uint32_t base, std::string_view rel) const {
        return rel.empty() ? walk_roots[base] : walk_roots[base] / std::string(rel);
    }
    uint32_t probe(uint32_t base, std::string_view rel, bool& too_long,
                   std::string& text) override {
        if (base >= walk_roots.size()) {
            return no_index;
        }
        std::error_code error;
        const bool found = probe_path(walk_path(base, rel), error);
        if (error) {
            too_long = error == std::errc::filename_too_long;
            text = error.message();
            return 2;
        }
        return found ? 1 : 0;
    }
    bool within(uint32_t base, std::string_view rel, uint32_t other) override {
        return base < walk_roots.size() && other < walk_roots.size() &&
               within_root(walk_path(base, rel), walk_roots[other]);
    }
    uint32_t load(uint32_t base, std::string_view rel, uint32_t allowed, uint32_t package,
                  bool shipped_std, bool package_entry, const Unit*& unit, std::string& name,
                  bool& entry_of, bool& too_long, std::string& text) override {
        if (base >= walk_roots.size() || allowed >= walk_roots.size() ||
            (package == no_index) != (source_plan == nullptr) ||
            (package != no_index && package >= walk_packages.size())) {
            return no_index;
        }
        auto path = walk_path(base, rel);
        const std::string package_id = package == no_index ? std::string() : walk_packages[package];
        std::error_code error;
        size_t dependency = 0;
        Opened opened = Opened::Ok;
        try {
            opened =
                open_unit(path, walk_roots[allowed], shipped_std, package_id, dependency, error);
        } catch (const Stop&) {
            return 6;
        }
        switch (opened) {
        case Opened::Ok:
            break;
        case Opened::Missing:
            return 1;
        case Opened::Unusable:
            too_long = error == std::errc::filename_too_long;
            text = error.message();
            return 2;
        case Opened::Outside:
            return 3;
        case Opened::TooLarge:
            text = source_size_limit_text();
            return 4;
        case Opened::NotRegular:
            return 5;
        }
        auto& target = *program.units[dependency];
        name = target.module.name;
        target.package_id = package_id;
        if (source_plan && !target.shipped_std) {
            target.module.name = package_id + '.' + target.module.name;
        }
        static_cast<void>(package_entry);
        entry_of = false;
        if (source_plan) {
            const auto& owner = source_plan->packages.at(package_id);
            entry_of =
                !owner.entry.empty() && entry_file(owner.entry) && equivalent(path, owner.entry);
        }
        unit = &target;
        return 0;
    }
    uint32_t report(uint32_t unit, std::string code, std::string message, Span span,
                    const std::vector<std::pair<Span, std::string>>& related) override {
        if (unit >= program.units.size()) {
            return 2;
        }
        auto& source = *program.units[unit]->source;
        const auto fits = [&](Span s) { return s.start <= s.end && s.end <= source.text.size(); };
        if (!fits(span) ||
            !std::ranges::all_of(related, [&](const auto& r) { return fits(r.first); })) {
            return 2;
        }
        const bool limit_code = code == "E0002";
        Diagnostic diagnostic{std::move(code), std::move(message), span, source.locate(span)};
        for (const auto& [at, text] : related) {
            diagnostic.related.push_back({source.locate(at), text});
        }
        // recover(): a reported import failure moves on unless it is E0002 or the file
        // reaches error_limit() (which first appends the E0002 note).
        try {
            source.fail(std::move(diagnostic));
        } catch (const Stop&) {
            if (limit_code) {
                return 1;
            }
        }
        const size_t limit = error_limit();
        if (limit == 0 || source.diagnostics.size() < limit) {
            return 0;
        }
        try {
            source.fail("E0002", error_limit_note(limit), source.diagnostics.back().span);
        } catch (const Stop&) {
            return 1;
        }
    }
    bool forget(uint32_t kept) override {
        if (kept == 0 || kept > program.units.size()) {
            return false;
        }
        program.units.erase(program.units.begin() + static_cast<ptrdiff_t>(kept),
                            program.units.end());
        if (snapshot_hydration && snapshot_hydration->unit_fixups.size() > program.units.size()) {
            snapshot_hydration->unit_fixups.resize(program.units.size());
        }
        return true;
    }
    bool frame_complete(uint32_t unit) override {
        if (unit >= program.units.size()) {
            return true;
        }
        try {
            resolve_embeds(*program.units[unit]);
        } catch (const Stop&) {
            return true;
        }
        return false;
    }

  public:
    // Runs the Crux load walk from the entry unit with this loader as its host, then merges
    // every unit's diagnostics into the entry (as run() does). The walk's status + dump body.
    uint32_t run_walk(LoadWalkHook hook, std::string& dump) {
        const size_t entry_start = entry.diagnostics.size();
        LoadFacts facts;
        facts.entry = program.units[0].get();
        facts.plan = source_plan;
        const auto add = [&](const fs::path& path) {
            walk_roots.push_back(path);
            facts.roots.push_back(path.string());
            return static_cast<uint32_t>(walk_roots.size() - 1);
        };
        facts.module_root = add(root);
        if (!std_root().empty()) {
            facts.std_root = add(std_root());
        }
        if (source_plan) {
            for (const auto& [id, package] : source_plan->packages) {
                walk_packages.push_back(id);
                const uint32_t source_root = add(package.source_root);
                const uint32_t package_root = add(package.root);
                const uint32_t entry_root = package.entry.empty() ? no_index : add(package.entry);
                facts.package_roots.push_back({source_root, package_root, entry_root});
            }
        }
        const uint32_t status = hook(facts, *this, dump);
        merge(entry_start);
        return status;
    }

    // P3.7 (D-P3.64): populates Unit import maps + Program::order from the Crux load walk's
    // `crux-resolve-1` dump so `run_crux` replaces the serial C++ walk while reusing `prefetch()`.
    bool apply_resolution_dump(std::string_view text) {
        auto next_line = [&]() -> std::optional<std::string_view> {
            if (text.empty()) {
                return std::nullopt;
            }
            const auto nl = text.find('\n');
            if (nl == std::string_view::npos) {
                const auto line = text;
                text = {};
                return line;
            }
            const auto line = text.substr(0, nl);
            text.remove_prefix(nl + 1);
            return line;
        };
        auto next_word = [](std::string_view& line) -> std::optional<std::string_view> {
            if (line.empty()) {
                return std::nullopt;
            }
            const auto sp = line.find(' ');
            if (sp == std::string_view::npos) {
                const auto w = line;
                line = {};
                return w;
            }
            const auto w = line.substr(0, sp);
            line.remove_prefix(sp + 1);
            return w;
        };
        auto parse_u64 = [](std::string_view tok, uint64_t& out) -> bool {
            if (tok.empty() || tok.size() > 20) {
                return false;
            }
            const auto [end, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), out);
            return ec == std::errc{} && end == tok.data() + tok.size();
        };
        auto parse_span = [&](std::string_view tok, Span& out) -> bool {
            const auto dots = tok.find("..");
            if (dots == std::string_view::npos) {
                return false;
            }
            uint64_t s = 0, e = 0;
            if (!parse_u64(tok.substr(0, dots), s) || !parse_u64(tok.substr(dots + 2), e) ||
                s > e) {
                return false;
            }
            out.start = static_cast<size_t>(s);
            out.end = static_cast<size_t>(e);
            return true;
        };
        auto unquote = [](std::string_view& line, std::string& out) -> bool {
            out.clear();
            if (line.empty() || line[0] != '"') {
                return false;
            }
            line.remove_prefix(1);
            while (!line.empty()) {
                const char c = line[0];
                line.remove_prefix(1);
                if (c == '"') {
                    if (!line.empty() && line[0] == ' ') {
                        line.remove_prefix(1);
                    }
                    return true;
                }
                if (c == '\\') {
                    if (line.size() < 3 || line[0] != 'x') {
                        return false;
                    }
                    auto hex = [](char ch) -> int {
                        if (ch >= '0' && ch <= '9') {
                            return ch - '0';
                        }
                        if (ch >= 'a' && ch <= 'f') {
                            return ch - 'a' + 10;
                        }
                        return -1;
                    };
                    const int hi = hex(line[1]), lo = hex(line[2]);
                    if (hi < 0 || lo < 0) {
                        return false;
                    }
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    line.remove_prefix(3);
                } else {
                    out.push_back(c);
                }
            }
            return false;
        };
        const auto hdr = next_line();
        if (!hdr || *hdr != "crux-resolve-1") {
            return false;
        }
        const auto uline = next_line();
        uint64_t unit_count = 0;
        if (!uline || !uline->starts_with("units ") || !parse_u64(uline->substr(6), unit_count) ||
            unit_count != program.units.size()) {
            return false;
        }
        Unit* cur = nullptr;
        bool saw_order = false, saw_loaded = false;
        while (auto line_opt = next_line()) {
            std::string_view line = *line_opt;
            if (line.empty()) {
                continue;
            }
            if (line.starts_with("unit ")) {
                line.remove_prefix(5);
                const auto idx_tok = next_word(line);
                uint64_t idx = 0;
                if (!idx_tok || !parse_u64(*idx_tok, idx) || idx >= program.units.size()) {
                    return false;
                }
                cur = program.units[static_cast<size_t>(idx)].get();
            } else if (line.starts_with("  import ") && cur) {
                line.remove_prefix(9);
                std::string alias;
                if (!unquote(line, alias)) {
                    return false;
                }
                uint64_t dep = 0;
                if (!parse_u64(line, dep) || dep >= program.units.size()) {
                    return false;
                }
                cur->imports[alias] = static_cast<size_t>(dep);
            } else if (line.starts_with("  path ") && cur) {
                line.remove_prefix(7);
                std::string path;
                if (!unquote(line, path)) {
                    return false;
                }
                uint64_t dep = 0;
                if (!parse_u64(line, dep) || dep >= program.units.size()) {
                    return false;
                }
                cur->import_paths[path] = static_cast<size_t>(dep);
            } else if ((line.starts_with("  symbol ") || line.starts_with("  symbol_path ")) &&
                       cur) {
                const bool is_path = line.starts_with("  symbol_path ");
                line.remove_prefix(is_path ? 14 : 9);
                std::string key, sym_name;
                if (!unquote(line, key)) {
                    return false;
                }
                const auto kind_tok = next_word(line);
                const auto def_tok = next_word(line);
                uint64_t kind = 0, def_unit = 0;
                if (!kind_tok || !def_tok || !parse_u64(*kind_tok, kind) || kind > 6 ||
                    !parse_u64(*def_tok, def_unit) || def_unit >= program.units.size() ||
                    !unquote(line, sym_name)) {
                    return false;
                }
                const auto dspan_tok = next_word(line);
                const auto ispan_tok = next_word(line);
                const auto reexp_tok = next_word(line);
                Span dspan{}, ispan{};
                uint64_t reexp = 0;
                if (!dspan_tok || !ispan_tok || !reexp_tok || !parse_span(*dspan_tok, dspan) ||
                    !parse_span(*ispan_tok, ispan) || !parse_u64(*reexp_tok, reexp) || reexp > 1) {
                    return false;
                }
                Unit::ImportedSymbol sym{static_cast<Unit::ImportedSymbol::Kind>(kind),
                                         static_cast<size_t>(def_unit),
                                         std::move(sym_name),
                                         dspan,
                                         ispan,
                                         reexp == 1};
                if (is_path) {
                    cur->symbol_paths.emplace(std::move(key), std::move(sym));
                } else {
                    cur->imported_symbols.emplace(std::move(key), std::move(sym));
                }
            } else if (line.starts_with("  builtin ") && cur) {
                line.remove_prefix(10);
                std::string alias, internal;
                if (!unquote(line, alias) || !unquote(line, internal)) {
                    return false;
                }
                cur->builtin_types[alias] = std::move(internal);
            } else if (line.starts_with("order")) {
                program.order.clear();
                line.remove_prefix(5);
                if (!line.empty() && line[0] == ' ') {
                    line.remove_prefix(1);
                }
                while (auto tok = next_word(line)) {
                    uint64_t idx = 0;
                    if (!parse_u64(*tok, idx) || idx >= program.units.size()) {
                        return false;
                    }
                    program.order.push_back(static_cast<size_t>(idx));
                }
                saw_order = true;
            } else if (line.starts_with("loaded")) {
                saw_loaded = true;
                break;
            }
        }
        return saw_order && saw_loaded;
    }

    // P3.7 (D-P3.64): runs `prefetch()` once on the parallel pool, then executes the Crux load
    // walk (`cxf_load`) reusing the prefetched parsed units and filesystem memos.
    Program run_crux(LoadWalkHook hook) {
        const size_t entry_start = entry.diagnostics.size();
        const progress::Scope stage(progress::Stage::load, 0);
        progress::reset_counts(0, program.units.size());
        bool merged = false;
        try {
            prefetch();
            std::string dump;
            const uint32_t status = run_walk(hook, dump);
            if (status == walk_not_run) {
                // No frontend session on this thread: fall back to the C++ walk, reusing prefetch.
                visit(0);
                for (auto& unit : program.units) {
                    unit->runtime_path = runtime_path(*unit);
                }
                capture_std_overlays();
                merge(entry_start);
                merged = true;
                if (entry.diagnostics.size() > entry_start) {
                    throw Stop{};
                }
                if (snapshot_hydration) {
                    snapshot_hydration->unit_fixups.resize(program.units.size());
                    program.snapshot_hydration = std::move(snapshot_hydration);
                }
                return std::move(program);
            }
            merged = true; // run_walk already merged unit diagnostics into entry
            if (status == 1) {
                entry.fail("E9000",
                           "internal compiler error: the Crux load walk refused the program; "
                           "please report",
                           {0, 0});
            }
            if (status == 2 || entry.diagnostics.size() > entry_start) {
                capture_std_overlays();
                throw Stop{};
            }
            if (!apply_resolution_dump(dump)) {
                entry.fail("E9000",
                           "internal compiler error: the Crux load walk produced an invalid "
                           "resolution dump; please report",
                           {0, 0});
            }
            for (auto& unit : program.units) {
                unit->runtime_path = runtime_path(*unit);
            }
            capture_std_overlays();
            load_walk_dump.emplace(entry.path, std::move(dump));
            if (snapshot_hydration) {
                snapshot_hydration->unit_fixups.resize(program.units.size());
                program.snapshot_hydration = std::move(snapshot_hydration);
            }
            return std::move(program);
        } catch (const Stop&) {
            capture_std_overlays();
            if (!merged) {
                merge(entry_start);
            }
            throw;
        }
    }

    // `partial`: return what loaded even after errors (load_program_partial).
    Program run(bool keep_partial = false) {
        partial = keep_partial;
        const size_t entry_start = entry.diagnostics.size();
        // Total unknown until the walk ends; the entry unit is loaded already.
        const progress::Scope stage(progress::Stage::load, 0);
        progress::reset_counts(0, program.units.size());
        try {
            prefetch();
            visit(0);
            for (auto& unit : program.units) {
                unit->runtime_path = runtime_path(*unit);
            }
            capture_std_overlays();
        } catch (const Stop&) {
            capture_std_overlays();
            merge(entry_start);
            if (partial) {
                return std::move(program);
            }
            throw;
        }
        merge(entry_start);
        if (!partial && entry.diagnostics.size() > entry_start) {
            throw Stop{};
        }
        if (snapshot_hydration) {
            snapshot_hydration->unit_fixups.resize(program.units.size());
            program.snapshot_hydration = std::move(snapshot_hydration);
        }
        return std::move(program);
    }
};
Program run_loader(Source& entry, Module module, const fs::path& root,
                   const SourcePlan* source_plan, const BuildConfig& build, const BodySkips* skips,
                   const StdSnapshot* std_snapshot = nullptr) {
    Loader loader(entry, std::move(module), root, source_plan, build);
    loader.skip_bodies(skips);
    loader.use_std_snapshot(std_snapshot);
    if (!load_walk_hook) {
        return loader.run();
    }
    return loader.run_crux(load_walk_hook);
}
} // namespace
void set_load_walk_hook(LoadWalkHook hook) {
    load_walk_hook = hook;
}
std::optional<std::string> take_load_walk_dump(const std::string& entry_path) {
    if (!load_walk_dump || load_walk_dump->first != entry_path) {
        return std::nullopt;
    }
    auto dump = std::move(load_walk_dump->second);
    load_walk_dump.reset();
    return dump;
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target) {
    return run_loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, nullptr);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build) {
    return run_loader(entry, std::move(module), root, source_plan, build, nullptr);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const BodySkips* skips, const StdSnapshot* std_snapshot) {
    return run_loader(entry, std::move(module), root, source_plan, build, skips, std_snapshot);
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target,
                     const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, &sources)
        .run();
}
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, build, &sources).run();
}
Program load_program_partial(Source& entry, Module module, const fs::path& root,
                             const SourcePlan* source_plan, const TargetDescription& target,
                             const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, BuildConfig{&target}, &sources)
        .run(true);
}
Program load_program_partial(Source& entry, Module module, const fs::path& root,
                             const SourcePlan* source_plan, const BuildConfig& build,
                             const SourceProvider& sources) {
    return Loader(entry, std::move(module), root, source_plan, build, &sources).run(true);
}

std::string shipped_std_text(std::string_view relative) {
    const auto read = read_bounded(fs::path(CRUX_STDLIB_DIR) / fs::path(relative), 1U << 20U);
    return read.status == BoundedRead::Ok ? read.text : std::string{};
}

std::vector<std::string_view> module_system_links(std::string_view module, bool shipped_std,
                                                  std::string_view os) {
    struct Row {
        std::string_view module, os, library;
    };
    // Bare names, resolved by the linker's own SDK search (link_library_argument). No bcrypt
    // row (VG5): the OS random source is the runtime's lazy builtins.a member os_random.o,
    // whose own directive names bcrypt, so only programs that reach it link the library.
    static constexpr std::array<Row, 17> table{{
        {"std.context.wake", "windows", "ws2_32"},
        {"std.task.poll", "windows", "ntdll"},
        {"std.task.poll", "windows", "ws2_32"},
        {"std.os.windows.ole", "windows", "ole32"},
        {"std.os.windows.bstr", "windows", "oleaut32"},
        {"std.os.windows.service", "windows", "advapi32"},
        {"std.os.windows.eventlog", "windows", "advapi32"},
        {"std.net.udp", "windows", "ws2_32"},
        {"std.net.tcp", "windows", "ws2_32"},
        {"std.net.wait", "windows", "ws2_32"},
        {"std.net.tls", "windows", "crypt32"},
        {"std.crypto.x509.system_roots", "windows", "crypt32"},
        {"std.sys.vendor.awslc", "windows", "advapi32"},
        {"std.sys.vendor.awslc", "linux", "pthread"},
        {"std.sys.vendor.argon2", "linux", "pthread"},
        {"std.sys.vendor.ngtcp2", "windows", "ws2_32"},
        {"std.sys.vendor.sqlite", "linux", "pthread"},
    }};
    std::vector<std::string_view> libs;
    if (shipped_std) {
        for (const Row& row : table) {
            if (row.module == module && row.os == os) {
                libs.push_back(row.library);
            }
        }
    }
    return libs;
}

std::vector<std::string> module_vendor_links(std::string_view module, bool shipped_std) {
    // `links = [...]` of shipped std modules (vendored-c.md step 6, D-C35): module -> vendored
    // libraries (names under lib/crux/vendor).
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 11> std_links{{
        {"std.compress.gzip", "zlib-ng"},
        {"std.compress.lz4", "lz4"},
        {"std.compress.zstd", "zstd"},
        {"std.sys.vendor.awslc", "aws-lc"},
        {"std.sys.vendor.blake3", "blake3"},
        {"std.sys.vendor.argon2", "argon2"},
        {"std.sys.vendor.ngtcp2", "ngtcp2"},
        {"std.sys.vendor.sqlite", "sqlite"},
        {"std.sys.vendor.llhttp", "llhttp"},
        {"std.sys.vendor.nghttp2", "nghttp2"},
        {"std.sys.vendor.zlib", "zlib-ng"},
    }};
    std::vector<std::string> libs;
    if (shipped_std) {
        for (const auto& [name, lib] : std_links) {
            if (name == module) {
                libs.emplace_back(lib);
            }
        }
    }
    // Test-only fixture metadata: "<module>=<lib>[,<lib>...][;...]".
    const auto fixture = environment_value("CRUX_INTERNAL_VENDOR_LINKS");
    std::string_view rest = fixture ? std::string_view(*fixture) : std::string_view{};
    while (!rest.empty()) {
        const auto end = rest.find(';');
        const auto entry = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        const auto equals = entry.find('=');
        if (equals == std::string_view::npos || entry.substr(0, equals) != module) {
            continue;
        }
        auto names = entry.substr(equals + 1);
        while (!names.empty()) {
            const auto comma = names.find(',');
            if (const auto name = names.substr(0, comma); !name.empty()) {
                libs.emplace_back(name);
            }
            names = comma == std::string_view::npos ? std::string_view{} : names.substr(comma + 1);
        }
    }
    return libs;
}
} // namespace crux
