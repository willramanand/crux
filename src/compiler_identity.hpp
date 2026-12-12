#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace crux {
inline constexpr size_t compiler_id_size = 64;

inline constexpr bool valid_compiler_id(std::string_view id) {
    return id.size() == compiler_id_size &&
           id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// Compatibility marker only. Never use the section to authenticate an executable.
bool compiler_has_identity(const std::filesystem::path& path, std::string_view expected);
} // namespace crux
