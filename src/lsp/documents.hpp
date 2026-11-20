#pragma once
// Documents and analysis.
#include "interval_index.hpp"
#include "positions.hpp"

namespace crux::lsp {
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
    // How this analysis's plan spells packages (D237); null for a standalone file. Requests and
    // publishing bind it, so a later analysis of another document never respells this one.
    std::shared_ptr<const PackageSpellings> spellings;
    std::string target;
    bool complete = false; // every stage ran; otherwise checking stopped at the first error
    // Position lookups (resolve_at): built on first use, then reused for this analysis.
    std::optional<IntervalIndex> reference_spans, type_path_spans;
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
fs::path normal(const fs::path& path);
// Mirrors `crux check`: offline local resolution without writing a lock. A project that
// needs preparation degrades to single-file analysis with an explicit note.
ProjectContext project_context(const fs::path& file);
// `probing`: the text holds the completion probe; checking records it (D207).
std::shared_ptr<Analysis> analyze(const Document& document, const SourceProvider& overlays,
                                  const TargetDescription& target, bool probing = false);
} // namespace crux::lsp
