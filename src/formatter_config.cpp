#include "formatter.hpp"
#include "toml_include.hpp"

namespace crux {
namespace fs = std::filesystem;
FormatConfiguration format_configuration(const fs::path& logical_file,
                                         const fs::path& explicit_config) {
    FormatConfiguration result;
    if (!explicit_config.empty()) {
        result.path = fs::absolute(explicit_config).lexically_normal();
        if (!fs::is_regular_file(result.path)) {
            throw FormatError("FMT0001",
                              "missing formatter configuration: " + result.path.string());
        }
    } else {
        auto directory = fs::absolute(logical_file).lexically_normal().parent_path();
        for (;;) {
            auto candidate = directory / "crux-fmt.toml";
            if (fs::exists(candidate)) {
                if (!fs::is_regular_file(candidate)) {
                    throw FormatError("FMT0001", "formatter configuration is not a file: " +
                                                     candidate.string());
                }
                result.path = candidate;
                break;
            }
            const auto parent = directory.parent_path();
            if (parent == directory) {
                break;
            }
            directory = parent;
        }
    }
    if (result.path.empty()) {
        return result;
    }
    // Bounded by the bytes read, not the stat size (a /proc-style file reports 0).
    const auto input = read_bounded(result.path, 65536);
    if (input.status == BoundedRead::TooLarge) {
        throw FormatError("FMT0001",
                          "formatter configuration exceeds 64 KiB: " + result.path.string());
    }
    if (input.status != BoundedRead::Ok) {
        throw FormatError("FMT0001",
                          "cannot read formatter configuration: " + result.path.string());
    }
    toml::table table;
    try {
        table = toml::parse(input.text, result.path.string());
    } catch (const toml::parse_error& error) {
        throw FormatError("FMT0001", "invalid formatter TOML: " + std::string(error.description()));
    }
    for (const auto& [key, value] : table) {
        const std::string name{key.str()};
        auto invalid = [&]() {
            throw FormatError("FMT0001", "invalid formatter setting '" + name + "' in " +
                                             result.path.string());
        };
        if (name == "indent_width" || name == "line_width") {
            const auto number = value.value<int64_t>();
            const int64_t minimum = name == "indent_width" ? 1 : 40;
            const int64_t maximum = name == "indent_width" ? 16 : 240;
            if (!value.is_integer() || !number || *number < minimum || *number > maximum) {
                invalid();
            }
            (name == "indent_width" ? result.options.indent_width : result.options.line_width) =
                static_cast<size_t>(*number);
        } else if (name == "use_tabs") {
            const auto boolean = value.value<bool>();
            if (!value.is_boolean() || !boolean) {
                invalid();
            }
            result.options.use_tabs = *boolean;
        } else if (name == "brace_style") {
            const auto text = value.value<std::string>();
            if (!text || (*text != "attached" && *text != "next_line")) {
                invalid();
            }
            result.options.braces =
                *text == "attached" ? FormatOptions::Attached : FormatOptions::NextLine;
        } else if (name == "wrap") {
            const auto text = value.value<std::string>();
            if (!text || (*text != "width" && *text != "preserve" && *text != "always")) {
                invalid();
            }
            result.options.wrapping = *text == "width"      ? FormatOptions::Width
                                      : *text == "preserve" ? FormatOptions::Preserve
                                                            : FormatOptions::Always;
        } else if (name == "trailing_commas") {
            const auto text = value.value<std::string>();
            if (!text || (*text != "preserve" && *text != "multiline")) {
                invalid();
            }
            result.options.commas =
                *text == "preserve" ? FormatOptions::Keep : FormatOptions::Multiline;
        } else if (name == "newline") {
            const auto text = value.value<std::string>();
            if (!text || (*text != "auto" && *text != "lf" && *text != "crlf")) {
                invalid();
            }
            result.options.newline = *text == "auto" ? FormatOptions::Auto
                                     : *text == "lf" ? FormatOptions::Lf
                                                     : FormatOptions::Crlf;
        } else {
            throw FormatError("FMT0001", "unknown formatter setting '" + name + "' in " +
                                             result.path.string());
        }
    }
    return result;
}
} // namespace crux
