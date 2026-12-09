#pragma once
// The language server: inbox, documents, diagnostics, requests and dispatch.
#include "documents.hpp"
#include "protocol.hpp"
#include "worker.hpp"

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
    mutable std::mutex manual_lock;            // manual_uris (D264 links, hover)
    // By parent directory: the link and when it was looked up (D366 lifetime without watchers).
    mutable std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>>
        manual_uris;
    mutable int64_t manual_lookups = 0; // manual_directory_uri walks (crux/stats; manual_lock)
    const TargetDescription* target = &host_target();
    bool test_build = true;
    bool utf8 = false, initialized = false, shutting_down = false;
    std::optional<int> exit_code;
    // `crux/stats` (D216): deterministic work counters, answered only when the client set
    // initializationOptions `crux.testing: true`.
    bool testing = false;
    bool snippets = false;    // client completionItem.snippetSupport: call snippets
    bool watch_files = false; // client can register workspace/didChangeWatchedFiles watchers
    struct Stats {
        int64_t finished_analyses = 0; // finished (not cancelled) document analyses
        // Of those that produced an analysis (D244): loaded and checked every unit / rechecked
        // the root of an earlier one (D241), and the units the rechecks checked.
        int64_t full_analyses = 0, incremental_analyses = 0, units_rechecked = 0;
        std::map<std::string, int64_t> fallbacks; // why an offered base was not reused
        // Composite type name bytes the worker's interning table held after the latest finished
        // document analysis (testing: bounded across rechecks, no full check between).
        int64_t interned_type_name_bytes = 0;
        int64_t analyses_started = 0;   // document analyses handed to the worker
        int64_t cancelled_analyses = 0; // superseded or preempted jobs that stopped early
        int64_t position_indexes = 0;   // interval indexes built for resolve_at
        int64_t hint_references = 0;    // references an inlay hint request looked at (D367)
        int64_t truncated_responses = 0;
        int64_t probe_analyses = 0;      // completion re-analyses with the probe identifier (D207)
        int64_t probe_hits = 0;          // completions whose probe the checker recorded
        int64_t probe_rechecks = 0;      // probes that rechecked the previous probe's root (D256)
        int64_t probe_body_rechecks = 0; // of those, rechecks that skipped other bodies (D270)
        int64_t probe_disk_trusted = 0;  // of those, rechecks that skipped disk revalidation (D272)
        std::map<std::string, int64_t> probe_fallbacks; // why an offered probe base was not reused
        // Idle prewarms (D341): submitted, installed as the probe base, cancelled.
        int64_t prewarms = 0, prewarms_kept = 0, prewarms_cancelled = 0;
        // Workspace index (R3c.3): finished / cancelled builds, and of the latest finished one
        // the programs built and files indexed.
        int64_t workspace_builds = 0, cancelled_workspace_builds = 0;
        // Run-loop turns a due workspace build waited for a backed-off prewarm (D345).
        int64_t workspace_holds = 0;
        int64_t workspace_programs = 0, workspace_files = 0;
        std::map<std::string, int64_t> requests; // served by method (table methods only)
    } stats;

    // ----- inbox -----
    void remember_cancellation(const Json& id);
    void pull(bool wait,
              std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);
    bool take_cancellation(const Json& id);
    bool change_pending(const std::string& uri) const;
    // ----- documents -----
    Document* find(const Json* params);
    size_t open_bytes() const;
    void invalidate(Document& document, bool own_change);
    // `disk`: the file at `key` changed on disk (watched-file event); the restaled documents'
    // root recheck bases are retired too, since their imports' stamps may predate the write.
    void mark_dependents_stale(const std::string& key, bool disk = false);
    void mark_all_stale();
    // Disk changed under every document (didSave, a non-source watched file): no base survives,
    // nor does any job submitted before now (disk_event_ticket).
    void forget_bases();
    uint64_t disk_event_ticket = 0; // jobs with tickets up to this one read disk before an event
    void refuse(Document& document, const std::string& reason);
    void collect_overlays(Overlays& result) const;
    const std::string* refusal(const std::string& file) const;
    Analysis* current(Document& document);
    // ----- analysis worker (D212) -----
    // The one job the worker holds, as the main thread submitted it.
    struct InFlight {
        uint64_t ticket = 0;
        std::string key;         // its document
        uint64_t generation = 0; // the document's generation at submission
        bool probing = false;    // a completion / signature probe for the request being served
        bool background = false; // a dependent restaled by another document, not an own edit
        std::shared_ptr<std::atomic<bool>> cancel;
        bool workspace = false; // a workspace build; `generation` = workspace_generation then
        bool prewarm = false;   // an idle prewarm probe (D341); `probing` is set too
    };
    std::optional<InFlight> in_flight;
    uint64_t tickets = 0, generations = 0;
    const Json* serving = nullptr; // id of the request being answered: its waits can be cancelled
    // The served request was cancelled while it waited; request() answers RequestCancelled.
    struct Interrupted final : std::exception {
        const char* what() const noexcept override {
            return "request cancelled while it waited";
        }
    };
    AnalysisJob job_for(const Document& document, std::shared_ptr<const std::string> text,
                        bool probing);
    void submit(Document& document);
    bool running_for(const Document& document) const;
    std::optional<AnalysisDone> collect();
    std::shared_ptr<Analysis> await(uint64_t ticket);
    void make_room(const Document& document);
    // `focus`: the cursor byte offset in `text` (where the caller put the probe identifier, or
    // the callee for signature help), never searched for: user text may spell the identifier.
    std::shared_ptr<Analysis> probe(const Document& document, std::string text, size_t focus);
    Document* next_stale(std::chrono::steady_clock::time_point now,
                         std::optional<std::chrono::steady_clock::time_point>& deadline);
    // Idle prewarm (C bench 6, D341): with nothing else to run, the active document (the last
    // one opened or edited) gets one background probe of its current text, so its first
    // completion rechecks a probe base instead of loading the program. Cancelled by any
    // invalidation and by a request needing the worker (make_room); at most one document holds
    // a prewarmed base. On unless crux.testing, then only with crux.prewarm: true.
    // D342: closing the active document hands the role to the open document active most
    // recently; a request for the prewarming document awaits the prewarm (it becomes the
    // request's base); a request for another document cancels it and backs the next prewarm
    // off (prewarm_backoff, doubling per request cancel up to max_prewarm_backoff, reset when
    // a prewarm is kept), so a stream of requests does not restart a full probe each idle gap.
    // D345: a due background workspace build waits out that backoff too (the same requests
    // would cancel it), then runs after the prewarm; `backed_off` reports the wait. A request
    // cancelling a background workspace build backs the next build off the same way.
    bool prewarm = true;
    size_t semantic_token_cap = max_semantic_tokens; // lower only under crux.testing (D343)
    std::string active_key;
    uint64_t activity = 0;                 // the last Document::active_tick handed out
    std::weak_ptr<Analysis> prewarmed;     // the prewarm base installed last
    std::vector<std::string> prewarm_keys; // the open documents the running prewarm read (D272)
    std::chrono::milliseconds prewarm_backoff{0};
    std::chrono::steady_clock::time_point prewarm_after{};
    static constexpr std::chrono::milliseconds min_prewarm_backoff{250};
    static constexpr std::chrono::milliseconds max_prewarm_backoff{8000};
    bool submit_prewarm(std::chrono::steady_clock::time_point now,
                        std::optional<std::chrono::steady_clock::time_point>& deadline,
                        bool& backed_off);
    // ----- workspace index (R3c.3, D245-D249) -----
    std::vector<fs::path> folders; // normalized workspace folders, at most max_workspace_folders
    std::shared_ptr<const WorkspaceIndex> workspace; // latest finished build
    // Bumped by every change a build reads (document text, disk events, target, folders); a
    // build serves only its own generation with the open versions it read (D246).
    uint64_t workspace_generation = 1;
    uint64_t workspace_failed = 0; // the generation whose build failed (not retried)
    std::chrono::steady_clock::time_point workspace_ready_at{};
    // D345: a request cancelling a background build pushes the next one back (same doubling as
    // the prewarm's, reset when a build finishes), so a request stream does not restart it.
    std::chrono::milliseconds workspace_backoff{0};
    void workspace_changed();
    bool workspace_fresh() const;
    void submit_workspace(bool background);
    std::shared_ptr<const WorkspaceIndex> current_workspace();
    bool workspace_due(std::chrono::steady_clock::time_point now,
                       std::optional<std::chrono::steady_clock::time_point>& deadline) const;
    void set_folders(const Json& params);
    void did_change_workspace_folders(const Json& params);
    // One site of a declaration: file key, path, identifier bytes and the text they index.
    struct Site {
        std::string key, path;
        Span span;
        const std::string* text = nullptr;
    };
    std::vector<Site> declaration_sites(const Analysis& analysis, const SymbolReference& found,
                                        bool include_declaration,
                                        const WorkspaceIndex* index) const;
    Json references(Document& document, const Json& params);
    // IS1 C3: a requirement (`found` = a bound call / its declaration, or the requirement name
    // under `offset` when nothing resolved) -> the requirement first, then every `fn T.m`
    // meeting it; empty when the cursor names no requirement.
    std::vector<Location> requirement_sites(const Analysis& analysis, size_t offset,
                                            const SymbolReference* found) const;
    // ----- rename (R3c.4, D214, D250) -----
    // Set by a handler that refuses: request() answers this error instead of the result.
    std::optional<std::pair<int, std::string>> failure;
    // What a rename at a position changes: the declaration (or, through an `as` alias, only the
    // alias binding: `alias`), spelled `name` at the cursor's site.
    struct RenameTarget {
        std::shared_ptr<Analysis> analysis;
        SymbolReference found;
        std::string name;
        bool alias = false;
    };
    std::optional<RenameTarget> rename_target(Document& document, const Json& params);
    bool editable(const std::string& path_key_text) const;
    Json prepare_rename(Document& document, const Json& params);
    Json rename(Document& document, const Json& params);
    Json document_highlight(Document& document, const Json& params);
    std::optional<Json> loan_region(const Analysis& analysis, size_t offset,
                                    const LineIndex& lines);
    Json workspace_symbols(const Json& params);
    // ----- diagnostics -----
    const std::string* unit_text(const Analysis& analysis, const std::string& file) const;
    Json location(const Analysis& analysis, const Location& where) const;
    Span foreign_anchor(const Analysis& analysis, const std::string& file) const;
    Json diagnostics(const Analysis& analysis) const;
    std::string manual_uri(const std::string& file) const;
    void forget_manual_uris(); // a watched-file event: docs/manual may have come or gone (D357)
    std::optional<std::pair<Span, std::string>> diagnostic_hover(Analysis& analysis,
                                                                 size_t offset) const;
    void publish(Document& document);
    void publish_refused(Document& document);
    // ----- notifications -----
    void did_open(const Json& params);
    void did_change(const Json& params);
    void did_close(const Json& params);
    void did_change_configuration(const Json& params);
    void did_change_watched_files(const Json& params);
    void register_watchers();
    // ----- requests -----
    Json initialize(const Json& params);
    static Json symbol(const std::string& name, int kind, const std::string& detail,
                       const LineIndex& lines, Span range, Span selection, bool utf8_positions);
    Json document_symbols(Document& document) const;
    void index_positions(Analysis& analysis);
    std::optional<SymbolReference> resolve_at(Analysis& analysis, size_t offset);
    std::optional<std::pair<Span, std::string>> new_site(Analysis& analysis, size_t offset);
    std::optional<std::pair<Span, std::string>> literal_site(Analysis& analysis, size_t offset);
    std::optional<std::pair<Span, std::string>> generic_site(Analysis& analysis, size_t offset);
    std::optional<std::pair<Span, std::string>> layout_site(Analysis& analysis, size_t offset);
    // Builtin type (`i32`, `char`, `never`, the `*` of `T*`) or keyword (`unsafe`, `&raw`) under
    // the cursor: one short doc from features_builtins.cpp's table + a manual link.
    std::optional<std::pair<Span, std::string>> builtin_site(Analysis& analysis, size_t offset);
    Json hover(Document& document, const Json& params);
    Json definition(Document& document, const Json& params);
    Json type_definition(Document& document, const Json& params);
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
    // ----- semantic tokens (R3c.5, D220, D251) -----
    uint64_t token_results = 0; // resultIds handed out
    static Json semantic_tokens_legend();
    std::optional<std::vector<uint32_t>> semantic_data(Document& document, size_t from, size_t to);
    Json semantic_tokens_full(Document& document);
    Json semantic_tokens_delta(Document& document, const Json& params);
    Json semantic_tokens_range(Document& document, const Json& params);
    // ----- inlay hints (R3c.5 slice 2, D221, D252) -----
    struct HintSettings {
        bool binding_types = true, parameter_names = true, borrow_sources = true, moves = true;
    } hint_settings;
    bool hint_refresh = false;      // client workspace.inlayHint.refreshSupport
    bool code_descriptions = false; // client publishDiagnostics.codeDescriptionSupport (D344)
    bool document_changes = false;  // client workspaceEdit.documentChanges, else rename `changes`
    uint64_t hint_refreshes = 0;    // workspace/inlayHint/refresh requests sent (their ids)
    // Applies the hint switches the settings name; true when one changed.
    bool apply_hint_settings(const Json* settings);
    Json inlay_hints(Document& document, const Json& params);
    // ----- code actions (R3c.6, D215, D253) -----
    Json code_actions(Document& document, const Json& params);
    // ----- call hierarchy (R3c.6, D254) -----
    Json prepare_call_hierarchy(Document& document, const Json& params);
    Json call_hierarchy(const Json& params, bool incoming);
    Json stats_result(const Json& params);
    // crux/dumpAnalysis (testing only, D244): the document's analysis as comparable state; with
    // `full`, a fresh full analysis of its current text that is never installed.
    Json dump_analysis(Document& document, const Json& params);
    // ----- dispatch -----
    struct RequestSpec;
    static const std::vector<RequestSpec>& request_table();
    Json capped(const RequestSpec& spec, Json result);
    void request(const Json& id, const std::string& method, const Json& params);
    void notify(const std::string& method, const Json& params);
    void dispatch(Pending& item);

    // Last member: destroyed first, so the worker stops before anything it reports to.
    AnalysisWorker worker{[this] { inbox.wake(); }};

  public:
    explicit Server(Inbox& source) : inbox(source) {}
    int run();
};
struct CalleeTarget {
    const Unit* owner;
    const Function* function;
    Span declaration; // the callee's name in its own unit's text
};
// The function a resolved reference declares (signature help, inlay hints).
std::optional<CalleeTarget> function_at(const Program& program, const SymbolReference& reference);
// R4c c1 (D559): the generic parameters a module declares (fn / struct / enum / alias), each
// with its owner's name. A fn's parameters are checked (c3, D468): `scope_end` = its body's end,
// and `generic_uses` finds the parameter's uses in its signature and body by token. A generic
// struct / enum's parameters are checked too (c5, D471): `scope_end` = the declaration's closing
// `}` (found by token); a generic alias's (c5 slice 2, D474) = its `;`. Const params are checked
// only on structs / enums (c5 slice 7, D484; `const_checked`), elsewhere still E0901.
struct GenericSite {
    const GenericParam* param;
    std::string_view owner;
    size_t scope_end = 0;
    bool const_checked = false;
};
std::vector<GenericSite> generic_sites(const Module& module, const std::vector<Token>& tokens);
std::vector<Span> generic_uses(const std::vector<Token>& tokens, const GenericSite& site);
// Where an added `import` line goes (code actions, auto-import completion; D253): after the last
// import line, else after the `module` line, else at the very top.
struct ImportInsertion {
    size_t at = 0;
    bool top = false;
    std::string line(const std::string& import) const {
        return top ? import + '\n' : '\n' + import;
    }
};
ImportInsertion import_insertion(const std::string& text,
                                 const std::vector<std::pair<std::string, Span>>& imports);
// The import path of a workspace module (its display name; another package's entry module by the
// package name alone), or nullopt when only an internal label spells it.
std::optional<std::string> import_module_path(const std::string& module, bool package_entry);
} // namespace crux::lsp
