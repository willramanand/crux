// Language server fuzz harness (editor-tooling-r3.md R3c.8). One input = one server session over
// a fixed scratch package: the harness frames `initialize` (testing on, snippets, watchers) and
// `initialized`, then the input, then `shutdown` + `exit`, and runs crux::lsp::Server on them.
// The first input byte picks the mode:
//   even: the rest is a raw framed byte stream (headers, bodies, JSON), cut by take_frames.
//   odd:  the rest decodes to an edit / request sequence over every request type (opcodes below),
//         so mutations reach the handlers instead of dying in the JSON parser.
// A crash, an abort or an exception the dispatch loop / worker turns into an internal error fails
// the input. With CRUX_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main
// runs the harness over corpus files (ctest fuzz-replay-lsp).
#include "lsp/positions.hpp"
#include "lsp/server.hpp"
#include "lsp/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace {
using crux::lsp::Json;
namespace fs = std::filesystem;

const char* const util_text = "module util;\n"
                              "/// Doubles a value.\n"
                              "pub fn twice(x: i32): i32 { return x + x; }\n"
                              "pub struct Point {\n    pub x: i32;\n    pub y: i32;\n}\n"
                              "pub enum Shape { circle, square, }\n"
                              "fn hidden(): i32 { return 1; }\n";
const char* const main_text = "module main;\n"
                              "import util;\n"
                              "fn helper(a: i32): i32 { return util::twice(a); }\n"
                              "fn main(): i32 {\n"
                              "    let p = util::Point { x: 1, y: 2 };\n"
                              "    let v = helper(p.x);\n"
                              "    return v + util::twice(p.y);\n"
                              "}\n";
const char* const extra_text = "module extra;\nfn lonely(): i32 { return twice(2); }\n";

// The scratch package every session indexes. Inputs never name other roots except through
// raw-mode messages, which only read what they name (as an editor would).
const fs::path& workspace_root() {
    static const fs::path root = [] {
        auto path = fs::temp_directory_path() / "crux-fuzz-lsp";
        fs::create_directories(path / "src");
        const auto put = [&](const fs::path& file, const char* text) {
            std::ofstream(file, std::ios::binary) << text;
        };
        put(path / "crux.toml", "[package]\nname = \"demo\"\nversion = \"0.1.0\"\n");
        put(path / "src" / "util.cx", util_text);
        put(path / "src" / "main.cx", main_text);
        return path;
    }();
    return root;
}

[[noreturn]] void crash(const char* what, const std::string& detail) {
    std::fprintf(stderr, "fuzz_lsp: %s: %s\n", what, detail.c_str());
    std::fflush(stderr);
#ifdef CRUX_LIBFUZZER
    std::abort();
#else
    std::_Exit(3); // no Windows abort dialog under ctest
#endif
}

class Cursor {
    const uint8_t* data;
    size_t size, at = 0;

  public:
    Cursor(const uint8_t* bytes, size_t count) : data(bytes), size(count) {}
    bool done() const {
        return at >= size;
    }
    uint8_t byte() {
        return at < size ? data[at++] : 0;
    }
    int64_t small(int64_t bound) {
        return static_cast<int64_t>(byte()) % bound;
    }
    // Up to 31 raw input bytes (any encoding: the server must take invalid UTF-8 too).
    std::string text() {
        const auto length = std::min<size_t>(byte() % 32, size - std::min(at, size));
        std::string result(reinterpret_cast<const char*>(data + at), length);
        at += length;
        return result;
    }
};

class Session {
    std::string stream;
    int64_t next_id = 1;
    std::vector<int64_t> versions = std::vector<int64_t>(3, 0);
    std::vector<std::string> uris;

    void frame(const Json& message) {
        const auto body = message.dump();
        stream += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    static Json position(Cursor& in) {
        // Mostly inside the fixture texts, sometimes far outside them.
        const bool wild = in.small(16) == 0;
        return Json::object()
            .set("line", Json::number(wild ? in.small(256) * 1000003 : in.small(9)))
            .set("character", Json::number(wild ? in.small(256) * 7919 : in.small(48)));
    }
    static Json range(Cursor& in) {
        auto start = position(in);
        return Json::object().set("start", std::move(start)).set("end", position(in));
    }
    Json document(Cursor& in, size_t* which = nullptr) {
        const auto index = static_cast<size_t>(in.small(3));
        if (which) {
            *which = index;
        }
        return Json::object().set("uri", Json::string(uris[index]));
    }
    Json located(Cursor& in) {
        auto document_id = document(in);
        return Json::object()
            .set("textDocument", std::move(document_id))
            .set("position", position(in));
    }
    void request(const char* method, Json params) {
        frame(Json::object()
                  .set("jsonrpc", Json::string("2.0"))
                  .set("id", Json::number(next_id++))
                  .set("method", Json::string(method))
                  .set("params", std::move(params)));
    }
    void notify(const char* method, Json params) {
        frame(Json::object()
                  .set("jsonrpc", Json::string("2.0"))
                  .set("method", Json::string(method))
                  .set("params", std::move(params)));
    }
    Json hierarchy_item(Cursor& in) {
        auto document_id = document(in);
        auto item = Json::object()
                        .set("name", Json::string(in.text()))
                        .set("kind", Json::number(in.small(30)))
                        .set("uri", Json::string(*document_id.string_at("uri")))
                        .set("range", range(in))
                        .set("selectionRange", range(in));
        if (in.small(2)) {
            item.set("data", Json::string(in.text())); // never trusted: re-resolved
        }
        return item;
    }

  public:
    Session() {
        const auto& root = workspace_root();
        uris = {crux::lsp::path_uri(root / "src" / "main.cx"),
                crux::lsp::path_uri(root / "src" / "util.cx"),
                crux::lsp::path_uri(root / "src" / "extra.cx")}; // never on disk
        const auto capabilities =
            Json::object()
                .set("textDocument",
                     Json::object().set(
                         "completion", Json::object().set("completionItem",
                                                          Json::object().set("snippetSupport",
                                                                             Json::boolean(true)))))
                .set(
                    "workspace",
                    Json::object()
                        .set("inlayHint", Json::object().set("refreshSupport", Json::boolean(true)))
                        .set("didChangeWatchedFiles",
                             Json::object().set("dynamicRegistration", Json::boolean(true))));
        request("initialize",
                Json::object()
                    .set("processId", Json{})
                    .set("rootUri", Json::string(crux::lsp::path_uri(root)))
                    .set("capabilities", capabilities)
                    .set("initializationOptions",
                         Json::object().set("crux",
                                            Json::object().set("testing", Json::boolean(true)))));
        notify("initialized", Json::object());
    }
    void raw(const uint8_t* data, size_t size) {
        stream.append(reinterpret_cast<const char*>(data), size);
    }
    void decode(Cursor& in) {
        const char* const bases[] = {main_text, util_text, extra_text};
        for (size_t steps = 0; !in.done() && steps < 64; ++steps) {
            switch (in.small(32)) {
            case 0: {
                size_t which = 0;
                auto document_id = document(in, &which);
                document_id.set("languageId", Json::string("crux"))
                    .set("version", Json::number(++versions[which]))
                    .set("text", Json::string(bases[which] + in.text()));
                notify("textDocument/didOpen",
                       Json::object().set("textDocument", std::move(document_id)));
                break;
            }
            case 1:
            case 2: {
                size_t which = 0;
                auto document_id = document(in, &which);
                document_id.set("version", Json::number(++versions[which]));
                auto change = Json::object().set("text", Json::string(in.text()));
                if (in.small(4)) {
                    change.set("range", range(in));
                }
                notify("textDocument/didChange",
                       Json::object()
                           .set("textDocument", std::move(document_id))
                           .set("contentChanges", Json::array().push(std::move(change))));
                break;
            }
            case 3:
                notify("textDocument/didClose", Json::object().set("textDocument", document(in)));
                break;
            case 4:
                notify("textDocument/didSave", Json::object().set("textDocument", document(in)));
                break;
            case 5:
                request("textDocument/hover", located(in));
                break;
            case 6:
                request("textDocument/definition", located(in));
                break;
            case 7:
                request("textDocument/completion", located(in));
                break;
            case 8:
                request("textDocument/signatureHelp", located(in));
                break;
            case 9: {
                auto params = located(in);
                params.set("context", Json::object().set("includeDeclaration",
                                                         Json::boolean(in.small(2) != 0)));
                request("textDocument/references", std::move(params));
                break;
            }
            case 10:
                request("textDocument/documentHighlight", located(in));
                break;
            case 11:
                request("textDocument/prepareRename", located(in));
                break;
            case 12: {
                auto params = located(in);
                params.set("newName", Json::string(in.small(2) ? "renamed" : in.text()));
                request("textDocument/rename", std::move(params));
                break;
            }
            case 13:
                request("textDocument/semanticTokens/full",
                        Json::object().set("textDocument", document(in)));
                break;
            case 14: {
                auto document_id = document(in);
                request(
                    "textDocument/semanticTokens/full/delta",
                    Json::object()
                        .set("textDocument", std::move(document_id))
                        .set("previousResultId",
                             Json::string(in.small(2) ? std::to_string(in.small(8)) : in.text())));
                break;
            }
            case 15:
            case 16: {
                const bool hints = in.small(2) != 0;
                auto document_id = document(in);
                request(hints ? "textDocument/inlayHint" : "textDocument/semanticTokens/range",
                        Json::object()
                            .set("textDocument", std::move(document_id))
                            .set("range", range(in)));
                break;
            }
            case 17: {
                auto document_id = document(in);
                auto where = range(in);
                // Client diagnostics are never trusted: the server re-derives its own.
                auto diagnostic = Json::object()
                                      .set("range", range(in))
                                      .set("message", Json::string(in.text()))
                                      .set("code", Json::string(in.small(2) ? "E0101" : in.text()));
                request("textDocument/codeAction",
                        Json::object()
                            .set("textDocument", std::move(document_id))
                            .set("range", std::move(where))
                            .set("context",
                                 Json::object().set("diagnostics",
                                                    Json::array().push(std::move(diagnostic)))));
                break;
            }
            case 18:
                request("textDocument/prepareCallHierarchy", located(in));
                break;
            case 19:
            case 20:
                request(in.small(2) ? "callHierarchy/incomingCalls" : "callHierarchy/outgoingCalls",
                        Json::object().set("item", hierarchy_item(in)));
                break;
            case 21:
                request("workspace/symbol", Json::object().set("query", Json::string(in.text())));
                break;
            case 22:
                request("textDocument/documentSymbol",
                        Json::object().set("textDocument", document(in)));
                break;
            case 23:
                request("textDocument/foldingRange",
                        Json::object().set("textDocument", document(in)));
                break;
            case 24: {
                auto document_id = document(in);
                request("textDocument/selectionRange",
                        Json::object()
                            .set("textDocument", std::move(document_id))
                            .set("positions", Json::array().push(position(in))));
                break;
            }
            case 25:
                request("textDocument/formatting",
                        Json::object()
                            .set("textDocument", document(in))
                            .set("options", Json::object()
                                                .set("tabSize", Json::number(4))
                                                .set("insertSpaces", Json::boolean(true))));
                break;
            case 26: {
                auto document_id = document(in);
                request("textDocument/rangeFormatting",
                        Json::object()
                            .set("textDocument", std::move(document_id))
                            .set("range", range(in))
                            .set("options", Json::object()
                                                .set("tabSize", Json::number(4))
                                                .set("insertSpaces", Json::boolean(true))));
                break;
            }
            case 27:
                notify("$/cancelRequest",
                       Json::object().set("id", Json::number(next_id + in.small(3) - 1)));
                break;
            case 28: {
                auto document_id = document(in);
                notify(
                    "workspace/didChangeWatchedFiles",
                    Json::object().set(
                        "changes", Json::array().push(
                                       Json::object()
                                           .set("uri", Json::string(*document_id.string_at("uri")))
                                           .set("type", Json::number(1 + in.small(3))))));
                break;
            }
            case 29:
                notify("workspace/didChangeConfiguration",
                       Json::object().set(
                           "settings",
                           Json::object().set(
                               "crux",
                               Json::object().set(
                                   "inlayHints",
                                   Json::object()
                                       .set("bindingTypes", Json::boolean(in.small(2) != 0))
                                       .set("parameterNames", Json::boolean(in.small(2) != 0))
                                       .set("borrowSources", Json::boolean(in.small(2) != 0))))));
                break;
            case 30: {
                // Remove or re-add the package root (an outside folder is never touched).
                const auto folder =
                    Json::object()
                        .set("uri", Json::string(crux::lsp::path_uri(workspace_root())))
                        .set("name", Json::string("demo"));
                const bool remove = in.small(2) != 0;
                notify(
                    "workspace/didChangeWorkspaceFolders",
                    Json::object().set(
                        "event",
                        Json::object()
                            .set("added", remove ? Json::array() : Json::array().push(folder))
                            .set("removed", remove ? Json::array().push(folder) : Json::array())));
                break;
            }
            default:
                request("crux/stats", Json::object());
                break;
            }
        }
    }
    std::vector<crux::lsp::Frame> finish() {
        request("shutdown", Json{});
        notify("exit", Json::object());
        std::vector<crux::lsp::Frame> frames;
        const auto fatal = crux::lsp::take_frames(stream, frames);
        if (!fatal.empty()) {
            frames.push_back({{}, false, fatal});
        }
        frames.push_back({{}, true, {}});
        return frames;
    }
};

// Replay `--echo`: print every server message, to check what a seed reaches.
bool echo = false;
void ignore(const std::string& text) {
    if (echo) {
        std::printf("%s\n", text.c_str());
    }
}
void internal_error(const std::string& what) {
    crash("internal error", what);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool ready = [] {
        crux::lsp::transport_hooks.output = ignore;
        crux::lsp::transport_hooks.log = ignore;
        crux::lsp::transport_hooks.internal_error = internal_error;
        crux::set_error_limit(crux::lsp::max_document_errors);
        return true;
    }();
    (void)ready;
    Session session;
    if (size > 0 && data[0] % 2 == 0) {
        session.raw(data + 1, size - 1);
    } else if (size > 0) {
        Cursor in(data + 1, size - 1);
        session.decode(in);
    }
    crux::lsp::Inbox inbox;
    inbox.push(session.finish());
    (void)crux::lsp::Server(inbox).run();
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t inputs = 0;
    auto replay = [&](const fs::path& path) {
        auto text = crux::read_file(path);
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text.data()), text.size());
        ++inputs;
    };
    try {
        for (int i = 1; i < argc; ++i) {
            const fs::path path = argv[i];
            if (path == "--echo") {
                echo = true;
            } else if (fs::is_directory(path)) {
                for (const auto& entry : fs::recursive_directory_iterator(path)) {
                    if (entry.is_regular_file()) {
                        replay(entry.path());
                    }
                }
            } else {
                replay(path);
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, error.what());
        return 1;
    }
    std::printf("replayed %zu lsp sessions\n", inputs);
    return inputs ? 0 : 1;
}
#endif
