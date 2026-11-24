#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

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
// H5.1 (spec 16 "Build conditions"): whether `name` is a leaf predicate (`os` .. `pointer_width`,
// `build::profile`, `build::feature`).
bool condition_predicate(std::string_view name);
// H5.3b: a profile or package feature name: `[a-z0-9_-]`, 1..64 bytes (D-H5.5).
inline constexpr size_t max_build_name = 64;
bool valid_build_name(std::string_view name);
// H5.1 / H5.3b: what conditions evaluate against: the target, the active profile chain (own name
// first, then what it inherits: `bench`, `release`) and the enabled package features. A set
// `declared_features` makes `@build::feature` of any other name E0804; unset (a single file
// without `--feature`) checks only the name's spelling.
struct BuildConfig {
    const TargetDescription* target = nullptr;
    std::vector<std::string> profiles = {"dev"};
    std::vector<std::string> features = {};
    std::vector<std::string> declared_features = {};
    bool features_declared = false;
    bool profile(std::string_view name) const;
    bool feature(std::string_view name) const;
};
// Bounds of a feature list (cruxc `--feature`, manifest `[features]`; D-H5.5).
inline constexpr size_t max_build_features = 1024;
// cruxc's configuration: `profile` empty = `release` / `dev` by `release`; a custom profile
// inherits that one (D-C302). `features` are enabled (single-file, D-H5.12); a non-empty
// `declared` (plus `features`) is the whole declared set, checked by E0804 (D-C303).
BuildConfig build_config(const TargetDescription& target, const std::string& profile, bool release,
                         std::vector<std::string> features, std::vector<std::string> declared,
                         bool check_declared = false);
// The cache-key part for a configuration: empty for the optimization level's default (keys
// unchanged), else `build=profile:a>b;features:x,y`.
std::string build_conditions_key(const BuildConfig& build);
struct TargetPredicate;
bool evaluate(const TargetPredicate& condition, const BuildConfig& build);
bool evaluate(const std::vector<TargetPredicate>& conditions, const BuildConfig& build);
// `any(os("linux"), build::feature("x"))`: a condition as written inside a combinator.
std::string condition_text(const TargetPredicate& condition);
// `@target::os("linux")` / `@build::feature("x")`: one stacked annotation.
std::string annotation_text(const TargetPredicate& condition);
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
// R6a.8 (D988): a system library named by `crux.toml [target.<alias>] libraries` or cruxc
// `--link-lib=`: `[A-Za-z0-9_.+-]+`, at most `max_link_library_name` bytes, no leading `-` or
// `.` (never a linker flag, a path or `..`). The list holds at most `max_link_libraries`.
inline constexpr size_t max_link_library_name = 128, max_link_libraries = 256;
bool valid_link_library(std::string_view name);
// The linker argument for library `name` on `target`: `name.lib` (COFF) or `-lname`.
std::string link_library_argument(const TargetDescription& target, std::string_view name);
// The build-cache / no-op key part for a library list: empty for none (keys unchanged), else
// `libs=a,b`.
std::string link_libraries_key(const std::vector<std::string>& names);
} // namespace crux
