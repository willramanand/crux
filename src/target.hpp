#pragma once

#include <span>
#include <string>
#include <string_view>

namespace crux {
struct TargetDescription {
    const char* name;
    const char* os;
    const char* arch;
    const char* abi;
    const char* environment;
    const char* llvm_triple;
    unsigned pointer_bits;
    // clang's `target datalayout` for the triple; lowering sizes follow it.
    const char* llvm_datalayout = "";
    bool family(std::string_view family_name) const;
};
std::span<const TargetDescription> target_descriptions();
const TargetDescription* find_target(std::string_view name);
const TargetDescription& host_target() noexcept;
bool native_target_available(const TargetDescription& target);
std::string target_description_json(const TargetDescription& target);
bool target_predicate_value(std::string_view predicate, std::string_view value);
} // namespace crux
