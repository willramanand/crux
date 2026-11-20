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
} // namespace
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
        const auto graph = cp::resolve(fs::canonical(*manifest_root), false, false);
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
std::shared_ptr<Analysis> analyze(const Document& document, const SourceProvider& overlays,
                                  const TargetDescription& target, bool probing) {
    auto result = std::make_shared<Analysis>();
    result->version = document.version;
    result->target = target.name;
    try {
        result->source =
            std::make_unique<Source>(Source{document.path.string(), document.text, {}});
    } catch (const std::exception& error) {
        // The narrow path form can be unrepresentable (Windows code page); report, never crash.
        result->source = std::make_unique<Source>(Source{"<document>", document.text, {}});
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
        auto context = project_context(document.path);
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
void Server::mark_dependents_stale(const std::string& key) {
    for (auto& [other, document] : documents) {
        if (other == key) {
            continue;
        }
        if (!document.analysis || document.analysis->depends_on_everything ||
            document.analysis->inputs.contains(key)) {
            document.stale = true;
        }
    }
}
void Server::mark_all_stale() {
    for (auto& [key, document] : documents) {
        (void)key;
        document.stale = true;
    }
}
void Server::refuse(Document& document, const std::string& reason) {
    document.refused = reason;
    document.text.clear();
    document.analysis.reset();
    document.symbols.reset();
    document.stale = true;
    show_message(1, document.uri + ": " + reason);
}
// A refused document still shadows its disk file: importers see an empty module and the
// resulting diagnostic is rewritten to name the refusal; open files are never read from disk.
void Server::collect_overlays(Overlays& result) const {
    static const std::string withheld;
    for (const auto& [key, document] : documents) {
        result.texts.emplace(key, document.refused.empty() ? &document.text : &withheld);
    }
}
const std::string* Server::refusal(const std::string& file) const {
    auto found = documents.find(path_key(file));
    return found == documents.end() || found->second.refused.empty() ? nullptr
                                                                     : &found->second.refused;
}
Analysis* Server::current(Document& document) {
    if (!document.refused.empty()) {
        return nullptr;
    }
    if (document.stale || !document.analysis || document.analysis->version != document.version) {
        run_analysis(document);
    }
    if (document.analysis) {
        set_package_spellings(document.analysis->spellings); // D237: spelled by its own plan
    }
    return document.analysis.get();
}
void Server::run_analysis(Document& document) {
    if (!document.refused.empty()) {
        document.stale = false;
        publish_refused(document);
        return;
    }
    Overlays sources;
    collect_overlays(sources);
    document.analysis = analyze(document, sources, *target);
    ++stats.full_analyses;
    document.stale = false;
    // Results for a version with queued edits are superseded; never publish them.
    pull(false);
    if (!change_pending(document.uri)) {
        publish(document);
    }
}
Document* Server::next_stale() {
    for (auto& [key, document] : documents) {
        (void)key;
        if (document.stale) {
            return &document;
        }
    }
    return nullptr;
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
    document->stale = true;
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
} // namespace crux::lsp
