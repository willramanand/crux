// Text-span helpers of src/resolution.cpp that have no LSP-reachable case of their own.
// module_declaration_path (r3c-bugs-1 carry): the declaration is the first token only; with
// none, a later identifier `module` (`s.module::x`) must not be taken as the declaration
// (import_insertion put the new import mid-body).
#include "crux.hpp"

#include <cstdio>
#include <exception>
#include <string>
#include <vector>

namespace {
int failures = 0;
std::string joined(const std::string& text, const std::vector<crux::Span>& spans) {
    std::string out;
    for (const auto& span : spans) {
        out += (out.empty() ? "" : "::") + text.substr(span.start, span.end - span.start);
    }
    return out;
}
void expect(const std::string& text, const std::string& expected) {
    const auto got = joined(text, crux::module_declaration_path(text));
    if (got != expected) {
        std::fprintf(stderr, "'%s': expected '%s', got '%s'\n", text.c_str(), expected.c_str(),
                     got.c_str());
        ++failures;
    }
}
} // namespace

int main() {
    try {
        expect("module main;\nfn main() {}\n", "main");
        expect("// The module entry.\n/// doc\nmodule app::cli;\n", "app::cli");
        expect("fn main(): i32 {\n    let v = s.module::x;\n}\n", "");
        expect("\"module\" module x;", "");
        expect("fn main() {}\nmodule late;\n", ""); // not first: never the declaration
        expect("", "");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "resolution-spans: %s\n", error.what());
        return 1;
    }
    if (failures == 0) {
        std::puts("resolution-spans: ok");
    }
    return failures == 0 ? 0 : 1;
}
