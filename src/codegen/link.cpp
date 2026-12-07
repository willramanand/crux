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
    std::memcpy(header + 40, "100644", 6);
    const std::string sz = std::to_string(size);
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
        if (sec_name.starts_with("/")) {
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
        const auto read = read_bounded(m.path, static_cast<std::size_t>(remaining));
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
        const fs::path bundle_path = bundles_dir / bundle_name;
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
} // namespace crux
