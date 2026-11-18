#include "crux.hpp"

#include <cctype>

namespace crux {
namespace fs = std::filesystem;
// Clang's Make dependency output preserves native Windows separators and escapes spaces.
// If a cache record cannot be validated, rebuild rather than guessing dependencies.
std::optional<std::string> runtime_record(const fs::path& dependencies, const fs::path& object,
                                          const std::string& context) {
    if (!fs::is_regular_file(dependencies) || !fs::is_regular_file(object)) {
        return {};
    }
    try {
        auto text = read_file(dependencies);
        auto separator = text.find(": ");
        if (separator == std::string::npos) {
            return {};
        }
        std::vector<std::string> paths;
        std::string path;
        for (size_t i = separator + 2; i < text.size(); ++i) {
            char c = text[i];
            if (c == '\\' && i + 1 < text.size()) {
                char next = text[i + 1];
                if (next == '\n' || (next == '\r' && i + 2 < text.size() && text[i + 2] == '\n')) {
                    i += next == '\r' ? 2 : 1;
                    continue;
                }
                if (next == ' ' || next == '\t' || next == '#' ||
                    (next == '\\' && fs::path::preferred_separator == '/')) {
                    path += next;
                    ++i;
                    continue;
                }
            }
            if (c == '$' && i + 1 < text.size() && text[i + 1] == '$') {
                ++i;
            }
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!path.empty()) {
                    paths.push_back(std::move(path));
                    path.clear();
                }
            } else {
                path += c;
            }
        }
        if (!path.empty()) {
            paths.push_back(std::move(path));
        }
        // No count bound: the depfile is Clang's output for the runtime build in our own cache,
        // and every listed path is read and fingerprinted anyway (work linear in its size).
        if (paths.empty()) {
            return {};
        }
        std::string record = context + '\n' + file_fingerprint(object) + '\n';
        for (const auto& dependency : paths) {
            if (!fs::is_regular_file(dependency)) {
                return {};
            }
            record += std::to_string(dependency.size()) + ':' + dependency + ':' +
                      fingerprint(read_file(dependency)) + '\n';
        }
        return record;
    } catch (const std::exception&) {
        return {};
    }
}
} // namespace crux
