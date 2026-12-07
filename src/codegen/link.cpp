#include "codegen/link.hpp"

#include "config.hpp"
#include "crux.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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
    if (opt_level != 1) {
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

std::vector<std::string> linker_thread_arguments(std::string_view os, std::size_t threads) {
    if (threads == 0) {
        return {};
    }
    const std::string linker_name = fs::path(CRUX_LINKER_PATH).filename().string();
    if (linker_name.find("lld") == std::string::npos) {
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
#ifndef _WIN32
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
} // namespace crux
