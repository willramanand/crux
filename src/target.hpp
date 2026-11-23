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
// R6a.1 (spec 14): the fixed-width Crux type a target C scalar (`c_int`, `c_long`, ..) has on
// `target` (LLP64 / LP64, plain-char sign), or null when `name` is no C scalar. `c_bool` -> bool.
const char* c_scalar_type(const TargetDescription& target, std::string_view name);
// R6a.1: callers sign / zero extend 8- and 16-bit C integer arguments and results (x86_64 SysV and
// Apple arm64 only; not Win64, AAPCS64 or Windows ARM64).
bool c_extends_small_integers(const TargetDescription& target);
// R6a.1: `_Bool` arguments and results are `zeroext` (every x86_64 target, Apple arm64).
bool c_bool_zeroext(const TargetDescription& target);
// R6a.6: the rule a target's C convention passes records (`c struct` / `c union`) and 128-bit
// integers by: Win64 (x86_64 Windows), SysV (x86_64 others, R6a.6b), or none implemented yet
// (by-value records refused E0609, never miscompiled).
enum class CAggregateRule { Win64, SysV, Unsupported };
CAggregateRule c_aggregate_rule(const TargetDescription& target);
} // namespace crux
