// H1 debug-info unit checks (debug-sanitizers.md): `remap_path` (D294: last matching flag wins,
// component boundary, Windows separators + case). Prints "ok ..." and exits 0, or the failure
// and exits 1.
#include "crux.hpp"

#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {
int failures = 0;
void expect(const std::string& what, const std::string& got, const std::string& want) {
    if (got != want) {
        std::cerr << "FAIL " << what << ": got '" << got << "' want '" << want << "'\n";
        ++failures;
    } else {
        std::cout << "ok " << what << "\n";
    }
}
using Remap = std::vector<std::pair<std::string, std::string>>;
int run() {
    using crux::remap_path;
    expect("no flags", remap_path("/src/a.cx", {}), "/src/a.cx");
    expect("prefix", remap_path("/src/a.cx", Remap{{"/src", "/r"}}), "/r/a.cx");
    expect("whole path", remap_path("/src", Remap{{"/src", "/r"}}), "/r");
    expect("trailing separator", remap_path("/src/a.cx", Remap{{"/src/", "R/"}}), "R/a.cx");
    // Component boundary: `/src` must not match `/srcx/a.cx`.
    expect("boundary", remap_path("/srcx/a.cx", Remap{{"/src", "/r"}}), "/srcx/a.cx");
    // Last matching flag wins (GCC / Clang), also when the earlier one is longer.
    expect("last wins", remap_path("/src/sub/a.cx", Remap{{"/src/sub", "S"}, {"/src", "R"}}),
           "R/sub/a.cx");
    expect("last match skips non-matching",
           remap_path("/src/a.cx", Remap{{"/src", "R"}, {"/other", "O"}}), "R/a.cx");
    expect("empty from ignored", remap_path("/src/a.cx", Remap{{"", "X"}}), "/src/a.cx");
#ifdef _WIN32
    expect("win separators", remap_path("C:\\repos\\p\\a.cx", Remap{{"C:/repos", "R"}}),
           "R\\p\\a.cx");
    expect("win case", remap_path("c:\\Repos\\p\\a.cx", Remap{{"C:\\repos", "R"}}), "R\\p\\a.cx");
    expect("win boundary", remap_path("C:\\repos2\\a.cx", Remap{{"C:\\repos", "R"}}),
           "C:\\repos2\\a.cx");
#else
    expect("posix case-sensitive", remap_path("/Src/a.cx", Remap{{"/src", "R"}}), "/Src/a.cx");
    expect("posix backslash literal", remap_path("/src\\a.cx", Remap{{"/src", "R"}}), "/src\\a.cx");
#endif
    return failures == 0 ? 0 : 1;
}
} // namespace

// A throw (iostream, allocation) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
int main() {
    try {
        return run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "crux-debug-unit: %s\n", error.what());
    } catch (...) {
        std::fprintf(stderr, "crux-debug-unit: unknown exception\n");
    }
    return 2;
}
