#pragma once
// `///` doc comments (docs/architecture/crux-doc.md "Source", "Tags"): block detection from lexer
// trivia, attachment to the items they sit directly above, and the body + block-tag split.

#include "crux.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::doc {

// A run of consecutive `///` lines (one newline apart, nothing else between). `target` = the
// byte offset of the token directly below the block, or npos when a blank line, another comment
// or the end of file follows (such a block documents nothing).
struct DocBlock {
    Span span;
    size_t target;
};
std::vector<DocBlock> doc_blocks(const std::string& text, const std::vector<Trivia>& trivia);

// Sets `doc` on the module (block above `module x;`) and on every fn, method, const, type alias,
// struct, field, enum, variant and global whose first token sits directly below a block.
// Returns a W0701 warning per block that attaches to nothing (not followed by an item).
std::vector<Diagnostic> attach_doc_comments(const Source& source, const std::vector<Token>& tokens,
                                            const std::vector<Trivia>& trivia, Module& module);

// One block tag (`@name argument text`). `argument` = first word for tags keyed by a name
// (`@param`, `@fails`, `@see`), the rest of the tag line for `@example` (fence attrs), else empty.
// `text` continues on following lines until the next tag (fences kept verbatim).
struct DocTag {
    std::string name, argument, text;
    Span span; // the tag line, from `@`
};
struct DocComment {
    std::string body;    // Markdown before the first tag, `/// ` prefix stripped
    std::string summary; // first sentence of the body, newlines folded to spaces
    std::vector<DocTag> tags;
};
// Splits the block at `span` of `text` (as found by doc_blocks) into body + tags. A line starting
// with `@` inside a ``` fence is body / tag text, not a tag.
DocComment parse_doc_comment(std::string_view text, Span span);

// One `@example` doc-test (crux-doc.md "`@example` doc-tests"): the first ```crux fence after the
// tag, before the next tag. `attrs` = tag argument + fence info after `crux` (manual fence attrs,
// D301); `output` = the body of a ```output fence after it in the same tag (expect-output).
struct DocExample {
    std::string attrs, code;
    std::optional<std::string> output;
    size_t fence; // byte offset of the opening ```crux line
};
// An `@example` with no ```crux fence yields nothing.
std::vector<DocExample> doc_examples(std::string_view text, Span span);
// Info string of a fence line: `line` with leading spaces / tabs, the backtick run and surrounding
// whitespace removed (`  ``` crux run` -> `crux run`). Empty when `line` is no ``` fence.
std::string_view fence_info(std::string_view line);
// `crux` or `crux attrs`: the info of a fence doc_examples runs.
bool crux_info(std::string_view info);
std::string summary_of(std::string_view body);

} // namespace crux::doc
