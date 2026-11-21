#include "docs.hpp"

#include "doc/editor.hpp"

#include <algorithm>
#include <string_view>

namespace crux::lsp {
const Docs::Entry& Docs::entry(const std::string& text, Span declaration) {
    auto [lines, fresh] = starts.try_emplace(&text);
    auto& begin = lines->second;
    if (fresh) {
        begin.push_back(0);
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\n') {
                begin.push_back(i + 1);
            }
        }
    }
    const auto line = static_cast<size_t>(
        std::upper_bound(begin.begin(), begin.end(), std::min(declaration.start, text.size())) -
        begin.begin() - 1);
    auto [at, inserted] = found.try_emplace({&text, line});
    if (!inserted) {
        return at->second;
    }
    // The `///` lines directly above, upward until a non-doc line or the byte budget.
    size_t top = line;
    size_t bytes = 0;
    for (size_t above = line; above-- > 0 && bytes <= max_completion_doc_bytes;) {
        std::string_view content(text.data() + begin[above], begin[above + 1] - begin[above]);
        auto first = content.find_first_not_of(" \t");
        // `////` is a plain comment (doc_comment.cpp), not documentation.
        if (first == std::string_view::npos || content.substr(first, 3) != "///" ||
            content.substr(first, 4) == "////") {
            break;
        }
        bytes += std::min(content.size() - first, max_completion_doc_bytes + 1);
        top = above;
    }
    auto& result = at->second;
    if (top == line) {
        return result;
    }
    result.comment = doc::parse_doc_comment(text, {begin[top], begin[line]});
    result.markdown = doc::editor_markdown(result.comment);
    if (result.markdown.size() > max_completion_doc_bytes) {
        size_t cut = max_completion_doc_bytes;
        while (cut > 0 && (static_cast<unsigned char>(result.markdown[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        result.markdown.resize(cut);
        result.markdown += "...";
    }
    return result;
}
} // namespace crux::lsp
