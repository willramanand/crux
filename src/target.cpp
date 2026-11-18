#include "target.hpp"

#include "crux.hpp"

#include <array>

namespace crux {
namespace {
constexpr std::array targets = {TargetDescription{"windows-x64", "windows", "x86_64", "msvc",
                                                  "msvc", "x86_64-pc-windows-msvc", 64,
                                                  "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
                                TargetDescription{"linux-x64", "linux", "x86_64", "sysv", "gnu",
                                                  "x86_64-unknown-linux-gnu", 64,
                                                  "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"},
                                TargetDescription{"macos-arm64", "macos", "aarch64", "darwin",
                                                  "darwin", "arm64-apple-darwin", 64,
                                                  "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"},
                                TargetDescription{"windows-arm64", "windows", "aarch64", "msvc",
                                                  "msvc", "aarch64-pc-windows-msvc", 64,
                                                  "e-m:w-p270:32:32-p271:32:32-p272:64:64-p:64:64-i32:32-i64:64-i128:128-n32:64-S128-Fn32"},
                                TargetDescription{"linux-arm64", "linux", "aarch64", "aapcs64",
                                                  "gnu", "aarch64-unknown-linux-gnu", 64,
                                                  "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32"},
                                TargetDescription{"macos-x64", "macos", "x86_64", "darwin",
                                                  "darwin", "x86_64-apple-darwin", 64,
                                                  "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"}};
} // namespace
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
bool target_predicate_value(std::string_view predicate, std::string_view value) {
    if (predicate == "os") {
        return value == "windows" || value == "linux" || value == "macos";
    }
    if (predicate == "arch") {
        return value == "x86_64" || value == "aarch64";
    }
    if (predicate == "family") {
        return value == "posix" || value == "windows";
    }
    return false;
}
void select_target(Source& source, Module& module, const TargetDescription& target,
                   std::vector<Span>& inactive_spans) {
    auto matches = [&](const auto& declaration) {
        return std::all_of(declaration.target_conditions.begin(),
                           declaration.target_conditions.end(), [&](const auto& condition) {
                               if (condition.predicate == "os") {
                                   return condition.value == target.os;
                               }
                               if (condition.predicate == "arch") {
                                   return condition.value == target.arch;
                               }
                               return target.family(condition.value);
                           });
    };
    auto filter = [&](auto& declarations) {
        std::erase_if(declarations, [&](const auto& declaration) {
            if (matches(declaration)) {
                return false;
            }
            inactive_spans.push_back(declaration.span);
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
            source.diagnostics.push_back(std::move(diagnostic));
            throw Stop{};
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
    if (!module.globals.empty()) {
        source.fail(
            "E0901",
            "active global variable storage is not implemented; use const or explicit local state",
            module.globals.front().span);
    }
    std::sort(inactive_spans.begin(), inactive_spans.end(),
              [](auto left, auto right) { return left.start < right.start; });
}
} // namespace crux
