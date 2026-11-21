// crux doc step 5 (docs/architecture/crux-doc.md "Steps", D307): src/doc/markdown.cpp renders every
// shared vector exactly like scripts/build_manual.py (tests/test_manual_site.py runs the same
// file). Usage: crux-doc-markdown-tests <tests/doc/markdown_cases.json>
#include "doc/markdown.hpp"
#include "lsp_json.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: crux-doc-markdown-tests <markdown_cases.json>\n");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    std::stringstream text;
    text << in.rdbuf();
    auto data = crux::lsp::parse_json(text.str());
    crux::doc::MarkdownOptions options;
    for (const auto& name : data.get("known")->items()) {
        options.known.insert(name.text());
    }
    int failures = 0, cases = 0;
    for (const auto& item : data.get("cases")->items()) {
        ++cases;
        const auto& name = *item.string_at("name");
        auto result = crux::doc::render_markdown(*item.string_at("markdown"), options);
        if (const auto* error = item.string_at("error")) {
            if (result.error != *error) {
                ++failures;
                std::fprintf(stderr, "%s: want error '%s', got '%s'\n", name.c_str(),
                             error->c_str(),
                             result.error ? result.error->c_str() : result.html.c_str());
            }
        } else if (result.error || result.html != *item.string_at("html")) {
            ++failures;
            std::fprintf(stderr, "%s:\n  want %s\n  got  %s\n", name.c_str(),
                         item.string_at("html")->c_str(),
                         result.error ? result.error->c_str() : result.html.c_str());
        }
    }
    // The manual's page rule: exactly one `#` title, else an error at line 1.
    options.require_title = true;
    auto untitled = crux::doc::render_markdown("text\n", options);
    auto titled = crux::doc::render_markdown("# T *x*\n", options);
    if (untitled.error != "1: no `#` title" || titled.error || titled.title != "T x") {
        ++failures;
        std::fprintf(stderr, "require_title: wrong result\n");
    }
    std::printf("%d failures, %d markdown cases\n", failures, cases);
    return failures ? 1 : 0;
}
