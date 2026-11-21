#pragma once
// Markdown subset -> HTML (docs/architecture/crux-doc.md "HTML site", D307): the same subset and
// output as scripts/build_manual.py's Converter, so the manual and API docs render alike. ATX
// headings (`#`..`###`), paragraphs, `-` / `*` / `1.` lists nested by indent, fenced code (manual
// fence badges), inline code, `*em*` / `**strong**`, `[label](target)`, pipe tables, `>` notes.
// Anything else (raw HTML, images, an unbalanced backtick, ...) is an error, not a silent loss.
// Shared vectors: tests/doc/markdown_cases.json (C++ test + tests/test_manual_site.py).
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace crux::doc {

struct MarkdownOptions {
    // `.md` file names a `[label](x.md#anchor)` may name (rewritten to `x.html`); other targets
    // must be `http(s)://` or `#anchor`.
    std::set<std::string, std::less<>> known;
    // The manual needs exactly one `#` title per page; doc comments have none.
    bool require_title = false;
};

struct Markdown {
    std::string html;
    std::string title; // the `#` heading text without `*` / backticks
    // First error as `<line>: <message>` (1-based line); `html` is then empty.
    std::optional<std::string> error;
};

Markdown render_markdown(std::string_view text, const MarkdownOptions& options = {});

} // namespace crux::doc
