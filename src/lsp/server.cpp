// Crux language server: bounded stdio transport, document store with overlays, frontend
// analysis without code generation, and editor requests answered from checker data.
#include "server.hpp"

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
void Server::pull(bool wait) {
    std::deque<Frame> frames;
    inbox.take(frames, wait);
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
    if (const auto* name = target_setting(params.get("initializationOptions"))) {
        if (const auto* selected = name->empty() ? &host_target() : find_target(*name)) {
            target = selected;
        } else {
            show_message(1, "unknown Crux target profile '" + *name + "'; using '" + target->name +
                                "'");
        }
    }
    initialized = true;
    auto sync = Json::object()
                    .set("openClose", Json::boolean(true))
                    .set("change", Json::number(2))
                    .set("save", Json::object().set("includeText", Json::boolean(false)));
    auto capabilities = Json::object()
                            .set("positionEncoding", Json::string(utf8 ? "utf-8" : "utf-16"))
                            .set("textDocumentSync", std::move(sync))
                            .set("hoverProvider", Json::boolean(true))
                            .set("definitionProvider", Json::boolean(true))
                            .set("documentSymbolProvider", Json::boolean(true))
                            .set("documentFormattingProvider", Json::boolean(true))
                            .set("documentRangeFormattingProvider", Json::boolean(true));
    return Json::object()
        .set("capabilities", std::move(capabilities))
        .set("serverInfo", Json::object()
                               .set("name", Json::string("crux-lsp"))
                               .set("version", Json::string(CRUX_COMPILER_VERSION)));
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
    static const std::set<std::string> document_requests = {
        "textDocument/hover", "textDocument/definition", "textDocument/documentSymbol",
        "textDocument/formatting", "textDocument/rangeFormatting"};
    if (!document_requests.contains(method)) {
        send(error_response(id, MethodNotFound, "unsupported request: " + method));
        return;
    }
    auto* document = find(&params);
    if (!document) {
        send(error_response(id, InvalidParams, "textDocument is not open"));
        return;
    }
    Json result;
    if (method == "textDocument/hover") {
        result = hover(*document, params);
    } else if (method == "textDocument/definition") {
        result = definition(*document, params);
    } else if (!document->refused.empty()) {
        result = Json{};
    } else if (method == "textDocument/documentSymbol") {
        result = document_symbols(*document);
    } else if (method == "textDocument/formatting") {
        result = formatting(*document);
    } else {
        result = range_formatting(*document, params);
    }
    // A cancellation that arrived during the work still wins; never send both.
    if (take_cancellation(id)) {
        send(error_response(id, RequestCancelled, "request cancelled"));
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
        mark_all_stale();
    } else if (method == "workspace/didChangeConfiguration") {
        did_change_configuration(params);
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
    while (!exit_code) {
        pull(false);
        if (pending.empty()) {
            if (initialized && !shutting_down) {
                if (auto* document = next_stale()) {
                    try {
                        run_analysis(*document);
                    } catch (const std::exception& error) {
                        document->stale = false;
                        log(std::string("analysis failed: ") + error.what());
                    }
                    continue;
                }
            }
            pull(true);
            continue;
        }
        auto item = std::move(pending.front());
        pending.pop_front();
        try {
            dispatch(item);
        } catch (const std::exception& error) {
            log(std::string("internal error: ") + error.what());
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
