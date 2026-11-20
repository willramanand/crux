#pragma once
// The language server: inbox, documents, diagnostics, requests and dispatch.
#include "documents.hpp"
#include "protocol.hpp"

namespace crux::lsp {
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
    // `crux/stats` (D216): deterministic work counters, answered only when the client set
    // initializationOptions `crux.testing: true`.
    bool testing = false;
    bool snippets = false; // client completionItem.snippetSupport: call snippets
    struct Stats {
        int64_t full_analyses = 0;
        int64_t position_indexes = 0; // interval indexes built for resolve_at
        int64_t truncated_responses = 0;
        int64_t probe_analyses = 0; // completion re-analyses with the probe identifier (D207)
        int64_t probe_hits = 0;     // completions whose probe the checker recorded
        std::map<std::string, int64_t> requests; // served by method (table methods only)
    } stats;

    // ----- inbox -----
    void remember_cancellation(const Json& id);
    void pull(bool wait);
    bool take_cancellation(const Json& id);
    bool change_pending(const std::string& uri) const;
    // ----- documents -----
    Document* find(const Json* params);
    size_t open_bytes() const;
    void mark_dependents_stale(const std::string& key);
    void mark_all_stale();
    void refuse(Document& document, const std::string& reason);
    void collect_overlays(Overlays& result) const;
    const std::string* refusal(const std::string& file) const;
    Analysis* current(Document& document);
    void run_analysis(Document& document);
    Document* next_stale();
    // ----- diagnostics -----
    const std::string* unit_text(const Analysis& analysis, const std::string& file) const;
    Json location(const Analysis& analysis, const Location& where) const;
    Span foreign_anchor(const Analysis& analysis, const std::string& file) const;
    Json diagnostics(const Analysis& analysis) const;
    void publish(Document& document);
    void publish_refused(Document& document);
    // ----- notifications -----
    void did_open(const Json& params);
    void did_change(const Json& params);
    void did_close(const Json& params);
    void did_change_configuration(const Json& params);
    // ----- requests -----
    Json initialize(const Json& params);
    static Json symbol(const std::string& name, int kind, const std::string& detail,
                       const LineIndex& lines, Span range, Span selection, bool utf8_positions);
    Json document_symbols(Document& document) const;
    void index_positions(Analysis& analysis);
    std::optional<SymbolReference> resolve_at(Analysis& analysis, size_t offset);
    Json hover(Document& document, const Json& params);
    Json definition(Document& document, const Json& params);
    std::optional<std::string> formatted(const Document& document);
    Json formatting(const Document& document);
    static std::vector<std::string> split_lines(const std::string& text);
    Json range_formatting(const Document& document, const Json& params);
    static size_t line_start(const std::string& text, size_t offset);
    static size_t line_rest(const std::string& text, size_t offset);
    Json completion(Document& document, const Json& params);
    Json signature_help(Document& document, const Json& params);
    Json folding_ranges(Document& document); // counts + announces its own truncation
    Json selection_ranges(Document& document, const Json& params) const;
    Json stats_result(const Json& params);
    // ----- dispatch -----
    struct RequestSpec;
    static const std::vector<RequestSpec>& request_table();
    Json capped(const RequestSpec& spec, Json result);
    void request(const Json& id, const std::string& method, const Json& params);
    void notify(const std::string& method, const Json& params);
    void dispatch(Pending& item);

  public:
    explicit Server(Inbox& source) : inbox(source) {}
    int run();
};
} // namespace crux::lsp
