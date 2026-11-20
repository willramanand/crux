#pragma once

#include "crux.hpp"

namespace crux {
struct FormatOptions {
    size_t indent_width = 4;
    size_t line_width = 100;
    bool use_tabs = false;
    enum Braces { Attached, NextLine } braces = Attached;
    enum Wrapping { Width, Preserve, Always } wrapping = Width;
    enum Commas { Keep, Multiline } commas = Keep;
    // Auto = the first line end outside comments in the input (LF when there is none), D206.
    enum Newline { Auto, Lf, Crlf } newline = Auto;
};
struct FormatConfiguration {
    FormatOptions options;
    std::filesystem::path path;
};
struct FormatError : std::runtime_error {
    std::string code;
    FormatError(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
FormatConfiguration format_configuration(const std::filesystem::path& logical_file,
                                         const std::filesystem::path& explicit_config = {});
// Parses syntax only. On failure Source retains diagnostics and no edit is returned.
std::string format_source(Source& source, const FormatOptions& options = {});
int run_formatter(int argc, char** argv);
} // namespace crux
