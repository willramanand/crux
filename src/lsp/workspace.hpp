#pragma once
// The workspace index (editor-tooling-r3.md R3c.3, D245-D249): one background Program per
// package source root under the open folders (plus one per standalone module root), each entered
// by a synthetic module that imports every `.cx` file of that root. Its references and
// declarations serve textDocument/references and workspace/symbol. Built on the analysis worker
// from an immutable job; the main thread only reads a finished index.
#include "documents.hpp"

#include <tuple>
#include <unordered_map>

namespace crux::lsp {
// The synthetic entry's file name under each indexed root. It is never read from disk; a real
// file of that name is not indexed (and CRUX_INTERNAL_ANALYSIS_STALL may name it to hold a
// build in tests).
inline constexpr std::string_view workspace_entry_name = "__crux_workspace__.cx";
// Everything one build reads, copied at submission.
struct WorkspaceJob {
    std::vector<fs::path> folders;
    std::shared_ptr<Overlays> overlays = std::make_shared<Overlays>();
    const TargetDescription* target = nullptr;
    bool test_build = true;
    uint64_t generation = 0;
    // Open documents (path key -> version) whose overlay texts the build reads (D246).
    std::map<std::string, int64_t> versions;
};
struct WorkspaceIndex {
    uint64_t generation = 0;
    std::map<std::string, int64_t> versions; // as in the job: requests check both (D246)
    struct File {
        std::string path, key;
        std::shared_ptr<const std::string> text; // as the build read it
    };
    std::vector<File> files;
    // Files whose load failed (syntax error, misplaced import): no uses of theirs are indexed
    // (D-C111). `text` is null when unreadable.
    struct Degraded {
        std::string path, key;
        std::shared_ptr<const std::string> text;
    };
    std::vector<Degraded> degraded;
    // A use or declaration site of one declaration identity (D247).
    struct Site {
        uint32_t file = 0;
        Span span;
        bool declaration = false; // the declaration's own name
        bool operator<(const Site& other) const {
            return std::tie(file, span.start, span.end) <
                   std::tie(other.file, other.span.start, other.span.end);
        }
        bool operator==(const Site& other) const {
            return file == other.file && span.start == other.span.start &&
                   span.end == other.span.end;
        }
    };
    // declaration_identity -> sites, sorted by (file, span), no duplicates.
    std::unordered_map<std::string, std::vector<Site>> references;
    struct Symbol {
        std::string name, container;
        int kind = 0; // LSP SymbolKind
        uint32_t file = 0;
        Span span;
        // Top-level declarations: the declaring module's internal name and `pub` (code action
        // imports, D215 / D253); empty / false for members.
        std::string module;
        bool public_symbol = false;
        bool package_entry = false; // the module is its package's entry: imported by package name
        Span extent; // functions and methods: the whole declaration (call hierarchy, D254)
    };
    std::vector<Symbol> symbols; // declarations in files under the folders (D248)
    size_t programs = 0;
    std::vector<std::string> notes; // roots or files that could not be indexed, why
    const std::vector<Site>* sites(const std::string& identity) const {
        auto found = references.find(identity);
        return found == references.end() ? nullptr : &found->second;
    }
};
// What every reference to one declaration shares (D247): the defining file's path key and the
// declaration name's bytes.
std::string declaration_identity(const std::string& target_key, Span declaration);
// A standalone file's `module a::b` against its path (<root>/a/b.cx): the name parts, the
// module root they imply, and the first part that disagrees with the path (the index skips
// that file; D361 publishes it as a warning).
struct ModulePath {
    std::vector<Span> names; // empty: no module declaration
    fs::path root;
    std::optional<Span> mismatch;
};
ModulePath module_path(const std::string& text, const fs::path& file);
// True when `file` lies under one of `folders` (all normalized).
bool under_folders(const fs::path& file, const std::vector<fs::path>& folders);
// Runs on the analysis worker: stops with AnalysisCancelled when the thread's flag is set.
std::shared_ptr<WorkspaceIndex> build_workspace(const WorkspaceJob& job);
} // namespace crux::lsp
