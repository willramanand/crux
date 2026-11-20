// Crux language server: bounded stdio transport, document store with overlays, frontend
// analysis without code generation, and editor requests answered from checker data.
#include "config.hpp"
#include "formatter.hpp"
#include "lsp.hpp"
#include "lsp_json.hpp"
#include "project.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace crux::lsp {
namespace {
namespace fs = std::filesystem;
namespace cp = crux::project;

constexpr size_t max_message_bytes = size_t{16} * 1024 * 1024;
constexpr size_t max_header_bytes = 8192;
constexpr size_t max_document_bytes = size_t{4} * 1024 * 1024;
constexpr size_t max_open_documents = 256;
constexpr size_t max_open_bytes = size_t{64} * 1024 * 1024;
constexpr size_t max_content_changes = 1024;
constexpr size_t max_queued_bytes = size_t{64} * 1024 * 1024;
constexpr size_t max_remembered_cancellations = 4096;
constexpr size_t max_cancel_id_bytes = 256;
// Diagnostics per document before the E0002 cutoff note (editor-tooling-r3.md D204; the CLI
// keeps --error-limit, default 32).
constexpr size_t max_document_errors = 1000;
constexpr int exit_protocol_error = 2;

// ---------------------------------------------------------------------------------------------
// Transport: a reader thread frames stdin messages; the main thread owns all output.

struct Frame {
    std::string body;
    bool eof = false;
    std::string fatal;
};
// What a frame counts against max_queued_bytes: its body plus a fixed per-message share, so a
// flood of empty frames is bounded too.
size_t frame_cost(const Frame& frame) {
    return frame.body.size() + 256;
}
// Frames stay charged from arrival until the server has dispatched them (release), not merely
// taken them: the server's own pending queue counts against the same bound, so the reader stops
// reading stdin while dispatch lags behind.
class Inbox {
    std::mutex mutex;
    std::condition_variable ready, room;
    std::deque<Frame> frames;
    size_t bytes = 0;

  public:
    void push(std::vector<Frame> batch) {
        std::unique_lock lock(mutex);
        room.wait(lock, [&] { return bytes < max_queued_bytes; });
        for (auto& frame : batch) {
            bytes += frame_cost(frame);
            frames.push_back(std::move(frame));
        }
        ready.notify_all();
    }
    // Moves every queued frame into `out`; with `wait`, blocks until at least one is queued.
    void take(std::deque<Frame>& out, bool wait) {
        std::unique_lock lock(mutex);
        if (wait) {
            ready.wait(lock, [&] { return !frames.empty(); });
        }
        while (!frames.empty()) {
            out.push_back(std::move(frames.front()));
            frames.pop_front();
        }
    }
    // Returns the charge of frames the server has finished with.
    void release(size_t cost) {
        std::lock_guard lock(mutex);
        bytes -= cost;
        room.notify_all();
    }
};
size_t read_input(char* buffer, size_t size) {
#ifdef _WIN32
    const int count = _read(0, buffer, static_cast<unsigned>(size));
#else
    const auto count = ::read(0, buffer, size);
#endif
    return count > 0 ? static_cast<size_t>(count) : 0;
}
std::string lower_ascii(std::string text) {
    for (auto& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}
std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}
// Returns the body length declared by one header section, or an error message.
std::variant<size_t, std::string> content_length(const std::string& headers) {
    std::optional<size_t> length;
    size_t start = 0;
    while (start < headers.size()) {
        auto end = headers.find("\r\n", start);
        if (end == std::string::npos) {
            end = headers.size();
        }
        const auto line = headers.substr(start, end - start);
        start = end + 2;
        const auto colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            return std::string("malformed header line");
        }
        const auto name = lower_ascii(trim(line.substr(0, colon)));
        const auto value = trim(line.substr(colon + 1));
        if (name != "content-length") {
            continue;
        }
        if (length) {
            return std::string("duplicate Content-Length header");
        }
        if (value.empty() || value.size() > 12 ||
            value.find_first_not_of("0123456789") != std::string::npos) {
            return std::string("invalid Content-Length value");
        }
        const auto parsed = std::stoull(value);
        if (parsed > max_message_bytes) {
            return "Content-Length " + value + " exceeds the 16 MiB message limit";
        }
        length = static_cast<size_t>(parsed);
    }
    if (!length) {
        return std::string("missing Content-Length header");
    }
    return *length;
}
void read_messages(Inbox& inbox) {
    try {
        std::string buffer;
        std::array<char, 65536> chunk{};
        while (true) {
            const auto count = read_input(chunk.data(), chunk.size());
            if (count == 0) {
                inbox.push({Frame{{}, true, {}}});
                return;
            }
            buffer.append(chunk.data(), count);
            std::vector<Frame> batch;
            std::string fatal;
            while (true) {
                const auto header_end = buffer.find("\r\n\r\n");
                if (header_end == std::string::npos) {
                    if (buffer.size() > max_header_bytes) {
                        fatal = "header section exceeds 8192 bytes";
                    }
                    break;
                }
                if (header_end > max_header_bytes) {
                    fatal = "header section exceeds 8192 bytes";
                    break;
                }
                const auto length = content_length(buffer.substr(0, header_end));
                if (const auto* error = std::get_if<std::string>(&length)) {
                    fatal = *error;
                    break;
                }
                const auto total = header_end + 4 + std::get<size_t>(length);
                if (buffer.size() < total) {
                    break;
                }
                batch.push_back({buffer.substr(header_end + 4, total - header_end - 4), false, {}});
                buffer.erase(0, total);
            }
            if (!fatal.empty()) {
                batch.push_back({{}, false, fatal});
                inbox.push(std::move(batch));
                return;
            }
            if (!batch.empty()) {
                inbox.push(std::move(batch));
            }
        }
    } catch (...) {
        try {
            inbox.push({Frame{{}, false, "transport failure"}});
        } catch (...) {
            std::_Exit(exit_protocol_error);
        }
    }
}
void send(const Json& message) {
    const auto body = message.dump();
    const auto header = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    std::fwrite(header.data(), 1, header.size(), stdout);
    std::fwrite(body.data(), 1, body.size(), stdout);
    std::fflush(stdout);
}
void log(const std::string& message) {
    std::fprintf(stderr, "crux lsp: %s\n", message.c_str());
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------------------------
// Text positions: compiler spans are UTF-8 bytes; LSP positions use the negotiated encoding.

size_t sequence_length(unsigned char lead) {
    if (lead < 0x80) {
        return 1;
    }
    if (lead >= 0xf0) {
        return 4;
    }
    if (lead >= 0xe0) {
        return 3;
    }
    return lead >= 0xc0 ? 2 : 1;
}
class LineIndex {
    const std::string& text;
    std::vector<size_t> starts{0};

  public:
    explicit LineIndex(const std::string& source) : text(source) {
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') {
                    ++i;
                }
                starts.push_back(i + 1);
            } else if (text[i] == '\n') {
                starts.push_back(i + 1);
            }
        }
    }
    size_t content_end(size_t line) const {
        auto end = line + 1 < starts.size() ? starts[line + 1] : text.size();
        if (end > starts[line] && text[end - 1] == '\n') {
            --end;
        }
        if (end > starts[line] && text[end - 1] == '\r') {
            --end;
        }
        return end;
    }
    Json position(size_t byte, bool utf8) const {
        byte = std::min(byte, text.size());
        const auto line = static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), byte) -
                                              starts.begin() - 1);
        const auto end = std::min(byte, content_end(line));
        size_t units = 0;
        for (size_t at = starts[line]; at < end;) {
            const auto width = sequence_length(static_cast<unsigned char>(text[at]));
            units += utf8 ? width : (width == 4 ? 2 : 1);
            at += width;
        }
        return Json::object()
            .set("line", Json::number(static_cast<int64_t>(line)))
            .set("character", Json::number(static_cast<int64_t>(units)));
    }
    Json range(Span span, bool utf8) const {
        return Json::object()
            .set("start", position(span.start, utf8))
            .set("end", position(std::max(span.start, span.end), utf8));
    }
    // Clamps past-the-end lines/characters and rounds positions inside a scalar down.
    size_t offset(int64_t line, int64_t character, bool utf8) const {
        if (line < 0) {
            return 0;
        }
        if (static_cast<uint64_t>(line) >= starts.size()) {
            return text.size();
        }
        const auto row = static_cast<size_t>(line);
        auto at = starts[row];
        const auto end = content_end(row);
        int64_t units = 0;
        while (at < end) {
            const auto width = sequence_length(static_cast<unsigned char>(text[at]));
            const int64_t step = utf8 ? static_cast<int64_t>(width) : (width == 4 ? 2 : 1);
            if (units + step > character) {
                break;
            }
            units += step;
            at += width;
        }
        return at;
    }
    std::optional<size_t> offset(const Json* position, bool utf8) const {
        if (!position || !position->is_object()) {
            return {};
        }
        const auto line = position->integer_at("line");
        const auto character = position->integer_at("character");
        if (!line || !character) {
            return {};
        }
        return offset(*line, *character, utf8);
    }
};

// ---------------------------------------------------------------------------------------------
// Paths and URIs.

std::string from_u8(const std::u8string& text) {
    return {text.begin(), text.end()};
}
// Display name for syntax-only work (symbols, formatting); never used to locate files.
std::string display_path(const fs::path& path) {
    try {
        return path.string();
    } catch (const std::exception&) {
        return from_u8(path.generic_u8string());
    }
}
std::string path_key(const fs::path& path) {
    std::error_code error;
    auto normal = fs::weakly_canonical(path, error);
    if (error) {
        normal = fs::absolute(path, error).lexically_normal();
    }
    auto key = from_u8(normal.generic_u8string());
#ifdef _WIN32
    key = lower_ascii(std::move(key));
#endif
    return key;
}
int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}
std::optional<fs::path> uri_path(const std::string& uri) {
    if (lower_ascii(uri.substr(0, 7)) != "file://") {
        return {};
    }
    std::string decoded;
    for (size_t i = 7; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size() && hex_value(uri[i + 1]) >= 0 &&
            hex_value(uri[i + 2]) >= 0) {
            decoded += static_cast<char>(hex_value(uri[i + 1]) * 16 + hex_value(uri[i + 2]));
            i += 2;
        } else if (uri[i] == '?' || uri[i] == '#') {
            break;
        } else {
            decoded += uri[i];
        }
    }
    if (decoded.empty() || decoded.find('\0') != std::string::npos) {
        return {};
    }
    if (decoded[0] != '/') {
        decoded = "//" + decoded; // file://server/share UNC authority
    }
#ifdef _WIN32
    if (decoded.size() >= 3 && decoded[0] == '/' && decoded[2] == ':') {
        decoded.erase(0, 1);
    }
#endif
    return fs::path(std::u8string(decoded.begin(), decoded.end())).lexically_normal();
}
std::string path_uri(const fs::path& path) {
    static constexpr std::array<char, 16> hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                 '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    const auto generic = from_u8(path.generic_u8string());
    std::string encoded;
    for (char raw : generic) {
        const auto c = static_cast<unsigned char>(raw);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~' || c == '/' || c == ':') {
            encoded += raw;
        } else {
            encoded += '%';
            encoded += hex[c >> 4U];
            encoded += hex[c & 0xfU];
        }
    }
    if (encoded.starts_with("//")) {
        return "file:" + encoded;
    }
    return encoded.starts_with('/') ? "file://" + encoded : "file:///" + encoded;
}

// ---------------------------------------------------------------------------------------------
// Documents and analysis.

class Overlays final : public SourceProvider {
  public:
    std::map<std::string, const std::string*> texts;
    const std::string* text(const fs::path& path) const override {
        auto found = texts.find(path_key(path));
        return found == texts.end() ? nullptr : found->second;
    }
};
struct Analysis {
    int64_t version = 0;
    std::unique_ptr<Source> source;
    std::optional<Program> program;
    ResolutionIndex index;
    SyntaxLayout layout;
    std::vector<Span> inactive;
    std::vector<std::pair<std::string, Span>> imports;
    std::set<std::string> inputs;
    bool depends_on_everything = true;
    std::string context_note;
    std::string target;
    bool complete = false; // every stage ran; otherwise checking stopped at the first error
};
struct Document {
    std::string uri, key;
    fs::path path;
    std::string text;
    int64_t version = 0;
    std::string refused; // non-empty: features disabled for this document state
    std::shared_ptr<Analysis> analysis;
    // Outline of the last text that parsed; answers documentSymbol while the current text has
    // no syntax tree (D227).
    std::optional<Json> symbols;
    bool stale = true;
    std::optional<int64_t> published;
};
struct ProjectContext {
    std::unique_ptr<SourcePlan> plan;
    fs::path root;
    std::string note;
};
bool inside(const fs::path& child, const fs::path& parent) {
    auto at = child.begin();
    for (const auto& part : parent) {
        if (at == child.end() || *at++ != part) {
            return false;
        }
    }
    return true;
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
            plan->packages.emplace(id, compiler);
        }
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
                                  const TargetDescription& target) {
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
    if (result->program && !result->program->units.empty() && result->program->structures) {
        index_declarations(*result->program, 0, result->index);
    }
    return result;
}

// ---------------------------------------------------------------------------------------------
// Protocol helpers.

Json error_response(const Json& id, int code, const std::string& message) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("id", id)
        .set("error",
             Json::object().set("code", Json::number(code)).set("message", Json::string(message)));
}
Json result_response(const Json& id, Json result) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("id", id)
        .set("result", std::move(result));
}
Json notification(const std::string& method, Json params) {
    return Json::object()
        .set("jsonrpc", Json::string("2.0"))
        .set("method", Json::string(method))
        .set("params", std::move(params));
}
void show_message(int type, const std::string& message) {
    send(notification(
        "window/showMessage",
        Json::object().set("type", Json::number(type)).set("message", Json::string(message))));
}
enum : int {
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    ServerNotInitialized = -32002,
    RequestCancelled = -32800,
};
const std::string* target_setting(const Json* settings) {
    if (!settings || !settings->is_object()) {
        return nullptr;
    }
    if (const auto* flat = settings->string_at("crux.target")) {
        return flat;
    }
    if (const auto* crux = settings->get("crux"); crux && crux->is_object()) {
        return crux->string_at("target");
    }
    return settings->string_at("target");
}

class Server {
    Inbox& inbox;
    struct Pending {
        Json message;
        std::string error;
        bool eof = false;
        std::string fatal;
        size_t cost = 0; // charge returned to the inbox once dispatched
    };
    std::deque<Pending> pending;
    std::unordered_set<std::string> cancelled;
    std::deque<std::string> cancelled_order;
    std::map<std::string, Document> documents; // by normalized path key
    const TargetDescription* target = &host_target();
    bool utf8 = false, initialized = false, shutting_down = false;
    std::optional<int> exit_code;

    // ----- inbox -----
    // Only ids a request may carry (integer, or a string of at most 256 bytes) are remembered;
    // any other id could never match, and long ones would hold up to 4096 x 16 MiB.
    void remember_cancellation(const Json& id) {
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
    void pull(bool wait) {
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
    bool take_cancellation(const Json& id) {
        pull(false);
        auto key = id.dump();
        if (!cancelled.erase(key)) {
            return false;
        }
        std::erase(cancelled_order, key);
        return true;
    }
    bool change_pending(const std::string& uri) const {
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

    // ----- documents -----
    Document* find(const Json* params) {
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
    size_t open_bytes() const {
        size_t total = 0;
        for (const auto& [key, document] : documents) {
            (void)key;
            total += document.text.size();
        }
        return total;
    }
    void mark_dependents_stale(const std::string& key) {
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
    void mark_all_stale() {
        for (auto& [key, document] : documents) {
            (void)key;
            document.stale = true;
        }
    }
    void refuse(Document& document, const std::string& reason) {
        document.refused = reason;
        document.text.clear();
        document.analysis.reset();
        document.symbols.reset();
        document.stale = true;
        show_message(1, document.uri + ": " + reason);
    }
    // A refused document still shadows its disk file: importers see an empty module and the
    // resulting diagnostic is rewritten to name the refusal; open files are never read from disk.
    void collect_overlays(Overlays& result) const {
        static const std::string withheld;
        for (const auto& [key, document] : documents) {
            result.texts.emplace(key, document.refused.empty() ? &document.text : &withheld);
        }
    }
    const std::string* refusal(const std::string& file) const {
        auto found = documents.find(path_key(file));
        return found == documents.end() || found->second.refused.empty() ? nullptr
                                                                         : &found->second.refused;
    }
    Analysis* current(Document& document) {
        if (!document.refused.empty()) {
            return nullptr;
        }
        if (document.stale || !document.analysis ||
            document.analysis->version != document.version) {
            run_analysis(document);
        }
        return document.analysis.get();
    }
    void run_analysis(Document& document) {
        if (!document.refused.empty()) {
            document.stale = false;
            publish_refused(document);
            return;
        }
        Overlays sources;
        collect_overlays(sources);
        document.analysis = analyze(document, sources, *target);
        document.stale = false;
        // Results for a version with queued edits are superseded; never publish them.
        pull(false);
        if (!change_pending(document.uri)) {
            publish(document);
        }
    }
    Document* next_stale() {
        for (auto& [key, document] : documents) {
            (void)key;
            if (document.stale) {
                return &document;
            }
        }
        return nullptr;
    }

    // ----- diagnostics -----
    const std::string* unit_text(const Analysis& analysis, const std::string& file) const {
        if (analysis.program) {
            for (const auto& unit : analysis.program->units) {
                if (unit->source->path == file) {
                    return &unit->source->text;
                }
            }
        }
        if (analysis.source && analysis.source->path == file) {
            return &analysis.source->text;
        }
        return nullptr;
    }
    Json location(const Analysis& analysis, const Location& where) const {
        Json range;
        if (const auto* text = unit_text(analysis, where.file)) {
            range = LineIndex(*text).range(where.bytes, utf8);
        } else {
            auto point = [](std::pair<size_t, size_t> at) {
                return Json::object()
                    .set("line", Json::number(static_cast<int64_t>(at.first ? at.first - 1 : 0)))
                    .set("character",
                         Json::number(static_cast<int64_t>(at.second ? at.second - 1 : 0)));
            };
            range = Json::object().set("start", point(where.start)).set("end", point(where.end));
        }
        auto key = path_key(where.file);
        auto uri = path_uri(fs::path(where.file));
        if (auto found = documents.find(key); found != documents.end()) {
            uri = found->second.uri;
        }
        return Json::object().set("uri", Json::string(uri)).set("range", std::move(range));
    }
    // An error inside another module is shown on the import that reaches it.
    Span foreign_anchor(const Analysis& analysis, const std::string& file) const {
        auto stem = from_u8(fs::path(file).replace_extension().generic_u8string());
        for (const auto& [path, span] : analysis.imports) {
            auto candidate = path;
            std::replace(candidate.begin(), candidate.end(), '.', '/');
            for (int attempt = 0; attempt < 2; ++attempt) {
                if (stem.ends_with('/' + candidate)) {
                    return span;
                }
                const auto slash = candidate.find_last_of('/');
                if (slash == std::string::npos) {
                    break;
                }
                candidate.erase(slash);
            }
        }
        return analysis.imports.empty() ? Span{} : analysis.imports.front().second;
    }
    Json diagnostics(const Analysis& analysis) const {
        const auto& source = *analysis.source;
        const LineIndex lines(source.text);
        auto diagnostics = Json::array();
        for (const auto& diagnostic : source.diagnostics) {
            const auto where = diagnostic.location.value_or(source.locate(diagnostic.span));
            auto item = Json::object();
            auto message = diagnostic.message;
            auto related = Json::array();
            if (where.file == source.path || path_key(where.file) == path_key(source.path)) {
                item.set("range", lines.range(diagnostic.span, utf8));
            } else {
                item.set("range", lines.range(foreign_anchor(analysis, where.file), utf8));
                if (const auto* reason = refusal(where.file)) {
                    message = "imported module " + where.file +
                              " is open with editor analysis disabled: " + *reason;
                } else {
                    std::string prefix = "in ";
                    prefix += where.file;
                    prefix += ':';
                    prefix += std::to_string(where.start.first);
                    prefix += ':';
                    prefix += std::to_string(where.start.second);
                    prefix += ": ";
                    message.insert(0, prefix);
                }
                related.push(Json::object()
                                 .set("location", location(analysis, where))
                                 .set("message", Json::string(diagnostic.message)));
            }
            for (const auto& [at, note] : diagnostic.related) {
                related.push(Json::object()
                                 .set("location", location(analysis, at))
                                 .set("message", Json::string(note)));
            }
            item.set("severity", Json::number(1))
                .set("code", Json::string(diagnostic.code))
                .set("source", Json::string("crux"))
                .set("message", Json::string(message));
            if (!related.items().empty()) {
                item.set("relatedInformation", std::move(related));
            }
            diagnostics.push(std::move(item));
        }
        if (!analysis.context_note.empty()) {
            diagnostics.push(Json::object()
                                 .set("range", lines.range({0, 0}, utf8))
                                 .set("severity", Json::number(2))
                                 .set("code", Json::string("project-context"))
                                 .set("source", Json::string("crux"))
                                 .set("message", Json::string(analysis.context_note)));
        }
        for (const auto& span : analysis.inactive) {
            diagnostics.push(
                Json::object()
                    .set("range", lines.range(span, utf8))
                    .set("severity", Json::number(4))
                    .set("code", Json::string("inactive-target"))
                    .set("source", Json::string("crux"))
                    .set("message", Json::string("inactive for target '" + analysis.target + "'"))
                    .set("tags", Json::array().push(Json::number(1))));
        }
        return diagnostics;
    }
    void publish(Document& document) {
        if (!document.analysis || document.analysis->version != document.version ||
            (document.published && *document.published > document.version)) {
            return;
        }
        document.published = document.version;
        send(notification("textDocument/publishDiagnostics",
                          Json::object()
                              .set("uri", Json::string(document.uri))
                              .set("version", Json::number(document.version))
                              .set("diagnostics", diagnostics(*document.analysis))));
    }
    void publish_refused(Document& document) {
        document.published = document.version;
        send(notification(
            "textDocument/publishDiagnostics",
            Json::object()
                .set("uri", Json::string(document.uri))
                .set("version", Json::number(document.version))
                .set("diagnostics",
                     Json::array().push(
                         Json::object()
                             .set("range", LineIndex(document.text).range({0, 0}, utf8))
                             .set("severity", Json::number(1))
                             .set("code", Json::string("E0002"))
                             .set("source", Json::string("crux"))
                             .set("message", Json::string(document.refused))))));
    }

    // ----- notifications -----
    void did_open(const Json& params) {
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
    void did_change(const Json& params) {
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
    void did_close(const Json& params) {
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
    void did_change_configuration(const Json& params) {
        // Settings without a target keep the current one; an empty target selects the host.
        const auto* name = target_setting(params.get("settings"));
        if (!name) {
            return;
        }
        const auto* selected = name->empty() ? &host_target() : find_target(*name);
        if (!selected) {
            show_message(1, "unknown Crux target profile '" + *name + "'; keeping '" +
                                target->name + "'");
            return;
        }
        if (selected != target) {
            target = selected;
            mark_all_stale();
        }
    }

    // ----- requests -----
    Json initialize(const Json& params) {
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
                show_message(1, "unknown Crux target profile '" + *name + "'; using '" +
                                    target->name + "'");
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
    static Json symbol(const std::string& name, int kind, const std::string& detail,
                       const LineIndex& lines, Span range, Span selection, bool utf8_positions) {
        if (selection.end <= selection.start || selection.start < range.start ||
            selection.end > range.end) {
            selection = {range.start, range.start};
        }
        auto result = Json::object()
                          .set("name", Json::string(name))
                          .set("kind", Json::number(kind))
                          .set("range", lines.range(range, utf8_positions))
                          .set("selectionRange", lines.range(selection, utf8_positions));
        if (!detail.empty()) {
            result.set("detail", Json::string(detail));
        }
        return result;
    }
    Json document_symbols(Document& document) const {
        Source source{display_path(document.path), document.text, {}};
        Module module;
        try {
            source.validate();
            auto tokens = lex(source);
            module = parse(source, tokens);
        } catch (const Stop&) {
            // No syntax tree for this text: keep the outline of the last text that parsed, so
            // it does not flicker away mid-edit (D227; its ranges may trail the edit).
            return document.symbols ? *document.symbols : Json::array();
        }
        const auto& text = document.text;
        const LineIndex lines(text);
        std::map<std::string, Json> structures;
        std::vector<std::string> structure_order;
        auto symbols = Json::array();
        for (const auto& structure : module.structures) {
            const auto names = keyword_path(text, structure.span, "struct");
            auto item = symbol(structure.name, 23, "", lines, structure.span,
                               names.empty() ? Span{} : names.front(), utf8);
            auto children = Json::array();
            for (const auto& field : structure.fields) {
                children.push(symbol(field.name, 8, display_type(field.type), lines, field.span,
                                     identifier_span(text, field.span, field.name), utf8));
            }
            item.set("children", std::move(children));
            structure_order.push_back(structure.name);
            structures.emplace(structure.name, std::move(item));
        }
        for (const auto& function : module.functions) {
            if (!function.destructor_target.empty()) {
                continue;
            }
            const auto names = keyword_path(text, function.span, "fn");
            const auto dot = function.name.find('.');
            // A placeholder's signature did not parse (D227): no detail to show.
            auto detail = function.placeholder ? std::string() : display_function(function);
            if (dot != std::string::npos) {
                auto owner = structures.find(function.name.substr(0, dot));
                auto item = symbol(function.name.substr(dot + 1), 6, detail, lines, function.span,
                                   names.empty() ? Span{} : names.back(), utf8);
                if (owner != structures.end()) {
                    // Children are rebuilt below; Json exposes no mutable element access.
                    auto rebuilt = Json::array();
                    if (const auto* existing = owner->second.get("children")) {
                        for (const auto& child : existing->items()) {
                            rebuilt.push(child);
                        }
                    }
                    rebuilt.push(std::move(item));
                    owner->second.set("children", std::move(rebuilt));
                } else {
                    item = symbol(function.name, 6, detail, lines, function.span,
                                  names.empty() ? Span{} : names.back(), utf8);
                    symbols.push(std::move(item));
                }
                continue;
            }
            symbols.push(symbol(function.name, 12, detail, lines, function.span,
                                names.empty() ? Span{} : names.back(), utf8));
        }
        for (const auto& enumeration : module.enumerations) {
            const auto names = keyword_path(text, enumeration.span, "enum");
            auto item = symbol(enumeration.name, 10, "", lines, enumeration.span,
                               names.empty() ? Span{} : names.front(), utf8);
            auto children = Json::array();
            for (const auto& variant : enumeration.variants) {
                children.push(symbol(variant.name, 22, "", lines, variant.span,
                                     identifier_span(text, variant.span, variant.name), utf8));
            }
            item.set("children", std::move(children));
            symbols.push(std::move(item));
        }
        for (const auto& constant : module.constants) {
            const auto names = keyword_path(text, constant.span, "const");
            symbols.push(symbol(constant.name, 14, display_type(constant.type), lines,
                                constant.span, names.empty() ? Span{} : names.front(), utf8));
        }
        for (const auto& name : structure_order) {
            symbols.push(std::move(structures.at(name)));
        }
        const auto module_names = keyword_path(text, {0, text.size()}, "module");
        const Span module_name = module_names.empty()
                                     ? Span{}
                                     : Span{module_names.front().start, module_names.back().end};
        auto root = symbol(display_type(Type{module.name}), 2, "", lines, {0, text.size()},
                           module_name, utf8);
        root.set("children", std::move(symbols));
        document.symbols = Json::array().push(std::move(root));
        return *document.symbols;
    }
    // The checker-recorded link under `offset`, else a type path resolved by the checker.
    static std::optional<SymbolReference> resolve_at(Analysis& analysis, size_t offset) {
        const SymbolReference* best = nullptr;
        for (const auto& reference : analysis.index.references) {
            if (reference.file != analysis.source->path || offset < reference.span.start ||
                offset > reference.span.end) {
                continue;
            }
            if (!best ||
                reference.span.end - reference.span.start < best->span.end - best->span.start) {
                best = &reference;
            }
        }
        if (best) {
            return *best;
        }
        if (!analysis.program || analysis.program->units.empty()) {
            return {};
        }
        const auto& text = analysis.source->text;
        for (const auto& type_path : analysis.layout.type_paths) {
            if (offset < type_path.start || offset > type_path.end) {
                continue;
            }
            const auto segments = path_spans(text, type_path.start, type_path.end);
            std::string name;
            for (size_t i = 0; i < segments.size(); ++i) {
                name += (i ? "." : "") +
                        text.substr(segments[i].start, segments[i].end - segments[i].start);
                if (offset < segments[i].start || offset > segments[i].end) {
                    continue;
                }
                std::optional<SymbolReference> found;
                const auto& unit = *analysis.program->units[0];
                if (i + 1 == segments.size()) {
                    found = resolve_type_reference(*analysis.program, 0, name);
                } else if (auto module = unit.imports.find(name); module != unit.imports.end()) {
                    found = describe_module(*analysis.program->units.at(module->second));
                }
                if (found) {
                    found->file = analysis.source->path;
                    found->span = segments[i];
                }
                return found;
            }
        }
        return {};
    }
    Json hover(Document& document, const Json& params) {
        auto* analysis = current(document);
        if (!analysis) {
            return {};
        }
        const LineIndex lines(analysis->source->text);
        const auto offset = lines.offset(params.get("position"), utf8);
        if (!offset) {
            return {};
        }
        auto found = resolve_at(*analysis, *offset);
        if (!found) {
            return {};
        }
        return Json::object()
            .set("contents", Json::object()
                                 .set("kind", Json::string("markdown"))
                                 .set("value", Json::string("```crux\n" + found->detail + "\n```")))
            .set("range", lines.range(found->span, utf8));
    }
    Json definition(Document& document, const Json& params) {
        auto* analysis = current(document);
        if (!analysis) {
            return {};
        }
        const LineIndex lines(analysis->source->text);
        const auto offset = lines.offset(params.get("position"), utf8);
        if (!offset) {
            return {};
        }
        auto found = resolve_at(*analysis, *offset);
        if (!found || found->target.empty()) {
            return {};
        }
        Location where;
        where.file = found->target;
        where.bytes = found->declaration;
        return location(*analysis, where);
    }
    // Shared formatter; unsafe or unsupported input yields no edits and a message.
    std::optional<std::string> formatted(const Document& document) {
        try {
            auto configuration = format_configuration(document.path);
            Source source{display_path(document.path), document.text, {}};
            return format_source(source, configuration.options);
        } catch (const FormatError& error) {
            show_message(2, "Crux formatting refused (" + error.code + "): " + error.what());
        } catch (const Stop&) {
            show_message(2, "Crux formatting refused: the document has syntax the formatter "
                            "cannot safely preserve; no edits were made");
        } catch (const std::exception& error) {
            show_message(2, std::string("Crux formatting refused: ") + error.what());
        }
        return {};
    }
    Json formatting(const Document& document) {
        auto result = formatted(document);
        if (!result || *result == document.text) {
            return Json::array();
        }
        const LineIndex lines(document.text);
        return Json::array().push(Json::object()
                                      .set("range", lines.range({0, document.text.size()}, utf8))
                                      .set("newText", Json::string(*result)));
    }
    static std::vector<std::string> split_lines(const std::string& text) {
        std::vector<std::string> result;
        size_t start = 0;
        while (start <= text.size()) {
            const auto end = text.find('\n', start);
            if (end == std::string::npos) {
                result.push_back(text.substr(start));
                break;
            }
            result.push_back(text.substr(start, end - start + 1));
            start = end + 1;
        }
        return result;
    }
    Json range_formatting(const Document& document, const Json& params) {
        const auto* range = params.get("range");
        if (!range) {
            return Json::array();
        }
        auto result = formatted(document);
        if (!result || *result == document.text) {
            return Json::array();
        }
        // The whole document is formatted once; the edit is accepted only when every changed
        // line lies inside the requested range.
        const auto before = split_lines(document.text), after = split_lines(*result);
        size_t prefix = 0;
        while (prefix < before.size() && prefix < after.size() && before[prefix] == after[prefix]) {
            ++prefix;
        }
        size_t suffix = 0;
        while (suffix < before.size() - prefix && suffix < after.size() - prefix &&
               before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
            ++suffix;
        }
        const LineIndex lines(document.text);
        const auto first = lines.offset(range->get("start"), utf8);
        const auto last = lines.offset(range->get("end"), utf8);
        size_t changed_start = 0;
        for (size_t i = 0; i < prefix; ++i) {
            changed_start += before[i].size();
        }
        size_t changed_end = document.text.size();
        for (size_t i = 0; i < suffix; ++i) {
            changed_end -= before[before.size() - 1 - i].size();
        }
        const auto allowed_end = [&](size_t offset) {
            const auto end = offset + line_rest(document.text, offset);
            return end < document.text.size() ? end + 1 : end;
        };
        if (!first || !last || changed_start < line_start(document.text, *first) ||
            changed_end > allowed_end(*last)) {
            show_message(3, "Crux range formatting would change lines outside the selection; "
                            "use document formatting");
            return Json::array();
        }
        std::string replacement;
        for (size_t i = prefix; i < after.size() - suffix; ++i) {
            replacement += after[i];
        }
        return Json::array().push(Json::object()
                                      .set("range", lines.range({changed_start, changed_end}, utf8))
                                      .set("newText", Json::string(replacement)));
    }
    static size_t line_start(const std::string& text, size_t offset) {
        while (offset > 0 && text[offset - 1] != '\n') {
            --offset;
        }
        return offset;
    }
    static size_t line_rest(const std::string& text, size_t offset) {
        const auto end = text.find('\n', offset);
        return (end == std::string::npos ? text.size() : end) - offset;
    }

    // ----- dispatch -----
    void request(const Json& id, const std::string& method, const Json& params) {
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
    void notify(const std::string& method, const Json& params) {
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
    void dispatch(Pending& item) {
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

  public:
    explicit Server(Inbox& source) : inbox(source) {}
    int run() {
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
                    send(error_response(*id, -32603,
                                        std::string("internal error: ") + error.what()));
                }
            }
            inbox.release(item.cost);
        }
        return *exit_code;
    }
};
} // namespace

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
