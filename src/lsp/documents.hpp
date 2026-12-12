#pragma once
// Documents and analysis.
#include "analysis_session.hpp"
#include "borrow_facts.hpp"
#include "interval_index.hpp"
#include "positions.hpp"

namespace crux::lsp {
// Every open document's text as an immutable snapshot (D212): an analysis on the worker reads
// these while the main thread goes on editing the documents themselves.
class Overlays final : public SourceProvider {
  public:
    std::map<std::string, std::shared_ptr<const std::string>> texts;
    const std::string* text(const fs::path& path) const override {
        auto found = texts.find(path_key(path));
        return found == texts.end() ? nullptr : found->second.get();
    }
};
struct HintIndex; // features_hints.cpp
struct InlayHintItem {
    size_t offset = 0;
    std::string label;
    int kind = 1; // 1 = Type, 2 = Parameter, 0 = none (a custom hint)
    bool pad_left = false, pad_right = false;
    std::string tooltip;
    // Made from borrow-check facts (`moved`, inferred `from p`), not from bindings / parameters:
    // the hints a syntax error drops and the last-good memo keeps (D375).
    bool borrow = false;
};
// Last-good inlay hints of one root-unit function (D375): its text and hints (offsets relative
// to its start) from syntax-clean analyses that answered hint requests over it. Only
// [covered_from, covered_to] (relative, inclusive) was asked for: ranges are never widened
// (D367 keeps a request to the references near it).
struct HintMemo {
    std::string text;
    size_t covered_from = 0, covered_to = 0;
    std::vector<InlayHintItem> hints;
};
struct Analysis {
    int64_t version = 0;
    std::unique_ptr<Source> source;
    std::optional<Program> program;
    ResolutionIndex index;
    // Move / loan facts of the full borrow check (R3d.6, D282); empty for a probe or a file the
    // check never reached. Facts of other units carry their own `source`: filter by it.
    BorrowFacts facts;
    SyntaxLayout layout;
    std::vector<Span> inactive;
    std::vector<std::pair<std::string, Span>> imports;
    // Own imports by the name they bind (`import std::memory;`: memory -> std.memory).
    std::map<std::string, std::string, std::less<>> import_aliases;
    std::set<std::string> inputs;
    bool depends_on_everything = true;
    bool outside_roots = false; // ProjectContext::outside_roots
    std::string context_note;
    // How this analysis's plan spells packages (D237); null for a standalone file. Requests and
    // publishing bind it, so a later analysis of another document never respells this one.
    std::shared_ptr<const PackageSpellings> spellings;
    std::string target;
    bool complete = false;      // every stage ran; otherwise checking stopped at the first error
    bool syntax_failed = false; // the own text had parse errors: never borrow-checked (D227)
    // Position lookups (resolve_at): built on first use, then reused for this analysis.
    std::optional<IntervalIndex> reference_spans, type_path_spans;
    // Own-file diagnostics with an explanation, by span (hover, D344); ids index
    // source->diagnostics.
    std::optional<IntervalIndex> explained_spans;
    // Inlay hint lookup (D367): own-file references by end, call spans; built on first use.
    std::shared_ptr<const HintIndex> hint_index;
    // Root recheck (editor-tooling-r3.md R3c.2, D241-D244). `incremental`: this analysis
    // rechecked units[0] of an earlier one's program (`units_checked` = 1) instead of loading
    // and checking every unit; `fallback`: why an offered earlier analysis was not reused.
    // `reusable`: `program` may serve the next edit's recheck. Only the worker touches these
    // and `program` once the document's version moved past `version`.
    bool incremental = false;
    size_t units_checked = 0;
    std::string fallback;
    bool reusable = false;
    std::vector<UnitOrigin> origins;
    std::string project; // the project context the program was loaded under (root + plan)
    // Probe bases (D272): the ticket of the job that last checked `program`'s disk view (loaded
    // it, or revalidated it in base_blocker) and the open-document paths it saw then. Set by
    // the main thread when the probe returns.
    uint64_t disk_checked = 0;
    std::vector<std::string> overlay_keys;
    // Bytes of composite type names the worker thread's interning table held when this analysis
    // finished (crux/stats, testing): a recheck must not let it grow edit after edit.
    size_t interned_type_name_bytes = 0;
};
struct Document {
    std::string uri, key;
    fs::path path;
    std::string text;
    int64_t version = 0;
    std::string refused; // non-empty: features disabled for this document state
    std::shared_ptr<Analysis> analysis;
    // The latest finished analysis of this document's own text (installed or superseded), the
    // next edit's root recheck base (D241). Once a job takes it, only the worker reads its
    // program: requests use `analysis` only at the document's current version.
    std::shared_ptr<Analysis> base;
    // The completion / signature probes' own recheck base (R3c.7, D256): the latest reusable
    // probe analysis. Never `base` or `analysis` (a probe consumes its base's program), and
    // offered to the next probe only while nothing else holds it.
    std::shared_ptr<Analysis> probe_base;
    int64_t prewarmed_version = -1; // the version an idle prewarm last ran for (D341)
    uint64_t active_tick = 0;       // when it last became the active document (D342)
    // Outline of the last text that parsed; answers documentSymbol while the current text has
    // no syntax tree (D227).
    std::optional<Json> symbols;
    // Inlay hints per function ("fn name" / "method name") while a syntax error hides the borrow
    // facts (D375, editor-r3d.md "Last-good inlay hints").
    std::unordered_map<std::string, HintMemo> hint_memo;
    // Semantic tokens (R3c.5, D251): the last stream answered and its resultId, the base of the
    // next full/delta request. One per document; an id the client sends is only compared.
    std::string tokens_id;
    std::vector<uint32_t> tokens;
    int64_t tokens_cut_noted = -1; // the version whose token cut was announced (D368)
    bool stale = true;
    std::optional<int64_t> published;
    // Scheduling (D212). `generation` counts invalidations, so a finished analysis knows whether
    // its document went stale while it ran. Own edits are `urgent` (no debounce); a document
    // made stale by another one waits until `ready_at` (background dependents).
    uint64_t generation = 0;
    bool urgent = true;
    std::chrono::steady_clock::time_point ready_at{};
    // Immutable copy of `text` handed to analyses; dropped on every text change and made again
    // on first use.
    const std::shared_ptr<const std::string>& shared_text() const {
        if (!snapshot) {
            snapshot = std::make_shared<const std::string>(text);
        }
        return snapshot;
    }
    void text_changed() {
        snapshot.reset();
    }

  private:
    mutable std::shared_ptr<const std::string> snapshot;
};
struct ProjectContext {
    std::unique_ptr<SourcePlan> plan;
    fs::path root;
    std::string note;
    // A manifest above the file, but no package source root of it holds the file (or the
    // graph failed to resolve): the workspace index leaves such a file out (D365).
    bool outside_roots = false;
};
fs::path normal(const fs::path& path);
// Mirrors `crux check`: offline local resolution without writing a lock. A project that
// needs preparation degrades to single-file analysis with an explicit note. Resolved package
// graphs are cached per manifest root (D239) and reused until a manifest or lock the
// resolution read changes on disk (re-checked on every use) or forget_project_contexts() runs
// (workspace/didChangeWatchedFiles, textDocument/didSave). Thread-safe: the worker resolves, the
// main thread forgets.
ProjectContext project_context(const fs::path& file);
void forget_project_contexts();
// Workspace index (R3c.3, D245): every package of the graph resolved at `manifest_root`, each
// with a plan whose entry package is that package, entered at `source_root / entry_name` (the
// synthetic all-modules entry). Empty with `note` set when the project cannot be resolved.
struct WorkspacePackage {
    std::string id;
    fs::path source_root;
    std::unique_ptr<SourcePlan> plan;
    fs::path entry; // the package's own entry file (the plan enters at the synthetic one)
};
std::vector<WorkspacePackage> workspace_packages(const fs::path& manifest_root,
                                                 const std::string& entry_name, std::string& note);
// Cancellable test hold at the start of an analysis or probe of `path`.
void stall_for_tests(const fs::path& path, bool probing = false);
int64_t project_resolutions(); // cp::resolve calls so far (crux/stats)
int64_t analysis_holds();      // test holds begun inside a root recheck so far (crux/stats)
// `name` spells a builtin type (i32, bool, void, ...). Uses the checker's own builtin list: the
// interner pre-seeds the builtin spellings as SymbolIds 1..kBuiltinSymbolCount. (Every short name
// interns, so two TypeNames sharing an id says nothing about builtin-ness.)
inline bool is_builtin_type_name(const std::string& name) {
    const auto id = TypeName(name).symbol_id();
    return id && *id != kEmptySymbolId && *id <= kBuiltinSymbolCount;
}
// One analysis of `text` (the document at `path`, `version`). `probing`: the text holds the
// completion probe; checking records it (D207). Runs on the analysis worker (D212): reads only
// its arguments, and stops with AnalysisCancelled when the thread's cancellation flag is set.
// `base`: the document's latest earlier analysis (an older version, never read by the main
// thread again), whose program a root recheck takes over when the rules allow (D241); an
// interrupted recheck leaves it reusable. `focus`: a probe's cursor byte offset; a probe
// recheck then checks only the root function body holding it (D270). `trust_disk`: the base's
// disk view is known current (D272, base_blocker).
std::shared_ptr<Analysis> analyze(const fs::path& path, const std::string& text, int64_t version,
                                  const SourceProvider& overlays, const TargetDescription& target,
                                  bool probing = false,
                                  const std::shared_ptr<Analysis>& base = nullptr,
                                  std::optional<size_t> focus = std::nullopt,
                                  bool trust_disk = false, bool test_build = true);
} // namespace crux::lsp
