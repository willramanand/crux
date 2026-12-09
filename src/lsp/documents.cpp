// Documents and analysis: the store, overlays, project context and
// the document-sync notifications.
#include "doc/check.hpp"
#include "server.hpp"

namespace crux::lsp {
namespace {
bool inside(const fs::path& child, const fs::path& parent) {
    auto at = child.begin();
    for (const auto& part : parent) {
        if (at == child.end() || *at++ != part) {
            return false;
        }
    }
    return true;
}
// What a cached resolution read, as last seen on disk (D239): existence, size and write time.
struct Stamp {
    fs::path path;
    bool exists = false;
    uintmax_t size = 0;
    fs::file_time_type time{};
    bool existence_only = false;
    bool operator==(const Stamp&) const = default;
};
// `existence_only`: resolution checks whether the file is there, never what it holds (the
// package entry, the default entry candidates), so editing it keeps the cache.
Stamp stamp(const fs::path& path, bool existence_only = false) {
    Stamp result;
    result.path = path;
    result.existence_only = existence_only;
    std::error_code error;
    if (existence_only) {
        // Any entry counts, as in cp::resolve (a dangling link included); an unreadable status
        // reads as present so the answer stays stable.
        result.exists = fs::symlink_status(path, error).type() != fs::file_type::not_found;
        return result;
    }
    result.exists = fs::is_regular_file(path, error);
    if (result.exists) {
        result.size = fs::file_size(path, error);
        result.time = fs::last_write_time(path, error);
    }
    return result;
}
// The manifest root's manifest and lock, then every package manifest the graph read.
std::vector<Stamp> root_stamps(const fs::path& root) {
    return {stamp(root / "clynx.toml"), stamp(root / "clynx.lock"), stamp(root / "crux.toml"),
            stamp(root / "crux.lock")};
}
struct CachedGraph {
    cp::Graph graph;
    std::vector<Stamp> stamps;
};
struct ContextCache {
    std::mutex lock;
    std::map<fs::path, std::shared_ptr<const CachedGraph>> graphs; // by canonical manifest root
    std::atomic<int64_t> resolutions{0};
};
ContextCache& context_cache() {
    static ContextCache cache;
    return cache;
}
bool fresh(const CachedGraph& cached) {
    return std::all_of(cached.stamps.begin(), cached.stamps.end(), [](const Stamp& seen) {
        return stamp(seen.path, seen.existence_only) == seen;
    });
}
// The package graph of `root`, resolved once and reused while fresh. Failures are not cached:
// the next analysis resolves again, as before the cache.
std::shared_ptr<const CachedGraph> resolved_graph(const fs::path& root) {
    auto& cache = context_cache();
    {
        std::lock_guard guard(cache.lock);
        if (auto found = cache.graphs.find(root); found != cache.graphs.end()) {
            if (fresh(*found->second)) {
                return found->second;
            }
            cache.graphs.erase(found);
        }
    }
    auto before = root_stamps(root);
    cache.resolutions.fetch_add(1, std::memory_order_relaxed);
    auto entry = std::make_shared<CachedGraph>();
    entry->graph = cp::resolve(root, false, false);
    entry->stamps = root_stamps(root);
    if (entry->stamps != before) {
        return entry; // the manifest or lock changed while resolving: use it once, never cache
    }
    // What cp::package_at reads besides the manifest: the entry
    // (PKG0002) and, without an explicit entry, which of src/main.cx and src/lib.cx exists
    // (the lock's declaration fingerprint includes the entry). No watcher is needed for these.
    for (const auto& [id, package] : entry->graph.packages) {
        (void)id;
        entry->stamps.push_back(stamp(package.root / "clynx.toml"));
        entry->stamps.push_back(stamp(package.root / "crux.toml"));
        for (const auto* candidate : {"src/main.cx", "src/lib.cx"}) {
            entry->stamps.push_back(stamp(package.root / candidate, true));
        }
        entry->stamps.push_back(stamp(package.entry, true));
        // R6a.9e: a `crux build` that generates a c-import module refreshes the graph.
        for (const auto& [name, import] : package.c_imports) {
            (void)name;
            entry->stamps.push_back(stamp(cp::c_import_output(package.root, import), true));
        }
    }
    // R6a.9e: c-import modules come from the build cache only (never libclang); a cold cache is
    // one PKG0002 "run crux build" project diagnostic.
    cp::attach_c_imports(entry->graph);
    std::lock_guard guard(cache.lock);
    cache.graphs[root] = entry;
    return entry;
}
// Test-only hold (LSP.md): CRUX_INTERNAL_ANALYSIS_STALL="<file name>:<ms>[:<poll>]" keeps the
// analysis of that document running for at least <ms> (it still stops at once on cancellation),
// so the cancellation tests need no build-speed-dependent fixture. Without <poll> the hold is at
// the start of every analysis; with it, once per process at the <poll>th cancellation poll of the
// first root recheck after the new root is installed (1 = its first declaration), which puts a
// cancel inside a recheck. CRUX_INTERNAL_PROBE_STALL="<file name>:<ms>:<poll>" is the same hold for
// the first probe recheck only (the edits' own rechecks never take it). Unset in normal use.
struct StallSpec {
    long millis = 0;
    long poll = 0; // 0: at the start
};
std::optional<StallSpec> stall_spec(const fs::path& path, bool probing = false) {
    static const std::string analysis =
        environment_value("CRUX_INTERNAL_ANALYSIS_STALL").value_or(std::string());
    static const std::string probe =
        environment_value("CRUX_INTERNAL_PROBE_STALL").value_or(std::string());
    const std::string& spec = probing ? probe : analysis;
    const auto first = spec.find(':');
    const auto last = spec.rfind(':');
    if (last == std::string::npos || spec.substr(0, first) != path.filename().string()) {
        return std::nullopt;
    }
    StallSpec found;
    found.millis = std::clamp(std::strtol(spec.c_str() + first + 1, nullptr, 10), 0L, 60000L);
    if (last != first) {
        found.poll = std::max(1L, std::strtol(spec.c_str() + last + 1, nullptr, 10));
    }
    return found;
}
std::atomic<int64_t> holds_begun{0};
void hold_for(long millis) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
    while (std::chrono::steady_clock::now() < deadline) {
        poll_cancellation();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
// The plan of `graph` with `owner` as the entry package whose entry is `entry`.
std::unique_ptr<SourcePlan> plan_for(const cp::Graph& graph, const cp::Package& owner,
                                     const fs::path& entry) {
    auto plan = std::make_unique<SourcePlan>();
    plan->entry_package = owner.id;
    plan->identity = fingerprint(cp::source_plan(graph));
    for (const auto& [id, package] : graph.packages) {
        CompilerPackage compiler;
        compiler.root = normal(package.root);
        compiler.source_root = normal(package.source_root);
        compiler.entry = &package == &owner ? entry : normal(package.entry);
        compiler.dependencies = package.dependencies;
        compiler.name = package.name;
        compiler.version = package.version;
        plan->packages.emplace(id, compiler);
    }
    assign_package_labels(*plan); // hover / diagnostics spell packages by name (D237)
    return plan;
}
} // namespace
void stall_for_tests(const fs::path& path) {
    if (const auto spec = stall_spec(path); spec && spec->poll == 0) {
        hold_for(spec->millis);
    }
}
namespace {
// The hold inside a recheck: installs the poll observer that holds once (see above).
std::function<void()> recheck_hold(const fs::path& path, bool probing) {
    static std::atomic<bool> used{false}, probe_used{false};
    const auto spec = stall_spec(path, probing);
    if (!spec || spec->poll == 0 || (probing ? probe_used : used).exchange(true)) {
        return nullptr;
    }
    return [millis = spec->millis, at = spec->poll, seen = 0L]() mutable {
        if (++seen == at) {
            holds_begun.fetch_add(1, std::memory_order_relaxed);
            hold_for(millis);
        }
    };
}
} // namespace
int64_t analysis_holds() {
    return holds_begun.load(std::memory_order_relaxed);
}
void forget_project_contexts() {
    auto& cache = context_cache();
    std::lock_guard guard(cache.lock);
    cache.graphs.clear();
}
int64_t project_resolutions() {
    return context_cache().resolutions.load(std::memory_order_relaxed);
}
fs::path normal(const fs::path& path) {
    std::error_code error;
    auto result = fs::weakly_canonical(path, error);
    return error ? path.lexically_normal() : result;
}
// Mirrors `crux check`: offline local resolution without writing a lock. A project that
// needs preparation degrades to single-file analysis with an explicit note.
ProjectContext project_context(const fs::path& file) {
    ProjectContext context;
    context.root = file.parent_path();
    std::optional<fs::path> manifest_root;
    for (auto directory = file.parent_path();; directory = directory.parent_path()) {
        std::error_code error;
        if (fs::is_regular_file(directory / "clynx.toml", error) ||
            fs::is_regular_file(directory / "crux.toml", error)) {
            manifest_root = directory;
            break;
        }
        if (directory == directory.parent_path() || directory.empty()) {
            break;
        }
    }
    if (!manifest_root) {
        return context;
    }
    try {
        const auto cached = resolved_graph(fs::canonical(*manifest_root));
        const auto& graph = cached->graph;
        const cp::Package* owner = nullptr;
        for (const auto& [id, package] : graph.packages) {
            (void)id;
            if (inside(file, normal(package.source_root)) &&
                (!owner || normal(package.source_root).string().size() >
                               normal(owner->source_root).string().size())) {
                owner = &package;
            }
        }
        if (!owner) {
            // Only a resolved graph proves the file is outside every source root; a broken
            // manifest (resolution throws below) says nothing about the index.
            context.outside_roots = true;
            context.note = "file is outside the package source roots of " +
                           manifest_root->string() + "; analyzing it as a standalone file";
            return context;
        }
        // The open document is analyzed as the root of its own package.
        context.plan = plan_for(graph, *owner, file);
        context.root = normal(owner->source_root);
    } catch (const cp::Error& error) {
        context.note = "project context unavailable (" + error.code + ": " + error.what() +
                       "); analyzing this file as a standalone file";
    } catch (const std::exception& error) {
        context.note = std::string("project context unavailable (") + error.what() +
                       "); analyzing this file as a standalone file";
    }
    return context;
}
std::vector<WorkspacePackage> workspace_packages(const fs::path& manifest_root,
                                                 const std::string& entry_name, std::string& note) {
    std::vector<WorkspacePackage> result;
    try {
        const auto cached = resolved_graph(fs::canonical(manifest_root));
        const auto& graph = cached->graph;
        for (const auto& [id, package] : graph.packages) {
            WorkspacePackage found;
            found.id = id;
            found.source_root = normal(package.source_root);
            found.plan = plan_for(graph, package, found.source_root / entry_name);
            found.entry = package.entry.empty() ? fs::path{} : normal(package.entry);
            result.push_back(std::move(found));
        }
    } catch (const cp::Error& error) {
        note = manifest_root.string() + ": project context unavailable (" + error.code + ": " +
               error.what() + ")";
    } catch (const std::exception& error) {
        note = manifest_root.string() + ": project context unavailable (" + error.what() + ")";
    }
    return result;
}
namespace {
std::vector<std::string> overlay_keys(const Overlays& overlays) {
    std::vector<std::string> keys;
    keys.reserve(overlays.texts.size());
    for (const auto& [key, text] : overlays.texts) {
        (void)text;
        keys.push_back(key);
    }
    return keys;
}
std::string path_bytes(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}
// What the loader reads from a project context besides the files (D241): the module root and
// every plan field. Length-prefixed, so no two contexts serialize alike.
std::string project_identity(const ProjectContext& context) {
    std::string out;
    const auto add = [&](const std::string& field) {
        out += std::to_string(field.size());
        out += ':';
        out += field;
    };
    add(path_bytes(context.root));
    if (const auto* plan = context.plan.get()) {
        add(plan->entry_package);
        add(plan->identity);
        for (const auto& [id, package] : plan->packages) {
            add(id);
            add(path_bytes(package.root));
            add(path_bytes(package.source_root));
            add(path_bytes(package.entry));
            add(package.name);
            add(package.version);
            add(package.label);
            for (const auto& [name, dependency] : package.dependencies) {
                add(name);
                add(dependency);
            }
            add("");
        }
    }
    return out;
}
enum class Recheck { Refused, Rerun, Complete, Stopped };
// The root recheck (D241): when the rules allow, `base`'s program takes the new root `module`
// in place of its units[0] and checks only that unit. Refused: nothing changed, the full
// analysis runs on (reason in result.fallback). Rerun: the program changed but the result may
// differ from a full analysis's, which must run from scratch (reason in `rerun`).
Recheck recheck(Analysis& result, Analysis& base, Module& module, const ProjectContext& context,
                const BuildConfig& build, const SourceProvider& overlays, bool syntax_failed,
                bool trust_disk, std::string& rerun) {
    const auto& target = *build.target;
    auto& source = *result.source;
    const auto refuse = [&](std::string reason) {
        result.fallback = std::move(reason);
        return Recheck::Refused;
    };
    if (!base.reusable || !base.program || base.program->units.empty()) {
        return refuse("not reusable");
    }
    auto& program = *base.program;
    if (base.target != target.name || program.target != &target ||
        program.build.test_build != build.test_build) {
        return refuse("target");
    }
    // L4: only the loader reads `@build::embed` files (package-root check, input record).
    if (!module.embeds.empty()) {
        return refuse("embed");
    }
    if (base.project != result.project) {
        return refuse("project");
    }
    if (auto why = base_blocker(program, base.origins, overlays, trust_disk); !why.empty()) {
        return refuse(std::move(why));
    }
    if (auto why = root_blocker(program, module, context.plan.get(), source.text.size());
        !why.empty()) {
        return refuse(std::move(why));
    }
    // Committed: the base's program changes from here. A cancelled recheck leaves it reusable
    // (forget_root_checking runs again first); anything else retires it. Until the program is
    // taken, its root points back at the base's own text and index.
    // A probe's references moved from the base go back with it (the next recheck reads only
    // the other units' ones).
    struct Hold {
        Analysis& base;
        Analysis& result;
        bool taken = false, moved = false;
        std::vector<SymbolReference> root_references{}; // the root's, erased from the base's list
        ~Hold() {
            if (!taken) {
                try {
                    restore();
                } catch (...) {
                    base.reusable =
                        false; // allocation failed mid-restore: the base list is partial
                }
            }
        }
        void restore() {
            base.program->units[0]->source = base.source.get();
            base.program->resolutions = &base.index;
            if (moved) {
                // The other units' links move back with the root's own: the base stays
                // reusable, so its list must be complete again (index.references invariant).
                const std::string root = result.source->path;
                base.index.references = std::move(result.index.references);
                std::erase_if(base.index.references, [&](const SymbolReference& reference) {
                    return reference.file == root;
                });
                base.index.references.insert(base.index.references.end(),
                                             std::make_move_iterator(root_references.begin()),
                                             std::make_move_iterator(root_references.end()));
            }
        }
    } hold{base, result};
    base.reusable = false;
    const auto again = [&](std::string reason) {
        rerun = std::move(reason);
        return Recheck::Rerun;
    };
    bool stopped = false, needs_full = false;
    try {
        forget_root_checking(program);
        std::vector<Span> inactive;
        prepare_root(source, module, context.plan.get(), build, inactive);
        install_root(program, source, std::move(module), std::move(inactive));
        program.resolutions = &result.index;
        // The other units' links. A probe's base is the probe's alone (job_for), so its
        // references are moved, not copied (D272).
        if (result.index.probing) {
            hold.moved = true;
            result.index.references = std::move(base.index.references);
            const auto split = std::stable_partition(
                result.index.references.begin(), result.index.references.end(),
                [&](const SymbolReference& reference) { return reference.file != source.path; });
            hold.root_references.assign(std::make_move_iterator(split),
                                        std::make_move_iterator(result.index.references.end()));
            result.index.references.erase(split, result.index.references.end());
        } else {
            for (const auto& reference : base.index.references) {
                if (reference.file != source.path) {
                    result.index.references.push_back(reference);
                }
            }
        }
        std::optional<PollObserver> hold_observer; // test hold inside the recheck
        if (auto observer = recheck_hold(source.path, result.index.probing)) {
            hold_observer.emplace(std::move(observer));
        }
        try {
            // P3.7 (D-P3.14): dispatch to cxf_recheck hook when registered and CLYNX_FRONTEND /
            // CRUX_FRONTEND != cxx.
            const auto frontend = clynx_env("FRONTEND");
            const bool use_crux_recheck = !frontend || frontend->empty() || *frontend != "cxx";
            if (!use_crux_recheck || !try_recheck_hook(program, false, needs_full)) {
                recheck_root(program, false, needs_full);
            }
            if (syntax_failed) {
                throw Stop{}; // an incomplete file is never borrow-checked (D227)
            }
            if (!result.index.probing) { // probes skip the borrow check (D259)
                uint64_t borrow_work = 0;
                check_borrows(program, borrow_work, true, &result.facts);
            }
        } catch (const Stop&) {
            stopped = true;
        }
    } catch (const AnalysisCancelled&) {
        base.reusable = true;
        throw;
    } catch (const Stop&) {
        return again("stopped");
    } catch (const std::exception& error) {
        // One counter key for every exception (crux/stats `fallbacks`); the text goes to the log.
        std::fprintf(stderr, "crux lsp: root recheck threw, rerunning full: %s\n", error.what());
        return again("error");
    }
    if (needs_full) {
        return again("shape"); // D242
    }
    for (size_t i = 1; i < program.units.size(); ++i) {
        if (!program.units[i]->source->diagnostics.empty()) {
            return again("import diagnostics");
        }
    }
    // D243: a budget the recheck hit may be one the full check would not have.
    if (std::any_of(source.diagnostics.begin(), source.diagnostics.end(),
                    [](const Diagnostic& diagnostic) { return diagnostic.code == "E0002"; })) {
        return again("budget");
    }
    hold.taken = true;
    result.program = std::move(base.program);
    base.program.reset();
    result.inputs = base.inputs;
    result.depends_on_everything = false;
    result.origins = std::move(base.origins);
    result.incremental = true;
    result.units_checked = 1;
    return stopped ? Recheck::Stopped : Recheck::Complete;
}
std::shared_ptr<Analysis> analyze_once(const fs::path& path, const std::string& text,
                                       int64_t version, const SourceProvider& overlays,
                                       const TargetDescription& target, bool probing,
                                       Analysis* base, std::optional<size_t> focus, bool trust_disk,
                                       bool test_build, std::string& rerun) {
    BuildConfig build{&target};
    build.test_build = test_build;
    auto result = std::make_shared<Analysis>();
    result->version = version;
    result->target = target.name;
    result->index.probing = probing; // a probe recheck records into this index too (D256)
    try {
        result->source = std::make_unique<Source>(Source{path.string(), text, {}});
    } catch (const std::exception& error) {
        // The narrow path form can be unrepresentable (Windows code page); report, never crash.
        result->source = std::make_unique<Source>(Source{"<document>", text, {}});
        result->source->diagnostics.push_back(
            {"E9000",
             std::string("cannot analyze this document path: ") + error.what(),
             {0, 0},
             std::nullopt});
        return result;
    }
    auto& source = *result->source;
    std::optional<PackageSpellingScope> spelling; // bound for the checker's detail strings
    try {
        source.validate();
        auto tokens = lex(source);
        auto module = parse(source, tokens, &result->layout);
        for (const auto& import : module.imports) {
            result->imports.emplace_back(import.path, import.span);
            result->import_aliases[import.alias] = import.path;
        }
        // Recovered syntax errors: what parsed still loads and type-checks, so hover and
        // definition keep working while one function is mid-edit (D227).
        const bool syntax_failed = !source.diagnostics.empty();
        result->syntax_failed = syntax_failed;
        auto context = project_context(path);
        result->context_note = std::move(context.note);
        result->outside_roots = context.outside_roots;
        result->project = project_identity(context);
        if (context.plan) {
            result->spellings = package_spellings(*context.plan);
        }
        spelling.emplace(result->spellings);
        // Selecting here keeps inactive ranges even when loading later stops.
        select_target(source, module, build, result->inactive);
        // D270: a probe recheck checks only the root body holding the cursor; a full probe
        // checks every body (it is the reference a recheck must match). Tests turn the body
        // scope off to compare a scoped recheck with an unscoped one.
        static const bool all_bodies =
            environment_value("CRUX_INTERNAL_PROBE_ALL_BODIES").value_or("") == "1";
        if (base && probing && !all_bodies) {
            result->index.probe_focus = focus;
        }
        const auto outcome = base ? recheck(*result, *base, module, context, build, overlays,
                                            syntax_failed, trust_disk, rerun)
                                  : Recheck::Refused;
        if (outcome == Recheck::Rerun) {
            return nullptr;
        }
        if (outcome != Recheck::Refused) {
            result->complete = outcome == Recheck::Complete;
        } else {
            result->index.probe_focus.reset();
            result->index.probe_bodies_skipped = 0;
            result->program.emplace(load_program(source, std::move(module), context.root,
                                                 context.plan.get(), build, overlays));
            auto& program = *result->program;
            result->depends_on_everything = false;
            for (const auto& unit : program.units) {
                result->inputs.insert(path_key(unit->source->path));
            }
            result->units_checked = program.units.size();
            result->origins = unit_origins(program, overlays); // right after the reads
            program.resolutions = &result->index;
            check(program, false);
            if (syntax_failed) {
                throw Stop{}; // an incomplete file is never borrow-checked (D227)
            }
            if (!probing) {               // probes skip the borrow check (D259)
                uint64_t borrow_work = 0; // the editor reports no timings
                check_borrows(program, borrow_work, false, &result->facts);
            }
            result->complete = true;
        }
        // D347: the open file's doc checks (`cruxc check --doc-check`) as warnings, once the
        // program checked clean; W0700 (missing docs) stays a CI lint, not an as-you-type one.
        if (!probing && result->complete && source.diagnostics.empty() && result->program) {
            // D-C219: lints of the open file (W0920 counting `for`, with a quick fix).
            for (auto& d : lint(*result->program, &source)) {
                source.warnings.push_back(std::move(d));
            }
            for (auto& d : doc::check_docs(*result->program, {}, &source)) {
                if (d.code != "W0700") {
                    source.warnings.push_back(std::move(d));
                }
            }
        }
    } catch (const Stop&) {
        result->complete = false; // first error already recorded in source.diagnostics
    } catch (const AnalysisCancelled&) {
        throw; // superseded (D212): the worker drops it
    } catch (const std::exception& error) {
        source.diagnostics.push_back({"E9000", error.what(), {0, 0}, std::nullopt});
    }
    if (!probing && result->program && !result->program->units.empty() &&
        result->program->structures) {
        index_declarations(*result->program, 0, result->index);
    }
    // D241: a base needs every phase run over every unit (root errors allowed: checking went
    // on past them) and its imports' origins. A probe's serves only the next probe (D256).
    result->reusable = result->program && !result->program->units.empty() &&
                       result->program->phases_complete &&
                       result->origins.size() + 1 == result->program->units.size();
    return result;
}
} // namespace
std::shared_ptr<Analysis> analyze(const fs::path& path, const std::string& text, int64_t version,
                                  const SourceProvider& overlays, const TargetDescription& target,
                                  bool probing, const std::shared_ptr<Analysis>& base,
                                  std::optional<size_t> focus, bool trust_disk, bool test_build) {
    poll_cancellation(); // superseded before it started
    if (!probing) {
        stall_for_tests(path);
    }
    std::string rerun;
    auto result = analyze_once(path, text, version, overlays, target, probing, base.get(), focus,
                               trust_disk, test_build, rerun);
    if (!result) {
        result = analyze_once(path, text, version, overlays, target, probing, nullptr, focus, false,
                              test_build, rerun);
        result->fallback = rerun;
    }
    result->interned_type_name_bytes = interned_type_name_bytes();
    return result;
}
Document* Server::find(const Json* params) {
    const auto* document = params ? params->get("textDocument") : nullptr;
    const auto* uri = document ? document->string_at("uri") : nullptr;
    if (!uri) {
        return nullptr;
    }
    auto path = uri_path(*uri);
    if (!path) {
        return nullptr;
    }
    auto found = documents.find(path_key(*path));
    return found == documents.end() ? nullptr : &found->second;
}
size_t Server::open_bytes() const {
    size_t total = 0;
    for (const auto& [key, document] : documents) {
        (void)key;
        total += document.text.size();
    }
    return total;
}
// A stale document is analyzed again; any job still running for it is superseded and stops at
// its next declaration boundary (D212). An own change also preempts a background job of another
// document, as a request does (make_room): that document stays stale and runs again after this one.
void Server::invalidate(Document& document, bool own_change) {
    workspace_changed();
    document.stale = true;
    document.generation = ++generations;
    const auto now = std::chrono::steady_clock::now();
    if (own_change) {
        document.urgent = true;
        document.ready_at = now;
    } else if (!document.urgent) {
        document.ready_at = now + dependent_debounce;
    }
    if (own_change) {
        active_key = document.key;
        document.active_tick = ++activity;
    }
    if (in_flight && in_flight->prewarm) {
        in_flight->cancel->store(true); // D341: any invalidation outranks a prewarm
        return;
    }
    if (!in_flight || in_flight->probing) {
        return;
    }
    if (in_flight->key == document.key) {
        in_flight->cancel->store(true);
    } else if (own_change && in_flight->background) {
        if (auto found = documents.find(in_flight->key); found != documents.end()) {
            found->second.stale = true;
        }
        in_flight->cancel->store(true);
    }
}
void Server::mark_dependents_stale(const std::string& key, bool disk) {
    if (disk) {
        disk_event_ticket = tickets;
        workspace_changed(); // the file may be indexed without any document reading it
    }
    for (auto& [other, document] : documents) {
        if (other == key) {
            continue;
        }
        if (!document.analysis || document.analysis->depends_on_everything ||
            document.analysis->inputs.contains(key)) {
            invalidate(document, false);
            if (disk) {
                // D241: a same-size write within the stamp's tick (or during the read) is
                // invisible to the base's stamps; the event is not.
                document.base.reset();
                document.probe_base.reset();
            }
        }
    }
}
void Server::forget_bases() {
    disk_event_ticket = tickets;
    workspace_changed();
    for (auto& [key, document] : documents) {
        (void)key;
        document.base.reset();
        document.probe_base.reset();
    }
}
void Server::mark_all_stale() {
    workspace_changed();
    for (auto& [key, document] : documents) {
        (void)key;
        invalidate(document, false);
    }
}
void Server::refuse(Document& document, const std::string& reason) {
    document.refused = reason;
    document.text.clear();
    document.text_changed();
    document.analysis.reset();
    document.base.reset();
    document.probe_base.reset();
    document.symbols.reset();
    invalidate(document, true);
    show_message(1, document.uri + ": " + reason);
}
// A refused document still shadows its disk file: importers see an empty module and the
// resulting diagnostic is rewritten to name the refusal; open files are never read from disk.
void Server::collect_overlays(Overlays& result) const {
    static const auto withheld = std::make_shared<const std::string>();
    for (const auto& [key, document] : documents) {
        result.texts.emplace(key, document.refused.empty() ? document.shared_text() : withheld);
    }
}
const std::string* Server::refusal(const std::string& file) const {
    auto found = documents.find(path_key(file));
    return found == documents.end() || found->second.refused.empty() ? nullptr
                                                                     : &found->second.refused;
}
// The document's analysis for its current version, waiting for the worker when needed (D212):
// a request never answers from another version's positions. Null for a refused document, or
// when the analysis failed.
Analysis* Server::current(Document& document) {
    if (!document.refused.empty()) {
        return nullptr;
    }
    const auto needed = [&] {
        return document.stale || !document.analysis ||
               document.analysis->version != document.version;
    };
    if (needed()) {
        if (!running_for(document)) {
            make_room(document);
            if (needed()) {
                submit(document);
            }
        }
        if (in_flight) {
            await(in_flight->ticket);
        }
    }
    if (!document.analysis || document.analysis->version != document.version) {
        return nullptr;
    }
    set_package_spellings(document.analysis->spellings); // D237: spelled by its own plan
    return document.analysis.get();
}
AnalysisJob Server::job_for(const Document& document, std::shared_ptr<const std::string> text,
                            bool probing) {
    AnalysisJob job;
    job.ticket = ++tickets;
    job.path = document.path;
    job.text = std::move(text);
    job.version = document.version;
    collect_overlays(*job.overlays);
    job.target = target;
    job.test_build = test_build;
    job.probing = probing;
    // D241: only an older version's analysis, which no request reads again.
    if (!probing && document.base && document.base->version < document.version) {
        job.base = document.base;
    }
    // D256: probes recheck the previous probe's program, never the edits' base; one a request
    // still holds (an earlier miss kept by completion) is not taken from under it.
    if (probing && document.probe_base && document.probe_base.use_count() == 1) {
        job.base = document.probe_base;
        // D272: no disk event since the base's disk view was checked and the same documents
        // open -> its file-system probes and stamps answer as then. Edits never trust: an
        // external write without a watch event is seen by the next edit's analysis.
        job.trust_disk = job.base->disk_checked > disk_event_ticket &&
                         job.base->overlay_keys == overlay_keys(*job.overlays);
    }
    return job;
}
// Hands the document's current text to the idle worker.
void Server::submit(Document& document) {
    const bool background = !document.urgent;
    document.stale = false;
    document.urgent = false;
    if (!document.refused.empty()) {
        publish_refused(document);
        return;
    }
    auto job = job_for(document, document.shared_text(), false);
    in_flight =
        InFlight{job.ticket, document.key, document.generation, false, background, job.cancel};
    ++stats.analyses_started;
    worker.submit(std::move(job));
}
bool Server::running_for(const Document& document) const {
    return in_flight && !in_flight->probing && in_flight->key == document.key &&
           in_flight->generation == document.generation;
}
// Takes the worker's finished job, if any. A document analysis whose document did not change
// meanwhile is installed and published; superseded and cancelled ones are dropped (their
// documents are stale and run again).
std::optional<AnalysisDone> Server::collect() {
    auto done = worker.take();
    if (!done) {
        return done;
    }
    const auto flight = std::exchange(in_flight, std::nullopt);
    if (flight && flight->workspace) {
        if (done->cancelled) {
            ++stats.cancelled_workspace_builds;
        } else if (done->workspace) {
            ++stats.workspace_builds;
            workspace_backoff = std::chrono::milliseconds{0};
            stats.workspace_programs = static_cast<int64_t>(done->workspace->programs);
            stats.workspace_files = static_cast<int64_t>(done->workspace->files.size());
            if (flight->generation == workspace_generation) {
                workspace = done->workspace;
            }
        } else {
            log("workspace index failed: " + done->error);
            workspace_failed = flight->generation;
        }
        return done;
    }
    if (flight && flight->prewarm) {
        // D341: kept as the probe base only for a document that has none yet (a request's
        // probe may have installed one meanwhile) and that no disk event since may have changed.
        auto found = documents.find(flight->key);
        const auto& analysis = done->analysis;
        if (done->cancelled) {
            ++stats.prewarms_cancelled;
            if (found != documents.end()) {
                found->second.prewarmed_version = -1; // try again when idle
            }
        } else if (analysis && found != documents.end() && !found->second.probe_base &&
                   analysis->reusable && done->ticket > disk_event_ticket) {
            // D272: its disk view is as of its submission, like a request's probe.
            analysis->disk_checked = done->ticket;
            analysis->overlay_keys = std::move(prewarm_keys);
            found->second.probe_base = analysis;
            prewarmed = analysis;
            prewarm_backoff = std::chrono::milliseconds{0};
            ++stats.prewarms_kept;
        }
        return done;
    }
    if (done->cancelled) {
        ++stats.cancelled_analyses;
        return done;
    }
    if (!done->error.empty()) {
        log("analysis failed: " + done->error);
    }
    if (!flight || flight->probing) {
        return done;
    }
    ++stats.finished_analyses;
    if (const auto& analysis = done->analysis) {
        stats.interned_type_name_bytes = static_cast<int64_t>(analysis->interned_type_name_bytes);
        if (analysis->incremental) {
            ++stats.incremental_analyses;
            stats.units_rechecked += static_cast<int64_t>(analysis->units_checked);
        } else {
            ++stats.full_analyses;
        }
        if (!analysis->fallback.empty()) {
            ++stats.fallbacks[analysis->fallback];
        }
    }
    auto found = documents.find(flight->key);
    // The next edit's base (D241), even from a superseded job; an analysis that cannot serve
    // (no program: the text did not parse) keeps the earlier base. No job runs now, so reading
    // `reusable` here races with nothing. A job submitted before the latest disk event may
    // have read a file the event reports as changed: never a base.
    if (found != documents.end() && done->analysis && done->ticket > disk_event_ticket) {
        auto& base = found->second.base;
        if (!base || !base->reusable ||
            (done->analysis->reusable && base->version <= done->analysis->version)) {
            base = done->analysis;
        }
    }
    if (found == documents.end() || found->second.generation != flight->generation) {
        return done;
    }
    auto& document = found->second;
    document.stale = false; // a preempted job that finished anyway still counts
    if (!done->analysis) {
        return done; // failed: logged; the next edit tries again
    }
    document.analysis = done->analysis;
    // Results for a version with queued edits are superseded; never publish them.
    pull(false);
    if (!change_pending(document.uri)) {
        publish(document);
    }
    return done;
}
// Waits for job `ticket`, still taking in frames (cancellations act at once; other messages
// queue). A cancelled served request stops waiting (its probe job stops too).
std::shared_ptr<Analysis> Server::await(uint64_t ticket) {
    for (;;) {
        if (auto done = collect()) {
            if (done->ticket == ticket) {
                return done->analysis;
            }
            continue;
        }
        if (serving && cancelled.contains(serving->dump())) {
            if (in_flight && in_flight->probing) {
                in_flight->cancel->store(true);
            }
            throw Interrupted{};
        }
        pull(true);
    }
}
// Frees the worker for a request on `document`: its own current analysis is awaited; any other
// job (a background dependent, an outdated version) is cancelled, its document left stale.
void Server::make_room(const Document& document) {
    if (!in_flight) {
        return;
    }
    if (in_flight->prewarm) {
        if (in_flight->key != document.key) {
            // D342: back the next prewarm off so a stream of requests does not restart it.
            prewarm_backoff =
                std::min(max_prewarm_backoff, std::max(min_prewarm_backoff, prewarm_backoff * 2));
            prewarm_after = std::chrono::steady_clock::now() + prewarm_backoff;
            in_flight->cancel->store(true);
        }
        // Its own document's prewarm runs on: it becomes this request's probe base.
    } else if (!running_for(document)) {
        if (in_flight->workspace && in_flight->background) {
            workspace_backoff =
                std::min(max_prewarm_backoff, std::max(min_prewarm_backoff, workspace_backoff * 2));
            workspace_ready_at = std::chrono::steady_clock::now() + workspace_backoff;
        }
        if (!in_flight->probing) {
            if (auto found = documents.find(in_flight->key); found != documents.end()) {
                found->second.stale = true;
            }
        }
        in_flight->cancel->store(true);
    }
    await(in_flight->ticket);
}
std::shared_ptr<Analysis> Server::probe(const Document& document, std::string text, size_t focus) {
    make_room(document);
    auto job = job_for(document, std::make_shared<const std::string>(std::move(text)), true);
    job.focus = focus;
    const auto ticket = job.ticket;
    const bool trusted = job.trust_disk;
    const uint64_t base_checked = job.base ? job.base->disk_checked : 0;
    auto keys = overlay_keys(*job.overlays);
    in_flight = InFlight{ticket, document.key, document.generation, true, false, job.cancel};
    ++stats.probe_analyses;
    worker.submit(std::move(job));
    auto result = await(ticket);
    if (result) {
        // D272: a trusted recheck keeps its base's disk view; anything else read the disk now.
        result->disk_checked = trusted && result->incremental ? base_checked : ticket;
        result->overlay_keys = std::move(keys);
        stats.probe_disk_trusted += trusted && result->incremental ? 1 : 0;
    }
    if (result && result->incremental) {
        ++stats.probe_rechecks;
        if (result->index.probe_bodies_skipped > 0) {
            ++stats.probe_body_rechecks;
        }
    }
    if (result && !result->fallback.empty()) {
        ++stats.probe_fallbacks[result->fallback];
    }
    // The next probe's base (D256); a base this probe consumed or broke is dropped. A job
    // submitted before the latest disk event may have read a changed file: never a base.
    if (auto found = documents.find(document.key); found != documents.end()) {
        auto& slot = found->second.probe_base;
        if (result && result->reusable && ticket > disk_event_ticket) {
            slot = result;
        } else if (slot && !slot->reusable) {
            slot.reset();
        }
    }
    return result;
}
// D341: one background probe of the active document's current text when it is analyzed and has
// no probe base; false when there is nothing to prewarm. The base a prewarm left on another
// document goes (one prewarmed program at a time); probe bases its own completions made stay.
bool Server::submit_prewarm(std::chrono::steady_clock::time_point now,
                            std::optional<std::chrono::steady_clock::time_point>& deadline,
                            bool& backed_off) {
    backed_off = false;
    auto found = prewarm ? documents.find(active_key) : documents.end();
    if (found == documents.end()) {
        return false;
    }
    auto& document = found->second;
    if (!document.refused.empty() || document.stale || document.probe_base ||
        document.prewarmed_version == document.version || !document.analysis ||
        document.analysis->version != document.version) {
        return false;
    }
    if (now < prewarm_after) { // D342: backed off after a request cancelled the last one
        if (!deadline || prewarm_after < *deadline) {
            deadline = prewarm_after;
        }
        backed_off = true;
        return false;
    }
    document.prewarmed_version = document.version;
    if (const auto earlier = prewarmed.lock()) {
        for (auto& [key, other] : documents) {
            if (key != document.key && other.probe_base == earlier) {
                other.probe_base.reset();
            }
        }
    }
    auto job = job_for(document, document.shared_text(), true);
    prewarm_keys = overlay_keys(*job.overlays);
    in_flight = InFlight{job.ticket, document.key, document.generation, true, true, job.cancel};
    in_flight->prewarm = true;
    ++stats.prewarms;
    worker.submit(std::move(job));
    return true;
}
// The next document to analyze in the background: own edits first, then dependents whose
// debounce passed. `deadline` = when the earliest waiting dependent becomes ready.
Document* Server::next_stale(std::chrono::steady_clock::time_point now,
                             std::optional<std::chrono::steady_clock::time_point>& deadline) {
    Document* ready = nullptr;
    for (auto& [key, document] : documents) {
        (void)key;
        if (!document.stale) {
            continue;
        }
        if (document.urgent) {
            return &document;
        }
        if (document.ready_at <= now) {
            ready = ready ? ready : &document;
        } else if (!deadline || document.ready_at < *deadline) {
            deadline = document.ready_at;
        }
    }
    return ready;
}
void Server::did_open(const Json& params) {
    const auto* document = params.get("textDocument");
    const auto* uri = document ? document->string_at("uri") : nullptr;
    const auto* text = document ? document->string_at("text") : nullptr;
    const auto version = document ? document->integer_at("version") : std::nullopt;
    if (!uri || !text || !version) {
        log("didOpen ignored: invalid parameters");
        return;
    }
    auto path = uri_path(*uri);
    if (!path) {
        show_message(2, "Crux analysis supports file: URIs only: " + *uri);
        return;
    }
    auto key = path_key(*path);
    if (!documents.contains(key) && documents.size() >= max_open_documents) {
        show_message(1, "Crux language server: open-document limit of " +
                            std::to_string(max_open_documents) + " reached; " + *uri +
                            " is not analyzed");
        return;
    }
    auto& stored = documents[key];
    stored = Document{};
    stored.uri = *uri;
    stored.key = key;
    stored.path = normal(*path);
    stored.version = *version;
    invalidate(stored, true);
    if (text->size() > max_document_bytes) {
        refuse(stored, "document exceeds the 4 MiB analysis limit; editor features are "
                       "disabled for it");
    } else if (open_bytes() + text->size() > max_open_bytes) {
        refuse(stored, "open documents exceed the 64 MiB total limit; editor features are "
                       "disabled for this document");
    } else {
        stored.text = *text;
    }
    mark_dependents_stale(key);
}
void Server::did_change(const Json& params) {
    auto* document = find(&params);
    const auto* identifier = params.get("textDocument");
    const auto version = identifier ? identifier->integer_at("version") : std::nullopt;
    const auto* changes = params.get("contentChanges");
    if (!document || !version || !changes || !changes->is_array()) {
        log("didChange ignored: unknown document or invalid parameters");
        return;
    }
    if (*version <= document->version) {
        log("didChange ignored: version " + std::to_string(*version) + " is not newer than " +
            std::to_string(document->version));
        return;
    }
    document->version = *version;
    invalidate(*document, true);
    document->text_changed();
    if (changes->items().size() > max_content_changes) {
        refuse(*document, "a change carried more than 1024 edits; reopen the document");
        return;
    }
    for (const auto& change : changes->items()) {
        const auto* text = change.string_at("text");
        if (!text) {
            refuse(*document, "invalid content change; reopen the document");
            return;
        }
        const auto* range = change.get("range");
        if (!range) {
            if (text->size() > max_document_bytes) {
                refuse(*document, "document exceeds the 4 MiB analysis limit; editor "
                                  "features are disabled for it");
                return;
            }
            document->refused.clear();
            document->text = *text;
            continue;
        }
        if (!document->refused.empty()) {
            continue; // incremental edits cannot restore a discarded state
        }
        const LineIndex lines(document->text);
        auto start = lines.offset(range->get("start"), utf8);
        auto end = lines.offset(range->get("end"), utf8);
        if (!start || !end || *start > *end) {
            refuse(*document, "invalid content change range; reopen the document");
            return;
        }
        if (document->text.size() - (*end - *start) + text->size() > max_document_bytes) {
            refuse(*document, "document exceeds the 4 MiB analysis limit; editor features "
                              "are disabled for it");
            return;
        }
        document->text.replace(*start, *end - *start, *text);
    }
    if (document->refused.empty() && open_bytes() > max_open_bytes) {
        refuse(*document, "open documents exceed the 64 MiB total limit");
    }
    mark_dependents_stale(document->key);
}
void Server::did_close(const Json& params) {
    auto* document = find(&params);
    if (!document) {
        return;
    }
    const auto uri = document->uri;
    const auto key = document->key;
    invalidate(*document, true); // a running analysis of it stops; its result finds no document
    documents.erase(key);
    // D342: the open document active most recently takes over the prewarm.
    active_key.clear();
    uint64_t latest = 0;
    for (const auto& [other_key, other] : documents) {
        if (other.active_tick >= latest) {
            latest = other.active_tick;
            active_key = other_key;
        }
    }
    mark_dependents_stale(key);
    send(notification(
        "textDocument/publishDiagnostics",
        Json::object().set("uri", Json::string(uri)).set("diagnostics", Json::array())));
}
void Server::did_change_configuration(const Json& params) {
    // Hint switches the settings name apply at once; the client re-asks when it supports it.
    if (apply_hint_settings(params.get("settings")) && hint_refresh) {
        send(Json::object()
                 .set("jsonrpc", Json::string("2.0"))
                 .set("id",
                      Json::string("crux-inlay-hint-refresh-" + std::to_string(++hint_refreshes)))
                 .set("method", Json::string("workspace/inlayHint/refresh")));
    }
    // Settings without a target keep the current one; an empty target selects the host.
    const auto* name = target_setting(params.get("settings"));
    if (!name) {
        return;
    }
    const auto* selected = name->empty() ? &host_target() : find_target(*name);
    if (!selected) {
        show_message(1,
                     "unknown Crux target profile '" + *name + "'; keeping '" + target->name + "'");
        return;
    }
    if (selected != target) {
        target = selected;
        mark_all_stale();
    }
}
// Files changed on disk (D239). A `.cx` file restales the documents that read it (an open
// document's own text stays authoritative) and keeps the project contexts: resolution reads no
// source contents (the entries it checks for are stamped). Anything else (a manifest, a lock)
// can change every project context, so the contexts are resolved again on next use and every
// document goes stale, as for more than max_watched_changes changes or a malformed list.
// The manual chapter (docs/manual/13-diagnostics.md, watched for its D264 links) changing only
// drops the manual lookups and republishes; any non-`.cx` event drops them too (D357).
void Server::did_change_watched_files(const Json& params) {
    const auto* changes = params.get("changes");
    if (!changes || !changes->is_array() || changes->items().size() > max_watched_changes) {
        forget_manual_uris();
        forget_project_contexts();
        forget_bases();
        mark_all_stale();
        return;
    }
    bool manual = false;
    for (const auto& change : changes->items()) {
        const auto* uri = change.is_object() ? change.string_at("uri") : nullptr;
        const auto path = uri ? uri_path(*uri) : std::nullopt;
        if (!path) {
            continue;
        }
        // Only docs/manual/13-diagnostics.md is the chapter (D360); a same-named file elsewhere
        // is any other non-source change. D364: compared ignoring ASCII case (a Windows client
        // may report `Docs\Manual\...`).
        const auto same = [](const fs::path& part, std::string_view want) {
            const auto text = part.string();
            return text.size() == want.size() &&
                   std::equal(text.begin(), text.end(), want.begin(), [](char a, char b) {
                       return std::tolower(static_cast<unsigned char>(a)) == b;
                   });
        };
        if (same(path->filename(), "13-diagnostics.md") &&
            same(path->parent_path().filename(), "manual") &&
            same(path->parent_path().parent_path().filename(), "docs")) {
            manual = true;
            continue;
        }
        if (path->extension() != ".cx") {
            forget_manual_uris();
            forget_project_contexts();
            forget_bases();
            mark_all_stale();
            return;
        }
        mark_dependents_stale(path_key(*path), true);
    }
    if (manual) {
        forget_manual_uris();
        mark_all_stale(); // republish every document with its new links
    }
}
// Asks a client that supports it to report changes of sources, manifests and locks.
void Server::register_watchers() {
    if (!watch_files) {
        return;
    }
    auto watchers = Json::array();
    for (const auto* pattern : {"**/*.cx", "**/clynx.toml", "**/clynx.lock", "**/crux.toml",
                                "**/crux.lock", "**/docs/manual/13-diagnostics.md"}) {
        watchers.push(Json::object().set("globPattern", Json::string(pattern)));
    }
    auto registration =
        Json::object()
            .set("id", Json::string("crux-watched-files"))
            .set("method", Json::string("workspace/didChangeWatchedFiles"))
            .set("registerOptions", Json::object().set("watchers", std::move(watchers)));
    send(Json::object()
             .set("jsonrpc", Json::string("2.0"))
             .set("id", Json::string("crux-register-watchers"))
             .set("method", Json::string("client/registerCapability"))
             .set("params", Json::object().set("registrations",
                                               Json::array().push(std::move(registration)))));
}
// Everything a later request can observe of one analysis, ordered so that an incremental and
// a full analysis of the same text compare equal (D244). Shapes are compared by name and
// spellings: their creator unit may differ when the spellings agree (D242).
Json Server::dump_analysis(Document& document, const Json& params) {
    std::shared_ptr<Analysis> analysis;
    const auto* full = params.get("full");
    if (full && full->as_boolean()) {
        if (!document.refused.empty()) {
            return Json{};
        }
        make_room(document);
        auto job = job_for(document, document.shared_text(), false);
        job.base.reset(); // detached: never a recheck, never installed (InFlight::probing)
        const auto ticket = job.ticket;
        in_flight = InFlight{ticket, document.key, document.generation, true, false, job.cancel};
        worker.submit(std::move(job));
        analysis = await(ticket);
    } else if (current(document)) {
        analysis = document.analysis;
    }
    if (!analysis) {
        return Json{};
    }
    const PackageSpellingScope spelling(analysis->spellings);
    const auto span = [](Span at) {
        return std::to_string(at.start) + '-' + std::to_string(at.end);
    };
    const auto sorted = [](std::vector<std::string> lines) {
        std::sort(lines.begin(), lines.end());
        auto out = Json::array();
        for (auto& line : lines) {
            out.push(Json::string(std::move(line)));
        }
        return out;
    };
    auto state = Json::object();
    state.set("version", Json::number(analysis->version))
        .set("complete", Json::boolean(analysis->complete))
        .set("diagnostics", diagnostics(*analysis));
    std::vector<std::string> raw, references, imports;
    for (const auto& diagnostic : analysis->source->diagnostics) {
        raw.push_back(diagnostic.code + ' ' + span(diagnostic.span) + ' ' + diagnostic.message);
    }
    for (const auto& reference : analysis->index.references) {
        references.push_back(std::to_string(reference.kind) + '|' + reference.file + '|' +
                             span(reference.span) + '|' + reference.target + '|' +
                             span(reference.declaration) + '|' + reference.detail);
    }
    for (const auto& [path, at] : analysis->imports) {
        imports.push_back(path + ' ' + span(at));
    }
    auto raw_json = Json::array(); // report order matters (D202)
    for (auto& line : raw) {
        raw_json.push(Json::string(std::move(line)));
    }
    state.set("raw_diagnostics", std::move(raw_json))
        .set("references", sorted(std::move(references)))
        .set("imports", sorted(std::move(imports)));
    if (analysis->program && !analysis->program->units.empty()) {
        const auto& program = *analysis->program;
        std::vector<std::string> units, nominal, layouts, functions, inactive;
        for (const auto& unit : program.units) {
            units.push_back(unit->source->path + ' ' + unit->module.name);
        }
        std::set<const Enumeration*> shapes;
        for (const auto& shape : program.result_shapes) {
            shapes.insert(shape.get());
        }
        if (program.structures) {
            for (const auto& [key, structure] : *program.structures) {
                nominal.push_back("struct " + key + ' ' + structure->module_name);
            }
        }
        if (program.enumerations) {
            for (const auto& [key, enumeration] : *program.enumerations) {
                nominal.push_back(shapes.contains(enumeration)
                                      ? "shape " + key + ' ' + display_type(enumeration->type)
                                      : "enum " + key + ' ' + enumeration->module_name);
            }
        }
        if (program.nominal_layouts) {
            for (const auto& [key, layout] : *program.nominal_layouts) {
                layouts.push_back(key + ' ' + std::to_string(layout.size) + ' ' +
                                  std::to_string(layout.align));
            }
        }
        const auto& root = *program.units[0];
        for (const auto& function : root.module.functions) {
            std::string bits;
            for (const bool replaces : function.replaces_parameters) {
                bits += replaces ? '1' : '0';
            }
            functions.push_back(display_function(function) + " replaces=" + bits);
        }
        for (const auto& at : root.inactive_spans) {
            inactive.push_back(span(at));
        }
        auto units_json = Json::array(); // load order is part of the state
        for (auto& unit : units) {
            units_json.push(Json::string(std::move(unit)));
        }
        state.set("units", std::move(units_json))
            .set("nominal", sorted(std::move(nominal)))
            .set("layouts", sorted(std::move(layouts)))
            .set("functions", sorted(std::move(functions)))
            .set("inactive", sorted(std::move(inactive)))
            .set("alias_result_positions",
                 Json::number(static_cast<int64_t>(program.alias_result_positions)));
    }
    return Json::object()
        .set("state", std::move(state))
        .set("incremental", Json::boolean(analysis->incremental))
        .set("units_checked", Json::number(static_cast<int64_t>(analysis->units_checked)))
        .set("fallback", Json::string(analysis->fallback));
}
} // namespace crux::lsp
