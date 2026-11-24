#include "crux.hpp"

#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void run() {
    using namespace crux;
    const auto all = target_descriptions();
    require(all.size() == 6, "target catalog must document every configured analysis profile");
    for (const auto& target : all) {
        require(find_target(target.name) == &target,
                "target lookup must retain canonical identity");
        require(target.pointer_bits == 64,
                "current compiler target profiles require 64-bit pointers");
        require(target_predicate_value("os", target.os),
                "every target OS must be a known predicate value");
        require(target_predicate_value("arch", target.arch),
                "every target architecture must be a known predicate value");
        require(std::string_view(target.abi).size() > 0 &&
                    std::string_view(target.environment).size() > 0,
                "target profiles require explicit ABI/environment");
        const auto json = target_description_json(target);
        require(json.find("\"os\":") != std::string::npos &&
                    json.find("\"families\":") != std::string::npos,
                "shared target reporting must expose OS and families");
        const bool windows = std::string_view(target.os) == "windows";
        require(target.family("posix") != windows,
                "Linux/macOS are POSIX profile members; Windows/MSVC is not");
        require(target.family("windows") == windows,
                "Windows family membership is independent of architecture");
        if (std::string_view(target.name) != host_target().name) {
            require(!native_target_available(target),
                    "analysis profiles must not claim cross-target native support");
        }
    }
    require(find_target("macos-arm64")->family("posix"),
            "macOS OS and POSIX family conditions overlap");
    require(!find_target("win64") && !target_predicate_value("os", "win64"),
            "OS identifiers must not encode pointer width");
    require(!target_predicate_value("os", "posix"), "POSIX is a family profile, not an OS");
    // H5.2: `feature` is a predicate now (D-C308: spelling-checked names), so the unknown
    // predicate probe uses `cpu` (a flag / manifest key, never a condition).
    require(!target_predicate_value("cpu", "posix") && !target_predicate_value("arch", "guess"),
            "unknown predicates and values must remain distinguishable from target profiles");
    require(target_predicate_value("feature", "sse4.2") &&
                !target_predicate_value("feature", "AVX2") &&
                !target_predicate_value("feature", ""),
            "feature names are checked by spelling only");
    Source source{"target-layout.cx",
                  R"(module targets;
        @target::os("\u{77}indows") fn selected(){}
        @target::os("linux") fn selected(x:Missing){unknown(x);}
        )",
                  {}};
    auto module = parse(source, lex(source));
    require(source.diagnostics.empty() && module.functions.size() == 2,
            "conditional declarations must parse before filtering");
    require(module.functions[0].target_conditions[0].value == "windows",
            "target strings must decode compile-time escapes");
    std::vector<Span> inactive;
    select_target(source, module, *find_target("windows-x64"), inactive);
    require(module.functions.size() == 1 && inactive.size() == 1,
            "inactive declarations must leave a reusable source range");
}
} // namespace
int main() {
    try {
        run();
        std::puts("Target description tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Target model test failed: %s\n", error.what());
        return 1;
    }
}
