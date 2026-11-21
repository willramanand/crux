// Native link line (fast-builds P1b 8c): moved from main.cpp so cruxc and llvm-smoke share it.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
// The configured native link (config.hpp, scripts/link_command.cmake): the captured driver
// arguments with the placeholder input replaced by `objects` and the placeholder output (alone
// or as a flag's suffix, e.g. `-out:`) by `output`.
//
// A line longer than `link_response_threshold()` characters once joined (fast-builds P1c 12a:
// Windows refuses command lines over 32767, reached by ~300 objects under a deep cache path)
// is written to `response_file` instead, one quoted argument per line, and the command becomes
// linker + `@response_file`. The caller owns `response_file`'s directory: cruxc passes its
// private, link-checked staging directory, written under the output lock.
// `extra` is appended after the captured arguments (H1.1: the debug link options).
std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const std::filesystem::path& output,
                                      const std::filesystem::path& response_file,
                                      const std::vector<std::string>& extra = {});
// H1.5 (D82): the link arguments `--sanitize=<set>` appends (`address`, `fuzzer`,
// `address,fuzzer`; empty: that set's runtime was not captured on this host).
std::vector<std::string> sanitizer_link_arguments(std::string_view set);
// H1.5 (D510): the configured ASan runtime DLL (absolute; empty off Windows / without ASan).
std::filesystem::path asan_runtime_dll();
// 30000 (headroom under Windows' 32767); test-only CRUX_INTERNAL_LINK_RSP_THRESHOLD=N
// overrides it (0 = always use a response file).
std::size_t link_response_threshold();
// One argument as the host linker's response-file tokenizer reads it back: lld-link (Windows
// rules: backslashes literal unless they precede a quote) or ld.lld (GNU rules: backslash
// escapes the next character).
std::string response_file_argument(std::string_view argument);
} // namespace crux
