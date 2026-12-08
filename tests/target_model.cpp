#include "crux.hpp"
#include "noop.hpp"

#include <cstdio>
#include <filesystem>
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
    // HX1.7 (L312): only the key's own sanitizer set asks for the ASan DLL copy. A library or a
    // fuzz target named *address* made every Windows no-op check miss (the DLL never exists).
    const auto& windows = *find_target("windows-x64");
    const auto output = std::filesystem::temp_directory_path() / "crux-target-tests-none" / "a.exe";
    for (const char* key : {"libs=address", "libs=x,address", "test libs=address",
                            "fuzzer target=m::address", "thread libs=myaddress", ""}) {
        require(!sanitizer_runtime_missing(windows, key, output),
                "a key part other than the sanitizer set must not need the ASan runtime");
    }
    for (const char* key : {"address", "address,fuzzer", "address test", "address libs=x"}) {
        require(sanitizer_runtime_missing(windows, key, output),
                "an address set without the DLL copy beside the output must relink");
    }
    require(!sanitizer_runtime_missing(*find_target("linux-x64"), "address", output),
            "only Windows copies the ASan runtime");
    // HX1.5 nit: COMDATs follow the one triple parser (object_format): COFF + ELF yes, Mach-O no.
    for (const char* triple :
         {"x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc", "x86_64-w64-windows-gnu",
          "x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu", "x86_64-apple-darwin-elf",
          "x86_64-windowsx-linux-gnu"}) {
        require(triple_has_comdats(triple), "COFF and ELF triples have COMDATs");
    }
    for (const char* triple : {"arm64-apple-darwin", "x86_64-apple-darwin",
                               "x86_64-apple-macosx14.0", "aarch64-unknown-ios17"}) {
        require(!triple_has_comdats(triple), "Mach-O triples have no COMDATs");
    }
    for (const auto& target : all) {
        require(triple_has_comdats(target.llvm_triple) != (std::string_view(target.os) == "macos"),
                "every macOS profile and only those lack COMDATs");
    }
    // R10: `--cpu=native`, `-O3`, and LLVM pass/MC nested timing stages.
    if (native_target_available(host_target())) {
        require(target_config_error(host_target(), "native", {}).empty(),
                "native CPU must be accepted on the native host target");
    }
    for (const auto& target : all) {
        if (!native_target_available(target)) {
            require(!target_config_error(target, "native", {}).empty(),
                    "native CPU must be rejected on non-native / cross targets");
        }
    }
    {
        auto native_build = build_config(host_target(), "", false, {}, {}, false, "native", {});
        require(target_config_key(native_build) == "build=cpu:native;target-features:",
                "target_config_key must keep cpu:native before LLVM resolution");
        native_build.resolved_cpu = "skylake";
        native_build.resolved_features = "+sse2,+avx,+avx2";
        require(target_config_key(native_build) == "build=cpu:native;target-features:",
                "target_config_key must keep cpu:native even after host resolution");
        require(llvm_target_cpu(native_build) == "skylake",
                "llvm_target_cpu must prefer resolved_cpu when set");
        require(native_build.target_feature("avx2") && !native_build.target_feature("avx512f"),
                "target_feature must evaluate against resolved host features");
        const auto fn_feats = llvm_function_features(native_build, {"fma"});
        require(fn_feats.find("+avx2") != std::string::npos &&
                    fn_feats.find("+fma") != std::string::npos,
                "llvm_function_features must preserve host features and append added ones");
    }
    require(opt_option(3) == "-O3", "opt_option(3) must spell -O3");
    require(Timings::nested_stage("llvm_passes") && Timings::nested_stage("llvm_mc_emit"),
            "llvm_passes and llvm_mc_emit must be nested timing stages");
    // V-016: `@build::test` / `build::test` zero-arg condition.
    {
        require(condition_predicate("build::test"),
                "condition_predicate must recognize build::test");
        TargetPredicate test_leaf{"build::test", "", {0, 0}};
        TargetPredicate not_test{"not", "", {0, 0}, {test_leaf}, TargetPredicate::Not};
        require(condition_text(test_leaf) == "build::test",
                "condition_text for build::test must omit parentheses");
        require(annotation_text(test_leaf) == "@build::test",
                "annotation_text for build::test must be @build::test");
        require(condition_text(not_test) == "not(build::test)",
                "condition_text for not(build::test) must format cleanly");
        BuildConfig non_test = build_config(host_target(), "", false, {}, {});
        BuildConfig test_cfg = build_config(host_target(), "", false, {}, {});
        test_cfg.test_build = true;
        require(!evaluate(test_leaf, non_test) && evaluate(not_test, non_test),
                "build::test must evaluate false when test_build is false");
        require(evaluate(test_leaf, test_cfg) && !evaluate(not_test, test_cfg),
                "build::test must evaluate true when test_build is true");
    }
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
