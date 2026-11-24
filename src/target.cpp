#include "target.hpp"

#include "crux.hpp"

#include <array>

namespace crux {
bool valid_link_library(std::string_view name) {
    // Untrusted (manifest / command line): a bare library name, never a flag (`-`, `/`),
    // a path (no separator in the charset) or a relative step (no leading `.`).
    if (name.empty() || name.size() > max_link_library_name || name.front() == '-' ||
        name.front() == '.') {
        return false;
    }
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '+' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}
std::string link_library_argument(const TargetDescription& target, std::string_view name) {
    return std::string_view(target.os) == "windows" ? std::string(name) + ".lib"
                                                    : "-l" + std::string(name);
}
std::string link_libraries_key(const std::vector<std::string>& names) {
    std::string key;
    for (const auto& name : names) {
        key += (key.empty() ? "libs=" : ",") + name;
    }
    return key;
}
namespace {
constexpr std::array targets = {
    TargetDescription{
        "windows-x64", "windows", "x86_64", "msvc", "msvc", "x86_64-pc-windows-msvc", 64,
        "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    TargetDescription{
        "linux-x64", "linux", "x86_64", "sysv", "gnu", "x86_64-unknown-linux-gnu", 64,
        "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
    TargetDescription{"macos-arm64", "macos", "aarch64", "darwin", "darwin", "arm64-apple-darwin",
                      64,
                      "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"},
    TargetDescription{
        "windows-arm64", "windows", "aarch64", "msvc", "msvc", "aarch64-pc-windows-msvc", 64,
        "e-m:w-p270:32:32-p271:32:32-p272:64:64-p:64:64-i32:32-i64:64-i128:128-n32:64-S128-Fn32"},
    TargetDescription{"linux-arm64", "linux", "aarch64", "aapcs64", "gnu",
                      "aarch64-unknown-linux-gnu", 64,
                      "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-"
                      "n32:64-S128-Fn32"},
    TargetDescription{
        "macos-x64", "macos", "x86_64", "darwin", "darwin", "x86_64-apple-darwin", 64,
        "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"}};
} // namespace
const char* c_scalar_type(const TargetDescription& target, std::string_view name) {
    if (!name.starts_with("c_")) {
        return nullptr;
    }
    const std::string_view os = target.os, arch = target.arch;
    // Windows is LLP64 (32-bit long); Linux / macOS LP64. Plain char is unsigned on AArch64
    // Linux (AAPCS64), signed on Apple and Windows AArch64 and on every x86_64 target.
    const bool long32 = os == "windows";
    const bool char_unsigned = arch == "aarch64" && os == "linux";
    struct Row {
        std::string_view c;
        const char* crux;
    };
    static constexpr Row fixed[] = {
        {"c_schar", "i8"},   {"c_uchar", "u8"},      {"c_short", "i16"},    {"c_ushort", "u16"},
        {"c_int", "i32"},    {"c_uint", "u32"},      {"c_longlong", "i64"}, {"c_ulonglong", "u64"},
        {"c_size", "usize"}, {"c_ptrdiff", "isize"}, {"c_bool", "bool"}};
    if (name == "c_char") {
        return char_unsigned ? "u8" : "i8";
    }
    if (name == "c_long") {
        return long32 ? "i32" : "i64";
    }
    if (name == "c_ulong") {
        return long32 ? "u32" : "u64";
    }
    for (const auto& row : fixed) {
        if (row.c == name) {
            return row.crux;
        }
    }
    return nullptr;
}
bool c_extends_small_integers(const TargetDescription& target) {
    // x86_64 SysV / Apple callers extend, Win64 does not; AAPCS64 and Windows ARM64 never do, only
    // Apple's DarwinPCS does (clang: `signext` / `zeroext` appear exactly there).
    const std::string_view os = target.os, arch = target.arch;
    return (arch == "x86_64" && os != "windows") || (arch == "aarch64" && os == "macos");
}
bool c_bool_zeroext(const TargetDescription& target) {
    // `_Bool` is `zeroext i1` on every x86_64 target (Win64 included) and Apple arm64; AAPCS64 and
    // Windows ARM64 take the plain `i1`.
    const std::string_view os = target.os, arch = target.arch;
    return arch == "x86_64" || (arch == "aarch64" && os == "macos");
}
CAggregateRule c_aggregate_rule(const TargetDescription& target) {
    const std::string_view os = target.os, arch = target.arch;
    if (arch != "x86_64") {
        return CAggregateRule::Unsupported;
    }
    return os == "windows" ? CAggregateRule::Win64 : CAggregateRule::SysV;
}
bool TargetDescription::family(std::string_view family_name) const {
    return family_name == "posix"
               ? std::string_view(os) == "linux" || std::string_view(os) == "macos"
               : family_name == "windows" && std::string_view(os) == "windows";
}
std::span<const TargetDescription> target_descriptions() {
    return targets;
}
const TargetDescription* find_target(std::string_view name) {
    for (const auto& target : targets) {
        if (target.name == name) {
            return &target;
        }
    }
    return nullptr;
}
const TargetDescription& host_target() noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return targets[0];
#elif defined(__linux__) && defined(__x86_64__)
    return targets[1];
#elif defined(__APPLE__) && defined(__aarch64__)
    return targets[2];
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
    return targets[3];
#elif defined(__linux__) && defined(__aarch64__)
    return targets[4];
#elif defined(__APPLE__) && defined(__x86_64__)
    return targets[5];
#else
    static constexpr TargetDescription unavailable{"unsupported",
                                                   "unsupported",
                                                   "unsupported",
                                                   "unsupported",
                                                   "unsupported",
                                                   "unsupported",
                                                   0};
    return unavailable;
#endif
}
bool native_target_available(const TargetDescription& target) {
    return std::string_view(target.name) == host_target().name &&
           std::string_view(target.arch) == "x86_64" &&
           (std::string_view(target.os) == "windows" || std::string_view(target.os) == "linux");
}
std::string target_description_json(const TargetDescription& target) {
    std::ostringstream output;
    output << "{\"name\":" << json_string(target.name) << ",\"os\":" << json_string(target.os)
           << ",\"arch\":" << json_string(target.arch) << ",\"abi\":" << json_string(target.abi)
           << ",\"environment\":" << json_string(target.environment)
           << ",\"llvm_triple\":" << json_string(target.llvm_triple)
           << ",\"pointer_bits\":" << target.pointer_bits << ",\"families\":[";
    if (target.family("posix")) {
        output << "\"posix\"";
    } else if (target.family("windows")) {
        output << "\"windows\"";
    }
    output << "]}";
    return output.str();
}
namespace {
// H5.1 (D-H5.2): every value a predicate accepts, including ones no profile has yet (they
// evaluate false).
struct PredicateValues {
    std::string_view predicate;
    std::array<std::string_view, 5> values;
};
constexpr PredicateValues predicate_values[] = {
    {"os", {"windows", "linux", "macos", "none", "uefi"}},
    {"arch", {"x86_64", "aarch64", "riscv64"}},
    {"family", {"posix", "windows", "freestanding"}},
    {"abi", {"msvc", "sysv", "aapcs64", "darwin", "efiapi"}},
    {"env", {"msvc", "gnu", "darwin", "none"}},
    {"endian", {"little", "big"}},
    {"pointer_width", {"16", "32", "64"}}};
} // namespace
bool target_predicate_value(std::string_view predicate, std::string_view value) {
    if (predicate == "build::profile" || predicate == "build::feature") {
        return valid_build_name(value);
    }
    for (const auto& row : predicate_values) {
        if (row.predicate == predicate) {
            return !value.empty() &&
                   std::find(row.values.begin(), row.values.end(), value) != row.values.end();
        }
    }
    return false;
}
bool condition_predicate(std::string_view name) {
    return name == "build::profile" || name == "build::feature" ||
           std::any_of(std::begin(predicate_values), std::end(predicate_values),
                       [&](const PredicateValues& row) { return row.predicate == name; });
}
bool valid_build_name(std::string_view name) {
    if (name.empty() || name.size() > max_build_name) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}
bool BuildConfig::profile(std::string_view name) const {
    return std::find(profiles.begin(), profiles.end(), name) != profiles.end();
}
bool BuildConfig::feature(std::string_view name) const {
    return std::find(features.begin(), features.end(), name) != features.end();
}
BuildConfig build_config(const TargetDescription& target, const std::string& profile, bool release,
                         std::vector<std::string> features, std::vector<std::string> declared,
                         bool check_declared) {
    BuildConfig build{&target};
    const std::string base = release ? "release" : "dev";
    build.profiles = {profile.empty() ? base : profile};
    if (!profile.empty() && profile != "dev" && profile != "release") {
        build.profiles.push_back(base);
    }
    std::sort(features.begin(), features.end());
    if (check_declared || !declared.empty()) {
        build.features_declared = true;
        declared.insert(declared.end(), features.begin(), features.end());
        std::sort(declared.begin(), declared.end());
        declared.erase(std::unique(declared.begin(), declared.end()), declared.end());
        build.declared_features = std::move(declared);
    }
    build.features = std::move(features);
    return build;
}
std::string build_conditions_key(const BuildConfig& build) {
    const bool default_profile = build.profiles.size() == 1 &&
                                 (build.profiles[0] == "dev" || build.profiles[0] == "release");
    if (default_profile && build.features.empty() && build.declared_features.empty()) {
        return {};
    }
    std::string key = "build=profile:";
    for (size_t i = 0; i < build.profiles.size(); ++i) {
        key += (i ? ">" : "") + build.profiles[i];
    }
    key += ";features:";
    for (size_t i = 0; i < build.features.size(); ++i) {
        key += (i ? "," : "") + build.features[i];
    }
    if (build.features_declared) {
        key += ";declared:";
        for (size_t i = 0; i < build.declared_features.size(); ++i) {
            key += (i ? "," : "") + build.declared_features[i];
        }
    }
    return key;
}
bool evaluate(const TargetPredicate& condition, const BuildConfig& build) {
    const auto& target = *build.target;
    switch (condition.kind) {
    case TargetPredicate::Any:
        return std::any_of(condition.children.begin(), condition.children.end(),
                           [&](const TargetPredicate& child) { return evaluate(child, build); });
    case TargetPredicate::All:
        return evaluate(condition.children, build);
    case TargetPredicate::Not:
        return !condition.children.empty() && !evaluate(condition.children.front(), build);
    case TargetPredicate::Leaf:
        break;
    }
    const std::string_view predicate = condition.predicate, value = condition.value;
    if (predicate == "os") {
        return value == target.os;
    }
    if (predicate == "arch") {
        return value == target.arch;
    }
    if (predicate == "family") {
        return target.family(value);
    }
    if (predicate == "abi") {
        return value == target.abi;
    }
    if (predicate == "env") {
        return value == target.environment;
    }
    if (predicate == "endian") {
        return value == "little"; // every configured profile is little-endian
    }
    if (predicate == "pointer_width") {
        return value == std::to_string(target.pointer_bits);
    }
    if (predicate == "build::profile") {
        return build.profile(value);
    }
    if (predicate == "build::feature") {
        return build.feature(value);
    }
    return false;
}
bool evaluate(const std::vector<TargetPredicate>& conditions, const BuildConfig& build) {
    return std::all_of(conditions.begin(), conditions.end(), [&](const TargetPredicate& condition) {
        return evaluate(condition, build);
    });
}
std::string condition_text(const TargetPredicate& condition) {
    if (condition.kind == TargetPredicate::Leaf) {
        return condition.predicate + "(" + json_string(condition.value) + ")";
    }
    std::string text = condition.kind == TargetPredicate::Any   ? "any("
                       : condition.kind == TargetPredicate::All ? "all("
                                                                : "not(";
    for (size_t i = 0; i < condition.children.size(); ++i) {
        text += (i ? ", " : "") + condition_text(condition.children[i]);
    }
    return text + ")";
}
std::string annotation_text(const TargetPredicate& condition) {
    return (condition.predicate.starts_with("build::") ? "@" : "@target::") +
           condition_text(condition);
}
void select_target(Source& source, Module& module, const TargetDescription& target,
                   std::vector<Span>& inactive_spans) {
    select_target(source, module, BuildConfig{&target}, inactive_spans);
}
void select_target(Source& source, Module& module, const BuildConfig& build,
                   std::vector<Span>& inactive_spans) {
    const auto& target = *build.target;
    // H5.3b E0804 (spec 16 rule 4): an undeclared feature name; a `pub` item a feature can
    // switch off (feature under an odd number of `not`s: features are additive). Checked on
    // every item, active or not, so the verdict is the same in every configuration.
    auto features = [&](const auto& self, const TargetPredicate& condition, bool negated,
                        bool visible) -> void {
        if (condition.kind != TargetPredicate::Leaf) {
            for (const auto& child : condition.children) {
                self(self, child, negated != (condition.kind == TargetPredicate::Not), visible);
            }
            return;
        }
        if (condition.predicate != "build::feature") {
            return;
        }
        if (build.features_declared &&
            std::find(build.declared_features.begin(), build.declared_features.end(),
                      condition.value) == build.declared_features.end()) {
            source.fail("E0804",
                        "feature '" + condition.value + "' is not declared by this package",
                        condition.span);
        }
        if (negated && visible) {
            source.fail("E0804",
                        "a `pub` item may not be removed by enabling feature '" + condition.value +
                            "' (features are additive)",
                        condition.span);
        }
    };
    auto matches = [&](const auto& declaration) {
        bool visible = false;
        if constexpr (requires { declaration.public_symbol; }) {
            visible = declaration.public_symbol;
        }
        for (const auto& condition : declaration.target_conditions) {
            features(features, condition, false, visible);
        }
        return evaluate(declaration.target_conditions, build);
    };
    std::vector<Span> removed;
    // H5.4: inner blocks come first, so a block is emptied only after the blocks inside it
    // were visited (their pointers stay valid); declarations are filtered after this.
    for (auto& site : module.condition_blocks) {
        const auto& conditions = site.arm ? site.arm->target_conditions : site.conditions;
        for (const auto& condition : conditions) {
            features(features, condition, false, false);
        }
        if (evaluate(conditions, build)) {
            continue;
        }
        const Span span = site.arm ? site.arm->span : site.block->span;
        inactive_spans.push_back(span);
        removed.push_back(span);
        if (site.arm) {
            std::erase_if(site.match->arms, [&](const auto& arm) { return arm.get() == site.arm; });
        } else {
            site.block->statements.clear();
        }
    }
    module.condition_blocks.clear();
    auto filter = [&](auto& declarations) {
        std::erase_if(declarations, [&](const auto& declaration) {
            if (matches(declaration)) {
                return false;
            }
            inactive_spans.push_back(declaration.span);
            removed.push_back(declaration.span);
            return true;
        });
    };
    filter(module.imports);
    filter(module.functions);
    filter(module.structures);
    filter(module.enumerations);
    filter(module.constants);
    filter(module.globals);
    filter(module.aliases);
    filter(module.static_asserts);
    // H5.4b: an inactive variant keeps its place (discriminant, D-H5.10) without a payload
    // (its types may be inactive too); uses of it fail to resolve (checker, D-H5.11).
    for (auto& enumeration : module.enumerations) {
        for (auto& variant : enumeration.variants) {
            for (const auto& condition : variant.target_conditions) {
                features(features, condition, false, enumeration.public_symbol);
            }
            if (!variant.target_conditions.empty() && !evaluate(variant.target_conditions, build)) {
                variant.inactive = true;
                variant.fields.clear();
                inactive_spans.push_back(variant.span);
            }
        }
    }
    // L4: an inactive declaration's `@build::embed` is freed with it and never read (a file
    // for another target need not exist here).
    if (!removed.empty()) {
        std::erase_if(module.embeds, [&](const Module::EmbedSite& site) {
            return std::any_of(removed.begin(), removed.end(), [&](Span span) {
                return site.start >= span.start && site.start < span.end;
            });
        });
    }
    struct Definition {
        Span span;
        bool conditional;
    };
    std::map<std::string, Definition> names;
    auto declare = [&](const std::string& name, Span span, bool conditional) {
        auto [previous, inserted] = names.emplace(name, Definition{span, conditional});
        if (!inserted && (conditional || previous->second.conditional)) {
            Diagnostic diagnostic{"E0123",
                                  "multiple active definitions of '" + name + "' for target '" +
                                      target.name + "'; target conditions have no precedence",
                                  span, source.locate(span)};
            diagnostic.related.push_back(
                {source.locate(previous->second.span), "other active definition"});
            source.fail(std::move(diagnostic));
        }
    };
    for (const auto& import : module.imports) {
        declare(import.alias, import.span, !import.target_conditions.empty());
    }
    auto declarations = [&](const auto& records) {
        for (const auto& record : records) {
            declare(record.name, record.span, !record.target_conditions.empty());
        }
    };
    declarations(module.functions);
    declarations(module.structures);
    declarations(module.enumerations);
    declarations(module.constants);
    declarations(module.globals);
    declarations(module.aliases);
    // R6a.7 slice 4 + H4.3: `extern C let / var` (foreign storage) and `static` are the global
    // storage forms; a plain module `let` / `var` stays refused (spec 4: no `static mut`).
    for (const auto& global : module.globals) {
        if (!global.c_extern && !global.is_static) {
            source.fail("E0901",
                        "active global variable storage is not implemented; use const or "
                        "explicit local state",
                        global.span);
        }
    }
    std::sort(inactive_spans.begin(), inactive_spans.end(),
              [](auto left, auto right) { return left.start < right.start; });
}
} // namespace crux
