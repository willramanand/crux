#pragma once
// Doc comments as editor Markdown (crux-doc.md step 4, D310): the LSP hover / completion /
// signatureHelp text of a `///` block, built from the same parse as `cruxc doc` (doc_comment.hpp)
// so an editor shows what the JSON / HTML docs show.

#include "doc/doc_comment.hpp"

#include <string>
#include <string_view>

namespace crux::doc {

// `{@link path}` -> `` `path` ``, `{@link path label}` -> `label`, outside ``` fences and code
// spans (the doc_links rule); everything else verbatim. The JSON `doc` body through this = the
// hover body.
std::string link_text(std::string_view body);

// Plain text of a Markdown line (search index + A-Z summaries): link_text, then code-span
// backticks dropped (span text kept verbatim), `*` / `**` emphasis marks dropped outside code
// spans, `[label](target)` -> label, newlines -> spaces.
std::string plain_text(std::string_view text);

// Tag text folded onto one line (continuation lines joined by single spaces), links as link_text.
std::string tag_line(std::string_view text);

// Body (link_text) followed by one section per tag kind, in this order: Parameters, Returns,
// Fails, Panics, Deprecated, Since, See, Examples. Unknown tags are left out (W0707 flags them).
std::string editor_markdown(const DocComment& comment);

} // namespace crux::doc
