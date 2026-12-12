#include "target.hpp"

#include "crux.hpp"

#include <algorithm>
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
    if (arch == "aarch64") {
        return CAggregateRule::Aapcs64;
    }
    if (arch != "x86_64") {
        return CAggregateRule::Unsupported;
    }
    return os == "windows" ? CAggregateRule::Win64 : CAggregateRule::SysV;
}
const char* abi_name(Abi abi) {
    switch (abi) {
    case Abi::C:
        return "C";
    case Abi::SysV64:
        return "sysv64";
    case Abi::Win64:
        return "win64";
    case Abi::EfiApi:
        return "efiapi";
    case Abi::VectorCall:
        return "vectorcall";
    }
    return "C";
}
std::optional<Abi> parse_abi(std::string_view name) {
    for (const Abi abi : {Abi::C, Abi::SysV64, Abi::Win64, Abi::EfiApi, Abi::VectorCall}) {
        if (name == abi_name(abi)) {
            return abi;
        }
    }
    return std::nullopt;
}
const char* abi_unsupported(const TargetDescription& target, Abi abi) {
    const std::string_view os = target.os, arch = target.arch;
    switch (abi) {
    case Abi::C:
        return nullptr;
    case Abi::SysV64:
    case Abi::Win64:
        return arch == "x86_64" ? nullptr : "it is an x86-64 convention";
    case Abi::EfiApi:
        return arch == "x86_64" || arch == "aarch64"
                   ? nullptr
                   : "UEFI has no convention on this architecture";
    case Abi::VectorCall:
        return arch == "x86_64" && os == "windows" ? nullptr : "it is a Windows x64 convention";
    }
    return nullptr;
}
namespace {
// The x86_64 convention `abi` stands for (efiapi = win64, C = the target's own); aarch64 has
// only C (efiapi = AAPCS64), so it maps there unchanged.
Abi x86_convention(const TargetDescription& target, Abi abi) {
    if (abi == Abi::EfiApi) {
        return std::string_view(target.arch) == "x86_64" ? Abi::Win64 : Abi::C;
    }
    if (abi == Abi::C && std::string_view(target.arch) == "x86_64") {
        return std::string_view(target.os) == "windows" ? Abi::Win64 : Abi::SysV64;
    }
    return abi;
}
} // namespace
CAggregateRule c_aggregate_rule(const TargetDescription& target, Abi abi) {
    switch (x86_convention(target, abi)) {
    case Abi::SysV64:
        return CAggregateRule::SysV;
    case Abi::Win64:
    case Abi::VectorCall:
        return CAggregateRule::Win64;
    default:
        return c_aggregate_rule(target);
    }
}
bool c_extends_small_integers(const TargetDescription& target, Abi abi) {
    switch (x86_convention(target, abi)) {
    case Abi::SysV64:
        return true;
    case Abi::Win64:
    case Abi::VectorCall:
        return false;
    default:
        return c_extends_small_integers(target);
    }
}
unsigned abi_call_conv(const TargetDescription& target, Abi abi) {
    const Abi own = x86_convention(target, Abi::C);
    const Abi wanted = x86_convention(target, abi);
    if (wanted == own) {
        return 0;
    }
    switch (wanted) {
    case Abi::SysV64:
        return 78; // LLVMX8664SysVCallConv
    case Abi::Win64:
        return 79; // LLVMWin64CallConv
    case Abi::VectorCall:
        return 80; // LLVMX86VectorCallCallConv
    default:
        return 0;
    }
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
ObjectFormat object_format(std::string_view triple) {
    // arch-vendor-os[-env]: match whole components, so a vendor or env named e.g. "windowsfoo"
    // never counts.
    bool coff = false;
    bool mach_o = false;
    size_t start = 0;
    for (int index = 0; start <= triple.size(); ++index) {
        const size_t end = std::min(triple.find('-', start), triple.size());
        const std::string_view part = triple.substr(start, end - start);
        if (index == 1 && part == "apple") {
            mach_o = true;
        }
        if (index >= 2) {
            if (part.starts_with("darwin") || part.starts_with("macos") ||
                part.starts_with("ios") || part.starts_with("tvos") ||
                part.starts_with("watchos")) {
                mach_o = true;
            } else if (part == "windows" || part == "win32" || part == "cygwin") {
                coff = true;
            } else if (part == "elf") {
                return ObjectFormat::elf; // llvm::Triple: an `-elf` env overrides the OS default
            }
        }
        start = end + 1;
    }
    return mach_o ? ObjectFormat::mach_o : coff ? ObjectFormat::coff : ObjectFormat::elf;
}
bool triple_has_comdats(std::string_view triple) {
    return object_format(triple) != ObjectFormat::mach_o;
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
    if (predicate == "feature") {
        return valid_target_feature_name(value); // H5.2 (D-C308)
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
    return name == "build::profile" || name == "build::feature" || name == "build::test" ||
           name == "feature" ||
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
namespace {
// H5.2 (D-H5.4): one CPU of an architecture and the features it enables directly (implications
// close over them). x86_64 levels follow the x86-64 psABI (`clang -march=x86-64-vN -dM -E`).
struct CpuRow {
    std::string_view arch, name;
    std::array<std::string_view, 32> features;
};
constexpr CpuRow cpu_rows[] = {
    {"x86_64", "x86-64", {"cmov", "cx8", "fxsr", "mmx", "sse", "sse2"}},
    {"x86_64",
     "x86-64-v2",
     {"cmov", "cx8", "fxsr", "mmx", "sse", "sse2", "cx16", "sahf", "popcnt", "sse3", "sse4.1",
      "sse4.2", "ssse3"}},
    {"x86_64", "x86-64-v3", {"cmov",   "cx8",  "fxsr",   "mmx",    "sse",   "sse2", "cx16", "sahf",
                             "popcnt", "sse3", "sse4.1", "sse4.2", "ssse3", "avx",  "avx2", "bmi",
                             "bmi2",   "f16c", "fma",    "lzcnt",  "movbe", "xsave"}},
    {"x86_64", "x86-64-v4", {"cmov",     "cx8",      "fxsr",    "mmx",   "sse",     "sse2",
                             "cx16",     "sahf",     "popcnt",  "sse3",  "sse4.1",  "sse4.2",
                             "ssse3",    "avx",      "avx2",    "bmi",   "bmi2",    "f16c",
                             "fma",      "lzcnt",    "movbe",   "xsave", "avx512f", "avx512bw",
                             "avx512cd", "avx512dq", "avx512vl"}},
    {"aarch64", "generic", {"neon", "fp-armv8"}},
    {"aarch64",
     "apple-m1",
     {"neon", "fp-armv8", "crc", "aes", "sha2", "lse", "rdm", "dotprod", "fullfp16", "rcpc"}},
};
// A known feature and what it implies (one step; the closure follows the chain).
struct FeatureRow {
    std::string_view arch, name;
    std::array<std::string_view, 12> implies;
};
// Every feature tag scripts/gen_arch_intrinsics.py emits must be a row here and in
// runtime_feature_bit (test_vendor_intrinsics_tags_guardable), else E0851 asks for a guard
// that E0802 refuses. Implies mirror LLVM X86.td (only names this table knows).
constexpr FeatureRow feature_rows[] = {
    {"x86_64", "cmov", {}},
    {"x86_64", "cx8", {}},
    {"x86_64", "fxsr", {}},
    {"x86_64", "mmx", {}},
    {"x86_64", "sse", {}},
    {"x86_64", "sse2", {"sse"}},
    {"x86_64", "sse3", {"sse2"}},
    {"x86_64", "ssse3", {"sse3"}},
    {"x86_64", "sse4.1", {"ssse3"}},
    {"x86_64", "sse4.2", {"sse4.1", "crc32", "popcnt"}},
    {"x86_64", "crc32", {}},
    {"x86_64", "cx16", {"cx8"}},
    {"x86_64", "sahf", {}},
    {"x86_64", "popcnt", {}},
    {"x86_64", "avx", {"sse4.2", "xsave"}},
    {"x86_64", "avx2", {"avx"}},
    {"x86_64", "fma", {"avx"}},
    {"x86_64", "f16c", {"avx"}},
    {"x86_64", "bmi", {}},
    {"x86_64", "bmi2", {}},
    {"x86_64", "lzcnt", {}},
    {"x86_64", "movbe", {}},
    {"x86_64", "xsave", {}},
    {"x86_64", "avx512f", {"avx2", "fma", "f16c"}},
    {"x86_64", "avx512bw", {"avx512f"}},
    {"x86_64", "avx512cd", {"avx512f"}},
    {"x86_64", "avx512dq", {"avx512f"}},
    {"x86_64", "avx512vl", {"avx512f"}},
    {"x86_64", "avx512vnni", {"avx512f"}},
    {"x86_64", "avx512ifma", {"avx512f"}},
    {"x86_64", "avx512vbmi", {"avx512bw"}},
    {"x86_64", "avx512vbmi2", {"avx512bw"}},
    {"x86_64", "avx512bitalg", {"avx512bw"}},
    {"x86_64", "avx512fp16", {"avx512bw"}},
    {"x86_64", "avx512bmm", {"avx512bw"}},
    {"x86_64", "avx512bf16", {"avx512bw"}},
    {"x86_64", "avx512vpopcntdq", {"avx512f"}},
    {"x86_64",
     "avx10.1",
     {"avx512cd", "avx512vbmi", "avx512ifma", "avx512vnni", "avx512vbmi2", "avx512bitalg",
      "avx512fp16", "avx512vl", "avx512dq", "avx512bf16", "avx512vpopcntdq"}},
    {"x86_64", "avx10.2", {"avx10.1"}},
    {"x86_64", "avxvnni", {"avx2"}},
    {"x86_64", "avxifma", {"avx2"}},
    {"x86_64", "avxneconvert", {"avx2"}},
    {"x86_64", "sha512", {"avx2"}},
    {"x86_64", "sm3", {"avx"}},
    {"x86_64", "sm4", {"avx2"}},
    {"x86_64", "movrs", {}},
    {"x86_64", "aes", {"sse2"}},
    {"x86_64", "pclmul", {"sse2"}},
    {"x86_64", "sha", {"sse2"}},
    {"x86_64", "gfni", {"sse2"}},
    {"x86_64", "vaes", {"avx2", "aes"}},
    {"x86_64", "vpclmulqdq", {"avx", "pclmul"}},
    {"x86_64", "rdrnd", {}},
    {"x86_64", "rdseed", {}},
    {"x86_64", "adx", {}},
    {"aarch64", "fp-armv8", {}},
    {"aarch64", "neon", {"fp-armv8"}},
    {"aarch64", "crc", {}},
    {"aarch64", "aes", {"neon"}},
    {"aarch64", "sha2", {"neon"}},
    {"aarch64", "lse", {}},
    {"aarch64", "rdm", {"neon"}},
    {"aarch64", "dotprod", {"neon"}},
    {"aarch64", "fullfp16", {"fp-armv8"}},
    {"aarch64", "rcpc", {}},
};
const CpuRow* find_cpu(const TargetDescription& target, std::string_view cpu) {
    for (const auto& row : cpu_rows) {
        if (row.arch == target.arch && row.name == cpu) {
            return &row;
        }
    }
    return nullptr;
}
const FeatureRow* find_feature(const TargetDescription& target, std::string_view name) {
    for (const auto& row : feature_rows) {
        if (row.arch == target.arch && row.name == name) {
            return &row;
        }
    }
    return nullptr;
}
// Adds `name` and everything it implies.
void enable_feature(const TargetDescription& target, std::string_view name,
                    std::vector<std::string>& set) {
    std::vector<std::string_view> work{name};
    while (!work.empty()) {
        const auto next = work.back();
        work.pop_back();
        if (next.empty() || std::find(set.begin(), set.end(), next) != set.end()) {
            continue;
        }
        set.emplace_back(next);
        if (const auto* row = find_feature(target, next)) {
            work.insert(work.end(), row->implies.begin(), row->implies.end());
        }
    }
}
// Whether `feature` implies `name` (directly or through the chain).
bool implies(const TargetDescription& target, std::string_view feature, std::string_view name) {
    std::vector<std::string> closure;
    enable_feature(target, feature, closure);
    return feature != name && std::find(closure.begin(), closure.end(), name) != closure.end();
}
} // namespace
const char* default_target_cpu(const TargetDescription& target) {
    return std::string_view(target.arch) == "aarch64" ? "generic" : "x86-64";
}
bool known_target_feature(const TargetDescription& target, std::string_view name) {
    return find_feature(target, name) != nullptr;
}
std::vector<std::string> target_feature_closure(const TargetDescription& target,
                                                const std::vector<std::string>& names) {
    std::vector<std::string> set;
    for (const auto& name : names) {
        enable_feature(target, name, set);
    }
    return set;
}
int runtime_feature_bit(const TargetDescription& target, std::string_view name) {
    // Keep in the order of runtime/cpu.c `crux_cpu_feature_names` (the bit = the index).
    static constexpr std::string_view x86_detected[] = {
        "sse3", "ssse3", "sse4.1", "sse4.2", "popcnt", "avx", "avx2", "fma", "f16c", "bmi", "bmi2",
        "lzcnt", "movbe", "xsave", "avx512f", "avx512bw", "avx512cd", "avx512dq", "avx512vl",
        "avx512vnni", "aes", "pclmul", "sha", "gfni", "vaes", "vpclmulqdq", "rdrnd", "rdseed",
        "adx", "cx16", "sahf",
        // H7.5 review: every tag the generated vendor rows carry.
        "crc32", "avx512ifma", "avx512vbmi", "avx512vbmi2", "avx512bitalg", "avx512fp16",
        "avx512bmm", "avx10.1", "avx10.2", "avxvnni", "avxifma", "avxneconvert", "sha512", "sm3",
        "sm4", "movrs", "avx512bf16", "avx512vpopcntdq"};
    // H7.4 slice 2: getauxval (Linux) / sysctlbyname (macOS) / IsProcessorFeaturePresent.
    static constexpr std::string_view aarch64_detected[] = {
        "fp-armv8", "neon", "crc", "aes", "sha2", "lse", "rdm", "dotprod", "fullfp16", "rcpc"};
    const std::string_view arch = target.arch;
    const std::span<const std::string_view> detected =
        arch == "x86_64"    ? std::span<const std::string_view>(x86_detected)
        : arch == "aarch64" ? std::span<const std::string_view>(aarch64_detected)
                            : std::span<const std::string_view>();
    for (size_t i = 0; i < detected.size(); ++i) {
        if (detected[i] == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}
bool valid_target_feature_name(std::string_view name) {
    if (name.empty() || name.size() > max_build_name) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}
std::string target_config_error(const TargetDescription& target, std::string_view cpu,
                                const std::vector<std::string>& changes) {
    if (cpu == "native") {
        if (!native_target_available(target)) {
            return "`native` CPU is only supported for the host target (" +
                   std::string(host_target().name) + ")";
        }
    } else if (!cpu.empty() && !find_cpu(target, cpu)) {
        std::string known;
        for (const auto& row : cpu_rows) {
            if (row.arch == target.arch) {
                known += (known.empty() ? "" : ", ") + std::string(row.name);
            }
        }
        return "unknown CPU for target " + std::string(target.name) + "; CPUs are " + known;
    }
    if (changes.size() > max_target_feature_changes) {
        return "at most " + std::to_string(max_target_feature_changes) + " target feature changes";
    }
    for (const auto& change : changes) {
        if (change.size() < 2 || (change[0] != '+' && change[0] != '-')) {
            return "a target feature change is `+name` or `-name`";
        }
        if (!find_feature(target, std::string_view(change).substr(1))) {
            return "unknown target feature for target " + std::string(target.name) +
                   " (names follow LLVM: avx2, sse4.2, neon, ..)";
        }
        // The psABI passes and returns floats in vector registers: dropping them would make
        // LLVM fail codegen on any float function.
        const auto name = std::string_view(change).substr(1);
        const bool x86 = std::string_view(target.arch) == "x86_64";
        if (change[0] == '-' &&
            (x86 ? (name == "sse" || name == "sse2") : (name == "neon" || name == "fp-armv8"))) {
            return "target feature `" + std::string(name) + "` cannot be removed: the " +
                   std::string(target.arch) + " ABI passes floats in " +
                   (x86 ? "SSE" : "NEON / FP") + " registers";
        }
    }
    return {};
}
namespace {
void apply_feature_changes(const TargetDescription& target, const std::vector<std::string>& changes,
                           std::vector<std::string>& set) {
    for (const auto& change : changes) {
        const auto name = std::string_view(change).substr(1);
        if (change.front() == '+') {
            enable_feature(target, name, set);
        } else {
            std::erase_if(set, [&](const std::string& feature) {
                return feature == name || implies(target, feature, name);
            });
        }
    }
}
std::vector<std::string> resolved_host_feature_set(const TargetDescription& target,
                                                   std::string_view resolved_features,
                                                   const std::vector<std::string>& changes) {
    std::vector<std::string> set;
    for (size_t at = 0; at < resolved_features.size();) {
        const size_t comma = std::min(resolved_features.find(',', at), resolved_features.size());
        const auto token = resolved_features.substr(at, comma - at);
        if (token.size() > 1 && token.front() == '+' && find_feature(target, token.substr(1))) {
            enable_feature(target, token.substr(1), set);
        }
        at = comma + 1;
    }
    apply_feature_changes(target, changes, set);
    std::sort(set.begin(), set.end());
    return set;
}
void append_explicit_removals(const TargetDescription& target, const std::vector<std::string>& set,
                              const std::vector<std::string>& changes, std::string& text) {
    for (const auto& row : feature_rows) {
        if (row.arch == target.arch && std::find(set.begin(), set.end(), row.name) == set.end() &&
            std::any_of(changes.begin(), changes.end(), [&](const std::string& change) {
                const auto removed = std::string_view(change).substr(1);
                return change.front() == '-' &&
                       (removed == row.name || implies(target, row.name, removed));
            })) {
            text += (text.empty() ? "-" : ",-") + std::string(row.name);
        }
    }
}
} // namespace
std::vector<std::string> static_target_features(const TargetDescription& target,
                                                std::string_view cpu,
                                                const std::vector<std::string>& changes) {
    std::vector<std::string> set;
    if (const auto* row = find_cpu(target, cpu.empty() ? default_target_cpu(target) : cpu)) {
        for (const auto feature : row->features) {
            enable_feature(target, feature, set);
        }
    }
    apply_feature_changes(target, changes, set);
    std::sort(set.begin(), set.end());
    return set;
}
std::string llvm_target_cpu(const BuildConfig& build) {
    if (!build.resolved_cpu.empty()) {
        return build.resolved_cpu;
    }
    return build.cpu.empty() ? default_target_cpu(*build.target) : build.cpu;
}
std::string llvm_target_features(const BuildConfig& build) {
    if (build.cpu.empty() && build.target_feature_changes.empty()) {
        return {};
    }
    if (build.cpu == "native" && !build.resolved_features.empty()) {
        std::string text = build.resolved_features;
        if (build.target_feature_changes.empty()) {
            return text;
        }
        const auto set = resolved_host_feature_set(*build.target, build.resolved_features,
                                                   build.target_feature_changes);
        std::vector<std::string> added;
        for (const auto& change : build.target_feature_changes) {
            if (change.front() == '+') {
                enable_feature(*build.target, std::string_view(change).substr(1), added);
            }
        }
        for (const auto& feature : added) {
            text += (text.empty() ? "+" : ",+") + feature;
        }
        append_explicit_removals(*build.target, set, build.target_feature_changes, text);
        return text;
    }
    const auto set = static_target_features(*build.target, build.cpu, build.target_feature_changes);
    std::string text;
    for (const auto& feature : set) {
        text += (text.empty() ? "+" : ",+") + feature;
    }
    // Removals stay explicit: LLVM's CPU model may enable more than the table lists.
    append_explicit_removals(*build.target, set, build.target_feature_changes, text);
    return text;
}
std::string llvm_function_features(const BuildConfig& build,
                                   const std::vector<std::string>& added) {
    auto text = llvm_target_features(build);
    for (const auto& name : added) {
        text += (text.empty() ? "+" : ",+") + name;
    }
    return text;
}
bool BuildConfig::target_feature(std::string_view name) const {
    const auto set =
        (cpu == "native" && !resolved_features.empty())
            ? resolved_host_feature_set(*target, resolved_features, target_feature_changes)
            : static_target_features(*target, cpu, target_feature_changes);
    return std::find(set.begin(), set.end(), name) != set.end();
}
bool BuildConfig::profile(std::string_view name) const {
    return std::find(profiles.begin(), profiles.end(), name) != profiles.end();
}
bool BuildConfig::feature(std::string_view name) const {
    return std::find(features.begin(), features.end(), name) != features.end();
}
BuildConfig build_config(const TargetDescription& target, const std::string& profile, bool release,
                         std::vector<std::string> features, std::vector<std::string> declared,
                         bool check_declared, std::string cpu,
                         std::vector<std::string> target_feature_changes) {
    BuildConfig build{&target};
    if (cpu != default_target_cpu(target) || !target_feature_changes.empty()) {
        build.cpu = std::move(cpu);
    }
    build.target_feature_changes = std::move(target_feature_changes);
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
const BuildConfig& BuildConfig::for_package(std::string_view id,
                                            std::optional<BuildConfig>& storage) const {
    if (packages.empty()) {
        return *this;
    }
    // Only the small shared fields are copied; the per-package sets come from `packages`.
    auto& result = storage.emplace();
    result.target = target;
    result.profiles = profiles;
    result.cpu = cpu;
    result.target_feature_changes = target_feature_changes;
    result.resolved_cpu = resolved_cpu;
    result.resolved_features = resolved_features;
    result.features_declared = true;
    result.test_build = test_build;
    const auto found = std::lower_bound(
        packages.begin(), packages.end(), id,
        [](const PackageFeatures& entry, std::string_view key) { return entry.id < key; });
    if (found != packages.end() && found->id == id) {
        result.features = found->features;
        result.declared_features = found->declared;
    }
    return result;
}
std::string target_config_key(const BuildConfig& build) {
    if (build.cpu.empty() && build.target_feature_changes.empty()) {
        return {};
    }
    const std::string_view cpu_name = build.cpu.empty()
                                          ? std::string_view(default_target_cpu(*build.target))
                                          : std::string_view(build.cpu);
    std::string key = "build=cpu:" + std::string(cpu_name) + ";target-features:";
    for (size_t i = 0; i < build.target_feature_changes.size(); ++i) {
        key += (i ? "," : "") + build.target_feature_changes[i];
    }
    return key;
}
std::string build_conditions_key(const BuildConfig& build) {
    const bool default_profile = build.profiles.size() == 1 &&
                                 (build.profiles[0] == "dev" || build.profiles[0] == "release");
    if (default_profile && build.features.empty() && build.declared_features.empty()) {
        return {};
    }
    std::string key = "profile:";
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
    if (predicate == "build::test") {
        return build.test_build;
    }
    if (predicate == "feature") {
        return build.target_feature(value);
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
        if (condition.predicate == "build::test") {
            return "build::test";
        }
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
    // H5.3a slice 2: the same walk records each build leaf's value (condition_inputs).
    std::set<std::string> inputs;
    auto features = [&](const auto& self, const TargetPredicate& condition, bool negated,
                        bool visible) -> void {
        if (condition.kind != TargetPredicate::Leaf) {
            for (const auto& child : condition.children) {
                self(self, child, negated != (condition.kind == TargetPredicate::Not), visible);
            }
            return;
        }
        if (condition.predicate == "build::profile") {
            inputs.insert("profile:" + condition.value +
                          (build.profile(condition.value) ? "=1" : "=0"));
            return;
        }
        if (condition.predicate == "build::test") {
            inputs.insert(build.test_build ? "test=1" : "test=0");
            return;
        }
        if (condition.predicate != "build::feature") {
            return;
        }
        inputs.insert("feature:" + condition.value +
                      (build.feature(condition.value) ? "=1" : "=0"));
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
    if (!module.target_conditions.empty()) {
        for (const auto& condition : module.target_conditions) {
            features(features, condition, false, false);
        }
        if (!evaluate(module.target_conditions, build)) {
            // RF1.b (D1030): the whole module is inactive: loaded but empty (no declarations,
            // no imports opened, no embeds read).
            Module gated;
            gated.name = std::move(module.name);
            gated.declared_std_root = module.declared_std_root;
            gated.doc = module.doc;
            gated.target_conditions = std::move(module.target_conditions);
            gated.inactive = true;
            gated.condition_inputs.assign(inputs.begin(), inputs.end());
            module = std::move(gated);
            inactive_spans.push_back({0, source.text.size()});
            return;
        }
    }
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
    auto filter_indexed = [&](auto& declarations) {
        std::vector<std::optional<size_t>> remap(declarations.size());
        size_t write = 0;
        for (size_t read = 0; read < declarations.size(); ++read) {
            if (matches(declarations[read])) {
                remap[read] = write;
                if (write != read) {
                    declarations[write] = std::move(declarations[read]);
                }
                ++write;
            } else {
                inactive_spans.push_back(declarations[read].span);
                removed.push_back(declarations[read].span);
            }
        }
        declarations.erase(declarations.begin() + static_cast<ptrdiff_t>(write),
                           declarations.end());
        return remap;
    };
    filter(module.imports);
    filter(module.functions);
    const auto structure_remap = filter_indexed(module.structures);
    const auto enumeration_remap = filter_indexed(module.enumerations);
    filter(module.constants);
    filter(module.globals);
    filter(module.aliases);
    filter(module.interfaces);
    filter(module.associated_definitions);
    std::erase_if(module.conformances, [&](ConformanceDecl& decl) {
        if (!matches(decl)) {
            if (!decl.owner) {
                inactive_spans.push_back(decl.span);
                removed.push_back(decl.span);
            }
            return true;
        }
        if (decl.owner) {
            const auto& remap = decl.owner_enumeration ? enumeration_remap : structure_remap;
            if (*decl.owner >= remap.size() || !remap[*decl.owner]) {
                return true;
            }
            decl.owner = *remap[*decl.owner];
        }
        return false;
    });
    filter(module.static_asserts);
    // A closure literal is lifted to a module fn (`$closure<N>`) with no conditions of its own;
    // it goes with the inactive fn or block that holds it (its captures are that body's locals).
    if (!removed.empty()) {
        std::erase_if(module.functions, [&](const Function& function) {
            return function.closure && std::any_of(removed.begin(), removed.end(), [&](Span span) {
                       return function.span.start >= span.start && function.span.start < span.end;
                   });
        });
    }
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
    module.condition_inputs.assign(inputs.begin(), inputs.end());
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
