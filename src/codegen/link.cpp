#include "codegen/link.hpp"

#include "config.hpp"

#include <string_view>

namespace crux {
namespace fs = std::filesystem;

// The configured native link (config.hpp, scripts/link_command.cmake): the captured driver
// arguments with the placeholder input replaced by `objects` and the placeholder output (alone
// or as a flag's suffix, e.g. `-out:`) by `output`.
std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const fs::path& output) {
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
    return arguments;
}
} // namespace crux
