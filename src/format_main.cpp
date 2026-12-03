#include "config.hpp"
#include "formatter.hpp"
#include "project.hpp"
#include "utf8.h"

#include <array>
#include <map>
#include <optional>
#include <random>
#include <string_view>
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
        throw FormatError("FMT0001", "source exceeds " + source_size_limit_text() + ": " +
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
// D-C261 (S1 slice 9b): the Crux formatter `fmt-cx` beside this executable serves the human
// CLI; its output and exit code 0 / 1 pass through. Anything else (exit 2, a crash, a spawn
// failure, no `fmt-cx`, or `CRUX_FMT_ENGINE=cxx`) returns nullopt and the C++ path runs on the
// same arguments and the same standard input bytes, so refusals keep C++ line:col diagnostics
// (fmt-cx applies no edits before a refusal).
std::optional<int> run_fmt_cx(int argc, char** argv, const std::string* standard_input) {
    if (clynx_env("FMT_ENGINE") == "cxx") {
        return std::nullopt;
    }
    try {
        auto tool = executable_path().parent_path() / "fmt-cx";
#ifdef _WIN32
        tool += ".exe";
#endif
        std::error_code error;
        if (!fs::is_regular_file(tool, error)) {
            return std::nullopt;
        }
        std::vector<std::string> arguments{tool.string()};
        for (int i = 1; i < argc; ++i) {
            arguments.emplace_back(argv[i]);
        }
        auto result = capture_process(arguments, SIZE_MAX, false, 0, standard_input);
        if (result.exit_code != 0 && result.exit_code != 1) {
            return std::nullopt;
        }
        std::cout << result.out << std::flush;
        std::cerr << result.err << std::flush;
        return result.exit_code;
    } catch (const std::exception&) {
        return std::nullopt;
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
// `@LIST` operands: one path per line (relative to the current directory), so any number of
// files fits regardless of the host's command-line length. A UTF-8 BOM, CR line endings and
// blank lines are ignored; lines are not trimmed or nested. The list is untrusted metadata,
// bounded like manifests (metadata_size_limit). Each path must be UTF-8 without NUL bytes (a NUL
// would silently cut the path at the OS boundary; invalid UTF-8 has no portable path spelling):
// such a line is refused as FMT0001 naming `@LIST:LINE`.
std::vector<fs::path> response_file(const std::string& name) {
    if (name.empty()) {
        throw FormatError("FMT0001", "@ must be followed by a path list file");
    }
    const auto list = read_bounded(name, metadata_size_limit());
    if (list.status == BoundedRead::TooLarge) {
        throw FormatError("FMT0001",
                          "path list exceeds " + metadata_size_limit_text() + ": " + name);
    }
    if (list.status != BoundedRead::Ok) {
        throw FormatError("FMT0002", "cannot read path list: @" + name);
    }
    std::string_view text = list.text;
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }
    std::vector<fs::path> paths;
    for (size_t number = 1; !text.empty(); ++number) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }
        const auto where = "@" + name + ":" + std::to_string(number) + ": ";
        if (line.find('\0') != std::string_view::npos) {
            throw FormatError("FMT0001", where + "path contains a NUL byte");
        }
        const auto* bytes = reinterpret_cast<const unsigned char*>(line.data());
        if (!crux_utf8_validate(bytes, line.size()).valid) {
            throw FormatError("FMT0001", where + "path is not valid UTF-8");
        }
        paths.emplace_back(std::u8string(line.begin(), line.end()));
    }
    return paths;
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
    std::vector<fs::path> operands;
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
                    << "crux fmt [FILE|DIR|@LIST]... [--check] [--config PATH] "
                       "[--format human|json]\n"
                       "crux fmt --stdin --stdin-filepath PATH [--check] [--config PATH]\n"
                       "No operand: every .cx source of the package around the current "
                       "directory.\n"
                       "DIR: every .cx file below it (links skipped). @LIST: one UTF-8 path per "
                       "line, relative to the current directory.\n"
                       "Files are replaced only after all inputs pass syntax/preservation checks.\n"
                       "Exit: 0 success, 1 needs formatting in check mode, 2 error.\n"
                       "Syntax/configuration errors apply no edits; replacements are atomic per "
                       "file.\n";
                return 0;
            } else if (argument.starts_with('-')) {
                throw FormatError("FMT0001", "unknown formatter option: " + argument);
            } else if (argument.starts_with('@')) {
                for (auto& listed : response_file(argument.substr(1))) {
                    operands.push_back(std::move(listed));
                }
            } else {
                operands.emplace_back(argument);
            }
        }
        if ((stdin_mode && (!operands.empty() || stdin_path.empty())) ||
            (!stdin_mode && !stdin_path.empty())) {
            throw FormatError("FMT0001", "provide files, directories or @FILE lists, or --stdin "
                                         "--stdin-filepath PATH without file arguments");
        }
        // Standard input is read once: fmt-cx gets it through a file, and the C++ re-run (after
        // a fmt-cx refusal) formats the same bytes.
        std::optional<std::string> standard_input;
        if (stdin_mode) {
            standard_input = input();
        }
        // fmt-cx lacks `--format json` and no-operand package discovery: C++ only (D-C261).
        if (!json && (stdin_mode || !operands.empty())) {
            if (auto code = run_fmt_cx(argc, argv, standard_input ? &*standard_input : nullptr)) {
                return *code;
            }
            // CRUX_FMT_ENGINE=crux (stage-install): a fallback to the C++ path is an error, so a
            // missing or failing fmt-cx cannot pass for the Crux engine.
            if (const auto engine = clynx_env("FMT_ENGINE");
                engine && (*engine == "crux" || *engine == "clynx")) {
                throw FormatError("FMT0002", "CLYNX_FMT_ENGINE: fmt-cx did not run or refused");
            }
        }
        // Operands: a file is formatted as given (twice is an error); a directory, or no operand
        // at all (the current package), expands to its .cx sources, which may overlap others.
        std::vector<std::pair<fs::path, bool>> paths;
        if (stdin_mode) {
            paths.emplace_back(stdin_path, true);
        } else if (operands.empty()) {
            std::vector<fs::path> sources;
            try {
                sources = project::package_sources(project::discover(fs::current_path()));
            } catch (const project::Error& error) {
                throw FormatError("FMT0001", std::string(error.what()) +
                                                 "; outside a package, name files, directories "
                                                 "or @FILE lists");
            }
            for (auto& source : sources) {
                paths.emplace_back(std::move(source), false);
            }
        } else {
            for (const auto& operand : operands) {
                if (fs::is_directory(operand)) {
                    for (auto& source : project::directory_sources(operand)) {
                        paths.emplace_back(std::move(source), false);
                    }
                } else {
                    paths.emplace_back(operand, true);
                }
            }
        }
        std::map<fs::path, bool> targets; // canonical target -> named as a file operand
        for (const auto& [path, explicit_file] : paths) {
            FileEdit edit;
            edit.logical = fs::absolute(path).lexically_normal();
            if (!stdin_mode) {
                if (!fs::is_regular_file(edit.logical)) {
                    throw FormatError("FMT0002", "source is not a file: " + edit.logical.string());
                }
                edit.target = fs::canonical(edit.logical);
                const auto [seen, added] = targets.emplace(edit.target, explicit_file);
                if (!added) {
                    if (explicit_file && seen->second) {
                        throw FormatError("FMT0001",
                                          "duplicate formatter target: " + edit.logical.string());
                    }
                    seen->second = seen->second || explicit_file;
                    continue;
                }
            }
            auto configuration = format_configuration(edit.logical, config);
            edit.config = configuration.path;
            edit.original = stdin_mode ? *standard_input : source_text(edit);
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
