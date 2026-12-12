#include "diagnostic_index.hpp"

#include "diagnostic_render.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <iterator>

namespace crux {
namespace {
#include "diagnostic_chapters.inc"
#define DIAGNOSTIC(code, meaning, chapters) {#code, meaning, links_##code},
constexpr DiagnosticCode diagnostic_codes[] = {
#include "diagnostic_index.inc"
};
#undef DIAGNOSTIC
constexpr size_t max_explain_code = 16;
} // namespace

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
            for (auto chapter = entry.chapters; chapter->file; ++chapter) {
                found.chapters.push_back(*chapter);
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
std::string explain_text_formatted(const DiagnosticExplanation& explanation, bool color) {
    if (!color) {
        return explain_text(explanation);
    }
    const auto p = ansi_palette(true);
    const char first = explanation.code.empty() ? '\0' : explanation.code[0];
    const auto code_color = (first == 'E' || first == 'P' || first == 'F') ? p.red_bold
                            : first == 'W'                                 ? p.yellow_bold
                                                                           : p.cyan_bold;
    std::string out;
    out += code_color;
    out += explanation.code;
    out += p.reset;
    out += ": ";
    out += p.bold;
    out += explanation.meaning;
    out += p.reset;
    out += '\n';
    for (const auto& chapter : explanation.chapters) {
        out += "  ";
        out += p.cyan_bold;
        out += "manual:";
        out += p.reset;
        out += ' ';
        out += chapter_label(chapter);
        out += " (docs/manual/";
        out += chapter.file;
        if (*chapter.anchor) {
            out += std::string("#") + chapter.anchor;
        }
        out += ")\n";
    }
    if (explanation.chapters.empty()) {
        out += "  ";
        out += p.cyan_bold;
        out += "manual:";
        out += p.reset;
        out += " chapter 13, Reading diagnostics (docs/manual/13-diagnostics.md#code-index)\n";
    }
    return out;
}

int run_explain(int argc, char** argv) {
    // argv[0] = "explain"
    std::string color_flag;
    std::string code_arg;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--color=")) {
            color_flag = std::string(arg.substr(8));
            if (!valid_color_value(color_flag)) {
                std::fputs("crux explain: --color takes auto, always or never\n", stderr);
                return 2;
            }
        } else if (arg == "--color" && i + 1 < argc) {
            color_flag = argv[++i];
            if (!valid_color_value(color_flag)) {
                std::fputs("crux explain: --color takes auto, always or never\n", stderr);
                return 2;
            }
        } else if (arg.starts_with('-') || !code_arg.empty()) {
            std::fputs("usage: crux explain CODE [--color=auto|always|never]   (for example crux "
                       "explain E0202)\n",
                       stderr);
            return 2;
        } else {
            code_arg = std::string(arg);
        }
    }
    if (code_arg.empty()) {
        std::fputs(
            "usage: crux explain CODE [--color=auto|always|never]   (for example crux explain "
            "E0202)\n",
            stderr);
        return 2;
    }
    const auto found = explain_diagnostic(code_arg);
    if (!found) {
        // Echo at most max_explain_code characters of the argument.
        std::fprintf(
            stderr,
            "crux explain: unknown code '%.*s%s' (codes look like E0202, W0700, P0001, F0001; "
            "the index is manual chapter 13)\n",
            static_cast<int>(std::min(code_arg.size(), max_explain_code)), code_arg.c_str(),
            code_arg.size() > max_explain_code ? "..." : "");
        return 1;
    }
    const bool use_color = resolve_color(color_flag, false, true);
    const auto text = explain_text_formatted(*found, use_color);
    std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
    return 0;
}
} // namespace crux
