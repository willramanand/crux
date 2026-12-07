#include "verify_incremental.hpp"

#include "crux.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <system_error>
#ifdef _WIN32
#include <process.h>
#include <stdlib.h>
#else
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace crux {
namespace {
constexpr const char* record_magic = "crux-build-record-1";

void set_variable(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str()); // an empty value removes it
#else
    if (value.empty()) {
        ::unsetenv(name);
    } else {
        ::setenv(name, value.c_str(), 1);
    }
#endif
}

bool switched_on(const char* suffix) {
    const auto value = clynx_env(suffix).value_or("");
    return !value.empty() && value != "0";
}

struct BuildRecord {
    struct Cgu {
        std::string name, key, digest;
        bool reused = false;
        fs::path object;
    };
    fs::path output;
    bool noop = false;
    std::vector<Cgu> cgus;
};

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    size_t at = 0;
    for (;;) {
        const auto tab = line.find('\t', at);
        fields.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
        if (tab == std::string::npos) {
            return fields;
        }
        at = tab + 1;
    }
}

// The record a child wrote, or nothing (it failed before writing one, or the file is not one).
std::optional<BuildRecord> read_record(const fs::path& file) {
    std::error_code error;
    if (!fs::is_regular_file(file, error)) {
        return std::nullopt;
    }
    std::istringstream lines(read_file(file));
    std::string line;
    if (!std::getline(lines, line) || line != record_magic) {
        return std::nullopt;
    }
    BuildRecord record;
    while (std::getline(lines, line)) {
        const auto fields = split_tabs(line);
        if (fields[0] == "output" && fields.size() == 2) {
            record.output = fields[1];
        } else if (fields[0] == "noop" && fields.size() == 2) {
            record.noop = fields[1] == "1";
        } else if (fields[0] == "cgu" && fields.size() == 7) {
            record.cgus.push_back({fields[2], fields[3], fields[4], fields[5] == "1", fields[6]});
        } else {
            return std::nullopt;
        }
    }
    return record;
}

std::string temp_name() {
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(_getpid());
#else
    const auto pid = static_cast<unsigned long long>(getpid());
#endif
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "crux-verify-" + std::to_string(pid) + "-" + std::to_string(now);
}

bool has_argument(const std::vector<std::string>& arguments, const std::string& name) {
    for (const auto& argument : arguments) {
        if (argument == name) {
            return true;
        }
    }
    return false;
}

// The value of the last `name VALUE` pair (the compiler's parser keeps the last one).
std::optional<std::string> last_value(const std::vector<std::string>& arguments,
                                      const std::string& name) {
    std::optional<std::string> found;
    for (size_t i = 0; i + 1 < arguments.size(); ++i) {
        if (arguments[i] == name) {
            found = arguments[i + 1];
        }
    }
    return found;
}

bool windows_debug_build(const std::vector<std::string>& arguments) {
#ifdef _WIN32
    bool debug = false;
    for (const auto& argument : arguments) {
        if (argument.starts_with("--debug=")) {
            debug = argument != "--debug=none"; // the last one wins, as in the parser
        }
    }
    return debug;
#else
    (void)arguments;
    return false;
#endif
}

std::string command_text(const std::vector<std::string>& command) {
    std::string text;
    for (const auto& argument : command) {
        text += argument;
        text += '\n';
    }
    return text;
}

void copy_if_present(const fs::path& from, const fs::path& to) {
    std::error_code error;
    if (!from.empty() && fs::is_regular_file(from, error)) {
        fs::copy_file(from, to, fs::copy_options::overwrite_existing, error);
    }
}

// The dump a mismatch leaves for the bug report: how both builds ran, what they recorded, the
// first differing objects (and executables).
void write_dump(const fs::path& dir, const std::vector<std::string>& incremental,
                const std::vector<std::string>& clean, const std::vector<std::string>& arguments,
                const std::string& difference) {
    std::string inputs = "difference: " + difference + "\ncwd: " + fs::current_path().string() +
                         "\n\n[incremental command]\n" + command_text(incremental) +
                         "\n[clean command]\n" + command_text(clean) + "\n[environment]\n";
#ifdef _WIN32
    char** variables = _environ;
#else
    char** variables = environ;
#endif
    for (char** variable = variables; variable && *variable; ++variable) {
        const std::string_view entry(*variable);
        if (entry.starts_with("CLYNX_") || entry.starts_with("CRUX_")) {
            inputs += *variable;
            inputs += '\n';
        }
    }
    write_file(dir / "inputs.txt", inputs);
    if (const auto plan = last_value(arguments, "--source-plan")) {
        copy_if_present(*plan, dir / "inputs.toml"); // crux removes its plan file after the build
    }
}
} // namespace

std::string build_record_header(const fs::path& output, bool noop) {
    return std::string(record_magic) + "\noutput\t" + output.string() + "\nnoop\t" +
           (noop ? "1" : "0") + "\n";
}

std::string build_record_cgu(size_t index, const std::string& name, const std::string& key,
                             const std::string& digest, bool reused, const fs::path& object) {
    return "cgu\t" + std::to_string(index) + '\t' + name + '\t' + key + '\t' + digest + '\t' +
           (reused ? "1" : "0") + '\t' + object.string() + '\n';
}

std::optional<std::vector<std::string>> verify_incremental_arguments(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) != "build") {
        return std::nullopt;
    }
    bool requested = switched_on("VERIFY_INCREMENTAL");
    std::vector<std::string> arguments;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--verify-incremental") {
            requested = true;
        } else {
            arguments.emplace_back(argv[i]);
        }
    }
    if (!requested) {
        return std::nullopt;
    }
    return arguments;
}

int verify_incremental(const std::vector<std::string>& arguments) {
    // The children must not verify again (nor take this process's kill switch: the first one
    // is the incremental build under test).
    set_variable("CLYNX_VERIFY_INCREMENTAL", "");
    set_variable("CRUX_VERIFY_INCREMENTAL", "");
    const std::string brand(invoked_brand_compiler());
    for (const char* refused : {"--emit-obj", "--emit-llvm", "--no-incremental"}) {
        if (has_argument(arguments, refused)) {
            std::fprintf(stderr, "%s: error: --verify-incremental does not combine with %s\n",
                         brand.c_str(), refused);
            return 1;
        }
    }
    if (switched_on("NO_INCREMENTAL")) {
        std::fprintf(stderr,
                     "%s: error: --verify-incremental with CLYNX_NO_INCREMENTAL / "
                     "CRUX_NO_INCREMENTAL set compares two clean builds; unset it\n",
                     brand.c_str());
        return 1;
    }
    const auto self = executable_path().string();
    const auto dir = fs::temp_directory_path() / temp_name();
    fs::create_directories(dir / "clean");
    const auto incremental_record = dir / "incremental.record", clean_record = dir / "clean.record";

    std::vector<std::string> incremental{self};
    incremental.insert(incremental.end(), arguments.begin(), arguments.end());
    // Phase 3A: disable global stdlib cache and stat-index under --verify-incremental by default
    // so verification validates full fresh hashing and compilation cleanly. Setting
    // `CRUX_INTERNAL_VERIFY_WITH_FAST_CACHES=1` keeps both fast caches enabled on the incremental
    // leg while still comparing byte-for-byte against the pure clean shadow build.
    const bool keep_fast_caches = environment_value("CRUX_INTERNAL_VERIFY_WITH_FAST_CACHES") ==
                                  std::optional<std::string>("1");
    set_variable("CRUX_INTERNAL_VERIFY_INCREMENTAL", keep_fast_caches ? "" : "1");
    set_variable("CRUX_INTERNAL_DISABLE_DEV_SHARED_DEPS", "1");
    set_variable("CRUX_INTERNAL_BUILD_RECORD", incremental_record.string());
    // A Windows debug executable cannot be compared (D-P2.57): skip the input-manifest no-op
    // (the driver's "checked to a miss" hint), so the CGU objects are compared instead.
    if (windows_debug_build(arguments)) {
        set_variable("CRUX_INTERNAL_NOOP_CHECKED", "miss");
    }
    const int incremental_code = process(incremental);
    set_variable("CRUX_INTERNAL_NOOP_CHECKED", "");
    const auto incremental_built = read_record(incremental_record);

    // The shadow: a clean-equivalent build of the same request into the temp directory, at the
    // same output file name (the executable embeds it).
    const auto name = incremental_built ? incremental_built->output.filename() : fs::path("out");
    std::vector<std::string> clean = incremental;
    clean.insert(clean.end(),
                 {"--no-incremental", "--cache-root", (dir / "clean" / "cache").string(), "-o",
                  (dir / "clean" / name).string(), "--timings",
                  (dir / "clean" / "timings.json").string()});
    set_variable("CRUX_INTERNAL_VERIFY_INCREMENTAL", "1");
    set_variable("CRUX_INTERNAL_BUILD_RECORD", clean_record.string());
    const auto shadow = capture_process(clean);
    set_variable("CRUX_INTERNAL_BUILD_RECORD", "");
    set_variable("CRUX_INTERNAL_VERIFY_INCREMENTAL", "");
    write_file(dir / "clean" / "output.txt", shadow.out + shadow.err);
    const auto clean_built = read_record(clean_record);

    std::string difference;
    std::vector<std::pair<fs::path, fs::path>> evidence; // (incremental, clean) files to keep
    if (incremental_code != shadow.exit_code) {
        difference = "the incremental build exited " + std::to_string(incremental_code) +
                     ", a clean build " + std::to_string(shadow.exit_code) +
                     " (clean output in clean/output.txt)";
    } else if (incremental_code == 0) {
        if (!incremental_built || !clean_built) {
            difference = "a build wrote no build record (internal error)";
        } else {
            const auto& a = *incremental_built;
            const auto& b = *clean_built;
            if (!a.noop) { // a no-op hit links nothing: only its executable is compared
                if (a.cgus.size() != b.cgus.size()) {
                    difference = "the incremental build has " + std::to_string(a.cgus.size()) +
                                 " CGUs, a clean build " + std::to_string(b.cgus.size());
                }
                for (size_t i = 0; difference.empty() && i < a.cgus.size(); ++i) {
                    if (a.cgus[i].name != b.cgus[i].name) {
                        difference = "CGU " + std::to_string(i) + " is `" + a.cgus[i].name +
                                     "` incrementally, `" + b.cgus[i].name + "` clean";
                    } else if (a.cgus[i].digest != b.cgus[i].digest) {
                        difference =
                            "CGU " + std::to_string(i) + " (module `" + a.cgus[i].name +
                            "`) object differs" +
                            (a.cgus[i].reused ? " (the incremental build reused a cached object)"
                                              : " (both built)") +
                            "; incremental key " + a.cgus[i].key + ", clean key " + b.cgus[i].key;
                        evidence.emplace_back(a.cgus[i].object, b.cgus[i].object);
                    }
                }
            }
            if (difference.empty() && !windows_debug_build(arguments)) {
                std::error_code error;
                const bool both =
                    fs::is_regular_file(a.output, error) && fs::is_regular_file(b.output, error);
                if (!both || file_fingerprint(a.output) != file_fingerprint(b.output)) {
                    difference = "the executable " + a.output.string() +
                                 " differs from a clean build's" +
                                 (a.noop ? " (incremental: a no-op hit)" : "");
                    evidence.emplace_back(a.output, b.output);
                }
            }
        }
    }
    if (!difference.empty()) {
        write_dump(dir, incremental, clean, arguments, difference);
        for (size_t i = 0; i < evidence.size(); ++i) {
            const auto ext = evidence[i].first.extension().string();
            copy_if_present(evidence[i].first, dir / ("incremental" + ext));
            copy_if_present(evidence[i].second, dir / ("clean" + ext));
        }
        std::fprintf(stderr,
                     "cruxc: error: --verify-incremental: the incremental build differs from a "
                     "clean build: %s\n"
                     "cruxc: note: repro dump kept in %s (inputs.txt, incremental.record + "
                     "clean.record with keys, both objects); please report\n",
                     difference.c_str(), dir.string().c_str());
        return 1;
    }
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    if (incremental_code == 0 && incremental_built) {
        const auto what = incremental_built->noop
                              ? std::string("no-op hit: executable")
                              : std::to_string(incremental_built->cgus.size()) + " CGUs" +
                                    (windows_debug_build(arguments) ? "" : " + executable");
        std::fprintf(stderr, "cruxc: --verify-incremental: matches a clean build (%s)\n",
                     what.c_str());
    }
    return incremental_code;
}
} // namespace crux
