// Native link line (fast-builds P1b 8c): moved from main.cpp so cruxc and llvm-smoke share it.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace crux {
// The configured native link (config.hpp, scripts/link_command.cmake): the captured driver
// arguments with the placeholder input replaced by `objects` and the placeholder output (alone
// or as a flag's suffix, e.g. `-out:`) by `output`.
std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const std::filesystem::path& output);
} // namespace crux
