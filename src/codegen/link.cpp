#include "codegen/link.hpp"

#include "config.hpp"
#include "crux.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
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
    const char* const* captured = set == "address"          ? address
                                  : set == "fuzzer"         ? fuzzer
                                  : set == "address,fuzzer" ? both
                                                            : nullptr;
    std::vector<std::string> arguments;
    for (const auto* const* at = captured; at && *at; ++at) {
        arguments.emplace_back(*at);
    }
    return arguments;
}

fs::path asan_runtime_dll() {
    return fs::path(CRUX_ASAN_DLL);
}

std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const fs::path& output, const fs::path& response_file,
                                      const std::vector<std::string>& extra) {
    static const char* const captured[] = {CRUX_LINK_ARGUMENTS nullptr};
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
} // namespace crux
