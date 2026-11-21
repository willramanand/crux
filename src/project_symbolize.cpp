// H1.6 slice 6a (D85, D86): out-of-process symbolization of a Crux panic trace. The program
// prints `crux-trace build-id=<hex>` + `crux-frame <n> 0x<image-relative return address>` after
// the panic line (runtime/panic.c); this rewrites each frame line through llvm-symbolizer
// (argv spawn, never a shell) into `  #<n> <function> at <file:line:col>`. Bounds here are the
// D85 caps on input; the hardened set (timeout, build-id check, fuzzed parser) is slice 6b.
#include "config.hpp"
#include "crux.hpp"
#include "project.hpp"

#include <charconv>
#include <string_view>

namespace crux::project {
namespace {
constexpr size_t max_frames = 256, max_line = 4096, max_symbolizer_output = size_t{1} << 20;
struct Frame {
    size_t line; // index into the log's lines
    unsigned long long address;
};
std::vector<std::string> split_lines(const std::string& log) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < log.size()) {
        auto end = log.find('\n', start);
        if (end == std::string::npos) {
            end = log.size();
        }
        lines.push_back(log.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}
std::string_view trimmed(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    return line;
}
// `crux-frame <n> 0x<hex>`; anything else (or over max_line) is not a frame.
std::optional<unsigned long long> frame_address(std::string_view line) {
    constexpr std::string_view prefix = "crux-frame ";
    line = trimmed(line);
    if (line.size() > max_line || !line.starts_with(prefix)) {
        return std::nullopt;
    }
    line.remove_prefix(prefix.size());
    const auto space = line.find(' ');
    if (space == std::string_view::npos || space == 0) {
        return std::nullopt;
    }
    for (char c : line.substr(0, space)) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    auto hex = line.substr(space + 1);
    if (!hex.starts_with("0x") || hex.size() < 3 || hex.size() > 18) {
        return std::nullopt;
    }
    hex.remove_prefix(2);
    unsigned long long value = 0;
    const auto [end, error] = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
    if (error != std::errc() || end != hex.data() + hex.size() || value == 0) {
        return std::nullopt;
    }
    return value;
}
// DWARF carries the linkage name `crux_fn_p_<hash>.<module>$<fn>` (PDB the short one): show
// `<module>::<fn>`.
std::string display_name(std::string_view name) {
    constexpr std::string_view prefix = "crux_fn_p_";
    const auto dot = name.find('.');
    if (!name.starts_with(prefix) || dot == std::string_view::npos) {
        return std::string(name);
    }
    std::string shown;
    for (char c : name.substr(dot + 1)) {
        shown += c == '$' ? std::string("::") : std::string(1, c);
    }
    return shown;
}
} // namespace

std::string symbolize_log(const fs::path& executable, const std::string& log,
                          std::string& warning) {
    auto lines = split_lines(log);
    std::vector<Frame> frames;
    for (size_t i = 0; i < lines.size() && frames.size() < max_frames; ++i) {
        if (auto address = frame_address(lines[i])) {
            frames.push_back({i, *address});
        }
    }
    if (frames.empty()) {
        return log;
    }
    const std::string symbolizer = CRUX_LLVM_SYMBOLIZER_PATH;
    if (symbolizer.empty() || symbolizer.ends_with("-NOTFOUND") ||
        !fs::is_regular_file(symbolizer)) {
        warning = "no llvm-symbolizer configured; frames left raw";
        return log;
    }
    std::vector<std::string> command{symbolizer, "--obj=" + executable.string()};
#ifdef _WIN32
    command.push_back("--relative-address"); // PE frames are RVAs; ELF ones are file vaddrs
#endif
    char buffer[24];
    for (const auto& frame : frames) {
        // A return address points past the call: look up the call instruction itself.
        const auto [end, error] =
            std::to_chars(buffer, buffer + sizeof(buffer), frame.address - 1, 16);
        (void)error;
        command.push_back("0x" + std::string(buffer, end));
    }
    const auto result = capture_process(command, max_symbolizer_output);
    if (result.exit_code != 0) {
        warning = "llvm-symbolizer failed; frames left raw";
        return log;
    }
    // LLVM output style: per address, (function, file:line:col) pairs (inlined frames first),
    // then a blank line.
    auto output = split_lines(result.out);
    std::vector<std::vector<std::pair<std::string, std::string>>> blocks(1);
    for (size_t i = 0; i < output.size(); ++i) {
        const auto line = trimmed(output[i]);
        if (line.empty()) {
            if (!blocks.back().empty()) {
                blocks.emplace_back();
            }
            continue;
        }
        const auto location = i + 1 < output.size() ? trimmed(output[i + 1]) : "";
        blocks.back().emplace_back(std::string(line), std::string(location));
        ++i;
    }
    for (size_t f = 0; f < frames.size() && f < blocks.size(); ++f) {
        std::string text;
        for (const auto& [function, location] : blocks[f]) {
            if (function == "??" && location.starts_with("??")) {
                continue;
            }
            text += (text.empty() ? "" : "\n") + std::string("  #") + std::to_string(f) + ' ' +
                    display_name(function) + " at " + location;
        }
        if (!text.empty()) {
            lines[frames[f].line] = text;
        }
    }
    std::string rewritten;
    for (const auto& line : lines) {
        rewritten += trimmed(line);
        rewritten += '\n';
    }
    if (!log.empty() && log.back() != '\n') {
        rewritten.pop_back();
    }
    return rewritten;
}
} // namespace crux::project
