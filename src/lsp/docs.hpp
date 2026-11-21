#pragma once
// `///` documentation above a declaration, shared by completion, hover and signatureHelp. The
// block is found by a live line scan of the (possibly unsaved) text and formatted through
// src/doc/ (D310: body + tag sections, the same parse as `cruxc doc`).
#include "bounds.hpp"
#include "doc/doc_comment.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace crux::lsp {
// Results are cut at max_completion_doc_bytes. Line starts and results are cached per request,
// so untrusted text costs O(size) however many items share a line.
class Docs {
    struct Entry {
        doc::DocComment comment;
        std::string markdown;
    };
    std::map<const std::string*, std::vector<size_t>> starts;
    std::map<std::pair<const std::string*, size_t>, Entry> found;
    const Entry& entry(const std::string& text, Span declaration);

  public:
    // Editor Markdown (doc::editor_markdown) of the block directly above `declaration`'s line.
    const std::string& operator()(const std::string& text, Span declaration) {
        return entry(text, declaration).markdown;
    }
    // The parsed block (body + tags), e.g. for a parameter's `@param` text.
    const doc::DocComment& comment(const std::string& text, Span declaration) {
        return entry(text, declaration).comment;
    }
};
} // namespace crux::lsp
