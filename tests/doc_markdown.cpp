// crux doc step 5 (docs/architecture/crux-doc.md "Steps", D307): src/doc/markdown.cpp renders every
// shared vector exactly like scripts/build_manual.py (tests/test_manual_site.py runs the same
// file). Usage: crux-doc-markdown-tests <tests/doc/markdown_cases.json>
#include "doc/html.hpp"
#include "doc/markdown.hpp"
#include "lsp_json.hpp"

#include <chrono>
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
    // Malformed doc JSON: a type id that is not `module::Name` is a clean error, never a throw;
    // a well-formed one renders and its search index has no row without a page.
    const std::string bad =
        R"({"modules":[{"path":"m","items":[{"id":"x","kind":"struct","name":"P"}]}]})";
    const std::string good =
        R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"}]}]})";
    auto refused = crux::doc::render_site(bad, {});
    auto rendered = crux::doc::render_site(good, {});
    bool empty_url = false;
    for (const auto& page : rendered.pages) {
        empty_url = empty_url || (page.path == "search-index.js" &&
                                  page.html.find(",\"\"],") != std::string::npos);
    }
    if (refused.error != "malformed doc JSON: type id `x` is not `m::P`" || rendered.error ||
        empty_url) {
        ++failures;
        std::fprintf(stderr, "render_site malformed JSON: wrong result\n");
    }
    // Phase end security review: unclosed `*` / `**` openers rescanned to the end of the
    // paragraph (quadratic; 300k openers ran for minutes on old code, here linear).
    std::string stars;
    for (int i = 0; i < 300000; ++i) {
        stars += "*a **b ";
    }
    auto flat = crux::doc::render_markdown(stars + "\n");
    if (flat.error || flat.html.find("<em>") != std::string::npos ||
        flat.html.find("<strong>") != std::string::npos) {
        ++failures;
        std::fprintf(stderr, "unclosed emphasis: wrong result\n");
    }
    // C nits 1: `[` runs with no `]`, and `[a](bb[a](bb...` with no `)`, rescanned to the end of
    // the text per `[` (quadratic; ~10 s per 100k on old code, here linear and ms).
    for (const char* unit : {"[", "[a](bb", "[a]"}) {
        std::string brackets;
        for (int i = 0; i < 300000; ++i) {
            brackets += unit;
        }
        const auto start = std::chrono::steady_clock::now();
        auto result = crux::doc::render_markdown(brackets + "\n");
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (result.error || result.html.find("<a ") != std::string::npos || seconds > 5.0) {
            ++failures;
            std::fprintf(stderr, "unclosed link '%s': wrong result or %.1f s\n", unit, seconds);
        }
    }
    // Crafted names in doc JSON never make a page path that leaves the site directory.
    const std::string crafted =
        R"({"modules":[{"path":"..\\..\\x","items":[{"id":"..\\..\\x::P/Q:R","kind":"struct",)"
        R"("name":"P/Q:R"}]},{"path":"C:/evil","items":[]},{"path":"..","items":[]}]})";
    auto hostile = crux::doc::render_site(crafted, {});
    bool escaped = static_cast<bool>(hostile.error);
    for (const auto& page : hostile.pages) {
        // At most `dir/file`, the file not a dot name, no separator or drive bytes in it.
        auto slash = page.path.find('/');
        auto file = slash == std::string::npos ? page.path : page.path.substr(slash + 1);
        escaped = escaped || file.empty() || file.front() == '.' ||
                  file.find_first_of("/\\:") != std::string::npos;
    }
    if (escaped || hostile.pages.empty()) {
        ++failures;
        std::fprintf(stderr, "crafted page stems: a page path leaves the site\n");
    }
    std::printf("%d failures, %d markdown cases\n", failures, cases);
    return failures ? 1 : 0;
}
