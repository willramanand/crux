// crux doc step 1 (docs/architecture/crux-doc.md "Steps"): `///` blocks attach to items and split
// into body + tags. Usage: crux-doc-tests <tests/doc/basic.cx>
#include "doc/doc_comment.hpp"

#include "crux.hpp"

#include <cstdio>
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

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: crux-doc-tests <basic.cx>");
        fixture(argv[1]);
        edge_cases();
        trailing_and_import();
        std::puts("Doc comment tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Doc comment test failed: %s\n", error.what());
        return 1;
    }
}
