// crux doc step 1 (docs/architecture/crux-doc.md "Steps"): `///` blocks attach to items and split
// into body + tags. Usage: crux-doc-tests <tests/doc/basic.cx>
#include "doc/doc_comment.hpp"

#include "crux.hpp"
#include "doc/editor.hpp"
#include "doc/model.hpp"
#include "lsp/docs.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

template <class T> const T& named(const std::vector<T>& items, const std::string& name) {
    for (const auto& item : items) {
        if (item.name == name) {
            return item;
        }
    }
    throw std::runtime_error("no item " + name);
}

std::string slice(const crux::Source& source, crux::Span span) {
    return source.text.substr(span.start, span.end - span.start);
}

void fixture(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "cannot open " + path);
    std::stringstream text;
    text << in.rdbuf();
    crux::Source source{path, text.str(), {}};
    std::vector<crux::Trivia> trivia;
    auto tokens = crux::lex(source, &trivia);
    auto module = crux::parse(source, tokens);
    require(source.diagnostics.empty(), "fixture parses");
    auto warnings = crux::doc::attach_doc_comments(source, tokens, trivia, module);

    // Module doc: block above `module geo;`.
    auto module_doc = crux::doc::parse_doc_comment(source.text, module.doc);
    require(module_doc.body == "Geometry helpers. Second sentence.\n\nMore detail.", "module body");
    require(module_doc.summary == "Geometry helpers.", "module summary");

    // Struct + field (with and without `pub`), enum + variant.
    const auto& point = named(module.structures, "Point");
    require(slice(source, point.doc) == "/// A point on the grid.", "struct doc");
    require(crux::doc::parse_doc_comment(source.text, named(point.fields, "x").doc).body ==
                "Horizontal position.",
            "pub field doc");
    require(named(point.fields, "y").doc.end == 0, "undocumented field has no doc");
    const auto& error = named(module.enumerations, "LoadError");
    require(crux::doc::parse_doc_comment(source.text, error.doc).summary ==
                "Why a point fails to load.",
            "enum doc");
    require(crux::doc::parse_doc_comment(source.text, named(error.variants, "missing").doc).body ==
                "The file is missing.",
            "variant doc");
    require(named(error.variants, "invalid").doc.end == 0, "undocumented variant");

    // fn with params / returns / fails / example; a fenced `@` line stays body.
    auto scale = crux::doc::parse_doc_comment(source.text, named(module.functions, "scale").doc);
    require(scale.summary == "Scales a value.", "fn summary");
    require(scale.body.find("@not_a_tag inside a fence") != std::string::npos, "fenced @ is body");
    require(scale.tags.size() == 5, "five tags");
    require(scale.tags[0].name == "param" && scale.tags[0].argument == "value" &&
                scale.tags[0].text == "the input,\n  wrapped onto a second line",
            "param continues on the next line");
    require(scale.tags[1].argument == "factor" && scale.tags[1].text == "how much", "param 2");
    require(scale.tags[2].name == "returns" && scale.tags[2].argument.empty() &&
                scale.tags[2].text == "the scaled value",
            "returns");
    require(scale.tags[3].name == "fails" && scale.tags[3].argument == "missing" &&
                scale.tags[3].text == "when absent",
            "fails variant");
    require(scale.tags[4].name == "example" && scale.tags[4].argument == "run expect-exit=0" &&
                scale.tags[4].text == "```crux\nmodule m;\n```",
            "example attrs + fence");
    require(slice(source, scale.tags[2].span) == "@returns the scaled value", "tag span");
    require(named(module.functions, "tail").doc.end == 0, "blank line breaks attachment");

    // W0701: inside a body, and above a blank line.
    require(warnings.size() == 2, "two orphan blocks, got " + std::to_string(warnings.size()));
    for (const auto& warning : warnings) {
        require(warning.code == "W0701", "orphan code");
    }
    require(slice(source, warnings[0].span) == "/// orphan inside a body", "orphan 1");
    require(slice(source, warnings[1].span) == "/// orphan above a blank line", "orphan 2");
}

void edge_cases() {
    // `////` is a plain comment; a plain comment between block and item breaks attachment; a block
    // at end of file is an orphan; an `@target` line belongs to the item below the block.
    crux::Source source{"edge.cx",
                        "module m;\n//// not doc\nfn a() {}\n/// broken\n// plain\nfn b() {}\n"
                        "/// targeted\n@target::os(\"linux\")\nfn c() {}\n/// end",
                        {}};
    std::vector<crux::Trivia> trivia;
    auto tokens = crux::lex(source, &trivia);
    auto module = crux::parse(source, tokens);
    require(source.diagnostics.empty(), "edge parses");
    auto warnings = crux::doc::attach_doc_comments(source, tokens, trivia, module);
    require(named(module.functions, "a").doc.end == 0, "//// is not doc");
    require(named(module.functions, "b").doc.end == 0, "plain comment breaks attachment");
    require(slice(source, named(module.functions, "c").doc) == "/// targeted", "@target item doc");
    require(warnings.size() == 2, "broken + end orphans");
}

void trailing_and_import() {
    // A `///` after code on its line documents nothing (W0701), never the next item; a block above
    // `import` is an orphan too (imports are not documented items).
    crux::Source source{
        "trail.cx",
        "module m;\n/// on import\nimport std::io;\nconst A: i32 = 1; /// the answer\n"
        "const B: i32 = 2;\n",
        {}};
    std::vector<crux::Trivia> trivia;
    auto tokens = crux::lex(source, &trivia);
    auto module = crux::parse(source, tokens);
    require(source.diagnostics.empty(), "trail parses");
    auto warnings = crux::doc::attach_doc_comments(source, tokens, trivia, module);
    require(named(module.constants, "B").doc.end == 0, "trailing /// does not document B");
    require(warnings.size() == 2,
            "import + trailing orphans, got " + std::to_string(warnings.size()));
    require(slice(source, warnings[0].span) == "/// on import", "import orphan");
    require(slice(source, warnings[1].span) == "/// the answer", "trailing orphan");
}

crux::Module parse_doc(crux::Source& source, std::vector<crux::Diagnostic>& warnings) {
    std::vector<crux::Trivia> trivia;
    auto tokens = crux::lex(source, &trivia);
    auto module = crux::parse(source, tokens);
    require(source.diagnostics.empty(), source.path + " parses");
    warnings = crux::doc::attach_doc_comments(source, tokens, trivia, module);
    return module;
}

void crlf_and_bom() {
    // CRLF lines: the `\r` never lands in body / tag text; blocks still attach.
    crux::Source crlf{
        "crlf.cx",
        "/// Mod doc.\r\nmodule m;\r\n/// Adds.\r\n/// More.\r\n/// @returns the sum\r\n"
        "///   on two lines\r\nfn a() {}\r\n",
        {}};
    std::vector<crux::Diagnostic> warnings;
    auto module = parse_doc(crlf, warnings);
    require(warnings.empty(), "crlf: no orphan");
    auto fn = crux::doc::parse_doc_comment(crlf.text, named(module.functions, "a").doc);
    require(fn.body == "Adds.\nMore." && fn.summary == "Adds.", "crlf body: " + fn.body);
    require(fn.tags.size() == 1 && fn.tags[0].text == "the sum\n  on two lines", "crlf tag text");
    require(crux::doc::parse_doc_comment(crlf.text, module.doc).body == "Mod doc.", "crlf module");

    // A UTF-8 BOM before a `///` on the first line: the line still starts the block, so the
    // module doc attaches (it used to be an orphan: the BOM bytes counted as code before it).
    crux::Source bom{"bom.cx", "\xEF\xBB\xBF/// Mod doc.\nmodule m;\n", {}};
    auto bom_module = parse_doc(bom, warnings);
    require(warnings.empty(), "bom: module doc is no orphan");
    require(crux::doc::parse_doc_comment(bom.text, bom_module.doc).body == "Mod doc.", "bom doc");
}

void indented_fence() {
    // An `@` line inside an indented fence (`///   ```crux`) is body, not a tag; the example
    // fence is found through the indent too.
    crux::Source source{
        "fence.cx",
        "module m;\n/// Does it.\n///   ```crux\n///   @example nope\n///   "
        "```\n/// @example run\n///   ```crux\n///   fn x() {}\n///   ```\nfn a() {}\n",
        {}};
    std::vector<crux::Diagnostic> warnings;
    auto module = parse_doc(source, warnings);
    const auto& doc = named(module.functions, "a").doc;
    auto parsed = crux::doc::parse_doc_comment(source.text, doc);
    require(parsed.body.find("@example nope") != std::string::npos, "indented fence keeps @ line");
    require(parsed.tags.size() == 1 && parsed.tags[0].argument == "run", "one real tag");
    auto examples = crux::doc::doc_examples(source.text, doc);
    require(examples.size() == 1 && examples[0].code == "  fn x() {}\n",
            "example in indented fence");
}

// Editor Markdown (LSP hover, D310): link text, sections in fixed order, unknown tags dropped.
void editor_markdown() {
    const std::string text = "/// Reads {@link a::b} and `{@link raw}`.\n"
                             "/// @fails missing when\n///   absent\n/// @param n the count\n"
                             "/// @deprecated use {@link c label}\n/// @odd skipped\n"
                             "/// @example run\n/// ```crux\n/// module m;\n/// ```\n";
    auto comment = crux::doc::parse_doc_comment(text, {0, text.size()});
    auto markdown = crux::doc::editor_markdown(comment);
    require(markdown == "Reads `a::b` and `{@link raw}`.\n\n**Parameters**\n\n- `n` the count"
                        "\n\n**Fails**\n\n- `missing` when absent\n\n**Deprecated** use label"
                        "\n\n**Example**\n\n```crux\nmodule m;\n```",
            "editor markdown: " + markdown);
}

// Search-index summaries (C bench 4): Markdown marks dropped, text kept.
void plain_text() {
    auto plain =
        crux::doc::plain_text("Moves *a* **point**; see {@link Point.x} and {@link Side.left the "
                              "left side}, `a * b`, [the lower one]({@link foo}).");
    require(plain == "Moves a point; see Point.x and the left side, a * b, the lower one.",
            "plain text: " + plain);
    plain = crux::doc::plain_text("No marks [here] (x) at\nall.");
    require(plain == "No marks [here] (x) at all.", "plain text verbatim: " + plain);
    // C bench 5: only paired emphasis delimiters go; literal `*` / `_` (math, snake_case) stay.
    plain =
        crux::doc::plain_text("Returns a * b or 2*n for snake_case __bold__ _it_ ***both*** *x.");
    require(plain == "Returns a * b or 2*n for snake_case bold it both *x.",
            "plain text literal marks: " + plain);
    // C bench 6 (D340): mixed-length runs pair per CommonMark; only the unpaired mark stays.
    const std::pair<const char*, const char*> mixed[] = {{"***a* b**", "a b"}, {"**c* x", "*c x"},
                                                         {"x *d**", "x d*"},   {"***e***", "e"},
                                                         {"*f**g**h*", "fgh"}, {"a**b*", "a**b*"}};
    for (const auto& [markdown, want] : mixed) {
        plain = crux::doc::plain_text(markdown);
        require(plain == want, std::string("plain text mixed runs: ") + markdown + " -> " + plain);
    }
}

// D348 guard: doc_links over every block of a file must scale linearly. The old searches ran to
// the end of the file for each doc line without a `{@link` (quadratic: 4x the blocks -> ~16x
// the time). Ratio of the best of several interleaved runs, 4x blocks: linear ~4, bound 9.
// Shared-host load (tests/host_timing.py): small / large runs alternate so a load burst hits
// both minimums alike, and a failing ratio is re-measured (more attempts when the gate's
// CRUX_TEST_TIMEOUT_SCALE says the host is busy); a quadratic search fails every attempt.
struct LinksCorpus {
    std::string text;
    std::vector<crux::Span> docs;
    explicit LinksCorpus(size_t blocks) {
        for (size_t i = 0; i < blocks; ++i) {
            const size_t start = text.size();
            text += "/// Plain doc line without links.\n/// A second one, see `code`.\n";
            docs.push_back({start, text.size()});
            text += "fn f" + std::to_string(i) + "() {}\n";
        }
    }
    double seconds() const {
        size_t found = 0;
        const auto begin = std::chrono::steady_clock::now();
        for (const auto& doc : docs) {
            found += crux::doc::doc_links(text, doc).size();
        }
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - begin;
        require(found == 0, "links scaling: no links expected");
        return took.count();
    }
};

// c-debt-batch8 (crux-doc 4 review row): the LSP Docs line scan capped its byte count but
// parse_doc_comment still copied a huge `///` line whole (old: body ~1 MB). Now at most twice
// the editor budget is parsed, cut on a UTF-8 boundary, and the Markdown ends in "...".
void huge_doc_line_is_bounded() {
    const size_t budget = crux::lsp::max_completion_doc_bytes;
    for (const std::string& unit : {std::string("x"), std::string("\xc3\xa9")}) {
        std::string text = "module m;\n/// x";
        for (size_t i = 0; i < 500000; ++i) {
            text += unit;
        }
        text += "\nfn f(): i32 { return 0; }\n";
        const auto at = text.find("fn f");
        crux::lsp::Docs docs;
        const auto& markdown = docs(text, {at, at + 4});
        require(markdown.size() <= budget + 3 && markdown.ends_with("..."),
                "huge doc line markdown size " + std::to_string(markdown.size()));
        const auto& body = docs.comment(text, {at, at + 4}).body;
        require(body.size() <= 2 * budget,
                "huge doc line body size " + std::to_string(body.size()));
        require(body.starts_with('x') && (body.size() - 1) % unit.size() == 0,
                "huge doc line body cut inside a UTF-8 sequence");
    }
    // Lines below a huge one keep their tags (signature help reads `@param`).
    {
        std::string tagged = "/// " + std::string(500000, 'y') +
                             "\n/// @param x the value\nfn f(x: i32): i32 { return x; }\n";
        const auto at = tagged.find("fn f");
        crux::lsp::Docs docs;
        const auto& comment = docs.comment(tagged, {at, at + 4});
        require(comment.body.size() <= budget + 1, "huge first line body size");
        require(comment.tags.size() == 1 && comment.tags[0].name == "param" &&
                    comment.tags[0].argument == "x" && comment.tags[0].text == "the value",
                "huge first line lost its @param tag");
    }
    // A small block is untouched.
    const std::string text = "/// Short.\nfn f(): i32 { return 0; }\n";
    const auto at = text.find("fn f");
    crux::lsp::Docs docs;
    require(docs(text, {at, at + 4}) == "Short.", "small doc block: " + docs(text, {at, at + 4}));
}

void links_scale_linearly() {
    const LinksCorpus small_corpus(6000), large_corpus(24000);
    double scale = 1;
    if (const auto env = crux::environment_value("CRUX_TEST_TIMEOUT_SCALE")) {
        char* end = nullptr;
        const double parsed = std::strtod(env->c_str(), &end);
        if (end != env->c_str() && parsed > 1 && parsed < 16) {
            scale = parsed;
        }
    }
    const int attempts = 2 + static_cast<int>(scale);
    double ratio = 0;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        double small = 1e9, large = 1e9;
        for (int run = 0; run < 5; ++run) {
            small = std::min(small, small_corpus.seconds());
            large = std::min(large, large_corpus.seconds());
        }
        ratio = large / std::max(small, 1e-6);
        std::printf("doc_links scaling: 6k blocks %.4f s, 24k %.4f s, ratio %.1f (bound 9)\n",
                    small, large, ratio);
        if (ratio < 9.0) {
            return;
        }
    }
    require(ratio < 9.0, "doc_links scales superlinearly (D348): ratio " + std::to_string(ratio));
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: crux-doc-tests <basic.cx>");
        fixture(argv[1]);
        edge_cases();
        trailing_and_import();
        crlf_and_bom();
        indented_fence();
        editor_markdown();
        plain_text();
        links_scale_linearly();
        huge_doc_line_is_bounded();
        std::puts("Doc comment tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Doc comment test failed: %s\n", error.what());
        return 1;
    }
}
