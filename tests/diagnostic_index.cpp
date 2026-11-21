// manual_link (D264, D275): the codeDescription target of a diagnostic code. A first chapter
// that shows the code under no `##` section links to the chapter file, not to `#code-index`
// (that anchor only exists in 13-diagnostics.md).
#include "diagnostic_index.hpp"

#include <cstdio>
#include <exception>
#include <string>

namespace {
int failures = 0;
void expect_link(const char* code, const std::string& expected) {
    const auto explanation = crux::explain_diagnostic(code);
    const auto link = explanation ? crux::manual_link(*explanation) : std::string("<unknown>");
    if (link != expected) {
        std::fprintf(stderr, "%s: expected '%s', got '%s'\n", code, expected.c_str(), link.c_str());
        ++failures;
    }
}
} // namespace

int main() {
    try {
        expect_link("E0005", "02-toolchain.md");              // chapter without a section
        expect_link("E0003", "13-diagnostics.md#code-index"); // the index chapter without a section
        expect_link("E0001", "13-diagnostics.md#code-index"); // no chapter
        expect_link("E0004", "03-types.md#bool-and-comparisons"); // a chapter section
    } catch (const std::exception& error) {
        std::fprintf(stderr, "diagnostic-index-links: %s\n", error.what());
        return 1;
    }
    if (failures == 0) {
        std::puts("diagnostic-index-links: ok");
    }
    return failures == 0 ? 0 : 1;
}
