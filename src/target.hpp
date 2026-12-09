#pragma once

#include <cstdint>
#include <optional>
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
// The object file format LLVM picks for a triple (llvm::Triple's default: apple / darwin / macos
// / ios -> Mach-O, windows / win32 / cygwin -> COFF, everything else ELF). Selects the per-function
// section scheme (6c D-C40); the C API has no getter for it.
enum class ObjectFormat { coff, elf, mach_o };
ObjectFormat object_format(std::string_view triple);
// Whether the object format of an LLVM `triple` has COMDATs: Mach-O (`arm64-apple-darwin`) has
// none, so a `linkonce_odr` definition there carries no `comdat` (ld64 keeps one weak_def copy).
bool triple_has_comdats(std::string_view triple);
bool native_target_available(const TargetDescription& target);
std::string target_description_json(const TargetDescription& target);
bool target_predicate_value(std::string_view predicate, std::string_view value);
// H5.1 (spec 16 "Build conditions"): whether `name` is a leaf predicate (`os` .. `pointer_width`,
// `build::profile`, `build::feature`, `build::test`).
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
    // H5.2: the target CPU (empty = the architecture's default) and the `+name` / `-name`
    // feature changes on top of it, in order. Both empty = the default configuration (keys
    // and IR unchanged).
    std::string cpu = {};
    std::vector<std::string> target_feature_changes = {};
    // R10: when `cpu == "native"`, cruxc resolves host CPU/features via LLVM after the no-op check
    // so IR lowering and `@target::feature` see the host capabilities while `target_config_key`
    // keeps `cpu:native` for LLVM-free parity with the `crux` driver.
    std::string resolved_cpu = {};
    std::string resolved_features = {};
    bool features_declared = false;
    bool test_build = false;
    // H5.3a slice 2 (plan v2): per package id its enabled + declared feature sets, sorted by id;
    // empty = one set for every module (`features` / `declared_features`, single-file cruxc).
    // A sorted vector, not a map: MSVC's debug map allocates in its default constructor.
    struct PackageFeatures {
        std::string id;
        std::vector<std::string> features, declared;
    };
    std::vector<PackageFeatures> packages = {};
    // The configuration a module of package `id` selects with: this one, with `features` /
    // `declared_features` from `packages` when that is set (a package it lacks: none, all
    // checked). Without `packages` that is `*this` (no copy); else the copy lands in `storage`.
    const BuildConfig& for_package(std::string_view id, std::optional<BuildConfig>& storage) const;
    bool profile(std::string_view name) const;
    bool feature(std::string_view name) const;
    // `@target::feature(name)`: membership in the static set the CPU and changes enable.
    bool target_feature(std::string_view name) const;
};
// H5.2 (D-H5.4): own CPU / feature table (LLVM-C has no CPU -> feature query). x86_64 levels
// `x86-64` .. `x86-64-v4` (psABI), aarch64 `generic` / `apple-m1`; implications close over
// (`avx2` => `avx` => `sse4.2` ..), a `-name` change also drops what implies `name`.
const char* default_target_cpu(const TargetDescription& target);
// A `feature(..)` value / change name: `[a-z0-9._-]`, 1..64 bytes (D-C308: names no table
// knows evaluate false, as D-H5.2 future values do).
bool valid_target_feature_name(std::string_view name);
// Bound of a `--target-feature` / manifest `features` change list.
inline constexpr size_t max_target_feature_changes = 256;
// Why `cpu` (empty = default) + `changes` (`+name` / `-name`) do not fit `target`, or empty.
std::string target_config_error(const TargetDescription& target, std::string_view cpu,
                                const std::vector<std::string>& changes);
// The sorted static feature set of `target` with `cpu` (empty = default) and `changes`.
std::vector<std::string> static_target_features(const TargetDescription& target,
                                                std::string_view cpu,
                                                const std::vector<std::string>& changes);
// H7.4 (spec 15 SIMD rule 7, D-H7.8): whether `name` is a feature of `target`'s table.
bool known_target_feature(const TargetDescription& target, std::string_view name);
// H7.4: `names` with everything they imply (`avx2` -> `avx`, `sse4.2`, ..), unsorted.
std::vector<std::string> target_feature_closure(const TargetDescription& target,
                                                const std::vector<std::string>& names);
// H7.4 (spec 15 SIMD rule 8): the bit of `name` in the run-time detected feature word
// (runtime/cpu.c `crux_cpu_features`, same order), or -1 when `target` does not detect it.
// Bit 63 marks the word as filled.
int runtime_feature_bit(const TargetDescription& target, std::string_view name);
// The LLVM `target-features` string (`+a,+b,-c`) of a non-default configuration; empty for
// the default one (no per-function attributes, machine features "").
std::string llvm_target_features(const BuildConfig& build);
// H7.4: a `@codegen::target_feature` fn's `target-features` string: the configuration's
// (llvm_target_features) plus `+name` per added feature.
std::string llvm_function_features(const BuildConfig& build, const std::vector<std::string>& added);
// The CPU LLVM targets: `build.cpu` or the architecture's default.
std::string llvm_target_cpu(const BuildConfig& build);
// Bounds of a feature list (cruxc `--feature`, manifest `[features]`; D-H5.5).
inline constexpr size_t max_build_features = 1024;
// cruxc's configuration: `profile` empty = `release` / `dev` by `release`; a custom profile
// inherits that one (D-C302). `features` are enabled (single-file, D-H5.12); a non-empty
// `declared` (plus `features`) is the whole declared set, checked by E0804 (D-C303).
// H5.2: `cpu` / `target_feature_changes` are checked by the caller (target_config_error); a CPU
// equal to the default with no changes normalizes to the default configuration.
BuildConfig build_config(const TargetDescription& target, const std::string& profile, bool release,
                         std::vector<std::string> features, std::vector<std::string> declared,
                         bool check_declared = false, std::string cpu = {},
                         std::vector<std::string> target_feature_changes = {});
// H5.2: the cache-key part of the CPU / target features: empty for the default (keys
// unchanged), else `build=cpu:c;target-features:+a,-b` (every CGU, slot and no-op record).
std::string target_config_key(const BuildConfig& build);
// H5.3a slice 2: the no-op key part of a single-file cruxc's profile / feature flags: empty for
// the optimization level's default, else `profile:a>b;features:x,y[;declared:..]`. Not in CGU
// keys: those hash each unit's condition_inputs instead (a toggle rebuilds only what it gates).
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
// integers by: Win64 (x86_64 Windows), SysV (x86_64 others, R6a.6b), Aapcs64 (every aarch64
// target, R6a.6c: AAPCS64 with the Apple / Windows ARM64 spellings), or none implemented yet
// (by-value records refused E0609, never miscompiled).
enum class CAggregateRule { Win64, SysV, Aapcs64, Unsupported };
CAggregateRule c_aggregate_rule(const TargetDescription& target);
// H6.1 (spec 15, codegen-control.md `### ABI names`): a foreign calling convention named after
// `extern` / `export`. C = the target's C convention; the others pin one convention on every
// target that supports it (abi_unsupported): sysv64 / win64 (x86_64), efiapi (UEFI: win64 on
// x86_64, C on aarch64), vectorcall (Windows x64).
enum class Abi : uint8_t { C, SysV64, Win64, EfiApi, VectorCall };
// The source spelling (`C`, `sysv64`, ..), and back (nullopt for an unknown name).
const char* abi_name(Abi abi);
std::optional<Abi> parse_abi(std::string_view name);
// Why `abi` has no meaning on `target` (E0608 text), or null when it does.
const char* abi_unsupported(const TargetDescription& target, Abi abi);
// The record rule, small-integer extension and `_Bool` extension of `abi` on `target` (the
// target's own C rule for Abi::C).
CAggregateRule c_aggregate_rule(const TargetDescription& target, Abi abi);
bool c_extends_small_integers(const TargetDescription& target, Abi abi);
// The LLVM calling convention id of `abi` on `target`: 0 (the C default) when it is the
// target's C convention (D-H6.1: no attribute then, as clang), else x86_64_sysvcc 78 / win64cc
// 79 / x86_vectorcallcc 80.
unsigned abi_call_conv(const TargetDescription& target, Abi abi);
// R6a.8 (D988): a system library named by `crux.toml [target.<alias>] libraries` or cruxc
// `--link-lib=`: `[A-Za-z0-9_.+-]+`, at most `max_link_library_name` bytes, no leading `-` or
// `.` (never a linker flag, a path or `..`). The list holds at most `max_link_libraries`.
inline constexpr size_t max_link_library_name = 128, max_link_libraries = 256;
// VG G3a / CI.2: cruxc `--link-archive=PATH` entries ([c-source] archives + project libraries).
inline constexpr size_t max_link_archives = 64;
bool valid_link_library(std::string_view name);
// The linker argument for library `name` on `target`: `name.lib` (COFF) or `-lname`.
std::string link_library_argument(const TargetDescription& target, std::string_view name);
// The build-cache / no-op key part for a library list: empty for none (keys unchanged), else
// `libs=a,b`.
std::string link_libraries_key(const std::vector<std::string>& names);
} // namespace crux
