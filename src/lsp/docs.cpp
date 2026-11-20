#include "docs.hpp"

#include <algorithm>
#include <string_view>

namespace crux::lsp {
const std::string& Docs::operator()(const std::string& text, Span declaration) {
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
    std::vector<std::string_view> block;
    size_t bytes = 0;
    for (size_t above = line; above-- > 0 && bytes <= max_completion_doc_bytes;) {
        std::string_view content(text.data() + begin[above], begin[above + 1] - begin[above]);
        while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
            content.remove_suffix(1);
        }
        size_t first = 0;
        while (first < content.size() && (content[first] == ' ' || content[first] == '\t')) {
            ++first;
        }
        if (content.substr(first, 3) != "///") {
            break;
        }
        content.remove_prefix(first + 3);
        if (!content.empty() && content.front() == ' ') {
            content.remove_prefix(1);
        }
        content = content.substr(0, max_completion_doc_bytes + 1);
        bytes += content.size() + 1;
        block.push_back(content);
    }
    auto& result = at->second;
    for (auto part = block.rbegin(); part != block.rend(); ++part) {
        if (!result.empty()) {
            result += '\n';
        }
        result += *part;
    }
    if (result.size() > max_completion_doc_bytes) {
        size_t cut = max_completion_doc_bytes;
        while (cut > 0 && (static_cast<unsigned char>(result[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        result.resize(cut);
        result += "...";
    }
    return result;
}
} // namespace crux::lsp
