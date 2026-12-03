// Crux language server: bounded stdio transport, document store with overlays, frontend
// analysis without code generation, and editor requests answered from checker data.
#include "server.hpp"

#include "frontend_cx/bridge.hpp"

namespace crux::lsp {
// Only ids a request may carry (integer, or a string of at most 256 bytes) are remembered;
// any other id could never match, and long ones would hold up to 4096 x 16 MiB.
void Server::remember_cancellation(const Json& id) {
    if (!(id.integer() || (id.is_string() && id.text().size() <= max_cancel_id_bytes))) {
        return;
    }
    auto key = id.dump();
    if (cancelled.insert(key).second) {
        cancelled_order.push_back(std::move(key));
        if (cancelled_order.size() > max_remembered_cancellations) {
            cancelled.erase(cancelled_order.front());
            cancelled_order.pop_front();
        }
    }
}
// Absorbs arrived frames; cancellations take effect immediately, ahead of queue order.
void Server::pull(bool wait, std::optional<std::chrono::steady_clock::time_point> deadline) {
    std::deque<Frame> frames;
    inbox.take(frames, wait, deadline);
    for (auto& frame : frames) {
        Pending item;
        item.cost = frame_cost(frame);
        item.eof = frame.eof;
        item.fatal = std::move(frame.fatal);
        if (!item.eof && item.fatal.empty()) {
            try {
                item.message = parse_json(frame.body);
            } catch (const JsonError& error) {
                item.error = error.what();
            }
            if (item.message.is_object()) {
                const auto* method = item.message.string_at("method");
                if (method && *method == "$/cancelRequest") {
                    if (const auto* params = item.message.get("params")) {
                        if (const auto* id = params->get("id")) {
                            remember_cancellation(*id);
                        }
                    }
                    inbox.release(item.cost);
                    continue;
                }
            }
        }
        pending.push_back(std::move(item));
    }
}
bool Server::take_cancellation(const Json& id) {
    pull(false);
    auto key = id.dump();
    if (!cancelled.erase(key)) {
        return false;
    }
    std::erase(cancelled_order, key);
    return true;
}
bool Server::change_pending(const std::string& uri) const {
    for (const auto& item : pending) {
        const auto* method = item.message.string_at("method");
        if (!method || *method != "textDocument/didChange") {
            continue;
        }
        const auto* params = item.message.get("params");
        const auto* document = params ? params->get("textDocument") : nullptr;
        const auto* changed = document ? document->string_at("uri") : nullptr;
        if (changed && *changed == uri) {
            return true;
        }
    }
    return false;
}
Json Server::initialize(const Json& params) {
    bool offers_utf8 = false;
    if (const auto* capabilities = params.get("capabilities")) {
        if (const auto* general = capabilities->get("general")) {
            if (const auto* encodings = general->get("positionEncodings")) {
                for (const auto& encoding : encodings->items()) {
                    offers_utf8 =
                        offers_utf8 || (encoding.is_string() && encoding.text() == "utf-8");
                }
            }
        }
    }
    utf8 = offers_utf8;
    snippets = false;
    if (const auto* capabilities = params.get("capabilities")) {
        const auto* document = capabilities->get("textDocument");
        const auto* completion = document ? document->get("completion") : nullptr;
        const auto* item = completion ? completion->get("completionItem") : nullptr;
        const auto* support = item ? item->get("snippetSupport") : nullptr;
        snippets = support && support->as_boolean();
        const auto* client = capabilities->get("workspace");
        const auto* watched = client ? client->get("didChangeWatchedFiles") : nullptr;
        const auto* dynamic = watched ? watched->get("dynamicRegistration") : nullptr;
        watch_files = dynamic && dynamic->as_boolean();
        const auto* hints = client ? client->get("inlayHint") : nullptr;
        const auto* refresh = hints ? hints->get("refreshSupport") : nullptr;
        hint_refresh = refresh && refresh->as_boolean();
        const auto* workspace_edit = client ? client->get("workspaceEdit") : nullptr;
        const auto* versioned = workspace_edit ? workspace_edit->get("documentChanges") : nullptr;
        document_changes = versioned && versioned->as_boolean();
        const auto* published = document ? document->get("publishDiagnostics") : nullptr;
        const auto* described = published ? published->get("codeDescriptionSupport") : nullptr;
        code_descriptions = described && described->as_boolean();
    }
    apply_hint_settings(params.get("initializationOptions"));
    if (const auto* name = target_setting(params.get("initializationOptions"))) {
        if (const auto* selected = name->empty() ? &host_target() : find_target(*name)) {
            target = selected;
        } else {
            show_message(1, "unknown Crux target profile '" + *name + "'; using '" + target->name +
                                "'");
        }
    }
    testing = testing_setting(params.get("initializationOptions"));
    // D341: initializationOptions `crux.prewarm` (nested) overrides the default (off when testing).
    {
        const auto* options = params.get("initializationOptions");
        const auto* crux = options && options->is_object() ? options->get("crux") : nullptr;
        const auto* value = crux && crux->is_object() ? crux->get("prewarm") : nullptr;
        prewarm = value && value->is_boolean() ? value->as_boolean() : !testing;
        // D343: test-only lower semantic token cap, crux.semanticTokenCap in
        // [1, max_semantic_tokens], read only with crux.testing (the cap test's time).
        const auto cap = testing && crux && crux->is_object() ? crux->integer_at("semanticTokenCap")
                                                              : std::optional<int64_t>{};
        semantic_token_cap = cap && *cap >= 1 && static_cast<uint64_t>(*cap) <= max_semantic_tokens
                                 ? static_cast<size_t>(*cap)
                                 : max_semantic_tokens;
    }
    set_folders(params);
    initialized = true;
    auto sync = Json::object()
                    .set("openClose", Json::boolean(true))
                    .set("change", Json::number(2))
                    .set("save", Json::object().set("includeText", Json::boolean(false)));
    auto capabilities =
        Json::object()
            .set("positionEncoding", Json::string(utf8 ? "utf-8" : "utf-16"))
            .set("textDocumentSync", std::move(sync))
            .set("hoverProvider", Json::boolean(true))
            .set("definitionProvider", Json::boolean(true))
            .set("typeDefinitionProvider", Json::boolean(true))
            .set("completionProvider",
                 Json::object()
                     .set("triggerCharacters",
                          Json::array().push(Json::string(".")).push(Json::string(":")))
                     .set("resolveProvider", Json::boolean(false)))
            .set("signatureHelpProvider",
                 Json::object()
                     .set("triggerCharacters",
                          Json::array().push(Json::string("(")).push(Json::string(",")))
                     .set("retriggerCharacters", Json::array().push(Json::string(","))))
            .set("foldingRangeProvider", Json::boolean(true))
            .set("selectionRangeProvider", Json::boolean(true))
            .set("documentSymbolProvider", Json::boolean(true))
            .set("documentFormattingProvider", Json::boolean(true))
            .set("documentRangeFormattingProvider", Json::boolean(true))
            .set("referencesProvider", Json::boolean(true))
            .set("documentHighlightProvider", Json::boolean(true))
            .set("workspaceSymbolProvider", Json::boolean(true))
            .set("renameProvider", Json::object().set("prepareProvider", Json::boolean(true)))
            .set("semanticTokensProvider",
                 Json::object()
                     .set("legend", semantic_tokens_legend())
                     .set("range", Json::boolean(true))
                     .set("full", Json::object().set("delta", Json::boolean(true))))
            .set("inlayHintProvider", Json::object().set("resolveProvider", Json::boolean(false)))
            .set("callHierarchyProvider", Json::boolean(true))
            .set(
                "codeActionProvider",
                Json::object().set("codeActionKinds", Json::array().push(Json::string("quickfix"))))
            .set("workspace",
                 Json::object().set("workspaceFolders",
                                    Json::object()
                                        .set("supported", Json::boolean(true))
                                        .set("changeNotifications", Json::boolean(true))));
    return Json::object()
        .set("capabilities", std::move(capabilities))
        .set("serverInfo",
             Json::object()
                 .set("name", Json::string(invoked_as_legacy_crux() ? "crux-lsp" : "clynx-lsp"))
                 .set("version", Json::string(CRUX_COMPILER_VERSION)));
}
namespace {
// What a request's params must hold before its handler runs (security: every method declares
// its schema here; positions are then read through LineIndex::offset, URIs through uri_path).
enum class ParamShape {
    None,      // anything (unused)
    Document,  // textDocument.uri: string
    Position,  // + position: {line, character}
    Range,     // + range: {start, end} positions
    Positions, // + positions: [position], at most max_selection_positions (D236)
    Query,     // query: string of at most max_workspace_query_bytes (no textDocument)
    Rename,    // Position + newName: string of at most max_rename_name_bytes
    Item,      // item: {uri: string, selectionRange: {start, end}} (no textDocument)
};
bool valid_position(const Json* position) {
    if (!position || !position->is_object()) {
        return false;
    }
    for (const auto* key : {"line", "character"}) {
        const auto value = position->integer_at(key);
        if (!value || *value < 0 || *value > max_position_value) {
            return false;
        }
    }
    return true;
}
std::string params_problem(ParamShape shape, const Json& params) {
    if (shape == ParamShape::None) {
        return {};
    }
    if (shape == ParamShape::Query) {
        const auto* query = params.string_at("query");
        if (!query || query->size() > max_workspace_query_bytes) {
            return "params.query must be a string of at most " +
                   std::to_string(max_workspace_query_bytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Item) {
        const auto* item = params.get("item");
        const auto* range = item && item->is_object() ? item->get("selectionRange") : nullptr;
        if (!item || !item->is_object() || !item->string_at("uri") || !range ||
            !range->is_object() || !valid_position(range->get("start")) ||
            !valid_position(range->get("end"))) {
            return "params.item must hold uri: string and selectionRange: {start, end}";
        }
        return {};
    }
    const auto* document = params.get("textDocument");
    if (!document || !document->is_object() || !document->string_at("uri")) {
        return "params.textDocument.uri must be a string";
    }
    if ((shape == ParamShape::Position || shape == ParamShape::Rename) &&
        !valid_position(params.get("position"))) {
        return "params.position must be {line, character} with integers 0 .. 2^31 - 1";
    }
    if (shape == ParamShape::Rename) {
        const auto* name = params.string_at("newName");
        if (!name || name->size() > max_rename_name_bytes) {
            return "params.newName must be a string of at most " +
                   std::to_string(max_rename_name_bytes) + " bytes";
        }
        return {};
    }
    if (shape == ParamShape::Positions) {
        const auto* positions = params.get("positions");
        if (!positions || !positions->is_array() ||
            positions->items().size() > max_selection_positions) {
            return "params.positions must be an array of at most " +
                   std::to_string(max_selection_positions) + " positions";
        }
        for (const auto& position : positions->items()) {
            if (!valid_position(&position)) {
                return "params.positions must hold {line, character} with integers 0 .. 2^31 - 1";
            }
        }
    }
    if (shape == ParamShape::Range) {
        const auto* range = params.get("range");
        if (!range || !range->is_object() || !valid_position(range->get("start")) ||
            !valid_position(range->get("end"))) {
            return "params.range must be {start, end} positions with integers 0 .. 2^31 - 1";
        }
    }
    return {};
}
// A method name echoed in an error, cut on a UTF-8 boundary.
std::string echoed(const std::string& method) {
    if (method.size() <= max_echoed_method_bytes) {
        return method;
    }
    size_t cut = max_echoed_method_bytes;
    while (cut > 0 && (static_cast<unsigned char>(method[cut]) & 0xc0) == 0x80) {
        --cut;
    }
    return method.substr(0, cut) + "...";
}
// The first `budget` nodes of a DocumentSymbol tree in preorder; children of a kept node that
// do not fit are dropped.
Json first_symbols(const Json& symbols, size_t& budget) {
    auto kept = Json::array();
    for (const auto& symbol : symbols.items()) {
        if (budget == 0) {
            break;
        }
        --budget;
        auto copy = Json::object();
        for (const auto& [key, value] : symbol.members()) {
            copy.set(key, key == "children" ? first_symbols(value, budget) : value);
        }
        kept.push(std::move(copy));
    }
    return kept;
}
size_t count_symbols(const Json& symbols) {
    size_t total = 0;
    for (const auto& symbol : symbols.items()) {
        total += 1;
        if (const auto* children = symbol.get("children"); children && children->is_array()) {
            total += count_symbols(*children);
        }
    }
    return total;
}
} // namespace

// One row per request method after the lifecycle (initialize / shutdown): its params schema,
// its response cap, and whether a refused document (over a bound) still answers.
struct Server::RequestSpec {
    std::string_view method;
    ParamShape params = ParamShape::None;
    size_t max_symbols = 0;       // response cap on a DocumentSymbol tree; 0 = not a list
    bool answers_refused = false; // false: a refused document answers null
    bool testing_only = false;    // D216: unknown (-32601) unless crux.testing was set
    Json (*document_handler)(Server&, Document&, const Json&) = nullptr;
    Json (*handler)(Server&, const Json&) = nullptr; // no document
};
const std::vector<Server::RequestSpec>& Server::request_table() {
    static const std::vector<RequestSpec> table = {
        {.method = "textDocument/hover",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler = [](Server& server, Document& document,
                                const Json& params) { return server.hover(document, params); }},
        {.method = "textDocument/definition",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.definition(document, params);
             }},
        {.method = "textDocument/typeDefinition",
         .params = ParamShape::Position,
         .answers_refused = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.type_definition(document, params);
             }},
        {.method = "textDocument/completion",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.completion(document, params);
             }},
        {.method = "textDocument/signatureHelp",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.signature_help(document, params);
             }},
        {.method = "textDocument/foldingRange",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.folding_ranges(document); }},
        {.method = "textDocument/selectionRange",
         .params = ParamShape::Positions,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.selection_ranges(document, params);
             }},
        {.method = "textDocument/documentSymbol",
         .params = ParamShape::Document,
         .max_symbols = max_document_symbols,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.document_symbols(document); }},
        {.method = "textDocument/formatting",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.formatting(document); }},
        {.method = "textDocument/rangeFormatting",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.range_formatting(document, params);
             }},
        {.method = "textDocument/references",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.references(document, params);
             }},
        {.method = "textDocument/documentHighlight",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.document_highlight(document, params);
             }},
        {.method = "textDocument/prepareRename",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.prepare_rename(document, params);
             }},
        {.method = "textDocument/rename",
         .params = ParamShape::Rename,
         .document_handler = [](Server& server, Document& document,
                                const Json& params) { return server.rename(document, params); }},
        {.method = "textDocument/semanticTokens/full",
         .params = ParamShape::Document,
         .document_handler = [](Server& server, Document& document,
                                const Json&) { return server.semantic_tokens_full(document); }},
        {.method = "textDocument/semanticTokens/full/delta",
         .params = ParamShape::Document,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.semantic_tokens_delta(document, params);
             }},
        {.method = "textDocument/semanticTokens/range",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.semantic_tokens_range(document, params);
             }},
        {.method = "textDocument/inlayHint",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.inlay_hints(document, params);
             }},
        {.method = "textDocument/codeAction",
         .params = ParamShape::Range,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.code_actions(document, params);
             }},
        {.method = "textDocument/prepareCallHierarchy",
         .params = ParamShape::Position,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.prepare_call_hierarchy(document, params);
             }},
        {.method = "callHierarchy/incomingCalls",
         .params = ParamShape::Item,
         .handler = [](Server& server,
                       const Json& params) { return server.call_hierarchy(params, true); }},
        {.method = "callHierarchy/outgoingCalls",
         .params = ParamShape::Item,
         .handler = [](Server& server,
                       const Json& params) { return server.call_hierarchy(params, false); }},
        {.method = "workspace/symbol",
         .params = ParamShape::Query,
         .handler = [](Server& server,
                       const Json& params) { return server.workspace_symbols(params); }},
        {.method = "crux/stats",
         .testing_only = true,
         .handler = [](Server& server, const Json& params) { return server.stats_result(params); }},
        {.method = "crux/dumpAnalysis",
         .params = ParamShape::Document,
         .testing_only = true,
         .document_handler =
             [](Server& server, Document& document, const Json& params) {
                 return server.dump_analysis(document, params);
             }},
    };
    return table;
}
Json Server::capped(const RequestSpec& spec, Json result) {
    if (!spec.max_symbols || !result.is_array()) {
        return result;
    }
    const auto total = count_symbols(result);
    if (total <= spec.max_symbols) {
        return result;
    }
    size_t budget = spec.max_symbols;
    ++stats.truncated_responses;
    show_message(2, std::string(spec.method) + ": " + std::to_string(total) +
                        " results, showing the first " + std::to_string(spec.max_symbols));
    return first_symbols(result, budget);
}
Json Server::stats_result(const Json&) {
    auto requests = Json::object();
    for (const auto& [method, count] : stats.requests) {
        requests.set(method, Json::number(count));
    }
    size_t analyzed = 0;
    for (const auto& [key, document] : documents) {
        analyzed += document.analysis ? 1 : 0;
    }
    auto fallbacks = Json::object();
    for (const auto& [reason, count] : stats.fallbacks) {
        fallbacks.set(reason, Json::number(count));
    }
    int64_t manual_walks = 0;
    {
        const std::lock_guard guard(manual_lock);
        manual_walks = manual_lookups;
    }
    auto probe_fallbacks = Json::object();
    for (const auto& [reason, count] : stats.probe_fallbacks) {
        probe_fallbacks.set(reason, Json::number(count));
    }
    return Json::object()
        .set("finished_analyses", Json::number(stats.finished_analyses))
        .set("full_analyses", Json::number(stats.full_analyses))
        .set("incremental_analyses", Json::number(stats.incremental_analyses))
        .set("units_rechecked", Json::number(stats.units_rechecked))
        .set("fallbacks", std::move(fallbacks))
        .set("interned_type_name_bytes", Json::number(stats.interned_type_name_bytes))
        .set("analyses_started", Json::number(stats.analyses_started))
        .set("cancelled_analyses", Json::number(stats.cancelled_analyses))
        .set("project_resolutions", Json::number(project_resolutions()))
        .set("manual_lookups", Json::number(manual_walks))
        .set("analysis_holds", Json::number(analysis_holds()))
        .set("analyzing", Json::boolean(in_flight.has_value()))
        .set("position_indexes", Json::number(stats.position_indexes))
        .set("hint_references", Json::number(stats.hint_references))
        .set("truncated_responses", Json::number(stats.truncated_responses))
        .set("probe_analyses", Json::number(stats.probe_analyses))
        .set("probe_hits", Json::number(stats.probe_hits))
        .set("probe_rechecks", Json::number(stats.probe_rechecks))
        .set("probe_body_rechecks", Json::number(stats.probe_body_rechecks))
        .set("probe_disk_trusted", Json::number(stats.probe_disk_trusted))
        .set("probe_fallbacks", std::move(probe_fallbacks))
        .set("prewarms", Json::number(stats.prewarms))
        .set("prewarms_kept", Json::number(stats.prewarms_kept))
        .set("prewarms_cancelled", Json::number(stats.prewarms_cancelled))
        .set("workspace_builds", Json::number(stats.workspace_builds))
        .set("cancelled_workspace_builds", Json::number(stats.cancelled_workspace_builds))
        .set("workspace_holds", Json::number(stats.workspace_holds))
        .set("workspace_programs", Json::number(stats.workspace_programs))
        .set("workspace_files", Json::number(stats.workspace_files))
        .set("workspace_fresh", Json::boolean(workspace_fresh()))
        .set("requests", std::move(requests))
        .set("open_documents", Json::number(static_cast<int64_t>(documents.size())))
        .set("analyzed_documents", Json::number(static_cast<int64_t>(analyzed)))
        .set("open_bytes", Json::number(static_cast<int64_t>(open_bytes())));
}
void Server::request(const Json& id, const std::string& method, const Json& params) {
    if (method == "initialize") {
        if (initialized) {
            send(error_response(id, InvalidRequest, "server is already initialized"));
            return;
        }
        send(result_response(id, initialize(params)));
        return;
    }
    if (!initialized) {
        send(error_response(id, ServerNotInitialized, "server is not initialized"));
        return;
    }
    if (shutting_down) {
        send(error_response(id, InvalidRequest, "server is shutting down"));
        return;
    }
    if (method == "shutdown") {
        shutting_down = true;
        send(result_response(id, Json{}));
        return;
    }
    const auto& table = request_table();
    const auto spec = std::find_if(table.begin(), table.end(), [&](const RequestSpec& entry) {
        return entry.method == method && (!entry.testing_only || testing);
    });
    // A cancellation that arrived meanwhile wins over an error reply too; never send both.
    const auto reply_error = [&](int code, const std::string& message) {
        if (take_cancellation(id)) {
            send(error_response(id, RequestCancelled, "request cancelled"));
            return;
        }
        send(error_response(id, code, message));
    };
    if (spec == table.end()) {
        reply_error(MethodNotFound, "unsupported request: " + echoed(method));
        return;
    }
    if (const auto problem = params_problem(spec->params, params); !problem.empty()) {
        reply_error(InvalidParams, problem);
        return;
    }
    Json result;
    failure.reset();
    if (spec->handler) {
        ++stats.requests[method]; // dispatched requests only
        serving = &id;            // workspace/symbol may wait for the index
        try {
            result = spec->handler(*this, params);
        } catch (const Interrupted&) { // NOLINT(bugprone-empty-catch): answered below
        } catch (...) {
            serving = nullptr;
            throw;
        }
        serving = nullptr;
    } else {
        auto* document = find(&params);
        if (!document) {
            reply_error(InvalidParams, "textDocument is not open");
            return;
        }
        ++stats.requests[method];
        // D237: spelled by the document's own plan; current() rebinds after a re-analysis.
        const PackageSpellingScope spelling(document->analysis ? document->analysis->spellings
                                                               : nullptr);
        if (document->refused.empty() || spec->answers_refused) {
            // D212: waits for the worker inside the handler can be cancelled by this id.
            serving = &id;
            try {
                result = capped(*spec, spec->document_handler(*this, *document, params));
            } catch (const Interrupted&) { // NOLINT(bugprone-empty-catch): answered below
            } catch (...) {
                serving = nullptr;
                throw;
            }
            serving = nullptr;
        }
    }
    // A cancellation that arrived during the work still wins; never send both.
    if (take_cancellation(id)) {
        send(error_response(id, RequestCancelled, "request cancelled"));
        return;
    }
    if (failure) {
        auto [code, message] = std::move(*failure);
        failure.reset();
        send(error_response(id, code, message));
        return;
    }
    send(result_response(id, std::move(result)));
}
void Server::notify(const std::string& method, const Json& params) {
    if (method == "exit") {
        exit_code = shutting_down ? 0 : 1;
        return;
    }
    if (!initialized || shutting_down) {
        return;
    }
    if (method == "textDocument/didOpen") {
        did_open(params);
    } else if (method == "textDocument/didChange") {
        did_change(params);
    } else if (method == "textDocument/didClose") {
        did_close(params);
    } else if (method == "textDocument/didSave") {
        // A save is the fallback for clients without file watchers (D239): resolve again.
        forget_project_contexts();
        forget_bases(); // D241: the saved file's importers' stamps may predate the write
        mark_all_stale();
    } else if (method == "workspace/didChangeConfiguration") {
        did_change_configuration(params);
    } else if (method == "workspace/didChangeWatchedFiles") {
        did_change_watched_files(params);
    } else if (method == "workspace/didChangeWorkspaceFolders") {
        did_change_workspace_folders(params);
    } else if (method == "initialized") {
        register_watchers();
    }
    // `initialized`, `$/` notifications and unknown notifications need no action.
}
void Server::dispatch(Pending& item) {
    if (item.eof) {
        exit_code = shutting_down ? 0 : 1;
        return;
    }
    if (!item.fatal.empty()) {
        log("protocol error: " + item.fatal + "; exiting");
        exit_code = exit_protocol_error;
        return;
    }
    if (!item.error.empty()) {
        send(error_response(Json{}, ParseError, "invalid JSON: " + item.error));
        return;
    }
    const auto& message = item.message;
    const auto* method = message.is_object() ? message.get("method") : nullptr;
    const auto* id = message.is_object() ? message.get("id") : nullptr;
    if (id && !id->is_string() && !id->integer()) {
        send(error_response(Json{}, InvalidRequest, "request id must be an integer or string"));
        return;
    }
    if (!method || !method->is_string()) {
        if (!id || !message.is_object()) {
            send(error_response(Json{}, InvalidRequest, "message is not a JSON-RPC request"));
        }
        return; // responses to server requests are not expected; ignore them
    }
    static const Json empty = Json::object();
    const auto* params = message.get("params");
    const auto& arguments = params && params->is_object() ? *params : empty;
    if (!id) {
        notify(method->text(), arguments);
        return;
    }
    if (take_cancellation(*id)) {
        send(error_response(*id, RequestCancelled, "request cancelled"));
        return;
    }
    request(*id, method->text(), arguments);
}
int Server::run() {
    frontend_cx::install_recheck();
    while (!exit_code) {
        pull(false);
        if (collect()) {
            continue;
        }
        if (pending.empty()) {
            // Background analysis (D212): one job at a time, own edits first, dependents after
            // their debounce; the wait ends at a frame, a finished job or that debounce.
            std::optional<std::chrono::steady_clock::time_point> deadline;
            if (initialized && !shutting_down && !in_flight) {
                const auto now = std::chrono::steady_clock::now();
                if (auto* document = next_stale(now, deadline)) {
                    submit(*document);
                    continue;
                }
                // Then the active document's probe base (D341): its first completion's.
                bool backed_off = false;
                if (submit_prewarm(now, deadline, backed_off)) {
                    continue;
                }
                // Then the workspace index (D246), once documents are analyzed; a backed-off
                // prewarm holds it (D345): the requests that backed it off would cancel it too.
                if (workspace_due(now, deadline)) {
                    if (!backed_off) {
                        submit_workspace(true);
                        continue;
                    }
                    ++stats.workspace_holds;
                }
            }
            pull(true, deadline);
            continue;
        }
        auto item = std::move(pending.front());
        pending.pop_front();
        try {
            dispatch(item);
        } catch (const std::exception& error) {
            log(std::string("internal error: ") + error.what());
            if (transport_hooks.internal_error) {
                transport_hooks.internal_error(error.what());
            }
            const auto* id = item.message.is_object() ? item.message.get("id") : nullptr;
            if (id && item.message.get("method")) {
                send(error_response(*id, -32603, std::string("internal error: ") + error.what()));
            }
        }
        inbox.release(item.cost);
    }
    return *exit_code;
}
int run_language_server(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument != "--stdio") {
            std::fprintf(stderr, "crux lsp: unsupported option '%s'; usage: crux lsp [--stdio]\n",
                         argv[i]);
            return 1;
        }
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    set_error_limit(max_document_errors);
    Inbox inbox;
    std::thread reader(read_messages, std::ref(inbox));
    reader.detach();
    int code = 1;
    try {
        code = Server(inbox).run();
    } catch (const std::exception& error) {
        log(std::string("fatal error: ") + error.what());
    }
    std::fflush(stdout);
    std::fflush(stderr);
    // The reader may still block on stdin; leave without joining or running destructors.
    std::_Exit(code);
}
} // namespace crux::lsp
