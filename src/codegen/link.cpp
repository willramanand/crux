#include "codegen/link.hpp"

#include "config.hpp"
#include "crux.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {
// The response file's bytes. Windows arguments are narrow strings in the ANSI code page (that is
// what process() gives _spawnv), but lld-link reads a response file without a BOM as UTF-8, so
// a non-ASCII path would not open. Transcode ACP -> UTF-8 (pure ASCII is identical either way).
std::string response_file_bytes(const std::string& text) {
#ifdef _WIN32
    bool ascii = true;
    for (const char c : text) {
        ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    }
    if (ascii) {
        return text;
    }
    const int length = static_cast<int>(text.size());
    const int wide_size = MultiByteToWideChar(CP_ACP, 0, text.data(), length, nullptr, 0);
    if (wide_size <= 0) {
        return text;
    }
    std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
    MultiByteToWideChar(CP_ACP, 0, text.data(), length, wide.data(), wide_size);
    const int utf8_size =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size, nullptr, 0, nullptr, nullptr);
    if (utf8_size <= 0) {
        return text;
    }
    std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size, utf8.data(), utf8_size, nullptr,
                        nullptr);
    return utf8;
#else
    return text;
#endif
}
} // namespace

std::size_t link_response_threshold() {
    constexpr std::size_t fallback = 30000;
    const auto raw = environment_value("CRUX_INTERNAL_LINK_RSP_THRESHOLD");
    if (!raw || raw->empty()) {
        return fallback;
    }
    const char* value = raw->c_str();
    // strtoull skips leading spaces and accepts a sign (" -1" wraps): digits only.
    if (*value < '0' || *value > '9') {
        return fallback;
    }
    char* end = nullptr;
    errno = 0;
    const auto parsed = std::strtoull(value, &end, 10);
    if (errno != 0 || *end != '\0') {
        return fallback;
    }
    return static_cast<std::size_t>(parsed);
}

std::string response_file_argument(std::string_view argument) {
    std::string quoted = "\"";
#ifdef _WIN32
    // CommandLineToArgvW rules (LLVM's Windows tokenizer, lld-link's default): 2n backslashes
    // + quote -> n backslashes and a toggle, 2n+1 + quote -> n and a literal quote; other
    // backslashes are literal. Same scheme as process() puts on the command line.
    std::size_t slashes = 0;
    for (const char c : argument) {
        if (c == '\\') {
            ++slashes;
            continue;
        }
        quoted.append(slashes * (c == '"' ? 2 : 1), '\\');
        slashes = 0;
        if (c == '"') {
            quoted += '\\';
        }
        quoted += c;
    }
    quoted.append(slashes * 2, '\\');
#else
    // GNU rules (ld.lld's default on a non-Windows host): inside double quotes a backslash
    // escapes the next character, whatever it is (a newline included).
    for (const char c : argument) {
        if (c == '\\' || c == '"') {
            quoted += '\\';
        }
        quoted += c;
    }
#endif
    quoted += '"';
    return quoted;
}

std::vector<std::string> sanitizer_link_arguments(std::string_view set) {
    static const char* const address[] = {CRUX_LINK_ASAN_ARGUMENTS nullptr};
    static const char* const fuzzer[] = {CRUX_LINK_FUZZER_ARGUMENTS nullptr};
    static const char* const both[] = {CRUX_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
    static const char* const thread[] = {CRUX_LINK_TSAN_ARGUMENTS nullptr};
    const char* const* captured = set == "address"          ? address
                                  : set == "fuzzer"         ? fuzzer
                                  : set == "address,fuzzer" ? both
                                  : set == "thread"         ? thread
                                                            : nullptr;
    std::vector<std::string> arguments;
    for (const auto* const* at = captured; at && *at; ++at) {
        arguments.emplace_back(*at);
    }
    // R8.2 slice 2 (D884): the sanitizer runtime archives carry SHT_LLVM_ADDRSIG sections lld
    // cannot use (sh_link 0), and `--icf=safe` warns once per such section (~126 lines per
    // link). Folding buys nothing in a sanitized build: the later `--icf=none` wins.
    static const char* const base[] = {CRUX_LINK_ARGUMENTS nullptr};
    const bool safe_icf = std::any_of(std::begin(base), std::end(base) - 1, [](const char* a) {
        return std::string_view(a) == "--icf=safe";
    });
    // Only when a runtime is actually linked: a set this toolchain did not capture (empty list)
    // links unsanitized, so the base `--icf=safe` stays.
    if (!arguments.empty() && safe_icf) {
        arguments.emplace_back("--icf=none");
    }
    return arguments;
}

std::vector<std::string> release_link_arguments(int opt_level) {
    if (opt_level > 1) {
        return {};
    }
    static const char* const base[] = {CRUX_LINK_ARGUMENTS nullptr};
#ifdef _WIN32
    auto ascii_iequals = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto ca = static_cast<unsigned char>(a[i]);
            const auto cb = static_cast<unsigned char>(b[i]);
            const char la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + ('a' - 'A'))
                                                     : static_cast<char>(ca);
            const char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + ('a' - 'A'))
                                                     : static_cast<char>(cb);
            if (la != lb) {
                return false;
            }
        }
        return true;
    };
    const bool has_icf = std::any_of(std::begin(base), std::end(base) - 1, [&](const char* a) {
        return ascii_iequals(a, "/OPT:ICF") || ascii_iequals(a, "-OPT:ICF");
    });
    if (has_icf) {
        return {"/OPT:NOICF"};
    }
#else
    const bool has_icf = std::any_of(std::begin(base), std::end(base) - 1, [](const char* a) {
        return std::string_view(a) == "--icf=safe";
    });
    if (has_icf) {
        return {"--icf=none"};
    }
#endif
    return {};
}

namespace {
char ascii_lower(char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A')) : static_cast<char>(u);
}

bool ascii_icontains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (ascii_lower(haystack[i + j]) != ascii_lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool ascii_istarts_with(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_lower(text[i]) != ascii_lower(prefix[i])) {
            return false;
        }
    }
    return true;
}
} // namespace

std::vector<std::string> linker_thread_arguments(std::string_view os, std::size_t threads) {
    if (threads == 0) {
        return {};
    }
    const std::string linker_name = fs::path(CRUX_LINKER_PATH).filename().string();
    if (!ascii_icontains(linker_name, "lld")) {
        return {};
    }
    if (os == "windows") {
        return {"/threads:" + std::to_string(threads)};
    }
    if (os == "linux") {
        return {"--threads=" + std::to_string(threads)};
    }
    return {};
}

fs::path asan_runtime_dll() {
    return fs::path(CRUX_ASAN_DLL);
}

namespace {
// The joined line, or linker + `@response_file` when it is over link_response_threshold().
std::vector<std::string> with_response_file(std::vector<std::string> arguments,
                                            const fs::path& response_file) {
    // The joined length as the command line holds it: each argument quoted, space-separated
    // (the response file's newline separators count the same).
    std::string listed;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        listed += response_file_argument(arguments[i]);
        listed += '\n';
    }
    const std::size_t joined = response_file_argument(arguments[0]).size() + listed.size();
    if (joined <= link_response_threshold()) {
        return arguments;
    }
    write_file(response_file, response_file_bytes(listed));
    return {arguments[0], "@" + response_file.string()};
}
std::vector<std::string> expand_link_line(const char* const* captured,
                                          const std::vector<std::string>& objects,
                                          const fs::path& output, const fs::path& response_file,
                                          const std::vector<std::string>& extra);
} // namespace

std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const fs::path& output, const fs::path& response_file,
                                      const std::vector<std::string>& extra) {
    static const char* const captured[] = {CRUX_LINK_ARGUMENTS nullptr};
    return expand_link_line(captured, objects, output, response_file, extra);
}

bool shared_link_available() {
    static const char* const captured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
    return captured[0] != nullptr;
}

std::vector<std::string> shared_link_command(const std::vector<std::string>& objects,
                                             const fs::path& output, const fs::path& response_file,
                                             const std::vector<std::string>& extra) {
    static const char* const captured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
    return expand_link_line(captured, objects, output, response_file, extra);
}

bool archive_available() {
    return !std::string_view(CRUX_ARCHIVER_PATH).empty();
}

std::vector<std::string> archive_command(const std::vector<std::string>& members,
                                         const fs::path& output, const fs::path& response_file) {
    std::vector<std::string> arguments{fs::path(CRUX_ARCHIVER_PATH).string()};
#ifdef _WIN32
    // lld-link's llvm-lib mode (deterministic, no timestamps): archive inputs are flattened
    // into the output's members.
    arguments.insert(arguments.end(), {"/lib", "/nologo", "/out:" + output.string()});
#else
    // q + L: append the members, an archive input's members flattened; D: no timestamps / ids.
    arguments.insert(arguments.end(), {"qcsDL", output.string()});
#endif
    arguments.insert(arguments.end(), members.begin(), members.end());
    return with_response_file(std::move(arguments), response_file);
}

namespace {
std::vector<std::string> expand_link_line(const char* const* captured,
                                          const std::vector<std::string>& objects,
                                          const fs::path& output, const fs::path& response_file,
                                          const std::vector<std::string>& extra) {
    const std::string_view input = CRUX_LINK_INPUT_PLACEHOLDER,
                           placeholder = CRUX_LINK_OUTPUT_PLACEHOLDER;
    std::vector<std::string> arguments{fs::path(CRUX_LINKER_PATH).string()};
    for (const auto* const* at = captured; *at; ++at) {
        const std::string_view argument = *at;
        if (argument == input) {
            arguments.insert(arguments.end(), objects.begin(), objects.end());
        } else if (!placeholder.empty() && argument.ends_with(placeholder)) {
            arguments.push_back(
                std::string(argument.substr(0, argument.size() - placeholder.size())) +
                output.string());
        } else {
            arguments.emplace_back(argument);
        }
    }
#ifdef _WIN32
    // Phase 4B: lld-link's `addLibSearchPaths()` probes Visual Studio via COM/Registry (~10-15 ms
    // per link) whenever `/winsysroot:` is absent, even though link_command.cmake already captured
    // every explicit MSVC/SDK `-libpath:` from CRUX_HOST_LIB. Pass `/lldignoreenv` and
    // `/winsysroot:NUL` (the reserved Windows device name, never a directory) ONLY when configure
    // captured non-empty host MSVC/SDK libpaths (CRUX_HAS_HOST_LIB) and the captured line carries
    // a `-libpath:` outside Clang's own resource dir.
#if CRUX_HAS_HOST_LIB
    const std::string linker_name = fs::path(CRUX_LINKER_PATH).filename().string();
    if (ascii_icontains(linker_name, "lld")) {
        bool has_host_libpath = false;
        bool has_ignoreenv = false;
        bool has_winsysroot = false;
        auto scan_overrides = [&](std::string_view a) {
            if (ascii_istarts_with(a, "-lldignoreenv") || ascii_istarts_with(a, "/lldignoreenv")) {
                has_ignoreenv = true;
            }
            if (ascii_istarts_with(a, "-winsysroot:") || ascii_istarts_with(a, "/winsysroot:")) {
                has_winsysroot = true;
            }
        };
        for (const auto& a : arguments) {
            if (ascii_istarts_with(a, "-libpath:") || ascii_istarts_with(a, "/libpath:")) {
                const std::string_view dir = std::string_view(a).substr(9);
                if (!ascii_icontains(dir, "\\lib\\clang\\") &&
                    !ascii_icontains(dir, "/lib/clang/")) {
                    has_host_libpath = true;
                }
            }
            scan_overrides(a);
        }
        for (const auto& a : extra) {
            scan_overrides(a);
        }
        if (has_host_libpath) {
            if (!has_ignoreenv) {
                arguments.emplace_back("/lldignoreenv");
            }
            if (!has_winsysroot) {
                arguments.emplace_back("/winsysroot:NUL");
            }
        }
    }
#endif
#else
    // H1.6 (D86): panic traces print the ELF NT_GNU_BUILD_ID; ask lld for one unless the
    // captured driver line already does.
    if (std::none_of(arguments.begin(), arguments.end(),
                     [](const std::string& a) { return a.starts_with("--build-id"); })) {
        arguments.emplace_back("--build-id=sha1");
    }
#endif
    arguments.insert(arguments.end(), extra.begin(), extra.end());
    return with_response_file(std::move(arguments), response_file);
}
} // namespace

namespace {
// Library names as vendor_c.py lib_dir() accepts them: never a path, never `..`.
bool vendor_name(std::string_view name) {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    for (const char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return name.front() != '-' && name.front() != '_';
}

// Non-empty, trimmed lines of a small text file (ARCHIVES / DEPS); false if unreadable.
bool read_lines(const fs::path& path, std::vector<std::string>& lines) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    return true;
}
} // namespace

VendorLink vendor_link_inputs(const std::vector<std::string>& needed, const fs::path& vendor_root) {
    VendorLink result;
    // Depth-first post-order (deps first), reversed: every library before its deps, each once.
    // A library on the current path again = cycle.
    enum class Mark { None, Active, Done };
    std::vector<std::pair<std::string, Mark>> marks;
    std::vector<std::string> post;
    auto mark_of = [&](const std::string& name) -> Mark& {
        for (auto& entry : marks) {
            if (entry.first == name) {
                return entry.second;
            }
        }
        return marks.emplace_back(name, Mark::None).second;
    };
    auto visit = [&](auto& self, const std::string& name, std::size_t depth) -> bool {
        if (!vendor_name(name)) {
            result.error = "invalid vendored library name '" + name + "'";
            return false;
        }
        if (depth > 64) {
            result.error = "vendored library dependencies nest deeper than 64 at '" + name + "'";
            return false;
        }
        if (mark_of(name) == Mark::Done) {
            return true;
        }
        if (mark_of(name) == Mark::Active) {
            result.error = "vendored library dependency cycle through '" + name + "'";
            return false;
        }
        mark_of(name) = Mark::Active;
        std::vector<std::string> deps;
        if (!read_lines(vendor_root / name / "DEPS", deps)) {
            result.error = "vendored library '" + name + "' is not installed under " +
                           vendor_root.string() + " (no DEPS)";
            return false;
        }
        // Reverse so the reversed post-order keeps DEPS order (curl: aws-lc, nghttp2, c-ares).
        for (auto dep = deps.rbegin(); dep != deps.rend(); ++dep) {
            if (!self(self, *dep, depth + 1)) {
                return false;
            }
        }
        mark_of(name) = Mark::Done;
        post.push_back(name);
        return true;
    };
    for (auto lib = needed.rbegin(); lib != needed.rend(); ++lib) {
        if (!visit(visit, *lib, 0)) {
            return {{}, {}, result.error};
        }
    }
    result.libs.assign(post.rbegin(), post.rend());
    for (const auto& lib : result.libs) {
        std::vector<std::string> names;
        if (!read_lines(vendor_root / lib / "ARCHIVES", names) || names.empty()) {
            return {{}, {}, "vendored library '" + lib + "' lists no ARCHIVES"};
        }
        for (const auto& name : names) {
            const fs::path file = vendor_root / lib / name;
            std::error_code error;
            if (name.find_first_of("/\\:") != std::string::npos || name == ".." ||
                !fs::is_regular_file(file, error)) {
                std::string message = "vendored archive '";
                message.append(name).append("' of '").append(lib).append("' is missing");
                return {{}, {}, message};
            }
            result.archives.push_back(file);
        }
    }
    return result;
}

fs::path vendor_root_for(const fs::path& compiler) {
    return compiler.parent_path().parent_path() / "lib" / "crux" / "vendor";
}

fs::path vendor_root() {
    if (const auto root = environment_value("CRUX_INTERNAL_VENDOR_ROOT"); root && !root->empty()) {
        return fs::path(*root);
    }
    const fs::path exe = executable_path();
    fs::path installed = vendor_root_for(exe);
    std::error_code error;
    if (fs::is_directory(installed, error)) {
        return installed;
    }
    fs::path staged = exe.parent_path() / "vendor-stage";
    if (fs::is_directory(staged, error)) {
        return staged;
    }
    return installed;
}

fs::path third_party_notices_path(const fs::path& output) {
    return output.parent_path() / (output.filename().string() + ".THIRD_PARTY_NOTICES.txt");
}

std::vector<fs::path> vendor_noop_inputs(const VendorLink& link, const fs::path& vendor_root,
                                         const fs::path& output) {
    std::vector<fs::path> files;
    if (link.libs.empty()) {
        return files;
    }
    for (const auto& lib : link.libs) {
        for (const char* name : {"DEPS", "ARCHIVES", "NOTICE.txt"}) {
            files.push_back(vendor_root / lib / name);
        }
    }
    files.insert(files.end(), link.archives.begin(), link.archives.end());
    files.push_back(third_party_notices_path(output));
    return files;
}

bool write_third_party_notices(const fs::path& output, const std::vector<std::string>& libs,
                               const fs::path& vendor_root, std::string& error) {
    // First-line marker: only a file that starts with it is ours to remove.
    static constexpr std::string_view marker = "Third-party software linked into ";
    const fs::path path = third_party_notices_path(output);
    if (libs.empty()) {
        std::string first;
        {
            std::ifstream in(path, std::ios::binary);
            if (!in || !std::getline(in, first) || !first.starts_with(marker)) {
                return true;
            }
        }
        std::error_code removed;
        fs::remove(path, removed);
        if (removed) {
            error = "cannot remove stale " + path.string();
            return false;
        }
        return true;
    }
    std::string text =
        std::string(marker) + output.filename().string() + " (vendored by the Crux toolchain).\n";
    for (const auto& lib : libs) {
        std::ifstream in(vendor_root / lib / "NOTICE.txt", std::ios::binary);
        if (!in) {
            error = "vendored library '" + lib + "' has no NOTICE.txt";
            return false;
        }
        std::ostringstream body;
        body << in.rdbuf();
        text += "\n==== " + lib + " ====\n" + body.str();
        if (!text.empty() && text.back() != '\n') {
            text += '\n';
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out.flush()) {
        error = "cannot write " + path.string();
        return false;
    }
    return true;
}

namespace {
constexpr std::string_view std_bundle_meta_header = "crux-std-bundle-meta-1\n";
constexpr std::size_t std_bundle_max_meta_bytes = 512;
constexpr std::size_t hex_size = hash_size * 2;

std::string bundle_unique_suffix() {
    static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(_getpid());
#else
    const auto pid = static_cast<unsigned long long>(::getpid());
#endif
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
    return std::to_string(pid) + "-" + std::to_string(now) + "-" + std::to_string(seq);
}

Digest std_bundle_meta_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.update("crux-std-bundle-meta-mac-1\n");
    h.update(body);
    return h.digest();
}

std::optional<Digest> parse_bundle_hex64(std::string_view text) {
    if (text.size() != hex_size) {
        return std::nullopt;
    }
    Digest out{};
    for (std::size_t i = 0; i < hash_size; ++i) {
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return 10 + (c - 'a');
            }
            return -1;
        };
        const int hi = nibble(text[2 * i]);
        const int lo = nibble(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return out;
}

std::optional<std::uint64_t> parse_bundle_u64(std::string_view text, std::uint64_t limit) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value > limit) {
        return std::nullopt;
    }
    return value;
}

std::uint16_t read_le16(const unsigned char* p) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t read_le32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

void append_be32(std::string& out, std::uint32_t v) {
    out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(v & 0xFFU));
}

void append_ar_header(std::string& out, std::string_view name, std::size_t size) {
    char header[60];
    std::memset(header, ' ', sizeof(header));
    const std::size_t name_len = std::min<std::size_t>(name.size(), 16);
    std::memcpy(header, name.data(), name_len);
    header[16] = '0'; // mtime
    header[28] = '0'; // uid
    header[34] = '0'; // gid
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar mode field
    std::memcpy(header + 40, "100644", 6);
    const std::string sz = std::to_string(size);
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar size field
    std::memcpy(header + 48, sz.data(), std::min<std::size_t>(sz.size(), 10));
    header[58] = '`';
    header[59] = '\n';
    out.append(header, sizeof(header));
}

// Extracts defined external symbol names from a regular COFF object file.
// Returns false if the object is BigObj, malformed, or contains `.CRT$` / `.drectve` sections
// (caller falls back cleanly to linking loose object files).
bool extract_coff_defined_externals(std::string_view bytes, std::vector<std::string_view>& out) {
    if (bytes.size() < 20) {
        return false;
    }
    const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::uint16_t machine = read_le16(raw + 0);
    const std::uint16_t num_sections = read_le16(raw + 2);
    const std::uint32_t sym_offset = read_le32(raw + 8);
    const std::uint32_t num_symbols = read_le32(raw + 12);
    const std::uint16_t opt_header_size = read_le16(raw + 16);
    if (machine == 0 && num_sections == 0xFFFFU) {
        return false; // BigObj COFF: fall back to loose objects
    }
    const std::size_t sec_table = 20U + static_cast<std::size_t>(opt_header_size);
    const std::size_t sec_bytes = static_cast<std::size_t>(num_sections) * 40U;
    if (sec_table > bytes.size() || sec_bytes > bytes.size() - sec_table) {
        return false;
    }
    bool has_str_table = false;
    std::size_t str_offset = 0;
    std::uint32_t str_size = 0;
    if (sym_offset != 0 && num_symbols != 0) {
        const std::uint64_t sym_table_bytes = static_cast<std::uint64_t>(num_symbols) * 18U;
        if (sym_offset > bytes.size() || sym_table_bytes > bytes.size() - sym_offset) {
            return false;
        }
        str_offset =
            static_cast<std::size_t>(sym_offset) + static_cast<std::size_t>(sym_table_bytes);
        if (str_offset + 4U > bytes.size()) {
            return false;
        }
        str_size = read_le32(raw + str_offset);
        if (str_size < 4U || str_size > bytes.size() - str_offset) {
            return false;
        }
        has_str_table = true;
    }
    auto lookup_str = [&](std::uint64_t offset) -> std::optional<std::string_view> {
        if (!has_str_table || offset < 4U || offset >= str_size) {
            return std::nullopt;
        }
        const std::size_t start = str_offset + static_cast<std::size_t>(offset);
        const std::size_t str_end = str_offset + static_cast<std::size_t>(str_size);
        const std::size_t nul = bytes.find('\0', start);
        if (nul == std::string_view::npos || nul >= str_end) {
            return std::nullopt;
        }
        return bytes.substr(start, nul - start);
    };
    for (std::uint16_t s = 0; s < num_sections; ++s) {
        const std::string_view raw_name(
            bytes.data() + sec_table + static_cast<std::size_t>(s) * 40U, 8);
        const std::size_t nul = raw_name.find('\0');
        std::string_view sec_name =
            nul == std::string_view::npos ? raw_name : raw_name.substr(0, nul);
        if (sec_name.starts_with('/')) {
            // COFF long section name (`/<decimal-offset>` into the string table).
            const auto off = parse_bundle_u64(sec_name.substr(1), str_size);
            if (!off) {
                return false;
            }
            const auto resolved = lookup_str(*off);
            if (!resolved) {
                return false;
            }
            sec_name = *resolved;
        }
        if (sec_name.starts_with(".CRT$") || sec_name.starts_with(".drectve")) {
            return false; // Never risk dropping static constructors or linker directives.
        }
    }
    if (sym_offset == 0 || num_symbols == 0) {
        return true;
    }
    for (std::uint32_t i = 0; i < num_symbols;) {
        const std::size_t off =
            static_cast<std::size_t>(sym_offset) + static_cast<std::size_t>(i) * 18U;
        const std::uint32_t n_zeros = read_le32(raw + off);
        const std::uint32_t n_str_off = read_le32(raw + off + 4);
        const std::uint32_t value = read_le32(raw + off + 8);
        const auto sec_num = static_cast<std::int16_t>(read_le16(raw + off + 12));
        const std::uint8_t sclass = raw[off + 16];
        const std::uint8_t naux = raw[off + 17];
        if (sclass == 105U) {
            return false; // IMAGE_SYM_CLASS_WEAK_EXTERNAL: fall back cleanly to loose objects.
        }
        // IMAGE_SYM_CLASS_EXTERNAL == 2; defined if sec_num > 0, absolute (-1), or common.
        if (sclass == 2U && (sec_num > 0 || sec_num == -1 || (sec_num == 0 && value > 0))) {
            if (n_zeros == 0) {
                const auto resolved = lookup_str(n_str_off);
                if (!resolved) {
                    return false;
                }
                out.push_back(*resolved);
            } else {
                const std::string_view short_name(bytes.data() + off, 8);
                const std::size_t nul = short_name.find('\0');
                out.push_back(nul == std::string_view::npos ? short_name
                                                            : short_name.substr(0, nul));
            }
        }
        const std::uint32_t step = 1U + static_cast<std::uint32_t>(naux);
        if (step > num_symbols - i) {
            return false;
        }
        i += step;
    }
    return true;
}

bool publish_bundle_best_effort(const fs::path& staged, const fs::path& dest) {
    try {
        publish_file(staged, dest);
        return true;
    } catch (const std::exception&) {
        std::error_code ec;
        fs::remove(staged, ec);
        return false;
    }
}
} // namespace

Digest std_bundle_key(const Digest& secret, std::string_view triple, std::string_view arch,
                      const std::vector<StdBundleMember>& members) {
    Hasher h(secret);
    h.update("crux-std-bundle-1\n");
    auto push_field = [&](std::string_view field) {
        const std::string len = std::to_string(field.size());
        h.update(len).update(":").update(field).update("\n");
    };
    push_field(triple);
    push_field(arch);
    const std::string count = std::to_string(members.size());
    h.update(count).update("\n");
    for (const auto& m : members) {
        h.update(m.cgu_key.data(), m.cgu_key.size());
        h.update(m.product_digest.data(), m.product_digest.size());
    }
    return h.digest();
}

std::string format_std_bundle_meta(const Digest& secret, const FileDigest& digest) {
    const std::string body =
        "size " + std::to_string(digest.size) + "\nproduct " + to_hex(digest.digest) + '\n';
    return std::string(std_bundle_meta_header) + "mac " +
           to_hex(std_bundle_meta_mac(secret, body)) + '\n' + body;
}

std::optional<FileDigest> parse_std_bundle_meta(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > std_bundle_max_meta_bytes || !bytes.starts_with(std_bundle_meta_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(std_bundle_meta_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_bundle_hex64(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    if (!digest_equal(*recorded_mac, std_bundle_meta_mac(secret, bytes))) {
        return std::nullopt;
    }
    const auto nl1 = bytes.find('\n');
    if (nl1 == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view size_line = bytes.substr(0, nl1);
    bytes.remove_prefix(nl1 + 1);
    const auto nl2 = bytes.find('\n');
    if (nl2 == std::string_view::npos || nl2 + 1 != bytes.size()) {
        return std::nullopt;
    }
    const std::string_view prod_line = bytes.substr(0, nl2);
    if (!size_line.starts_with("size ") || !prod_line.starts_with("product ")) {
        return std::nullopt;
    }
    const auto size = parse_bundle_u64(size_line.substr(5), std_bundle_max_bytes);
    const auto prod = parse_bundle_hex64(prod_line.substr(8));
    if (!size || !prod) {
        return std::nullopt;
    }
    return FileDigest{*prod, *size};
}

std::optional<FileDigest> write_std_bundle_archive(const Digest& secret,
                                                   const std::vector<StdBundleMember>& members,
                                                   const fs::path& output, bool coff_indexed) {
    if (members.empty()) {
        return std::nullopt;
    }
    std::vector<std::string> blobs;
    blobs.reserve(members.size());
    std::uint64_t total_payload = 0;
    for (const auto& m : members) {
        if (!query_file_stat(m.path)) {
            return std::nullopt;
        }
        const std::uint64_t remaining =
            total_payload < std_bundle_max_bytes ? (std_bundle_max_bytes - total_payload) : 0;
        auto read = read_bounded(m.path, static_cast<std::size_t>(remaining));
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        if (!digest_equal(product_digest(secret, read.text), m.product_digest)) {
            return std::nullopt;
        }
        total_payload += read.text.size();
        blobs.push_back(std::move(read.text));
    }

    std::vector<std::pair<std::size_t, std::string_view>> sym_entries;
    std::size_t names_bytes = 0;
    if (coff_indexed) {
        std::vector<std::string_view> member_syms;
        for (std::size_t idx = 0; idx < blobs.size(); ++idx) {
            member_syms.clear();
            if (!extract_coff_defined_externals(blobs[idx], member_syms)) {
                return std::nullopt;
            }
            for (const std::string_view sym : member_syms) {
                sym_entries.emplace_back(idx, sym);
                names_bytes += sym.size() + 1U;
            }
        }
    }

    std::uint64_t sym_body_len = 0;
    std::uint64_t sym_padded_len = 0;
    std::uint64_t first_member_offset = 8U;
    if (coff_indexed) {
        sym_body_len = 4U + 4U * static_cast<std::uint64_t>(sym_entries.size()) +
                       static_cast<std::uint64_t>(names_bytes);
        sym_padded_len = sym_body_len + (sym_body_len & 1U);
        first_member_offset = 8U + 60U + sym_padded_len;
    }

    std::vector<std::uint32_t> member_offsets;
    member_offsets.reserve(blobs.size());
    std::uint64_t cursor = first_member_offset;
    for (const auto& blob : blobs) {
        if (cursor > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        member_offsets.push_back(static_cast<std::uint32_t>(cursor));
        cursor += 60U + static_cast<std::uint64_t>(blob.size()) +
                  (static_cast<std::uint64_t>(blob.size()) & 1U);
    }
    if (cursor > std_bundle_max_bytes) {
        return std::nullopt;
    }

    std::string archive;
    archive.reserve(static_cast<std::size_t>(cursor));
    archive.append("!<arch>\n", 8);
    if (coff_indexed) {
        append_ar_header(archive, "/", static_cast<std::size_t>(sym_body_len));
        append_be32(archive, static_cast<std::uint32_t>(sym_entries.size()));
        for (const auto& [m_idx, _] : sym_entries) {
            append_be32(archive, member_offsets[m_idx]);
        }
        for (const auto& [_, sym] : sym_entries) {
            archive.append(sym.data(), sym.size());
            archive.push_back('\0');
        }
        if ((sym_body_len & 1U) != 0U) {
            archive.push_back('\n');
        }
    }
    for (std::size_t idx = 0; idx < blobs.size(); ++idx) {
        const std::string name = "m" + std::to_string(idx) + ".o/";
        append_ar_header(archive, name, blobs[idx].size());
        archive.append(blobs[idx]);
        if ((blobs[idx].size() & 1U) != 0U) {
            archive.push_back('\n');
        }
    }

    const Digest prod = product_digest(secret, archive);
    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    if (!out) {
        return std::nullopt;
    }
    out.write(archive.data(), static_cast<std::streamsize>(archive.size()));
    if (!out.flush()) {
        return std::nullopt;
    }
    return FileDigest{prod, archive.size()};
}

std::optional<fs::path> prepare_std_bundle(const Digest& secret, std::string_view triple,
                                           std::string_view arch,
                                           std::vector<StdBundleMember> members,
                                           const fs::path& cache_root,
                                           const fs::path& staging_output, StatIndex* stat_index,
                                           bool coff_indexed, bool* cache_hit) {
    if (cache_hit) {
        *cache_hit = false;
    }
    if (members.size() < std_bundle_min_objects) {
        return std::nullopt;
    }
    if (environment_value("CRUX_INTERNAL_STD_BUNDLE") == std::optional<std::string>("off")) {
        return std::nullopt;
    }
    std::sort(members.begin(), members.end(),
              [](const StdBundleMember& a, const StdBundleMember& b) {
                  if (a.cgu_key != b.cgu_key) {
                      return a.cgu_key < b.cgu_key;
                  }
                  return a.product_digest < b.product_digest;
              });
    if (cache_root.empty()) {
        if (!write_std_bundle_archive(secret, members, staging_output, coff_indexed)) {
            std::error_code ec;
            fs::remove(staging_output, ec);
            return std::nullopt;
        }
        return staging_output;
    }

    try {
        require_no_links(cache_root, fs::path("bundles"), "bundle cache directory");
        const fs::path bundles_dir = cache_root / "bundles";
        std::error_code ec;
        const auto dir_st = fs::symlink_status(bundles_dir, ec);
        if (!ec && fs::exists(dir_st) && !fs::is_directory(dir_st)) {
            return std::nullopt;
        }
        if (ec || !fs::exists(dir_st)) {
            ec.clear();
            fs::create_directories(bundles_dir, ec);
            if (ec) {
                return std::nullopt;
            }
        }
        require_no_links(cache_root, fs::path("bundles"), "bundle cache directory");

        const std::string hex = to_hex(std_bundle_key(secret, triple, arch, members));
        const std::string bundle_name = hex + (coff_indexed ? ".lib" : ".a");
        const std::string meta_name = hex + ".sha";
        require_no_links(bundles_dir, fs::path(bundle_name), "bundle cache file");
        require_no_links(bundles_dir, fs::path(meta_name), "bundle metadata file");
        fs::path bundle_path = bundles_dir / bundle_name;
        const fs::path meta_path = bundles_dir / meta_name;

        auto verify_existing = [&](const FileDigest& expected) -> bool {
            if (!query_file_stat(bundle_path)) {
                return false;
            }
            const auto actual =
                stat_index ? stat_index->product_digest_of(bundle_path, std_bundle_max_bytes)
                           : file_product_digest(secret, bundle_path, std_bundle_max_bytes);
            return actual && actual->size == expected.size &&
                   digest_equal(actual->digest, expected.digest);
        };

        if (query_file_stat(meta_path)) {
            const auto meta_read = read_bounded(meta_path, std_bundle_max_meta_bytes);
            if (meta_read.status == BoundedRead::Ok) {
                if (const auto expected = parse_std_bundle_meta(secret, meta_read.text);
                    expected && verify_existing(*expected)) {
                    if (cache_hit) {
                        *cache_hit = true;
                    }
                    return bundle_path;
                }
            }
        }

        const std::string suffix = bundle_unique_suffix();
        const fs::path staged_bundle = bundles_dir / ("." + hex + ".tmp-" + suffix);
        const auto written = write_std_bundle_archive(secret, members, staged_bundle, coff_indexed);
        if (!written) {
            fs::remove(staged_bundle, ec);
            return std::nullopt;
        }
        if (!publish_bundle_best_effort(staged_bundle, bundle_path)) {
            if (verify_existing(*written)) {
                return bundle_path;
            }
            if (write_std_bundle_archive(secret, members, staging_output, coff_indexed)) {
                return staging_output;
            }
            return std::nullopt;
        }
        const fs::path staged_meta = bundles_dir / ("." + hex + ".sha.tmp-" + suffix);
        const std::string meta_text = format_std_bundle_meta(secret, *written);
        try {
            write_file(staged_meta, meta_text);
            (void)publish_bundle_best_effort(staged_meta, meta_path);
        } catch (const std::exception&) {
            fs::remove(staged_meta, ec);
        }
        return bundle_path;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {
constexpr std::string_view dev_deps_meta_header = "crux-dev-deps-meta-1\n";
constexpr std::size_t dev_deps_max_meta_bytes = 1024;
constexpr std::size_t dev_deps_max_exports = 60000;

Digest dev_deps_meta_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.update("crux-dev-deps-meta-mac-1\n");
    h.update(body);
    return h.digest();
}

void sort_unique_strings(std::vector<std::string>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

// MSVC/clang-cl per-binary private COMDATs (immutable string/float/SIMD constant pools and inline
// UCRT/security helper wrappers) are intentionally emitted into each PE binary independently and
// never exported across DLL boundaries; they must not trigger Rule 3/4 duplicate-definition
// kick-outs between EXE and DLL candidates.
bool is_msvc_private_comdat_symbol(std::string_view name) {
    if (name.starts_with("??_C@") || name.starts_with("__real@") || name.starts_with("__xmm@") ||
        name.starts_with("__ymm@") || name.starts_with("__zmm@")) {
        return true;
    }
    static constexpr std::string_view kPrivateExact[] = {
        "_fltused",
        "__local_stdio_printf_options",
        "__local_stdio_scanf_options",
        "printf",
        "fprintf",
        "sprintf",
        "snprintf",
        "vprintf",
        "vfprintf",
        "vsprintf",
        "vsnprintf",
        "sscanf",
        "vsscanf",
        "_vfprintf_l",
        "_vsnprintf_l",
        "_vsprintf_l",
        "_vsscanf_l",
        "_snprintf_l",
        "_sprintf_l",
        "_vsnprintf",
        "_vsprintf",
    };
    for (const auto sym : kPrivateExact) {
        if (name == sym) {
            return true;
        }
    }
    static constexpr std::string_view kPrivatePrefixes[] = {
        "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
        "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
        "__scrt_",     "_RTC_",           "__report_",
    };
    for (const auto prefix : kPrivatePrefixes) {
        if (name.starts_with(prefix)) {
            return true;
        }
    }
    return false;
}
} // namespace

bool is_exportable_dev_deps_symbol(std::string_view name) {
    if (name.empty() || name.size() > 512) {
        return false;
    }
    if (name.front() == '.' || name.front() == '?' || name.front() == '@') {
        return false;
    }
    for (const char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
        if (!ok) {
            return false;
        }
    }
    static constexpr std::string_view kBlockedExact[] = {
        "main",
        "wmain",
        "WinMain",
        "wWinMain",
        "DllMain",
        "_DllMainCRTStartup",
        "mainCRTStartup",
        "wmainCRTStartup",
        "__local_stdio_printf_options",
        "__local_stdio_scanf_options",
        "printf",
        "fprintf",
        "sprintf",
        "snprintf",
        "vprintf",
        "vfprintf",
        "vsprintf",
        "vsnprintf",
        "sscanf",
        "vsscanf",
        "_vfprintf_l",
        "_vsnprintf_l",
        "_vsprintf_l",
        "_vsscanf_l",
        "_snprintf_l",
        "_sprintf_l",
        "_vsnprintf",
        "_vsprintf",
    };
    for (const auto blocked : kBlockedExact) {
        if (name == blocked) {
            return false;
        }
    }
    static constexpr std::string_view kBlockedPrefixes[] = {
        "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
        "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
        "__scrt_",     "_RTC_",           "__report_",
    };
    for (const auto prefix : kBlockedPrefixes) {
        if (name.starts_with(prefix)) {
            return false;
        }
    }
    return true;
}

bool inspect_coff_object(std::string_view bytes, CoffSymbolSummary& out) {
    out = {};
    if (bytes.size() < 20) {
        return false;
    }
    const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::uint16_t machine = read_le16(raw + 0);
    const std::uint16_t num_sections = read_le16(raw + 2);
    const std::uint32_t sym_offset = read_le32(raw + 8);
    const std::uint32_t num_symbols = read_le32(raw + 12);
    const std::uint16_t opt_header_size = read_le16(raw + 16);
    // Validate known COFF target machines (also rejects BigObj/import header where machine == 0).
    if (machine != 0x8664U /*AMD64*/ && machine != 0xAA64U /*ARM64*/ &&
        machine != 0x014CU /*I386*/) {
        return false;
    }
    const std::size_t sec_table = 20U + static_cast<std::size_t>(opt_header_size);
    const std::size_t sec_bytes = static_cast<std::size_t>(num_sections) * 40U;
    if (sec_table > bytes.size() || sec_bytes > bytes.size() - sec_table) {
        return false;
    }
    bool has_str_table = false;
    std::size_t str_offset = 0;
    std::uint32_t str_size = 0;
    if (sym_offset != 0 && num_symbols != 0) {
        const std::uint64_t sym_table_bytes = static_cast<std::uint64_t>(num_symbols) * 18U;
        if (sym_offset > bytes.size() || sym_table_bytes > bytes.size() - sym_offset) {
            return false;
        }
        str_offset =
            static_cast<std::size_t>(sym_offset) + static_cast<std::size_t>(sym_table_bytes);
        if (str_offset + 4U > bytes.size()) {
            return false;
        }
        str_size = read_le32(raw + str_offset);
        if (str_size < 4U || str_size > bytes.size() - str_offset) {
            return false;
        }
        has_str_table = true;
    }
    auto lookup_str = [&](std::uint64_t offset) -> std::optional<std::string_view> {
        if (!has_str_table || offset < 4U || offset >= str_size) {
            return std::nullopt;
        }
        const std::size_t start = str_offset + static_cast<std::size_t>(offset);
        const std::size_t str_end = str_offset + static_cast<std::size_t>(str_size);
        const std::size_t nul = bytes.find('\0', start);
        if (nul == std::string_view::npos || nul >= str_end) {
            return std::nullopt;
        }
        return bytes.substr(start, nul - start);
    };
    std::vector<bool> sec_is_code(num_sections, false);
    for (std::uint16_t s = 0; s < num_sections; ++s) {
        const std::size_t sh = sec_table + static_cast<std::size_t>(s) * 40U;
        const std::string_view raw_name(bytes.data() + sh, 8);
        const std::size_t nul = raw_name.find('\0');
        std::string_view sec_name =
            nul == std::string_view::npos ? raw_name : raw_name.substr(0, nul);
        if (sec_name.starts_with('/')) {
            const auto off = parse_bundle_u64(sec_name.substr(1), str_size);
            if (!off) {
                return false;
            }
            const auto resolved = lookup_str(*off);
            if (!resolved) {
                return false;
            }
            sec_name = *resolved;
        }
        if (sec_name.starts_with(".CRT$")) {
            out.has_crt_section = true;
        } else if (sec_name.starts_with(".drectve")) {
            out.has_drectve = true;
        }
        const std::uint32_t chars = read_le32(raw + sh + 36U);
        // IMAGE_SCN_CNT_CODE (0x20) | IMAGE_SCN_MEM_EXECUTE (0x20000000)
        sec_is_code[s] = (chars & 0x20000020U) != 0U;
    }
    if (sym_offset == 0 || num_symbols == 0) {
        return true;
    }
    auto resolve_sym = [&](std::size_t off) -> std::optional<std::string_view> {
        const std::uint32_t n_zeros = read_le32(raw + off);
        const std::uint32_t n_str_off = read_le32(raw + off + 4U);
        if (n_zeros == 0) {
            return lookup_str(n_str_off);
        }
        const std::string_view short_name(bytes.data() + off, 8);
        const std::size_t nul = short_name.find('\0');
        return nul == std::string_view::npos ? short_name : short_name.substr(0, nul);
    };
    for (std::uint32_t i = 0; i < num_symbols;) {
        const std::size_t off =
            static_cast<std::size_t>(sym_offset) + static_cast<std::size_t>(i) * 18U;
        const std::uint32_t value = read_le32(raw + off + 8U);
        const auto sec_num = static_cast<std::int16_t>(read_le16(raw + off + 12U));
        const std::uint8_t sclass = raw[off + 16U];
        const std::uint8_t naux = raw[off + 17U];
        if (sclass == 105U) {
            out.has_weak_external = true;
            const auto name = resolve_sym(off);
            if (!name) {
                return false;
            }
            if (!name->empty()) {
                out.undefined.emplace_back(*name);
            }
        } else if (sclass == 2U) {
            const auto name = resolve_sym(off);
            if (!name) {
                return false;
            }
            if (!name->empty()) {
                if (sec_num == 0 && value == 0) {
                    out.undefined.emplace_back(*name);
                } else if (sec_num > 0) {
                    if (static_cast<std::size_t>(sec_num) > num_sections) {
                        return false;
                    }
                    if (sec_is_code[static_cast<std::size_t>(sec_num - 1)]) {
                        out.defined_code.emplace_back(*name);
                    } else {
                        out.defined_data.emplace_back(*name);
                    }
                } else if (sec_num == -1 || (sec_num == 0 && value > 0)) {
                    out.defined_data.emplace_back(*name);
                }
            }
        }
        const std::uint32_t step = 1U + static_cast<std::uint32_t>(naux);
        if (step > num_symbols - i) {
            return false;
        }
        i += step;
    }
    sort_unique_strings(out.defined_code);
    sort_unique_strings(out.defined_data);
    sort_unique_strings(out.undefined);
    if (!out.defined_data.empty() && !out.defined_code.empty()) {
        std::unordered_set<std::string_view> data_set(out.defined_data.begin(),
                                                      out.defined_data.end());
        out.defined_code.erase(
            std::remove_if(out.defined_code.begin(), out.defined_code.end(),
                           [&](const std::string& s) { return data_set.contains(s); }),
            out.defined_code.end());
    }
    return true;
}

bool inspect_coff_archive(std::string_view bytes, CoffSymbolSummary& out) {
    out = {};
    if (bytes.size() < 8U || bytes.substr(0, 8U) != "!<arch>\n") {
        return false;
    }
    std::unordered_set<std::string> code_set;
    std::unordered_set<std::string> data_set;
    std::unordered_set<std::string> undef_set;
    std::size_t member_count = 0;
    std::size_t pos = 8U;
    while (pos < bytes.size()) {
        if (bytes.size() - pos < 60U) {
            return false;
        }
        const std::string_view hdr = bytes.substr(pos, 60U);
        if (hdr[58] != '`' || hdr[59] != '\n') {
            return false;
        }
        std::string_view name = hdr.substr(0, 16);
        while (!name.empty() && name.back() == ' ') {
            name.remove_suffix(1);
        }
        std::string_view sz_text = hdr.substr(48, 10);
        while (!sz_text.empty() && sz_text.back() == ' ') {
            sz_text.remove_suffix(1);
        }
        while (!sz_text.empty() && sz_text.front() == ' ') {
            sz_text.remove_prefix(1);
        }
        if (sz_text.empty()) {
            return false;
        }
        std::uint64_t sz = 0;
        const auto [ptr, ec] = std::from_chars(sz_text.data(), sz_text.data() + sz_text.size(), sz);
        if (ec != std::errc{} || ptr != sz_text.data() + sz_text.size()) {
            return false;
        }
        pos += 60U;
        if (sz > bytes.size() - pos) {
            return false;
        }
        const std::string_view body = bytes.substr(pos, static_cast<std::size_t>(sz));
        pos += static_cast<std::size_t>(sz);
        if ((sz & 1U) != 0U && pos < bytes.size()) {
            ++pos;
        }
        if (name == "/" || name == "//" || name == "/<ECSYMBOLS>/" || name == "/SYM64/") {
            continue;
        }
        if (name.starts_with("#1/")) {
            return false; // BSD extended member name: reject cleanly
        }
        CoffSymbolSummary member;
        if (!inspect_coff_object(body, member)) {
            return false;
        }
        ++member_count;
        out.has_crt_section = out.has_crt_section || member.has_crt_section;
        out.has_drectve = out.has_drectve || member.has_drectve;
        out.has_weak_external = out.has_weak_external || member.has_weak_external;
        for (auto& s : member.defined_code) {
            code_set.insert(std::move(s));
        }
        for (auto& s : member.defined_data) {
            data_set.insert(std::move(s));
        }
        for (auto& s : member.undefined) {
            undef_set.insert(std::move(s));
        }
    }
    if (member_count == 0) {
        return false;
    }
    for (const auto& s : data_set) {
        code_set.erase(s);
    }
    for (const auto& s : code_set) {
        undef_set.erase(s);
    }
    for (const auto& s : data_set) {
        undef_set.erase(s);
    }
    out.defined_code.assign(code_set.begin(), code_set.end());
    out.defined_data.assign(data_set.begin(), data_set.end());
    out.undefined.assign(undef_set.begin(), undef_set.end());
    sort_unique_strings(out.defined_code);
    sort_unique_strings(out.defined_data);
    sort_unique_strings(out.undefined);
    return true;
}

std::vector<bool> partition_dev_deps_windows(const std::vector<CoffSymbolSummary>& exe_objects,
                                             const std::vector<DevDepsCandidate>& candidates) {
    const std::size_t n = candidates.size();
    std::vector<bool> in_dll(n, false);
    std::unordered_set<std::string_view> exe_undefs;
    std::unordered_set<std::string_view> exe_defs;

    auto add_to_exe = [&](const CoffSymbolSummary& s) {
        for (const auto& sym : s.undefined) {
            exe_undefs.insert(sym);
        }
        for (const auto& sym : s.defined_code) {
            if (!is_msvc_private_comdat_symbol(sym)) {
                exe_defs.insert(sym);
            }
        }
        for (const auto& sym : s.defined_data) {
            if (!is_msvc_private_comdat_symbol(sym)) {
                exe_defs.insert(sym);
            }
        }
    };
    for (const auto& obj : exe_objects) {
        add_to_exe(obj);
    }
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = candidates[i];
        bool ok = c.eligible && !c.symbols.has_weak_external;
        if (ok && c.kind == DevDepsCandidate::Kind::StdCgu) {
            if (c.symbols.has_crt_section || c.symbols.has_drectve) {
                ok = false;
            }
        }
        if (ok) {
            in_dll[i] = true;
        } else {
            add_to_exe(c.symbols);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (!in_dll[i]) {
                continue;
            }
            const auto& s = candidates[i].symbols;
            bool kick = false;
            // Rule 1: never put a candidate in the DLL if EXE references any of its DATA symbols.
            for (const auto& sym : s.defined_data) {
                if (exe_undefs.contains(sym)) {
                    kick = true;
                    break;
                }
            }
            // Rule 2: never put a candidate in the DLL if EXE references a non-exportable code sym.
            if (!kick) {
                for (const auto& sym : s.defined_code) {
                    if (exe_undefs.contains(sym) && !is_exportable_dev_deps_symbol(sym)) {
                        kick = true;
                        break;
                    }
                }
            }
            // Rule 3: DLL must be self-contained (never reference a symbol defined in EXE).
            if (!kick) {
                for (const auto& sym : s.undefined) {
                    if (exe_defs.contains(sym)) {
                        kick = true;
                        break;
                    }
                }
            }
            // Rule 4: never define the same symbol in BOTH the EXE and the DLL (prevents duplicate
            // definitions, COMDAT/linkonce_odr identity splits, dyn/vtable splits, or user
            // overrides).
            if (!kick) {
                for (const auto& sym : s.defined_code) {
                    if (exe_defs.contains(sym)) {
                        kick = true;
                        break;
                    }
                }
            }
            if (!kick) {
                for (const auto& sym : s.defined_data) {
                    if (exe_defs.contains(sym)) {
                        kick = true;
                        break;
                    }
                }
            }
            if (kick) {
                in_dll[i] = false;
                add_to_exe(s);
                changed = true;
            }
        }
    }

    std::size_t dll_std = 0;
    std::size_t dll_vendor = 0;
    bool has_runtime_candidate = false;
    bool runtime_in_dll = false;
    std::unordered_set<std::string_view> exports;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = candidates[i];
        if (c.kind == DevDepsCandidate::Kind::Runtime) {
            has_runtime_candidate = true;
            runtime_in_dll = in_dll[i];
        }
        if (!in_dll[i]) {
            continue;
        }
        if (c.kind == DevDepsCandidate::Kind::StdCgu) {
            ++dll_std;
        } else if (c.kind == DevDepsCandidate::Kind::VendorArchive) {
            ++dll_vendor;
        }
        for (const auto& sym : c.symbols.defined_code) {
            if (is_exportable_dev_deps_symbol(sym)) {
                exports.insert(sym);
            }
        }
    }
    if ((has_runtime_candidate && !runtime_in_dll) ||
        (dll_vendor == 0 && dll_std < std_bundle_min_objects) || exports.empty() ||
        exports.size() > dev_deps_max_exports) {
        return {};
    }
    return in_dll;
}

Digest dev_deps_key(const Digest& secret, const DevDepsKeyInput& input) {
    Hasher h(secret);
    h.update("crux-dev-deps-3\n");
    auto push_field = [&](std::string_view field) {
        const std::string len = std::to_string(field.size());
        h.update(len).update(":").update(field).update("\n");
    };
    push_field(input.triple);
    push_field(input.arch);
    push_field(input.debug_name);
    push_field(input.linker_identity);
    push_field(input.runtime_fp);
    push_field(input.int128_fp);
    push_field(input.include_runtime ? "rt=1" : "rt=0");

    std::vector<std::string> sys_sorted = input.system_links;
    sort_unique_strings(sys_sorted);
    h.update("sys:").update(std::to_string(sys_sorted.size())).update("\n");
    for (const auto& s : sys_sorted) {
        push_field(s);
    }

    std::vector<StdBundleMember> std_sorted = input.std_members;
    std::sort(std_sorted.begin(), std_sorted.end(),
              [](const StdBundleMember& a, const StdBundleMember& b) {
                  if (a.cgu_key != b.cgu_key) {
                      return a.cgu_key < b.cgu_key;
                  }
                  return a.product_digest < b.product_digest;
              });
    h.update("std:").update(std::to_string(std_sorted.size())).update("\n");
    for (const auto& m : std_sorted) {
        h.update(m.cgu_key.data(), m.cgu_key.size());
        h.update(m.product_digest.data(), m.product_digest.size());
    }

    std::vector<DevDepsVendorMember> vendor_sorted = input.vendor_members;
    std::sort(vendor_sorted.begin(), vendor_sorted.end(),
              [](const DevDepsVendorMember& a, const DevDepsVendorMember& b) {
                  if (a.name != b.name) {
                      return a.name < b.name;
                  }
                  return a.raw_digest < b.raw_digest;
              });
    h.update("vendor:").update(std::to_string(vendor_sorted.size())).update("\n");
    for (const auto& v : vendor_sorted) {
        push_field(v.name);
        push_field(v.raw_digest);
    }
    return h.digest();
}

std::string format_dev_deps_meta(const Digest& secret, const DevDepsMeta& meta) {
    const std::string body = "dll_size " + std::to_string(meta.dll.size) + "\ndll_product " +
                             to_hex(meta.dll.digest) + "\nlib_size " +
                             std::to_string(meta.implib.size) + "\nlib_product " +
                             to_hex(meta.implib.digest) + '\n';
    return std::string(dev_deps_meta_header) + "mac " + to_hex(dev_deps_meta_mac(secret, body)) +
           '\n' + body;
}

std::optional<DevDepsMeta> parse_dev_deps_meta(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > dev_deps_max_meta_bytes || !bytes.starts_with(dev_deps_meta_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(dev_deps_meta_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_bundle_hex64(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    if (!digest_equal(*recorded_mac, dev_deps_meta_mac(secret, bytes))) {
        return std::nullopt;
    }
    auto next_line = [&]() -> std::optional<std::string_view> {
        const auto nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1);
        return line;
    };
    const auto l1 = next_line();
    const auto l2 = next_line();
    const auto l3 = next_line();
    const auto l4 = next_line();
    if (!l1 || !l2 || !l3 || !l4 || !bytes.empty()) {
        return std::nullopt;
    }
    if (!l1->starts_with("dll_size ") || !l2->starts_with("dll_product ") ||
        !l3->starts_with("lib_size ") || !l4->starts_with("lib_product ")) {
        return std::nullopt;
    }
    const auto dll_size = parse_bundle_u64(l1->substr(9), dev_deps_max_bytes);
    const auto dll_prod = parse_bundle_hex64(l2->substr(12));
    const auto lib_size = parse_bundle_u64(l3->substr(9), dev_deps_max_bytes);
    const auto lib_prod = parse_bundle_hex64(l4->substr(12));
    if (!dll_size || *dll_size == 0 || !dll_prod || !lib_size || !lib_prod) {
        return std::nullopt;
    }
    return DevDepsMeta{FileDigest{*dll_prod, *dll_size}, FileDigest{*lib_prod, *lib_size}};
}

namespace {
constexpr std::size_t dev_deps_cache_max_entries = 8;
constexpr std::uint64_t dev_deps_cache_max_total_bytes = std::uint64_t{512} << 20U; // 512 MiB

// Synthesizes a minimal deterministic Win64 COFF object whose `.CRT$XCU` constructor tail-jumps to
// `crux_rt_mark_executable()`. Linked ONLY into `dev-deps-<key32>.dll` (which is exclusively used
// by executable builds, never `--lib shared` DLLs), guaranteeing `crux_rt_is_executable() == 1`
// before `main()` even when the program does not import `std::crash` / `std::os::signal`.
std::string make_windows_mark_executable_ctor_obj() {
    auto push_le16 = [](std::string& s, std::uint16_t v) {
        s.push_back(static_cast<char>(v & 0xFFU));
        s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    };
    auto push_le32 = [](std::string& s, std::uint32_t v) {
        s.push_back(static_cast<char>(v & 0xFFU));
        s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
        s.push_back(static_cast<char>((v >> 16U) & 0xFFU));
        s.push_back(static_cast<char>((v >> 24U) & 0xFFU));
    };

    std::string strtab(4, '\0');
    auto add_str = [&](std::string_view name) -> std::uint32_t {
        const auto off = static_cast<std::uint32_t>(strtab.size());
        strtab.append(name.data(), name.size());
        strtab.push_back('\0');
        return off;
    };
    const std::uint32_t sym0_off = add_str("crux_rt_mark_executable");
    const std::uint32_t sym1_off = add_str("crux_dev_deps_mark_exe_fn");
    const std::uint32_t sym2_off = add_str("crux_dev_deps_mark_exe_ctor");
    const auto str_sz = static_cast<std::uint32_t>(strtab.size());
    strtab[0] = static_cast<char>(str_sz & 0xFFU);
    strtab[1] = static_cast<char>((str_sz >> 8U) & 0xFFU);
    strtab[2] = static_cast<char>((str_sz >> 16U) & 0xFFU);
    strtab[3] = static_cast<char>((str_sz >> 24U) & 0xFFU);

    constexpr std::uint32_t text_off = 20U + 2U * 40U;      // 100
    constexpr std::uint32_t text_reloc_off = text_off + 5U; // 105
    constexpr std::uint32_t crt_off = text_reloc_off + 10U; // 115
    constexpr std::uint32_t crt_reloc_off = crt_off + 8U;   // 123
    constexpr std::uint32_t sym_off = crt_reloc_off + 10U;  // 133

    std::string obj;
    obj.reserve(sym_off + 3U * 18U + strtab.size());
    // COFF header (20 bytes)
    push_le16(obj, 0x8664U); // IMAGE_FILE_MACHINE_AMD64
    push_le16(obj, 2U);      // NumberOfSections
    push_le32(obj, 0U);      // TimeDateStamp
    push_le32(obj, sym_off); // PointerToSymbolTable
    push_le32(obj, 3U);      // NumberOfSymbols
    push_le16(obj, 0U);      // SizeOfOptionalHeader
    push_le16(obj, 0U);      // Characteristics

    // Section 1: .text (40 bytes)
    obj.append(".text\0\0\0", 8);
    push_le32(obj, 0U);             // VirtualSize
    push_le32(obj, 0U);             // VirtualAddress
    push_le32(obj, 5U);             // SizeOfRawData
    push_le32(obj, text_off);       // PointerToRawData
    push_le32(obj, text_reloc_off); // PointerToRelocations
    push_le32(obj, 0U);             // PointerToLinenumbers
    push_le16(obj, 1U);             // NumberOfRelocations
    push_le16(obj, 0U);             // NumberOfLinenumbers
    push_le32(obj, 0x60500020U);    // CNT_CODE | ALIGN_16BYTES | MEM_EXECUTE | MEM_READ

    // Section 2: .CRT$XCU (40 bytes)
    obj.append(".CRT$XCU", 8);
    push_le32(obj, 0U);            // VirtualSize
    push_le32(obj, 0U);            // VirtualAddress
    push_le32(obj, 8U);            // SizeOfRawData
    push_le32(obj, crt_off);       // PointerToRawData
    push_le32(obj, crt_reloc_off); // PointerToRelocations
    push_le32(obj, 0U);            // PointerToLinenumbers
    push_le16(obj, 1U);            // NumberOfRelocations
    push_le16(obj, 0U);            // NumberOfLinenumbers
    push_le32(obj, 0x40400040U);   // CNT_INITIALIZED_DATA | ALIGN_8BYTES | MEM_READ

    // .text payload: jmp rel32 (crux_rt_mark_executable)
    obj.push_back(static_cast<char>(0xE9U));
    push_le32(obj, 0U);
    // .text reloc: VirtualAddress=1, SymbolTableIndex=0, Type=IMAGE_REL_AMD64_REL32 (4)
    push_le32(obj, 1U);
    push_le32(obj, 0U);
    push_le16(obj, 4U);

    // .CRT$XCU payload: 8-byte pointer slot
    push_le32(obj, 0U);
    push_le32(obj, 0U);
    // .CRT$XCU reloc: VirtualAddress=0, SymbolTableIndex=1, Type=IMAGE_REL_AMD64_ADDR64 (1)
    push_le32(obj, 0U);
    push_le32(obj, 1U);
    push_le16(obj, 1U);

    // Symbol 0: extern crux_rt_mark_executable (undefined external)
    push_le32(obj, 0U);
    push_le32(obj, sym0_off);
    push_le32(obj, 0U);
    push_le16(obj, 0U);                   // IMAGE_SYM_UNDEFINED
    push_le16(obj, 0x20U);                // function
    obj.push_back(static_cast<char>(2U)); // IMAGE_SYM_CLASS_EXTERNAL
    obj.push_back('\0');

    // Symbol 1: static crux_dev_deps_mark_exe_fn (.text + 0)
    push_le32(obj, 0U);
    push_le32(obj, sym1_off);
    push_le32(obj, 0U);
    push_le16(obj, 1U);                   // section 1 (.text)
    push_le16(obj, 0x20U);                // function
    obj.push_back(static_cast<char>(3U)); // IMAGE_SYM_CLASS_STATIC
    obj.push_back('\0');

    // Symbol 2: extern crux_dev_deps_mark_exe_ctor (.CRT$XCU + 0)
    push_le32(obj, 0U);
    push_le32(obj, sym2_off);
    push_le32(obj, 0U);
    push_le16(obj, 2U); // section 2 (.CRT$XCU)
    push_le16(obj, 0U);
    obj.push_back(static_cast<char>(2U)); // IMAGE_SYM_CLASS_EXTERNAL
    obj.push_back('\0');

    obj += strtab;
    return obj;
}

std::optional<std::string> extract_dev_deps_group_key(std::string_view fname) {
    if (fname.empty() || fname.front() == '.') {
        return std::nullopt;
    }
    auto is_hex32 = [](std::string_view s) {
        if (s.size() != 32U) {
            return false;
        }
        for (const char c : s) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
        return true;
    };
    if (fname.starts_with("dev-deps-") && (fname.ends_with(".dll") || fname.ends_with(".lib"))) {
        const auto k = fname.substr(9, fname.size() - 13);
        return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
    }
    if (fname.starts_with("libdevdeps-") && fname.ends_with(".so")) {
        const auto k = fname.substr(11, fname.size() - 14);
        return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
    }
    if (fname.starts_with("idx-") && fname.ends_with(".idx")) {
        const auto k = fname.substr(4, fname.size() - 8);
        return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
    }
    if (fname.ends_with(".sha")) {
        const auto k = fname.substr(0, fname.size() - 4);
        return is_hex32(k) ? std::optional<std::string>(k) : std::nullopt;
    }
    return std::nullopt;
}

void trim_dev_deps_cache(const fs::path& deps_dir, std::string_view keep_key32) {
    struct Group {
        std::string key;
        std::vector<fs::path> files;
        std::uint64_t total_bytes = 0;
        fs::file_time_type newest{};
        bool has_time = false;
    };
    std::unordered_map<std::string, Group> by_key;
    std::uint64_t grand_total = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(deps_dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code st_ec;
        if (!entry.is_regular_file(st_ec) || st_ec) {
            continue;
        }
        const std::string fname = entry.path().filename().string();
        const auto key = extract_dev_deps_group_key(fname);
        if (!key) {
            continue;
        }
        const auto sz = entry.file_size(st_ec);
        const std::uint64_t fsize = st_ec ? 0 : static_cast<std::uint64_t>(sz);
        st_ec.clear();
        const auto mt = entry.last_write_time(st_ec);
        auto& g = by_key[*key];
        g.key = *key;
        g.files.push_back(entry.path());
        g.total_bytes += fsize;
        grand_total += fsize;
        if (!st_ec && (!g.has_time || mt > g.newest)) {
            g.newest = mt;
            g.has_time = true;
        }
    }
    if (by_key.size() <= dev_deps_cache_max_entries &&
        grand_total <= dev_deps_cache_max_total_bytes) {
        return;
    }
    std::vector<Group> victims;
    victims.reserve(by_key.size());
    for (auto& [k, g] : by_key) {
        if (k != keep_key32) {
            victims.push_back(std::move(g));
        }
    }
    std::sort(victims.begin(), victims.end(), [](const Group& a, const Group& b) {
        if (a.has_time != b.has_time) {
            return !a.has_time;
        }
        if (a.newest != b.newest) {
            return a.newest < b.newest;
        }
        return a.key < b.key;
    });
    std::size_t remaining_groups = by_key.size();
    for (const auto& v : victims) {
        if (remaining_groups <= dev_deps_cache_max_entries &&
            grand_total <= dev_deps_cache_max_total_bytes) {
            break;
        }
        bool any_removed = false;
        for (const auto& f : v.files) {
            std::error_code rm_ec;
            if (fs::remove(f, rm_ec) && !rm_ec) {
                any_removed = true;
            }
        }
        if (any_removed) {
            grand_total = grand_total > v.total_bytes ? grand_total - v.total_bytes : 0;
            if (remaining_groups > 0) {
                --remaining_groups;
            }
        }
    }
}
} // namespace

std::optional<DevDepsResult>
prepare_dev_deps(const Digest& secret, const DevDepsKeyInput& input,
                 const std::vector<std::string>& export_symbols, const fs::path& runtime_obj,
                 const fs::path& int128_archive, const std::vector<std::string>& system_link_args,
                 const fs::path& cache_root, const fs::path& staging_dir, StatIndex* stat_index,
                 bool windows_os, std::size_t link_threads, bool* spawned_linker) {
    if (spawned_linker) {
        *spawned_linker = false;
    }
    if (cache_root.empty() || !shared_link_available()) {
        return std::nullopt;
    }
    if (input.vendor_members.empty() && input.std_members.size() < std_bundle_min_objects) {
        return std::nullopt;
    }
    if (windows_os && (export_symbols.empty() || export_symbols.size() > dev_deps_max_exports)) {
        return std::nullopt;
    }

    try {
        require_no_links(cache_root, fs::path("dev-deps"), "dev-deps cache directory");
        const fs::path deps_dir = cache_root / "dev-deps";
        std::error_code ec;
        const auto dir_st = fs::symlink_status(deps_dir, ec);
        if (!ec && fs::exists(dir_st) && !fs::is_directory(dir_st)) {
            return std::nullopt;
        }
        if (ec || !fs::exists(dir_st)) {
            ec.clear();
            fs::create_directories(deps_dir, ec);
            if (ec) {
                return std::nullopt;
            }
        }
        require_no_links(cache_root, fs::path("dev-deps"), "dev-deps cache directory");

        const std::string key32 = to_hex(dev_deps_key(secret, input)).substr(0, 32);
        const std::string dll_name =
            windows_os ? ("dev-deps-" + key32 + ".dll") : ("libdevdeps-" + key32 + ".so");
        const std::string lib_name = windows_os ? ("dev-deps-" + key32 + ".lib") : std::string();
        const std::string meta_name = key32 + ".sha";

        require_no_links(deps_dir, fs::path(dll_name), "dev-deps shared library");
        if (windows_os) {
            require_no_links(deps_dir, fs::path(lib_name), "dev-deps import library");
        }
        require_no_links(deps_dir, fs::path(meta_name), "dev-deps metadata file");

        const fs::path dll_path = deps_dir / dll_name;
        const fs::path lib_path = windows_os ? (deps_dir / lib_name) : dll_path;
        const fs::path meta_path = deps_dir / meta_name;

        auto verify_file = [&](const fs::path& path, const FileDigest& expected) -> bool {
            if (!query_file_stat(path)) {
                return false;
            }
            const auto actual = stat_index ? stat_index->product_digest_of(path, dev_deps_max_bytes)
                                           : file_product_digest(secret, path, dev_deps_max_bytes);
            return actual && actual->size == expected.size &&
                   digest_equal(actual->digest, expected.digest);
        };
        auto verify_pair = [&](const DevDepsMeta& expected) -> bool {
            if (!verify_file(dll_path, expected.dll)) {
                return false;
            }
            if (windows_os) {
                if (expected.implib.size == 0 || !verify_file(lib_path, expected.implib)) {
                    return false;
                }
            }
            return true;
        };

        if (query_file_stat(meta_path)) {
            const auto meta_read = read_bounded(meta_path, dev_deps_max_meta_bytes);
            if (meta_read.status == BoundedRead::Ok) {
                if (const auto expected = parse_dev_deps_meta(secret, meta_read.text);
                    expected && verify_pair(*expected)) {
                    std::error_code touch_ec;
                    fs::last_write_time(meta_path, fs::file_time_type::clock::now(), touch_ec);
                    return DevDepsResult{dll_path, lib_path, expected->dll, true,
                                         input.include_runtime};
                }
            }
        }

        // Cache miss: link into uniquely named temp files in `deps_dir` (putting `suffix` BEFORE
        // `.lib` so lld-link's sibling `.exp` file is uniquely named per process/invocation).
        const std::string suffix = bundle_unique_suffix();
        const fs::path staged_dll =
            deps_dir / ("." + key32 + "-" + suffix + (windows_os ? ".dll" : ".so"));
        const fs::path staged_lib =
            windows_os ? (deps_dir / ("." + key32 + "-" + suffix + ".lib")) : fs::path();
        const fs::path staged_exp =
            windows_os ? (deps_dir / ("." + key32 + "-" + suffix + ".exp")) : fs::path();

        auto cleanup_staged = [&]() {
            std::error_code rm_ec;
            fs::remove(staged_dll, rm_ec);
            if (!staged_lib.empty()) {
                fs::remove(staged_lib, rm_ec);
            }
            if (!staged_exp.empty()) {
                fs::remove(staged_exp, rm_ec);
            }
        };

        std::vector<std::string> dll_inputs;
        dll_inputs.reserve(input.std_members.size() + input.vendor_members.size() + 8);
        for (const auto& m : input.std_members) {
            dll_inputs.push_back(m.path.string());
        }
        if (input.include_runtime && !runtime_obj.empty()) {
            dll_inputs.push_back(runtime_obj.string());
        }
        fs::path ctor_obj_path;
        if (windows_os && input.include_runtime && input.arch == "x86_64") {
            ctor_obj_path = staging_dir / ("dev-deps-mark-exe-" + suffix + ".obj");
            write_file(ctor_obj_path, make_windows_mark_executable_ctor_obj());
            dll_inputs.push_back(ctor_obj_path.string());
        }
        if (!input.vendor_members.empty()) {
            if (!windows_os) {
                dll_inputs.emplace_back("--whole-archive");
            }
            for (const auto& v : input.vendor_members) {
                dll_inputs.push_back(v.path.string());
            }
            if (!windows_os) {
                dll_inputs.emplace_back("--no-whole-archive");
            }
        }
        if (!int128_archive.empty()) {
            dll_inputs.push_back(int128_archive.string());
        }

        std::vector<std::string> dll_extra;
        if (windows_os) {
            const fs::path def_path = staging_dir / ("dev-deps-" + suffix + ".def");
            std::string def_text = "LIBRARY \"" + dll_name + "\"\nEXPORTS\n";
            for (const auto& sym : export_symbols) {
                def_text += "  \"";
                def_text += sym;
                def_text += "\"\n";
            }
            write_file(def_path, def_text);
            dll_extra.push_back("/DEF:" + def_path.string());
            dll_extra.push_back("/IMPLIB:" + staged_lib.string());
            if (!ctor_obj_path.empty()) {
                dll_extra.emplace_back("/INCLUDE:crux_dev_deps_mark_exe_ctor");
            }
        } else {
            dll_extra.push_back("-soname=" + dll_name);
            dll_extra.emplace_back("--no-undefined");
        }
        const auto tuned = release_link_arguments(0);
        dll_extra.insert(dll_extra.end(), tuned.begin(), tuned.end());
        const auto thread_args =
            linker_thread_arguments(windows_os ? "windows" : "linux", link_threads);
        dll_extra.insert(dll_extra.end(), thread_args.begin(), thread_args.end());
        if (windows_os) {
            const auto crt_args = windows_dev_deps_dynamic_crt_args();
            dll_extra.insert(dll_extra.end(), crt_args.begin(), crt_args.end());
        }
        dll_extra.insert(dll_extra.end(), system_link_args.begin(), system_link_args.end());
        if (windows_os && !input.vendor_members.empty()) {
            // Exporting all code symbols of a vendored C archive (e.g. aws-lc socket BIOs) can
            // pull archive members that import standard Windows SDK libraries beyond what the
            // user's current call graph reached; import libs add zero overhead when unreferenced.
            for (const char* sdk_lib :
                 {"ws2_32.lib", "advapi32.lib", "bcrypt.lib", "crypt32.lib"}) {
                if (std::none_of(dll_extra.begin(), dll_extra.end(), [&](const std::string& a) {
                        return ascii_icontains(a, sdk_lib);
                    })) {
                    dll_extra.emplace_back(sdk_lib);
                }
            }
        }

        const auto cmd = shared_link_command(
            dll_inputs, staged_dll, staging_dir / ("dev-deps-" + suffix + ".rsp"), dll_extra);
        if (spawned_linker) {
            *spawned_linker = true;
        }
        const auto link_res =
            capture_process(cmd, 1U << 20U, false, 0, nullptr, nullptr, nullptr, nullptr, true);
        if (link_res.exit_code != 0) {
            cleanup_staged();
            return std::nullopt;
        }
        const auto dll_digest = file_product_digest(secret, staged_dll, dev_deps_max_bytes);
        if (!dll_digest || dll_digest->size == 0) {
            cleanup_staged();
            return std::nullopt;
        }
        FileDigest lib_digest{};
        if (windows_os) {
            const auto ld = file_product_digest(secret, staged_lib, dev_deps_max_bytes);
            if (!ld || ld->size == 0) {
                cleanup_staged();
                return std::nullopt;
            }
            lib_digest = *ld;
            std::error_code rm_ec;
            fs::remove(staged_exp, rm_ec);
        }
        const DevDepsMeta meta{*dll_digest, lib_digest};
        if (!publish_bundle_best_effort(staged_dll, dll_path)) {
            if (!verify_file(dll_path, meta.dll)) {
                cleanup_staged();
                return std::nullopt;
            }
        }
        if (windows_os) {
            if (!publish_bundle_best_effort(staged_lib, lib_path)) {
                if (!verify_file(lib_path, meta.implib)) {
                    cleanup_staged();
                    return std::nullopt;
                }
            }
        }
        const fs::path staged_meta = deps_dir / ("." + key32 + ".sha.tmp-" + suffix);
        try {
            write_file(staged_meta, format_dev_deps_meta(secret, meta));
            (void)publish_bundle_best_effort(staged_meta, meta_path);
        } catch (const std::exception&) {
            fs::remove(staged_meta, ec);
        }
        trim_dev_deps_cache(deps_dir, key32);
        return DevDepsResult{dll_path, lib_path, meta.dll, false, input.include_runtime};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<std::string> windows_dev_deps_dynamic_crt_args() {
    return {
        "/NODEFAULTLIB:libcmt",
        "/NODEFAULTLIB:libcmtd",
        "/NODEFAULTLIB:libvcruntime",
        "/NODEFAULTLIB:libvcruntimed",
        "/NODEFAULTLIB:libucrt",
        "/NODEFAULTLIB:libucrtd",
        "msvcrt.lib",
        "vcruntime.lib",
        "ucrt.lib",
    };
}

namespace {
constexpr std::string_view dev_deps_idx_header = "crux-dev-deps-idx-2\n";
constexpr std::size_t dev_deps_data_bloom_bytes = 16384;  // 131,072 bits
constexpr std::size_t dev_deps_undef_bloom_bytes = 16384; // 131,072 bits (Rules 3 & 4)
constexpr std::size_t dev_deps_idx_payload_bytes =
    32U + dev_deps_data_bloom_bytes + dev_deps_undef_bloom_bytes;
constexpr std::size_t dev_deps_idx_total_bytes =
    dev_deps_idx_header.size() + hash_size + dev_deps_idx_payload_bytes;

Digest dev_deps_idx_mac(const Digest& secret, std::string_view payload) {
    Hasher h(secret);
    h.update("crux-dev-deps-idx-mac-2\n");
    h.update(payload);
    return h.digest();
}

void bloom_add(std::uint8_t* bits, std::size_t num_bytes, std::string_view sym) {
    const Digest d = hash_bytes(sym);
    const std::uint32_t mask = static_cast<std::uint32_t>(num_bytes * 8U - 1U);
    for (std::size_t k = 0; k < 5U; ++k) {
        const std::uint32_t w = read_le32(d.data() + k * 4U) & mask;
        bits[w >> 3U] |= static_cast<std::uint8_t>(1U << (w & 7U));
    }
}

bool bloom_might_contain(const std::uint8_t* bits, std::size_t num_bytes, std::string_view sym) {
    const Digest d = hash_bytes(sym);
    const std::uint32_t mask = static_cast<std::uint32_t>(num_bytes * 8U - 1U);
    for (std::size_t k = 0; k < 5U; ++k) {
        const std::uint32_t w = read_le32(d.data() + k * 4U) & mask;
        if ((bits[w >> 3U] & static_cast<std::uint8_t>(1U << (w & 7U))) == 0U) {
            return false;
        }
    }
    return true;
}
} // namespace

std::optional<DevDepsResult>
try_dev_deps_fast_hit_windows(const Digest& secret, const DevDepsKeyInput& all_candidates_key,
                              const std::vector<CoffSymbolSummary>& exe_objects,
                              const fs::path& cache_root, StatIndex* stat_index) {
    if (cache_root.empty() || !shared_link_available()) {
        return std::nullopt;
    }
    if (all_candidates_key.vendor_members.empty() &&
        all_candidates_key.std_members.size() < std_bundle_min_objects) {
        return std::nullopt;
    }
    try {
        require_no_links(cache_root, fs::path("dev-deps"), "dev-deps cache directory");
        const fs::path deps_dir = cache_root / "dev-deps";
        const std::string key32 = to_hex(dev_deps_key(secret, all_candidates_key)).substr(0, 32);
        const std::string idx_name = "idx-" + key32 + ".idx";
        require_no_links(deps_dir, fs::path(idx_name), "dev-deps fast index");
        const fs::path idx_path = deps_dir / idx_name;
        if (!query_file_stat(idx_path)) {
            return std::nullopt;
        }
        const auto read = read_bounded(idx_path, dev_deps_idx_total_bytes + 1U);
        if (read.status != BoundedRead::Ok || read.text.size() != dev_deps_idx_total_bytes) {
            return std::nullopt;
        }
        const std::string_view sv(read.text);
        if (!sv.starts_with(dev_deps_idx_header)) {
            return std::nullopt;
        }
        Digest recorded_mac{};
        std::memcpy(recorded_mac.data(), sv.data() + dev_deps_idx_header.size(), hash_size);
        const std::string_view payload = sv.substr(dev_deps_idx_header.size() + hash_size);
        if (!digest_equal(recorded_mac, dev_deps_idx_mac(secret, payload))) {
            return std::nullopt;
        }
        if (payload.substr(0, 32) != key32) {
            return std::nullopt;
        }
        const auto* data_bloom = reinterpret_cast<const std::uint8_t*>(payload.data() + 32U);
        const auto* undef_bloom =
            reinterpret_cast<const std::uint8_t*>(payload.data() + 32U + dev_deps_data_bloom_bytes);
        // Zero-false-negative soundness check: if ANY EXE undef might collide with DLL data or
        // non-exportable code, or ANY EXE def might collide with DLL undef, fall back to full scan.
        for (const auto& obj : exe_objects) {
            for (const auto& sym : obj.undefined) {
                if (bloom_might_contain(data_bloom, dev_deps_data_bloom_bytes, sym)) {
                    return std::nullopt;
                }
            }
            for (const auto& sym : obj.defined_code) {
                if (!is_msvc_private_comdat_symbol(sym) &&
                    bloom_might_contain(undef_bloom, dev_deps_undef_bloom_bytes, sym)) {
                    return std::nullopt;
                }
            }
            for (const auto& sym : obj.defined_data) {
                if (!is_msvc_private_comdat_symbol(sym) &&
                    bloom_might_contain(undef_bloom, dev_deps_undef_bloom_bytes, sym)) {
                    return std::nullopt;
                }
            }
        }

        const std::string dll_name = "dev-deps-" + key32 + ".dll";
        const std::string lib_name = "dev-deps-" + key32 + ".lib";
        const std::string meta_name = key32 + ".sha";
        require_no_links(deps_dir, fs::path(dll_name), "dev-deps shared library");
        require_no_links(deps_dir, fs::path(lib_name), "dev-deps import library");
        require_no_links(deps_dir, fs::path(meta_name), "dev-deps metadata file");
        const fs::path dll_path = deps_dir / dll_name;
        const fs::path lib_path = deps_dir / lib_name;
        const fs::path meta_path = deps_dir / meta_name;
        if (!query_file_stat(meta_path) || !query_file_stat(dll_path) ||
            !query_file_stat(lib_path)) {
            return std::nullopt;
        }
        const auto meta_read = read_bounded(meta_path, dev_deps_max_meta_bytes);
        if (meta_read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        const auto expected = parse_dev_deps_meta(secret, meta_read.text);
        if (!expected || expected->implib.size == 0) {
            return std::nullopt;
        }
        auto verify_file = [&](const fs::path& path, const FileDigest& exp) {
            const auto actual = stat_index ? stat_index->product_digest_of(path, dev_deps_max_bytes)
                                           : file_product_digest(secret, path, dev_deps_max_bytes);
            return actual && actual->size == exp.size && digest_equal(actual->digest, exp.digest);
        };
        if (!verify_file(dll_path, expected->dll) || !verify_file(lib_path, expected->implib)) {
            return std::nullopt;
        }
        std::error_code touch_ec;
        fs::last_write_time(meta_path, fs::file_time_type::clock::now(), touch_ec);
        return DevDepsResult{dll_path, lib_path, expected->dll, true, true};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void write_dev_deps_fast_index_windows(const Digest& secret,
                                       const DevDepsKeyInput& all_candidates_key,
                                       const std::vector<DevDepsCandidate>& candidates,
                                       const fs::path& cache_root) {
    if (cache_root.empty()) {
        return;
    }
    try {
        require_no_links(cache_root, fs::path("dev-deps"), "dev-deps cache directory");
        const fs::path deps_dir = cache_root / "dev-deps";
        const std::string key32 = to_hex(dev_deps_key(secret, all_candidates_key)).substr(0, 32);
        const std::string idx_name = "idx-" + key32 + ".idx";
        require_no_links(deps_dir, fs::path(idx_name), "dev-deps fast index");

        std::string payload(dev_deps_idx_payload_bytes, '\0');
        std::memcpy(payload.data(), key32.data(), 32U);
        auto* data_bloom = reinterpret_cast<std::uint8_t*>(payload.data() + 32U);
        auto* undef_bloom =
            reinterpret_cast<std::uint8_t*>(payload.data() + 32U + dev_deps_data_bloom_bytes);
        for (const auto& c : candidates) {
            for (const auto& sym : c.symbols.defined_data) {
                bloom_add(data_bloom, dev_deps_data_bloom_bytes, sym);
                // Rule 4: EXE defining any non-CRT symbol also defined in DLL must miss fast path.
                if (!is_msvc_private_comdat_symbol(sym)) {
                    bloom_add(undef_bloom, dev_deps_undef_bloom_bytes, sym);
                }
            }
            for (const auto& sym : c.symbols.defined_code) {
                if (!is_exportable_dev_deps_symbol(sym)) {
                    bloom_add(data_bloom, dev_deps_data_bloom_bytes, sym);
                }
                // Rule 4: EXE defining any non-CRT code symbol also defined in DLL must miss fast
                // path.
                if (!is_msvc_private_comdat_symbol(sym)) {
                    bloom_add(undef_bloom, dev_deps_undef_bloom_bytes, sym);
                }
            }
            for (const auto& sym : c.symbols.undefined) {
                if (!is_msvc_private_comdat_symbol(sym)) {
                    bloom_add(undef_bloom, dev_deps_undef_bloom_bytes, sym);
                }
            }
        }
        const Digest mac = dev_deps_idx_mac(secret, payload);
        std::string bytes;
        bytes.reserve(dev_deps_idx_total_bytes);
        bytes.append(dev_deps_idx_header);
        bytes.append(reinterpret_cast<const char*>(mac.data()), hash_size);
        bytes.append(payload);

        const fs::path staged = deps_dir / ("." + idx_name + ".tmp-" + bundle_unique_suffix());
        write_file(staged, bytes);
        (void)publish_bundle_best_effort(staged, deps_dir / idx_name);
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort fast-path index
        // Best-effort fast-path index: failure only means next build runs exact COFF scan.
    }
}
} // namespace crux
