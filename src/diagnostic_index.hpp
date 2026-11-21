// The diagnostic code index: code -> meaning + manual chapters, generated from
// docs/manual/13-diagnostics.md (scripts/gen_diagnostic_index.py -> diagnostic_index.inc, D263).
// `crux explain` and the language server (diagnostic link, hover) read it.
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
struct DiagnosticChapter {
    const char* file;    // "06-borrowing.md"
    const char* title;   // the chapter's `#` heading
    const char* section; // `##` heading where the code is shown, "" when none
    const char* anchor;  // GitHub-style anchor of the section, "" when none
};
struct DiagnosticCode {
    const char* code;
    const char* meaning;
    int first, count; // chapters[first .. first + count)
};
struct DiagnosticExplanation {
    std::string_view code, meaning;
    std::vector<DiagnosticChapter> chapters;
};
// The index row for `code` (`E0202`, case-insensitive); nullopt for an unknown code.
std::optional<DiagnosticExplanation> explain_diagnostic(std::string_view code);
// Plain text for `crux explain`: the row + where the manual shows the code.
std::string explain_text(const DiagnosticExplanation& explanation);
// Markdown for editors: bold code, meaning, chapters (linked to `manual_uri` + file when it is
// non-empty, a directory URI ending in '/').
std::string explain_markdown(const DiagnosticExplanation& explanation, std::string_view manual_uri);
// `crux explain CODE`: prints to stdout; 0 on success, 1 for an unknown code, 2 for bad usage.
int run_explain(int argc, char** argv);
} // namespace crux
