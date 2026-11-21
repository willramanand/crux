#include "diagnostic_index.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace crux {
#include "diagnostic_index.inc"
namespace {
constexpr size_t max_explain_code = 16;
}

std::optional<DiagnosticExplanation> explain_diagnostic(std::string_view code) {
    // Codes are 5 characters (E0202); anything longer is unknown without a copy (R3d phase end
    // security review: the argument is caller input).
    if (code.size() > max_explain_code) {
        return std::nullopt;
    }
    std::string upper(code);
    for (auto& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    for (const auto& entry : diagnostic_codes) {
        if (upper == entry.code) {
            DiagnosticExplanation found{entry.code, entry.meaning, {}};
            for (int i = 0; i < entry.count; ++i) {
                found.chapters.push_back(diagnostic_chapters[entry.first + i]);
            }
            return found;
        }
    }
    return std::nullopt;
}
namespace {
// "06-borrowing.md" -> "6".
std::string chapter_number(const char* file) {
    std::string number;
    for (const char* c = file; *c >= '0' && *c <= '9'; ++c) {
        number += *c;
    }
    const auto first = number.find_first_not_of('0');
    return first == std::string::npos ? number : number.substr(first);
}
std::string chapter_label(const DiagnosticChapter& chapter) {
    std::string label = "chapter " + chapter_number(chapter.file) + ", " + chapter.title;
    if (*chapter.section) {
        label += ", section \"" + std::string(chapter.section) + '"';
    }
    return label;
}
} // namespace
std::string manual_link(const DiagnosticExplanation& explanation) {
    if (explanation.chapters.empty()) {
        return "13-diagnostics.md#code-index";
    }
    const auto& chapter = explanation.chapters[0];
    std::string link = chapter.file;
    if (*chapter.anchor) {
        link += std::string("#") + chapter.anchor;
    } else if (link == "13-diagnostics.md") {
        link += "#code-index";
    }
    return link;
}
std::string explain_text(const DiagnosticExplanation& explanation) {
    std::string out;
    out += explanation.code;
    out += ": ";
    out += explanation.meaning;
    out += '\n';
    for (const auto& chapter : explanation.chapters) {
        out += "  manual: " + chapter_label(chapter) + " (docs/manual/" + chapter.file;
        if (*chapter.anchor) {
            out += std::string("#") + chapter.anchor;
        }
        out += ")\n";
    }
    if (explanation.chapters.empty()) {
        out += "  manual: chapter 13, Reading diagnostics "
               "(docs/manual/13-diagnostics.md#code-index)\n";
    }
    return out;
}
std::string explain_markdown(const DiagnosticExplanation& explanation,
                             std::string_view manual_uri) {
    std::string out = "**";
    out += explanation.code;
    out += "**: ";
    out += explanation.meaning;
    for (const auto& chapter : explanation.chapters) {
        out += "\n\nManual: ";
        const auto label = chapter_label(chapter);
        if (manual_uri.empty()) {
            out += label;
        } else {
            out += '[' + label + "](" + std::string(manual_uri) + chapter.file;
            if (*chapter.anchor) {
                out += std::string("#") + chapter.anchor;
            }
            out += ')';
        }
    }
    return out;
}
int run_explain(int argc, char** argv) {
    // argv[0] = "explain"
    if (argc != 2) {
        std::fputs("usage: crux explain CODE   (for example crux explain E0202)\n", stderr);
        return 2;
    }
    const auto found = explain_diagnostic(argv[1]);
    if (!found) {
        // Echo at most max_explain_code characters of the argument.
        std::fprintf(stderr,
                     "crux explain: unknown code '%.*s%s' (codes look like E0202, W0700, P0001; "
                     "the index is manual chapter 13)\n",
                     static_cast<int>(std::min(std::strlen(argv[1]), max_explain_code)), argv[1],
                     std::strlen(argv[1]) > max_explain_code ? "..." : "");
        return 1;
    }
    std::fputs(explain_text(*found).c_str(), stdout);
    return 0;
}
} // namespace crux
