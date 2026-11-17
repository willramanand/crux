#include "config.hpp"
#include "formatter.hpp"

#include <array>
#include <random>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace crux {
namespace fs = std::filesystem;
namespace {
struct FileEdit {
    fs::path logical, target, config;
    std::string original, formatted;
    bool written = false;
    bool changed() const {
        return original != formatted;
    }
};
// Source reads are bounded by the bytes read, not the stat size, which a growing file or a
// /proc-style file (size 0) understates.
std::string source_text(const FileEdit& edit) {
    auto source = read_bounded(edit.target, source_size_limit());
    if (source.status == BoundedRead::TooLarge) {
        throw FormatError("FMT0001",
                          "source exceeds " + source_size_limit_text() + ": " +
                              edit.logical.string());
    }
    if (source.status != BoundedRead::Ok) {
        throw FormatError("FMT0002", "cannot read source: " + edit.logical.string());
    }
    return std::move(source.text);
}
// The target still holds exactly the bytes that were formatted (no larger read than that).
bool unchanged(const FileEdit& edit) {
    const auto current = read_bounded(edit.target, edit.original.size());
    return current.status == BoundedRead::Ok && current.text == edit.original;
}
void replace(FileEdit& edit) {
    fs::path directory, temporary;
    std::random_device random;
    for (size_t attempt = 0; attempt < 16; ++attempt) {
        auto candidate = edit.target.parent_path() /
                         (".crux-fmt-" + std::to_string(random()) + '-' + std::to_string(random()));
        if (fs::create_directory(candidate)) {
            directory = std::move(candidate);
            temporary = directory / "source";
            break;
        }
    }
    if (directory.empty()) {
        throw FormatError("FMT0002",
                          "cannot prepare an atomic source replacement: " + edit.logical.string());
    }
    try {
        std::ofstream pending(temporary, std::ios::binary);
        pending.write(edit.formatted.data(), static_cast<std::streamsize>(edit.formatted.size()));
        pending.close();
        if (!pending) {
            throw FormatError("FMT0002",
                              "cannot completely write formatted source: " + edit.logical.string());
        }
        fs::permissions(temporary, fs::status(edit.target).permissions());
        if (!unchanged(edit)) {
            throw FormatError("FMT0002",
                              "source changed during formatting; retry: " + edit.logical.string());
        }
        fs::rename(temporary, edit.target);
        edit.written = true;
        std::error_code cleanup_error;
        fs::remove(directory, cleanup_error);
    } catch (...) {
        std::error_code error;
        fs::remove(temporary, error);
        fs::remove(directory, error);
        throw;
    }
}
std::string input() {
    std::string text;
    std::array<char, 8192> buffer;
    while (std::cin) {
        std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        text.append(buffer.data(), static_cast<size_t>(std::cin.gcount()));
        if (text.size() > source_size_limit()) {
            throw FormatError("FMT0001", "standard input exceeds " + source_size_limit_text());
        }
    }
    if (std::cin.bad() || !std::cin.eof()) {
        throw FormatError("FMT0002", "cannot completely read standard input");
    }
    return text;
}
void report(int code, bool check, const std::vector<FileEdit>& files,
            const std::string& diagnostic = {}, const std::string& message = {},
            const std::vector<Diagnostic>& syntax_diagnostics = {}, bool stdin_mode = false) {
    std::cout << "{\"schema_version\":\"1.0\",\"component\":\"crux\",\"tool_version\":"
                 "\"" CRUX_COMPILER_VERSION "\",\"command\":\"fmt\",\"status\":"
              << json_string(code == 0   ? "success"
                             : code == 1 ? "needs_formatting"
                                         : "error")
              << ",\"exit_code\":" << code << ",\"check\":" << (check ? "true" : "false")
              << ",\"phases\":[],\"packages\":[],\"files\":[";
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& file = files[i];
        std::cout << (i ? "," : "") << "{\"path\":" << json_string(file.logical.string())
                  << ",\"changed\":" << (file.changed() ? "true" : "false")
                  << ",\"written\":" << (file.written ? "true" : "false") << ",\"config\":"
                  << (file.config.empty() ? "null" : json_string(file.config.string())) << '}';
    }
    std::cout << ']';
    if (stdin_mode && !check && code == 0 && files.size() == 1) {
        std::cout << ",\"formatted_source\":" << json_string(files[0].formatted);
    }
    std::cout << ",\"diagnostics\":[";
    bool first = true;
    if (!diagnostic.empty()) {
        std::cout << "{\"code\":" << json_string(diagnostic)
                  << ",\"message\":" << json_string(message) << '}';
        first = false;
    }
    for (const auto& item : syntax_diagnostics) {
        std::cout << (first ? "" : ",") << "{\"code\":" << json_string(item.code)
                  << ",\"message\":" << json_string(item.message);
        if (item.location) {
            const auto& location = *item.location;
            std::cout << ",\"file\":" << json_string(location.file)
                      << ",\"start_byte\":" << location.bytes.start
                      << ",\"end_byte\":" << location.bytes.end
                      << ",\"line\":" << location.start.first
                      << ",\"column\":" << location.start.second;
        }
        std::cout << '}';
        first = false;
    }
    std::cout << "]}\n";
}
} // namespace
int run_formatter(int argc, char** argv) {
    bool json = false, check = false, stdin_mode = false;
    fs::path stdin_path, config;
    std::vector<fs::path> paths;
    std::vector<FileEdit> edits;
    std::vector<Diagnostic> diagnostics;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string_view(argv[i]) == "--format" && std::string_view(argv[i + 1]) == "json") {
            json = true;
        }
    }
    try {
#ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
            _setmode(_fileno(stdout), _O_BINARY) == -1) {
            throw FormatError("FMT0002", "cannot enable byte-preserving standard streams");
        }
#endif
        for (int i = 1; i < argc; ++i) {
            const std::string argument = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 == argc) {
                    throw FormatError("FMT0001", "missing value after " + argument);
                }
                return argv[++i];
            };
            if (argument == "--check") {
                check = true;
            } else if (argument == "--stdin" || argument == "-") {
                stdin_mode = true;
            } else if (argument == "--stdin-filepath") {
                stdin_path = value();
            } else if (argument == "--config") {
                config = value();
            } else if (argument == "--format") {
                const auto format = value();
                if (format != "human" && format != "json") {
                    throw FormatError("FMT0001", "format must be human or json");
                }
                json = format == "json";
            } else if (argument == "--help" || argument == "-h") {
                std::cout
                    << "crux fmt FILE... [--check] [--config PATH] [--format human|json]\n"
                       "crux fmt --stdin --stdin-filepath PATH [--check] [--config PATH]\n"
                       "Files are replaced only after all inputs pass syntax/preservation checks.\n"
                       "Exit: 0 success, 1 needs formatting in check mode, 2 error.\n"
                       "Syntax/configuration errors apply no edits; replacements are atomic per "
                       "file.\n";
                return 0;
            } else if (argument.starts_with('-')) {
                throw FormatError("FMT0001", "unknown formatter option: " + argument);
            } else {
                paths.emplace_back(argument);
            }
        }
        if ((stdin_mode && (!paths.empty() || stdin_path.empty())) ||
            (!stdin_mode && (!stdin_path.empty() || paths.empty()))) {
            throw FormatError(
                "FMT0001",
                "provide one or more files, or --stdin --stdin-filepath PATH without file arguments");
        }
        if (stdin_mode) {
            paths.push_back(stdin_path);
        }
        for (const auto& path : paths) {
            FileEdit edit;
            edit.logical = fs::absolute(path).lexically_normal();
            if (!stdin_mode) {
                if (!fs::is_regular_file(edit.logical)) {
                    throw FormatError("FMT0002", "source is not a file: " + edit.logical.string());
                }
                edit.target = fs::canonical(edit.logical);
                if (std::any_of(edits.begin(), edits.end(), [&](const auto& previous) {
                        return previous.target == edit.target;
                    })) {
                    throw FormatError("FMT0001",
                                      "duplicate formatter target: " + edit.logical.string());
                }
            }
            auto configuration = format_configuration(edit.logical, config);
            edit.config = configuration.path;
            edit.original = stdin_mode ? input() : source_text(edit);
            Source source{edit.logical.string(), edit.original, {}};
            try {
                edit.formatted = format_source(source, configuration.options);
            } catch (const Stop&) {
                diagnostics = std::move(source.diagnostics);
                throw FormatError("FMT0003", "source cannot be formatted safely; no edits applied");
            }
            edits.push_back(std::move(edit));
        }
        const bool changed = std::any_of(edits.begin(), edits.end(),
                                         [](const auto& edit) { return edit.changed(); });
        const int code = check && changed ? 1 : 0;
        if (!check && !stdin_mode) {
            for (const auto& edit : edits) {
                if (!unchanged(edit)) {
                    throw FormatError("FMT0002", "source changed during formatting; retry: " +
                                                     edit.logical.string());
                }
            }
            for (auto& edit : edits) {
                if (edit.changed()) {
                    replace(edit);
                }
            }
        }
        if (json) {
            report(code, check, edits, {}, {}, {}, stdin_mode);
        } else if (stdin_mode && !check) {
            std::cout << edits[0].formatted;
        } else if (check && changed) {
            for (const auto& edit : edits) {
                if (edit.changed()) {
                    std::cerr << "needs formatting: " << edit.logical.string() << '\n';
                }
            }
        }
        return code;
    } catch (const FormatError& error) {
        if (json) {
            report(2, check, edits, error.code, error.what(), diagnostics);
        } else {
            std::cerr << error.code << ": " << error.what() << '\n';
            for (const auto& diagnostic : diagnostics) {
                const auto& location = *diagnostic.location;
                std::cerr << location.file << ':' << location.start.first << ':'
                          << location.start.second << ": " << diagnostic.code << ": "
                          << diagnostic.message << '\n';
            }
        }
    } catch (const std::exception& error) {
        if (json) {
            report(2, check, edits, "FMT0002", error.what());
        } else {
            std::cerr << "FMT0002: " << error.what() << '\n';
        }
    }
    return 2;
}
} // namespace crux
