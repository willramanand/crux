// The workspace index on the server side (editor-tooling-r3.md R3c.3, D245-D249): folders,
// freshness and the background refresh, then textDocument/references,
// textDocument/documentHighlight and workspace/symbol.
#include "server.hpp"

#include <cctype>
#include <unordered_map>

namespace crux::lsp {
namespace {
std::string lowered(std::string text) {
    for (auto& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}
// D248 ranks: 0 exact, 1 prefix, 2 substring, 3 subsequence (ASCII case folded); none: no match.
std::optional<int> match_rank(const std::string& name, const std::string& query) {
    if (query.empty()) {
        return 0;
    }
    const auto folded = lowered(name);
    if (folded == query) {
        return 0;
    }
    if (folded.starts_with(query)) {
        return 1;
    }
    if (folded.find(query) != std::string::npos) {
        return 2;
    }
    size_t at = 0;
    for (const char c : folded) {
        if (at < query.size() && c == query[at]) {
            ++at;
        }
    }
    return at == query.size() ? std::optional<int>(3) : std::nullopt;
}
// path_key needs a file-system call: once per distinct path string per request.
class Keys {
    std::unordered_map<std::string, std::string> keys;

  public:
    const std::string& operator()(const std::string& path) {
        auto found = keys.find(path);
        if (found == keys.end()) {
            found = keys.emplace(path, path_key(fs::path(path))).first;
        }
        return found->second;
    }
};
// Line indexes per file key for one response.
class Lines {
    std::unordered_map<std::string, std::unique_ptr<LineIndex>> lines;

  public:
    const LineIndex& operator()(const std::string& key, const std::string& text) {
        auto& slot = lines[key];
        if (!slot) {
            slot = std::make_unique<LineIndex>(text);
        }
        return *slot;
    }
};
} // namespace
void Server::workspace_changed() {
    ++workspace_generation;
    // Never earlier than a backoff make_room set (D345): a change only debounces.
    workspace_ready_at =
        std::max(workspace_ready_at, std::chrono::steady_clock::now() + workspace_debounce);
    if (in_flight && in_flight->workspace) {
        in_flight->cancel->store(true); // it read something that changed
    }
}
// D246: a build serves only the generation it was submitted at, and only while every open
// document is at the version it read (a second guard: every version change bumps the generation).
bool Server::workspace_fresh() const {
    if (!workspace || workspace->generation != workspace_generation ||
        workspace->versions.size() != documents.size()) {
        return false;
    }
    for (const auto& [key, document] : documents) {
        auto found = workspace->versions.find(key);
        if (found == workspace->versions.end() || found->second != document.version) {
            return false;
        }
    }
    return true;
}
void Server::submit_workspace(bool background) {
    auto job = std::make_shared<WorkspaceJob>();
    job->folders = folders;
    collect_overlays(*job->overlays);
    job->target = target;
    job->test_build = test_build;
    job->generation = workspace_generation;
    for (const auto& [key, document] : documents) {
        job->versions.emplace(key, document.version);
    }
    AnalysisJob work;
    work.ticket = ++tickets;
    work.workspace = std::move(job);
    in_flight =
        InFlight{work.ticket, "", workspace_generation, false, background, work.cancel, true};
    worker.submit(std::move(work));
}
// The index for the current generation, built now when needed; the wait can be cancelled by
// the served request (D212). Null without folders or when this generation's build failed.
std::shared_ptr<const WorkspaceIndex> Server::current_workspace() {
    if (folders.empty()) {
        return nullptr;
    }
    for (;;) {
        if (workspace_fresh()) {
            return workspace;
        }
        if (workspace_failed == workspace_generation) {
            return nullptr;
        }
        if (in_flight && !(in_flight->workspace && in_flight->generation == workspace_generation)) {
            // Another job: a document analysis reruns later, an outdated build is dropped.
            if (!in_flight->probing && !in_flight->workspace) {
                if (auto found = documents.find(in_flight->key); found != documents.end()) {
                    found->second.stale = true;
                }
            }
            in_flight->cancel->store(true);
            await(in_flight->ticket);
            continue;
        }
        if (!in_flight) {
            submit_workspace(false);
        }
        await(in_flight->ticket);
    }
}
// The background refresh (D246): with folders, an outdated index rebuilds once nothing changed
// for workspace_debounce; a failed generation waits for the next change.
bool Server::workspace_due(std::chrono::steady_clock::time_point now,
                           std::optional<std::chrono::steady_clock::time_point>& deadline) const {
    if (folders.empty() || workspace_fresh() || workspace_failed == workspace_generation) {
        return false;
    }
    if (workspace_ready_at <= now) {
        return true;
    }
    if (!deadline || workspace_ready_at < *deadline) {
        deadline = workspace_ready_at;
    }
    return false;
}
// initialize: workspaceFolders, else rootUri, else rootPath (file: URIs / paths only).
// `workspaceFolders: null` means no folder is open: nothing is indexed, no fallback.
void Server::set_folders(const Json& params) {
    std::vector<std::string> uris;
    std::optional<fs::path> root_path;
    const auto* list = params.get("workspaceFolders");
    if (list && list->is_null()) {
        // no folder open
    } else if (list && list->is_array()) {
        for (const auto& folder : list->items()) {
            if (const auto* uri = folder.is_object() ? folder.string_at("uri") : nullptr) {
                uris.push_back(*uri);
            }
        }
    } else if (const auto* uri = params.string_at("rootUri")) {
        uris.push_back(*uri);
    } else if (const auto* path = params.string_at("rootPath")) {
        root_path = fs::path(*path);
    }
    std::vector<fs::path> paths;
    for (const auto& uri : uris) {
        if (auto path = uri_path(uri)) {
            paths.push_back(*path);
        }
    }
    if (root_path) {
        paths.push_back(*root_path);
    }
    folders.clear();
    size_t dropped = 0;
    for (const auto& path : paths) {
        const auto folder = normal(path);
        if (std::find(folders.begin(), folders.end(), folder) != folders.end()) {
            continue;
        }
        if (folders.size() == max_workspace_folders) {
            ++dropped;
            continue;
        }
        folders.push_back(folder);
    }
    if (dropped) {
        show_message(2, "Crux language server: indexing the first " +
                            std::to_string(max_workspace_folders) + " workspace folders; " +
                            std::to_string(dropped) + " more are not indexed");
    }
}
void Server::did_change_workspace_folders(const Json& params) {
    const auto* event = params.get("event");
    if (!event || !event->is_object()) {
        return;
    }
    const auto each = [&](const char* name, auto&& action) {
        const auto* list = event->get(name);
        if (!list || !list->is_array()) {
            return;
        }
        for (const auto& folder : list->items()) {
            const auto* uri = folder.is_object() ? folder.string_at("uri") : nullptr;
            if (const auto path = uri ? uri_path(*uri) : std::nullopt) {
                action(normal(*path));
            }
        }
    };
    each("removed", [&](const fs::path& folder) { std::erase(folders, folder); });
    size_t dropped = 0;
    each("added", [&](const fs::path& folder) {
        if (std::find(folders.begin(), folders.end(), folder) != folders.end()) {
            return;
        }
        if (folders.size() == max_workspace_folders) {
            ++dropped;
            return;
        }
        folders.push_back(folder);
    });
    if (dropped) {
        show_message(2, "Crux language server: indexing the first " +
                            std::to_string(max_workspace_folders) + " workspace folders; " +
                            std::to_string(dropped) + " more are not indexed");
    }
    workspace_changed();
    if (folders.empty()) {
        workspace.reset();
    }
}
// D247: every site of `found`'s declaration, from `analysis` (the document's current version)
// and `index` (same open versions, D246), sorted by (file key, span) without duplicates.
std::vector<Server::Site> Server::declaration_sites(const Analysis& analysis,
                                                    const SymbolReference& found,
                                                    bool include_declaration,
                                                    const WorkspaceIndex* index) const {
    Keys keys;
    const auto target_key = keys(found.target);
    std::vector<Site> hits;
    std::unordered_map<std::string, const std::string*> texts;
    for (const auto& reference : analysis.index.references) {
        if (reference.declaration.start != found.declaration.start ||
            reference.declaration.end != found.declaration.end || reference.target.empty() ||
            keys(reference.target) != target_key) {
            continue;
        }
        const auto& file_key = keys(reference.file);
        const bool declaration = file_key == target_key &&
                                 reference.span.start == reference.declaration.start &&
                                 reference.span.end == reference.declaration.end;
        if (declaration && !include_declaration) {
            continue;
        }
        auto text = texts.find(reference.file);
        if (text == texts.end()) {
            text = texts.emplace(reference.file, unit_text(analysis, reference.file)).first;
        }
        if (text->second) {
            hits.push_back({file_key, reference.file, reference.span, text->second});
        }
    }
    if (index) {
        if (const auto* sites = index->sites(declaration_identity(target_key, found.declaration))) {
            for (const auto& site : *sites) {
                if (site.declaration && !include_declaration) {
                    continue;
                }
                const auto& file = index->files[site.file];
                hits.push_back({file.key, file.path, site.span, file.text.get()});
            }
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Site& a, const Site& b) {
        return std::tie(a.key, a.span.start, a.span.end) <
               std::tie(b.key, b.span.start, b.span.end);
    });
    hits.erase(std::unique(hits.begin(), hits.end(),
                           [](const Site& a, const Site& b) {
                               return a.key == b.key && a.span.start == b.span.start &&
                                      a.span.end == b.span.end;
                           }),
               hits.end());
    return hits;
}
Json Server::references(Document& document, const Json& params) {
    if (!current(document)) {
        return {};
    }
    const auto analysis = document.analysis; // held: waiting for the index may install another
    const LineIndex here(analysis->source->text);
    const auto offset = here.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    const auto found = resolve_at(*analysis, *offset);
    // IS1 C3: a requirement also lists every `fn T.m` meeting it (list, statement, foreign).
    const auto requirement = requirement_sites(*analysis, *offset, found ? &*found : nullptr);
    if (requirement.empty() &&
        (!found || found->target.empty() || found->declaration.end <= found->declaration.start)) {
        return {};
    }
    const auto* context = params.get("context");
    const auto* flag =
        context && context->is_object() ? context->get("includeDeclaration") : nullptr;
    const bool include_declaration = flag && flag->as_boolean();
    const auto index = current_workspace();
    std::vector<Site> hits;
    if (found && !found->target.empty() && found->declaration.end > found->declaration.start) {
        hits = declaration_sites(*analysis, *found, include_declaration, index.get());
    }
    for (size_t i = 0; i < requirement.size(); ++i) {
        const auto& where = requirement[i];
        const auto key = path_key(fs::path(where.file));
        const auto* text = unit_text(*analysis, where.file);
        const bool seen = std::any_of(hits.begin(), hits.end(), [&](const Site& hit) {
            return hit.key == key && hit.span.start == where.bytes.start;
        });
        if (!text || seen || (i == 0 && !include_declaration)) {
            continue; // [0] = the requirement's own declaration
        }
        hits.push_back({key, where.file, where.bytes, text});
    }
    if (hits.size() > max_references) {
        ++stats.truncated_responses;
        show_message(2, "textDocument/references: " + std::to_string(hits.size()) +
                            " results, showing the first " + std::to_string(max_references));
        hits.resize(max_references);
    }
    Lines lines;
    auto result = Json::array();
    for (const auto& hit : hits) {
        auto uri = path_uri(fs::path(hit.path));
        if (auto open = documents.find(hit.key); open != documents.end()) {
            uri = open->second.uri;
        }
        result.push(Json::object()
                        .set("uri", Json::string(std::move(uri)))
                        .set("range", lines(hit.key, *hit.text).range(hit.span, utf8)));
    }
    return result;
}
// D261, D282: the cursor on the `&` / `&mut` of a borrow highlights the loan's region: the borrow
// itself and every read of a holder that keeps it live (Read for a shared loan, Write for an
// exclusive one). Facts come from the last full borrow check; none -> the symbol highlight.
std::optional<Json> Server::loan_region(const Analysis& analysis, size_t offset,
                                        const LineIndex& lines) {
    const auto& text = analysis.source->text;
    const auto& tokens = analysis.layout.tokens;
    // The end of the borrow operator at `start`: `&`, or through the `mut` token of `&mut` /
    // `& mut` (parser tokens, so spacing between them does not matter).
    const auto operator_end = [&](size_t start, bool exclusive) {
        auto at = std::partition_point(tokens.begin(), tokens.end(), [&](const Token& token) {
            return token.span.start < start;
        });
        if (at == tokens.end() || at->span.start != start) {
            return start + 1;
        }
        if (exclusive && at + 1 != tokens.end() && at[1].kind == Token::Word &&
            at[1].text == "mut") {
            return at[1].span.end;
        }
        return at->span.end;
    };
    std::vector<Span> spans;
    bool mut = false;
    for (const auto& loan : analysis.facts.loans) {
        const auto start = loan.taken.start;
        if (loan.source->path != analysis.source->path || start >= text.size() ||
            text[start] != '&') {
            continue; // an implicit borrow of an argument has no `&` to point at
        }
        if (offset < start || offset >= operator_end(start, loan.mut)) { // `&mut` / `&`
            continue;
        }
        mut = mut || loan.mut;
        spans.push_back(loan.taken);
        spans.insert(spans.end(), loan.live.begin(), loan.live.end());
    }
    if (spans.empty()) {
        return std::nullopt;
    }
    std::sort(spans.begin(), spans.end(),
              [](Span a, Span b) { return std::tie(a.start, a.end) < std::tie(b.start, b.end); });
    spans.erase(std::unique(spans.begin(), spans.end(),
                            [](Span a, Span b) { return a.start == b.start && a.end == b.end; }),
                spans.end());
    if (spans.size() > max_references) {
        spans.resize(max_references);
    }
    auto result = Json::array();
    for (const auto span : spans) {
        result.push(Json::object()
                        .set("range", lines.range(span, utf8))
                        .set("kind", Json::number(mut ? 3 : 2))); // Write / Read
    }
    return result;
}
// The document's own sites of the declaration under the cursor (its analysis only).
Json Server::document_highlight(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    if (auto region = loan_region(*analysis, *offset, lines)) {
        return std::move(*region);
    }
    const auto found = resolve_at(*analysis, *offset);
    if (!found || found->target.empty() || found->declaration.end <= found->declaration.start) {
        return {};
    }
    Keys keys;
    const auto target_key = keys(found->target);
    std::vector<Span> spans;
    for (const auto& reference : analysis->index.references) {
        if (reference.file == analysis->source->path &&
            reference.declaration.start == found->declaration.start &&
            reference.declaration.end == found->declaration.end && !reference.target.empty() &&
            keys(reference.target) == target_key) {
            spans.push_back(reference.span);
        }
    }
    std::sort(spans.begin(), spans.end(),
              [](Span a, Span b) { return std::tie(a.start, a.end) < std::tie(b.start, b.end); });
    spans.erase(std::unique(spans.begin(), spans.end(),
                            [](Span a, Span b) { return a.start == b.start && a.end == b.end; }),
                spans.end());
    if (spans.size() > max_references) {
        ++stats.truncated_responses;
        show_message(2, "textDocument/documentHighlight: " + std::to_string(spans.size()) +
                            " results, showing the first " + std::to_string(max_references));
        spans.resize(max_references);
    }
    auto result = Json::array();
    for (const auto span : spans) {
        result.push(Json::object()
                        .set("range", lines.range(span, utf8))
                        .set("kind", Json::number(1))); // Text
    }
    return result;
}
// D248: declarations under the folders whose name matches the query, best rank first.
Json Server::workspace_symbols(const Json& params) {
    const auto query = lowered(*params.string_at("query"));
    const auto index = current_workspace();
    auto result = Json::array();
    if (!index) {
        return result;
    }
    std::vector<std::pair<int, size_t>> matches;
    for (size_t i = 0; i < index->symbols.size(); ++i) {
        if (const auto rank = match_rank(index->symbols[i].name, query)) {
            matches.emplace_back(*rank, i);
        }
    }
    const auto& symbols = index->symbols;
    std::sort(matches.begin(), matches.end(), [&](const auto& a, const auto& b) {
        const auto& x = symbols[a.second];
        const auto& y = symbols[b.second];
        return std::tie(a.first, x.name, x.container, index->files[x.file].key, x.span.start) <
               std::tie(b.first, y.name, y.container, index->files[y.file].key, y.span.start);
    });
    if (matches.size() > max_workspace_symbols) {
        ++stats.truncated_responses;
        show_message(2, "workspace/symbol: " + std::to_string(matches.size()) +
                            " results, showing the first " + std::to_string(max_workspace_symbols));
        matches.resize(max_workspace_symbols);
    }
    Lines lines;
    for (const auto& [rank, i] : matches) {
        (void)rank;
        const auto& symbol = symbols[i];
        const auto& file = index->files[symbol.file];
        auto uri = path_uri(fs::path(file.path));
        if (auto open = documents.find(file.key); open != documents.end()) {
            uri = open->second.uri;
        }
        result.push(
            Json::object()
                .set("name", Json::string(symbol.name))
                .set("kind", Json::number(symbol.kind))
                .set("location",
                     Json::object()
                         .set("uri", Json::string(std::move(uri)))
                         .set("range", lines(file.key, *file.text).range(symbol.span, utf8)))
                .set("containerName", Json::string(symbol.container)));
    }
    return result;
}
} // namespace crux::lsp
