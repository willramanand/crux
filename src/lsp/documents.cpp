// Documents and analysis: the store, overlays, project context and
// the document-sync notifications.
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
// package entry, the default entry candidates, legacy metadata), so editing it keeps the cache.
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
// The manifest root's manifest and lock (current and legacy names: a legacy file changes how
// resolution fails), then every package manifest the graph read.
std::vector<Stamp> root_stamps(const fs::path& root) {
    std::vector<Stamp> stamps{stamp(root / "crux.toml"), stamp(root / "crux.lock")};
    for (const auto& format : cp::legacy_formats) {
        stamps.push_back(stamp(root / format.manifest));
        stamps.push_back(stamp(root / format.lock));
    }
    return stamps;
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
    // What cp::package_at reads besides the manifest: legacy metadata (PKG0003), the entry
    // (PKG0002) and, without an explicit entry, which of src/main.cx and src/lib.cx exists
    // (the lock's declaration fingerprint includes the entry). No watcher is needed for these.
    for (const auto& [id, package] : entry->graph.packages) {
        (void)id;
        entry->stamps.push_back(stamp(package.root / "crux.toml"));
        for (const auto& format : cp::legacy_formats) {
            entry->stamps.push_back(stamp(package.root / format.manifest, true));
            entry->stamps.push_back(stamp(package.root / format.lock, true));
        }
        for (const auto* candidate : {"src/main.cx", "src/lib.cx"}) {
            entry->stamps.push_back(stamp(package.root / candidate, true));
        }
        entry->stamps.push_back(stamp(package.entry, true));
    }
    std::lock_guard guard(cache.lock);
    cache.graphs[root] = entry;
    return entry;
}
// Test-only hold (LSP.md): CRUX_INTERNAL_ANALYSIS_STALL="<file name>:<ms>" keeps the analysis of
// that document running for at least <ms> (it still stops at once on cancellation), so the
// cancellation tests need no build-speed-dependent fixture. Unset in normal use.
void stall_for_tests(const fs::path& path) {
    static const std::string spec =
        environment_value("CRUX_INTERNAL_ANALYSIS_STALL").value_or(std::string());
    const auto colon = spec.rfind(':');
    if (colon == std::string::npos || spec.substr(0, colon) != path.filename().string()) {
        return;
    }
    const auto millis = std::clamp(std::strtol(spec.c_str() + colon + 1, nullptr, 10), 0L, 60000L);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
    while (std::chrono::steady_clock::now() < deadline) {
        poll_cancellation();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
} // namespace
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
        if (fs::is_regular_file(directory / "crux.toml", error)) {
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
            context.note = "file is outside the package source roots of " +
                           manifest_root->string() + "; analyzing it as a standalone file";
            return context;
        }
        auto plan = std::make_unique<SourcePlan>();
        plan->entry_package = owner->id;
        plan->identity = fingerprint(cp::source_plan(graph));
        for (const auto& [id, package] : graph.packages) {
            CompilerPackage compiler;
            compiler.root = normal(package.root);
            compiler.source_root = normal(package.source_root);
            // The open document is analyzed as the root of its own package.
            compiler.entry = &package == owner ? file : normal(package.entry);
            compiler.dependencies = package.dependencies;
            compiler.name = package.name;
            compiler.version = package.version;
            plan->packages.emplace(id, compiler);
        }
        assign_package_labels(*plan); // hover / diagnostics spell packages by name (D237)
        context.root = normal(owner->source_root);
        context.plan = std::move(plan);
    } catch (const cp::Error& error) {
        context.note = "project context unavailable (" + error.code + ": " + error.what() +
                       "); analyzing this file as a standalone file";
    } catch (const std::exception& error) {
        context.note = std::string("project context unavailable (") + error.what() +
                       "); analyzing this file as a standalone file";
    }
    return context;
}
std::shared_ptr<Analysis> analyze(const fs::path& path, const std::string& text, int64_t version,
                                  const SourceProvider& overlays, const TargetDescription& target,
                                  bool probing) {
    poll_cancellation(); // superseded before it started
    if (!probing) {
        stall_for_tests(path);
    }
    auto result = std::make_shared<Analysis>();
    result->version = version;
    result->target = target.name;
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
        }
        // Recovered syntax errors: what parsed still loads and type-checks, so hover and
        // definition keep working while one function is mid-edit (D227).
        const bool syntax_failed = !source.diagnostics.empty();
        auto context = project_context(path);
        result->context_note = std::move(context.note);
        if (context.plan) {
            result->spellings = package_spellings(*context.plan);
        }
        spelling.emplace(result->spellings);
        // Selecting here keeps inactive ranges even when loading later stops.
        select_target(source, module, target, result->inactive);
        result->program.emplace(load_program(source, std::move(module), context.root,
                                             context.plan.get(), target, overlays));
        auto& program = *result->program;
        result->depends_on_everything = false;
        for (const auto& unit : program.units) {
            result->inputs.insert(path_key(unit->source->path));
        }
        program.resolutions = &result->index;
        result->index.probing = probing;
        check(program, false);
        if (syntax_failed) {
            throw Stop{}; // an incomplete file is never borrow-checked (D227)
        }
        uint64_t borrow_work = 0; // the editor reports no timings
        check_borrows(program, borrow_work);
        result->complete = true;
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
    document.stale = true;
    document.generation = ++generations;
    const auto now = std::chrono::steady_clock::now();
    if (own_change) {
        document.urgent = true;
        document.ready_at = now;
    } else if (!document.urgent) {
        document.ready_at = now + dependent_debounce;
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
void Server::mark_dependents_stale(const std::string& key) {
    for (auto& [other, document] : documents) {
        if (other == key) {
            continue;
        }
        if (!document.analysis || document.analysis->depends_on_everything ||
            document.analysis->inputs.contains(key)) {
            invalidate(document, false);
        }
    }
}
void Server::mark_all_stale() {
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
    job.probing = probing;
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
    ++stats.full_analyses;
    auto found = documents.find(flight->key);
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
    if (!running_for(document)) {
        if (!in_flight->probing) {
            if (auto found = documents.find(in_flight->key); found != documents.end()) {
                found->second.stale = true;
            }
        }
        in_flight->cancel->store(true);
    }
    await(in_flight->ticket);
}
std::shared_ptr<Analysis> Server::probe(const Document& document, std::string text) {
    make_room(document);
    auto job = job_for(document, std::make_shared<const std::string>(std::move(text)), true);
    const auto ticket = job.ticket;
    in_flight = InFlight{ticket, document.key, document.generation, true, false, job.cancel};
    ++stats.probe_analyses;
    worker.submit(std::move(job));
    return await(ticket);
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
    mark_dependents_stale(key);
    send(notification(
        "textDocument/publishDiagnostics",
        Json::object().set("uri", Json::string(uri)).set("diagnostics", Json::array())));
}
void Server::did_change_configuration(const Json& params) {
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
void Server::did_change_watched_files(const Json& params) {
    const auto* changes = params.get("changes");
    if (!changes || !changes->is_array() || changes->items().size() > max_watched_changes) {
        forget_project_contexts();
        mark_all_stale();
        return;
    }
    for (const auto& change : changes->items()) {
        const auto* uri = change.is_object() ? change.string_at("uri") : nullptr;
        const auto path = uri ? uri_path(*uri) : std::nullopt;
        if (!path) {
            continue;
        }
        if (path->extension() != ".cx") {
            forget_project_contexts();
            mark_all_stale();
            return;
        }
        mark_dependents_stale(path_key(*path));
    }
}
// Asks a client that supports it to report changes of sources, manifests and locks.
void Server::register_watchers() {
    if (!watch_files) {
        return;
    }
    auto watchers = Json::array();
    for (const auto* pattern : {"**/*.cx", "**/crux.toml", "**/crux.lock"}) {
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
} // namespace crux::lsp
