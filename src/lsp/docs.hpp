#pragma once
// `///` documentation lines above a declaration (D208), shared by completion, hover and
// signatureHelp.
#include "bounds.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace crux::lsp {
// `///` lines directly above a declaration's line, as raw Markdown (D208), cut at
// max_completion_doc_bytes. Line starts and results are cached per request, so untrusted text
// costs O(size) however many items share a line.
class Docs {
    std::map<const std::string*, std::vector<size_t>> starts;
    std::map<std::pair<const std::string*, size_t>, std::string> found;

  public:
    const std::string& operator()(const std::string& text, Span declaration);
};
} // namespace crux::lsp
