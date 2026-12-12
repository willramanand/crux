#include "bind_c/bind_c.hpp"
#include "bind_c/manifest.hpp"
#include "build_id.hpp"
#include "c_source.hpp"
#include "codegen/pool.hpp"
#include "compiler_identity.hpp"
#include "config.hpp"
#include "daemon.hpp"
#include "diagnostic_index.hpp"
#include "diagnostic_render.hpp"
#include "formatter.hpp"
#include "hash.hpp"
#include "lsp.hpp"
#include "lsp_json.hpp"
#include "noop.hpp"
#include "process_tuning.hpp"
#include "progress.hpp"
#include "project.hpp"
#include "stack.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace cp = crux::project;
namespace fs = std::filesystem;
namespace {
// P2 a0: where a --timings report's total_ms starts (set first thing in main).
std::chrono::steady_clock::time_point driver_start = std::chrono::steady_clock::now();
#ifdef _WIN32
constexpr const char* executable_suffix = ".exe";
#else
constexpr const char* executable_suffix = "";
#endif
// The user's program is not ours: a print loop must not grow `crux` without bound while its
// output is buffered for the report. Past this, the report says program_output_truncated.
// (Compiler output is captured whole; see capture_process.)
constexpr size_t program_output_limit = size_t{4} * 1024 * 1024;
// Writes captured child output to one of our streams. On Windows the stream is text mode (it
// turns '\n' into CRLF) while cruxc already wrote CRLF through its own text-mode streams, so a
// CR before '\n' is dropped here: each relayed line ends in exactly one CRLF, not `\r\r\n`.
void relay(std::ostream& stream, const std::string& text) {
#ifdef _WIN32
    std::string lines;
    lines.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r' || i + 1 >= text.size() || text[i + 1] != '\n') {
            lines += text[i];
        }
    }
    stream << lines;
#else
    stream << text;
#endif
}
const char* const host = crux::host_target().name;
// R6a.9e slice 3 (D791): the crux.lock row of one generated (or vendored) output: its bind-c
// manifest (untrusted, bounded reader) names every header opened; only inputs under the package
// root count toward `headers` (SDK / system roots differ per machine), `output` = BLAKE3 of the
// `.cx` bytes as read now.
// CI.1: each package-local input is also re-read now (bounded, CRLF folded like bind-c): a
// vendored output is never regenerated, so its manifest digests alone would hide a header edited
// since `bind-c --vendor`. `vendored`: the row keeps the manifest digests (what the output was
// bound from) and `stale` marks a mismatch. A table bind-c just generated records the manifest
// digests too (the bytes bind-c bound, not a later re-read); a cache table under
// `check --locked` records the bytes now on disk, so an edit since the last build shows as
// drift (headers).
// The `bind-c` arguments for one table (argv[0] = "bind-c"): what generate_c_imports runs, and
// what a vendored table's options digest is recomputed from (CI.1).
std::vector<std::string> c_import_arguments(const cp::Package& package, const cp::CImport& import,
                                            const crux::TargetDescription& target,
                                            const fs::path& output) {
    std::vector<std::string> arguments{"bind-c",
                                       "--header",
                                       import.header.string(),
                                       "--module",
                                       cp::c_import_module_declaration(import),
                                       "--target",
                                       target.name,
                                       "--out",
                                       output.string()};
    for (const auto& include : import.includes) {
        arguments.insert(arguments.end(), {"--include", include.string()});
    }
    for (const auto& include : import.system_includes) {
        arguments.insert(arguments.end(), {"--system-include", include.string()});
    }
    if (import.clang_builtins) {
        arguments.emplace_back("--clang-builtins");
    }
    for (const auto& define : import.defines) {
        arguments.insert(arguments.end(), {"--define", define});
    }
    if (!import.dylib_table.empty()) {
        arguments.insert(arguments.end(), {"--dylib-table", import.dylib_table});
    }
    // HX1.7 (L1604): the paths were checked at manifest parse; bind-c re-resolves them and
    // refuses one that a link swapped in since then takes outside the package root or, for
    // an env-rooted entry (D793), outside the canonical ${NAME} value the manifest check
    // resolved (the base, not the entry: bind-c would canonicalize the entry to itself).
    // The package root comes first: the options digest spells paths relative to it.
    arguments.insert(arguments.end(), {"--confine", package.root.string()});
    for (const auto& base : import.env_bases) {
        arguments.insert(arguments.end(), {"--confine", base.string()});
    }
    return arguments;
}
// CI.1 (finding 5): a committed manifest is untrusted; its inputs are read at most once each
// and at most this many bytes in all, so a hostile one cannot make a check re-read the same
// large header a million times.
constexpr uint64_t c_import_lock_read_budget = uint64_t{1} << 30;
// Where a lock row's output comes from: bind-c just wrote it (`Generated`), vendor/c-import
// (`Vendored`), or the build cache as `check --locked` finds it (`Cached`, never regenerated).
enum class LockRowSource { Generated, Vendored, Cached };
cp::CImportLock c_import_lock_row(const cp::Package& package, const std::string& name,
                                  const cp::CImport& import, const crux::TargetDescription& target,
                                  const fs::path& output, LockRowSource source) {
    const bool vendored = source == LockRowSource::Vendored;
    std::string why;
    const auto manifest = crux::bind_c::read_manifest(crux::bind_c::manifest_path(output), why);
    if (!manifest) {
        throw cp::Error("PKG0001", "[c-import." + name + "] bind-c manifest is unusable: " + why);
    }
    if (manifest->target != target.name) {
        throw cp::Error("PKG0001",
                        "[c-import." + name + "] output was generated for another target; run " +
                            std::string(crux::invoked_brand_cli()) +
                            (vendored ? " bind-c --vendor --target " : " build --target ") +
                            std::string(target.name));
    }
    std::vector<fs::path> roots{import.header.parent_path()};
    roots.insert(roots.end(), import.includes.begin(), import.includes.end());
    roots.insert(roots.end(), import.system_includes.begin(), import.system_includes.end());
    std::string recorded;
    std::string live;
    const auto append = [](std::string& into, const std::string& spelled, std::string_view digest) {
        into += std::to_string(spelled.size());
        into += ':';
        into += spelled;
        into += '=';
        into += digest;
        into += '\n';
    };
    std::set<std::string> seen;
    uint64_t budget = c_import_lock_read_budget;
    for (const auto& input : manifest->inputs) {
        if (input.root >= roots.size()) {
            continue; // the clang builtins root (last) or a root this table no longer names
        }
        const auto file = roots[input.root] / input.path;
        const auto relative = file.lexically_relative(package.root);
        if (relative.empty() || *relative.begin() == "..") {
            continue;
        }
        const auto spelled = relative.generic_string();
        if (!seen.insert(spelled).second) {
            continue; // listed twice (bind-c never does): read and counted once
        }
        append(recorded, spelled, input.digest);
        if (source == LockRowSource::Generated) {
            continue; // bind-c read these bytes just now: nothing to re-read
        }
        const auto bytes = crux::read_bounded(
            file, static_cast<size_t>(std::min<uint64_t>(crux::bind_c::header_max_bytes, budget)));
        if (bytes.status == crux::BoundedRead::Ok) {
            budget -= bytes.text.size();
        } else if (bytes.status == crux::BoundedRead::TooLarge &&
                   budget < crux::bind_c::header_max_bytes) {
            throw cp::Error("PKG0001",
                            "[c-import." + name + "] the headers its manifest lists exceed " +
                                std::to_string(c_import_lock_read_budget >> 20) + " MiB in all");
        }
        append(live, spelled,
               bytes.status == crux::BoundedRead::Ok ? crux::bind_c::text_digest(bytes.text)
                                                     : std::string("unreadable"));
    }
    const auto bytes = crux::read_bounded(output, crux::bind_c::manifest_max_bytes);
    if (bytes.status != crux::BoundedRead::Ok) {
        throw cp::Error("PKG0001", "[c-import." + name + "] output is unreadable or too large");
    }
    cp::CImportLock row{name,
                        target.name,
                        crux::hash_hex(source == LockRowSource::Cached ? live : recorded),
                        crux::bind_c::text_digest(bytes.text),
                        manifest->generator,
                        ""};
    row.vendored = vendored;
    if (vendored && live != recorded) {
        row.stale = "headers";
    } else if (vendored && manifest->options.empty()) {
        row.options_unchecked = true; // vendored before CI.1: a plain build says so
    } else if (source != LockRowSource::Generated && !manifest->options.empty()) {
        // CI.1 (D-CI1-2): a `define`, header or include edit in the toml changes what bind-c
        // would bind (a define can change a struct's layout) without touching a header byte.
        // A cache manifest from before CI.1 has no options digest; the next build regenerates.
        const auto current =
            crux::bind_c::options_digest(c_import_arguments(package, import, target, output), why);
        if (!current) {
            throw cp::Error("PKG0001", "[c-import." + name + "] bind-c options: " + why);
        }
        if (*current != manifest->options) {
            row.stale = "options";
        }
    }
    return row;
}
// R6a.9e (D-C236): runs `crux bind-c` in process for each `[c-import.*]` of the entry package
// into the project build cache (`.crux/c-import/..`, links refused, cp::c_import_output). The
// paths come validated from cp::package_at (inside the package root or under an env root,
// D793); bind-c re-checks every file the header opens against the roots (D985). Its stdout
// notes go to stderr, so a JSON report stays clean; a refusal stops the build naming the table.
// A vendored module root (D792) is never generated (no libclang) unless `vendor` re-vendors.
// Each output's lock row is recorded / checked (`locked`, D791) once all are generated.
void generate_c_imports(const cp::Package& package, const crux::TargetDescription& target,
                        bool locked, bool vendor = false,
                        const std::vector<cp::CImport>& extra = {}) {
    std::vector<cp::CImportLock> rows;
    std::vector<std::pair<const cp::CImport*, bool>> work;
    for (const auto& [name, import] : package.c_imports) {
        (void)name;
        work.emplace_back(&import, true);
    }
    for (const auto& import : extra) {
        work.emplace_back(&import, false);
    }
    for (const auto& [import_ptr, declared] : work) {
        const auto& import = *import_ptr;
        const auto& name = import.name;
        if (declared && !vendor && cp::c_import_is_vendored(package.root, import)) {
            const auto vendored = cp::c_import_vendored(package.root, import);
            if (!fs::is_regular_file(vendored)) {
                throw cp::Error("PKG0002", "[c-import." + name + "] is not vendored; run " +
                                               std::string(crux::invoked_brand_cli()) +
                                               " bind-c --vendor");
            }
            rows.push_back(c_import_lock_row(package, name, import, target, vendored,
                                             LockRowSource::Vendored));
            if (rows.back().options_unchecked && !locked) {
                std::cerr << "warning: [c-import." << name
                          << "] was vendored before the options check; its [c-import] options "
                             "are not checked (re-run "
                          << crux::invoked_brand_cli() << " bind-c --vendor)\n";
            }
            if (const auto& stale = rows.back().stale; !stale.empty() && !locked) {
                // D-CI1-1: no libclang on this path (D792), so nothing is regenerated; the build
                // keeps the vendored output and the lock its vendored digest, and says so.
                std::cerr << "warning: [c-import." << name
                          << (stale == "options" ? "] its [c-import] options changed"
                                                 : "] a header changed")
                          << " since it was vendored; the build uses vendor/c-import as it is (run "
                          << crux::invoked_brand_cli() << " bind-c --vendor)\n";
            }
            continue;
        }
        const auto output = cp::c_import_output(package.root, import);
        // Every directory down to the output, the output and its manifest: none may be a link
        // (a planted link would redirect bind-c's writes outside the cache).
        for (const auto& written : {output, crux::bind_c::manifest_path(output)}) {
            crux::require_no_links(package.root, written.lexically_relative(package.root),
                                   "c-import cache path");
        }
        fs::create_directories(output.parent_path());
        auto arguments = c_import_arguments(package, import, target, output);
        crux::internal_race_hook("CRUX_INTERNAL_C_IMPORT_RACE");
        std::vector<char*> argv;
        argv.reserve(arguments.size());
        for (auto& argument : arguments) {
            argv.push_back(argument.data());
        }
        auto* const saved = std::cout.rdbuf(std::cerr.rdbuf());
        int code = 1;
        try {
            code = crux::bind_c::run_bind_c(static_cast<int>(argv.size()), argv.data());
        } catch (...) {
            std::cout.rdbuf(saved);
            throw;
        }
        std::cout.rdbuf(saved);
        if (code != 0) {
            throw cp::Error("PKG0001", "[c-import." + name + "] bind-c failed (see above)");
        }
        if (declared) {
            rows.push_back(
                c_import_lock_row(package, name, import, target, output, LockRowSource::Generated));
        }
        if (declared && vendor) {
            // D792: the output and its manifest (lock row inputs) are committed under
            // vendor/c-import; no link anywhere from the package root down to them.
            const auto vendored = cp::c_import_vendored(package.root, import);
            for (const auto& written : {vendored, crux::bind_c::manifest_path(vendored)}) {
                crux::require_no_links(package.root, written.lexically_relative(package.root),
                                       "c-import vendor path");
            }
            fs::create_directories(vendored.parent_path());
            fs::copy_file(output, vendored, fs::copy_options::overwrite_existing);
            fs::copy_file(crux::bind_c::manifest_path(output),
                          crux::bind_c::manifest_path(vendored),
                          fs::copy_options::overwrite_existing);
            std::cerr << "bind-c: vendored [c-import." << name << "] into "
                      << vendored.lexically_relative(package.root).generic_string() << "\n";
        }
    }
    cp::record_c_import_lock(package.root, package, target.name, rows, locked);
}
// CI.1: `check --locked` (and the other commands that never run bind-c) still holds each
// declared table to its crux.lock row: the row is built from what they read (vendor/c-import, or
// the build cache, as attach_c_imports picks) plus the headers on disk now. A table not
// generated yet is left to attach_c_imports (PKG0002 "run build").
void check_c_import_lock(const cp::Package& package, const crux::TargetDescription& target) {
    if (package.c_imports.empty()) {
        return;
    }
    std::vector<cp::CImportLock> rows;
    for (const auto& [name, import] : package.c_imports) {
        const bool vendored = cp::c_import_is_vendored(package.root, import);
        const auto output = vendored ? cp::c_import_vendored(package.root, import)
                                     : cp::c_import_output(package.root, import);
        std::error_code error;
        if (!fs::is_regular_file(output, error)) {
            continue;
        }
        rows.push_back(
            c_import_lock_row(package, name, import, target, output,
                              vendored ? LockRowSource::Vendored : LockRowSource::Cached));
    }
    cp::record_c_import_lock(package.root, package, target.name, rows, true);
}
#ifdef _WIN32
BOOL WINAPI ignore_interrupt(DWORD event) {
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
#else
void ignore_interrupt(int) {}
#endif
// Ctrl-C in the console reaches both crux and an inheriting child (libFuzzer): crux keeps
// waiting while the child writes its final report, then returns the child's status. A handler,
// not SIG_IGN / a NULL console handler, so the child does not inherit the ignore.
class InterruptGuard {
#ifndef _WIN32
    struct sigaction previous{};
#endif

  public:
    InterruptGuard() {
#ifdef _WIN32
        SetConsoleCtrlHandler(ignore_interrupt, TRUE);
#else
        struct sigaction action{};
        action.sa_handler = ignore_interrupt;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, &previous);
#endif
    }
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;
    ~InterruptGuard() {
#ifdef _WIN32
        SetConsoleCtrlHandler(ignore_interrupt, FALSE);
#else
        sigaction(SIGINT, &previous, nullptr);
#endif
    }
};
// `crux doc --open`: hands `target` to the desktop opener and returns at once. The opener is
// never waited on (xdg-open may block until the browser exits); POSIX double-forks so no zombie
// is left, Windows spawns detached. False = Windows could not spawn it, or the POSIX fork failed;
// an `execlp` failure in the POSIX grandchild is not seen (true), since nothing waits on it.
bool open_detached(const std::string& opener, const std::string& target) {
#ifdef _WIN32
    // The CRT joins argv unquoted; a site path holds no `"` on Windows.
    const std::string quoted = "\"" + target + "\"";
    return _spawnlp(_P_DETACH, opener.c_str(), opener.c_str(), quoted.c_str(), nullptr) != -1;
#else
    const pid_t child = fork();
    if (child < 0) {
        return false;
    }
    if (child == 0) {
        setsid();
        if (fork() == 0) {
            const int null = ::open("/dev/null", O_RDWR);
            if (null >= 0) {
                dup2(null, 0);
                dup2(null, 1);
                dup2(null, 2);
            }
            execlp(opener.c_str(), opener.c_str(), target.c_str(), static_cast<char*>(nullptr));
        }
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return true;
#endif
}
class PlanFile {
    fs::path directory;

  public:
    fs::path path;
    explicit PlanFile(const std::string& data) {
        std::random_device random;
        for (size_t attempt = 0; attempt < 16; ++attempt) {
            directory = fs::temp_directory_path() / ("crux-inputs-" + std::to_string(random()) +
                                                     '-' + std::to_string(random()));
            if (fs::create_directory(directory)) {
                path = directory / "inputs.toml";
                crux::write_file(path, data);
                return;
            }
        }
        throw cp::Error("PKG0002", "cannot create an isolated compiler input file");
    }
    PlanFile(const PlanFile&) = delete;
    PlanFile& operator=(const PlanFile&) = delete;
    ~PlanFile() {
        std::error_code error;
        if (!path.empty()) {
            fs::remove(path, error);
        }
        fs::remove(directory, error);
    }
};
struct Phase {
    std::string name;
    double milliseconds;
    std::optional<bool> cache_hit;
};
struct TestResult {
    std::string path;
    int exit_code;
    std::string compiler_json, out, err;
    bool output_truncated = false;
};
// L3 (D639): one `test "name" { }` declaration's outcome.
struct UnitTestResult {
    std::string module, name, expected_panic, status, out, err, message;
    bool serial = false;
    std::vector<std::string> tags;
};
struct UnitTestOptions {
    std::string filter;
    std::vector<std::string> excludes;
    std::vector<std::string> include_tags;
    std::vector<std::string> exclude_tags;
    size_t jobs = 0; // 0 = auto (headroom-aware default_workers)
    // Failed tests: emit the report and its PKG0010 here (`--fail-fast`), or only return 1 so the
    // caller runs tests/*.cx programs too and reports every failure at once.
    bool emit_failure = true;
};
bool valid_test_tag(std::string_view tag) {
    if (tag.empty() || tag.size() > 64) {
        return false;
    }
    return std::all_of(tag.begin(), tag.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
               ch == '_' || ch == '.' || ch == '-';
    });
}
// VG (G1b): one `bench "name" (b: &mut test::Bencher) { }` measurement.
struct BenchCaseResult {
    std::string module, name;
    size_t samples = 0;
    uint64_t iters_per_sample = 0;
    double median_ns = 0, p95_ns = 0, min_ns = 0, mad_ns = 0, cpu_wall_ratio = 1.0;
    std::optional<double> mb_per_sec, ratio_median{}, ratio_min{}, ratio_max{};
};
struct Report {
    std::string command;
    bool json = false, locked = false, offline = false, color = false, quiet = false;
    const crux::TargetDescription* target = &crux::host_target();
    std::vector<Phase> phases;
    std::optional<cp::Graph> graph;
    std::optional<crux::ProcessOutput> compiler, program;
    std::vector<TestResult> tests;
    std::vector<UnitTestResult> unit_tests;
    size_t unit_filtered = 0;
    bool unit_ran = false;
    std::vector<BenchCaseResult> bench_cases;
    bool bench_ran = false;
    std::vector<std::string> copied_artifacts;
    void emit(int code, const std::string& diagnostic = {}, const std::string& message = {}) const {
        crux::progress::stop(); // the report never lands on the progress line
        if (!json) {
            if (compiler) {
                if (!quiet || code != 0) {
                    relay(std::cout, compiler->out);
                }
                relay(std::cerr, compiler->err);
            }
            if (!program && !quiet && graph) {
                for (const auto& w : graph->warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
            }
            if (program) {
                if (!quiet && graph) {
                    for (const auto& w : graph->warnings) {
                        std::cerr << "warning: " << w << '\n';
                    }
                }
                relay(std::cout, program->out);
                relay(std::cerr, program->err);
            }
            if (!diagnostic.empty()) {
                if (color) {
                    const auto p = crux::ansi_palette(true);
                    std::cerr << p.red_bold << "error[" << diagnostic << ']' << p.reset << p.bold
                              << ": " << message << p.reset << '\n';
                } else {
                    std::cerr << diagnostic << ": " << message << '\n';
                }
            }
            return;
        }
        std::cout << "{\"schema_version\":\"1.0\",\"component\":\"crux\",\"tool_version\":"
                     "\"" CRUX_COMPILER_VERSION "\",\"command\":"
                  << crux::json_string(command)
                  << ",\"status\":" << crux::json_string(code == 0 ? "success" : "error")
                  << ",\"exit_code\":" << code << ",\"offline\":" << (offline ? "true" : "false")
                  << ",\"target_model\":" << crux::target_description_json(*target)
                  << ",\"locked\":" << (locked ? "true" : "false") << ",\"phases\":[";
        bool first = true;
        for (const auto& phase : phases) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"name\":" << crux::json_string(phase.name)
                      << ",\"milliseconds\":" << phase.milliseconds << ",\"cache_hit\":"
                      << (phase.cache_hit ? (*phase.cache_hit ? "true" : "false") : "null") << '}';
        }
        std::cout << "],\"packages\":" << (graph ? cp::graph_json(*graph) : "[]");
        if (compiler) {
            std::cout << ",\"compiler_report_json\":" << crux::json_string(compiler->out)
                      << ",\"compiler_stderr\":" << crux::json_string(compiler->err)
                      << ",\"compiler_output_truncated\":"
                      << (compiler->truncated ? "true" : "false");
        }
        if (program) {
            std::cout << ",\"program_stdout\":" << crux::json_string(program->out)
                      << ",\"program_stderr\":" << crux::json_string(program->err)
                      << ",\"program_output_truncated\":"
                      << (program->truncated ? "true" : "false");
        }
        std::cout << ",\"tests\":[";
        first = true;
        for (const auto& test : tests) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"path\":" << crux::json_string(test.path)
                      << ",\"exit_code\":" << test.exit_code
                      << ",\"compiler_report_json\":" << crux::json_string(test.compiler_json)
                      << ",\"stdout\":" << crux::json_string(test.out)
                      << ",\"stderr\":" << crux::json_string(test.err)
                      << ",\"output_truncated\":" << (test.output_truncated ? "true" : "false")
                      << '}';
        }
        std::cout << ']';
        if (unit_ran) {
            // L3 (D639): `test_cases` (one per selected declaration) + `test_summary`.
            size_t passed = 0, skipped = 0;
            std::cout << ",\"test_cases\":[";
            first = true;
            for (const auto& test : unit_tests) {
                passed += test.status == "pass" ? 1 : 0;
                skipped += test.status == "skipped" ? 1 : 0; // L-3 (D1049)
                std::cout << (first ? "" : ",") << "{\"module\":" << crux::json_string(test.module)
                          << ",\"name\":" << crux::json_string(test.name) << ",\"expected_panic\":"
                          << (test.expected_panic.empty() ? "null"
                                                          : crux::json_string(test.expected_panic))
                          << ",\"serial\":" << (test.serial ? "true" : "false") << ",\"tags\":[";
                for (size_t ti = 0; ti < test.tags.size(); ++ti) {
                    std::cout << (ti ? "," : "") << crux::json_string(test.tags[ti]);
                }
                std::cout << "],\"status\":" << crux::json_string(test.status)
                          << ",\"message\":" << crux::json_string(test.message)
                          << ",\"stdout\":" << crux::json_string(test.out)
                          << ",\"stderr\":" << crux::json_string(test.err) << '}';
                first = false;
            }
            std::cout << "],\"test_summary\":{\"passed\":" << passed
                      << ",\"failed\":" << unit_tests.size() - passed - skipped
                      << ",\"skipped\":" << skipped << ",\"filtered\":" << unit_filtered << '}';
        }
        if (bench_ran) {
            auto opt_num = [](const std::optional<double>& v) -> std::string {
                if (!v) {
                    return "null";
                }
                std::ostringstream oss;
                oss << *v;
                return oss.str();
            };
            std::cout << ",\"bench_cases\":[";
            first = true;
            for (const auto& b : bench_cases) {
                std::cout << (first ? "" : ",") << "{\"module\":" << crux::json_string(b.module)
                          << ",\"name\":" << crux::json_string(b.name)
                          << ",\"samples\":" << b.samples
                          << ",\"iters_per_sample\":" << b.iters_per_sample
                          << ",\"median_ns\":" << b.median_ns << ",\"p95_ns\":" << b.p95_ns
                          << ",\"min_ns\":" << b.min_ns << ",\"mad_ns\":" << b.mad_ns
                          << ",\"mb_per_sec\":" << opt_num(b.mb_per_sec)
                          << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio
                          << ",\"ratio_median\":" << opt_num(b.ratio_median)
                          << ",\"ratio_min\":" << opt_num(b.ratio_min)
                          << ",\"ratio_max\":" << opt_num(b.ratio_max) << '}';
                first = false;
            }
            std::cout << ']';
        }
        if (!copied_artifacts.empty()) {
            std::cout << ",\"copied_artifacts\":[";
            for (size_t i = 0; i < copied_artifacts.size(); ++i) {
                std::cout << (i ? "," : "") << crux::json_string(copied_artifacts[i]);
            }
            std::cout << ']';
        }
        if (graph && !graph->warnings.empty()) {
            std::cout << ",\"warnings\":[";
            for (size_t i = 0; i < graph->warnings.size(); ++i) {
                std::cout << (i ? "," : "") << crux::json_string(graph->warnings[i]);
            }
            std::cout << ']';
        }
        std::cout << ",\"diagnostics\":[";
        if (!diagnostic.empty()) {
            std::cout << "{\"code\":" << crux::json_string(diagnostic)
                      << ",\"message\":" << crux::json_string(message) << '}';
        }
        std::cout << "]}\n";
    }
};
double elapsed(std::chrono::steady_clock::time_point start);
// L3: every module of the package's source root but the entry, as the logical names the entry
// can import (`dir.file`), sorted. A file whose path is no identifier chain is no module.
std::vector<std::string> test_module_names(const cp::Package& package) {
    const auto identifier = [](const std::string& part) {
        return !part.empty() && !std::isdigit(static_cast<unsigned char>(part[0])) &&
               std::all_of(part.begin(), part.end(), [](char c) {
                   return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
               });
    };
    std::vector<std::string> names;
    const auto entry = package.entry.lexically_normal();
    for (const auto& file : cp::module_sources(package)) {
        if (file == entry) {
            continue;
        }
        auto relative = file.lexically_relative(package.source_root.lexically_normal());
        relative.replace_extension();
        std::string name;
        bool valid = !relative.empty();
        for (const auto& part : relative) {
            valid = valid && identifier(part.string());
            name += (name.empty() ? "" : ".") + part.string();
        }
        if (valid) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}
// The `crux test` progress summary (stderr, progress on only): counts, wall time, and the
// slowest tests by begin-to-end time as the watch saw it.
void print_test_summary(
    size_t passed, size_t failed, size_t skips, std::chrono::steady_clock::duration wall,
    const std::vector<size_t>& pending, const std::vector<std::string>& labels,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>& began,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>& ended) {
    const auto seconds = [](std::chrono::steady_clock::duration spent) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(spent).count();
        return ms < 1000 ? std::to_string(ms) + " ms"
                         : std::to_string(ms / 1000) + "." + std::to_string(ms / 100 % 10) + "s";
    };
    std::vector<std::pair<std::chrono::steady_clock::duration, size_t>> times;
    for (const size_t index : pending) {
        if (began[index] && ended[index] && *ended[index] >= *began[index]) {
            times.emplace_back(*ended[index] - *began[index], index);
        }
    }
    constexpr size_t slowest = 3;
    const auto shown = std::min(times.size(), slowest);
    std::partial_sort(times.begin(), times.begin() + static_cast<std::ptrdiff_t>(shown),
                      times.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string line = "progress: tests done: " + std::to_string(passed) + " passed, " +
                       std::to_string(failed) + " failed, " + std::to_string(skips) +
                       " skipped in " + seconds(wall);
    for (size_t i = 0; i < shown; ++i) {
        line +=
            (i ? ", " : "; slowest: ") + labels[times[i].second] + " " + seconds(times[i].first);
    }
    crux::progress::print_line(line);
}
// L3 (D639): builds the `cruxc --test` binary of the entry package, lists its tests, filters
// by `UnitTestOptions`, and runs parallelizable tests across worker threads (default: host core
// count) followed by `@test::serial` tests on one worker; a panic ends that child process, which
// continues with the remaining indices of its batch. Nonzero = build failure (emitted;
// `report.unit_ran` false) or failed test (emitted only with `opts.emit_failure`).
template <class Compile>
int run_unit_tests(Report& report, Compile& compile, bool& unit_tests, const fs::path& build_root,
                   bool release, const UnitTestOptions& opts) {
    const auto& entry = report.graph->packages.at(report.graph->entry);
    const auto binary = build_root / (release ? "release" : "dev") / "tests" /
                        (entry.name + "-tests" + executable_suffix);
    unit_tests = true;
    const int built = compile(*report.graph, binary);
    unit_tests = false;
    if (built) {
        report.emit(built);
        return built;
    }
    if (!report.json && report.compiler) {
        relay(std::cout, report.compiler->out);
        relay(std::cerr, report.compiler->err);
    }
    report.compiler.reset();
    report.unit_ran = true;
    const auto listing =
        crux::capture_process({binary.string(), "--crux-test-list"}, program_output_limit);
    if (listing.exit_code) {
        throw cp::Error("PKG0010", "test binary did not list its tests: " + listing.err);
    }
    std::vector<UnitTestResult> all;
    std::istringstream lines(listing.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto first = line.find('\t');
        const auto second = first == std::string::npos ? first : line.find('\t', first + 1);
        if (second == std::string::npos) {
            throw cp::Error("PKG0010", "test binary listed a malformed line");
        }
        const auto third = line.find('\t', second + 1);
        const auto panics = line.substr(first + 1, second - first - 1);
        const auto name = third == std::string::npos ? line.substr(second + 1)
                                                     : line.substr(second + 1, third - second - 1);
        bool serial = false;
        std::vector<std::string> tags;
        if (third != std::string::npos) {
            const auto meta = line.substr(third + 1);
            for (size_t pos = 0; pos <= meta.size();) {
                const auto comma = std::min(meta.find(',', pos), meta.size());
                const auto item = meta.substr(pos, comma - pos);
                if (item == "@serial") {
                    serial = true;
                } else if (!item.empty()) {
                    tags.push_back(item);
                }
                pos = comma + 1;
            }
        }
        all.push_back({line.substr(0, first), name, panics == "-" ? std::string() : panics, "", "",
                       "", "", serial, std::move(tags)});
    }
    const auto matches_filter = [&](const UnitTestResult& test) -> bool {
        const std::string full = test.module + "::" + test.name;
        if (full.find(opts.filter) == std::string::npos) {
            return false;
        }
        for (const auto& excluded : opts.excludes) {
            if (full.find(excluded) != std::string::npos) {
                return false;
            }
        }
        auto has_tag = [&](const std::string& wanted) {
            return std::find(test.tags.begin(), test.tags.end(), wanted) != test.tags.end();
        };
        if (!opts.include_tags.empty() &&
            std::none_of(opts.include_tags.begin(), opts.include_tags.end(), has_tag)) {
            return false;
        }
        if (std::any_of(opts.exclude_tags.begin(), opts.exclude_tags.end(), has_tag)) {
            return false;
        }
        return true;
    };
    std::vector<size_t> pending, parallel_pending, serial_pending;
    for (size_t i = 0; i < all.size(); ++i) {
        if (matches_filter(all[i])) {
            pending.push_back(i);
            (all[i].serial ? serial_pending : parallel_pending).push_back(i);
        } else {
            ++report.unit_filtered;
        }
    }
    const auto start = std::chrono::steady_clock::now();
    std::vector<bool> done(all.size());
    std::vector<size_t> print_order;
    print_order.reserve(parallel_pending.size() + serial_pending.size());
    print_order.insert(print_order.end(), parallel_pending.begin(), parallel_pending.end());
    print_order.insert(print_order.end(), serial_pending.begin(), serial_pending.end());
    std::vector<std::string> rendered(all.size());
    size_t next_to_print = 0;
    using Clock = std::chrono::steady_clock;
    const bool live = crux::progress::enabled();
    std::vector<std::string> labels;
    std::vector<std::optional<Clock::time_point>> began, ended;
    if (live) {
        labels.reserve(all.size());
        for (const auto& test : all) {
            labels.push_back(test.module + "::" + test.name);
        }
        began.resize(all.size());
        ended.resize(all.size());
    }
    std::optional<crux::progress::Scope> stage;
    if (live) {
        stage.emplace(crux::progress::Stage::tests, pending.size());
    }
    std::mutex io_mu;
    const auto print_result = [&](const std::string& text) {
        const crux::progress::Hold hold;
        std::cout << text;
        std::cout.flush();
    };
    const auto flush_ordered = [&] {
        while (next_to_print < print_order.size() && done[print_order[next_to_print]]) {
            const size_t idx = print_order[next_to_print++];
            if (!rendered[idx].empty()) {
                print_result(rendered[idx]);
                rendered[idx].clear();
            }
        }
    };
    const auto finish = [&](size_t index, bool returned, const std::string& panic,
                            bool ended_in_watch) {
        auto& test = all[index];
        const bool expected = test.expected_panic.empty() ? returned : panic == test.expected_panic;
        test.status = expected ? "pass" : "fail";
        if (!expected) {
            test.message = test.expected_panic.empty()
                               ? (panic.empty() ? "the test process ended" : "panicked " + panic)
                           : returned ? "expected panic " + test.expected_panic + ", test returned"
                                      : "expected panic " + test.expected_panic + ", got " +
                                            (panic.empty() ? "an abnormal exit" : panic);
        }
        std::lock_guard<std::mutex> lock(io_mu);
        done[index] = true;
        if (live) {
            if (!expected) {
                crux::progress::add(crux::progress::state.failed);
            }
            if (!ended_in_watch) {
                crux::progress::advance();
            }
        }
        if (!report.json && !(report.quiet && expected)) {
            const auto p = crux::ansi_palette(report.color);
            const std::string status_label =
                expected ? (std::string(p.green_bold) + "ok" + std::string(p.reset))
                         : (std::string(p.red_bold) + "FAILED" + std::string(p.reset));
            rendered[index] = "test " + test.module + "::" + test.name + " ... " + status_label +
                              '\n' +
                              (expected ? std::string() : "  " + test.message + '\n' + test.err);
        }
        flush_ordered();
    };
    // L-3 (D1049): `std::test::skip(reason)` printed `crux-test-skip <reason>` and exited 77.
    const auto skipped = [&](size_t index, const std::string& reason) {
        auto& test = all[index];
        test.status = "skipped";
        test.message = reason;
        std::lock_guard<std::mutex> lock(io_mu);
        done[index] = true;
        if (live) {
            crux::progress::add(crux::progress::state.skipped);
            crux::progress::advance();
        }
        if (!report.json && !report.quiet) {
            const auto p = crux::ansi_palette(report.color);
            rendered[index] = "test " + test.module + "::" + test.name + " ... " +
                              std::string(p.yellow_bold) + "skipped" + std::string(p.reset) +
                              (reason.empty() ? std::string() : ": " + reason) + '\n';
        }
        flush_ordered();
    };
    constexpr int skip_status = 77;
    // P2 a1: one run's argv stays under the Windows command-line limit (32767 UTF-16 units,
    // quotes included), so a package with thousands of tests runs them in batches.
    constexpr size_t test_run_command_limit = 16384;
    const auto run_slice = [&](const std::vector<size_t>& items, size_t slice_begin,
                               size_t slice_end) {
        size_t pos = slice_begin;
        std::string partial_line;
        const std::function<void(std::string_view)> watch = [&](std::string_view chunk) {
            for (const char c : chunk) {
                if (c != '\n') {
                    if (partial_line.size() < 64) { // markers are short; longer lines are output
                        partial_line += c;
                    }
                    continue;
                }
                std::string_view line(partial_line);
                if (line.ends_with('\r')) {
                    line.remove_suffix(1);
                }
                const bool begin = line.starts_with("crux-test-begin ");
                if (begin || line.starts_with("crux-test-end ")) {
                    const auto digits = line.substr(begin ? 16 : 14);
                    const auto index = crux::parse_count(std::string(digits));
                    if (index && *index < all.size()) {
                        (begin ? began : ended)[*index] = Clock::now();
                        std::lock_guard<std::mutex> lock(io_mu);
                        if (begin) {
                            crux::progress::working_on(&labels[*index]);
                        } else {
                            crux::progress::advance();
                        }
                    }
                }
                partial_line.clear();
            }
        };
        while (pos < slice_end) {
            partial_line.clear();
            std::vector<std::string> run{binary.string(), "--crux-test-run"};
            size_t length = binary.string().size() + 20;
            size_t batch_end = pos;
            for (; batch_end < slice_end; ++batch_end) {
                auto index = std::to_string(items[batch_end]);
                if (batch_end > pos && length + index.size() + 3 > test_run_command_limit) {
                    break;
                }
                length += index.size() + 3; // quotes + separator
                run.push_back(std::move(index));
            }
            auto result =
                crux::capture_process(run, program_output_limit, false, 0, nullptr, nullptr,
                                      nullptr, live ? &watch : nullptr, false, true);
            const auto run_ended = Clock::now();
            std::optional<size_t> current;
            std::optional<std::string> skip_reason; // of `current`
            std::string output;
            std::istringstream stream(result.out);
            for (std::string line; std::getline(stream, line);) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.starts_with("crux-test-begin ") || line.starts_with("crux-test-end ")) {
                    const bool begin = line.starts_with("crux-test-begin ");
                    const auto index = std::stoull(line.substr(begin ? 16 : 14));
                    if (begin) {
                        current = index;
                        skip_reason.reset();
                        output.clear();
                    } else if (current == index && index < all.size()) {
                        while (!output.empty() && output.back() == '\n') {
                            output.pop_back();
                        }
                        all[index].out = output.empty() ? output : output + '\n';
                        finish(index, true, "", true);
                        current.reset();
                        ++pos;
                    }
                    continue;
                }
                if (current && line.starts_with("crux-test-skip ")) {
                    skip_reason = line.substr(15);
                    continue;
                }
                if (current) {
                    output += line + '\n';
                }
            }
            if (live && current && !ended[*current]) {
                ended[*current] = run_ended; // a skip or a panic ends the run inside the test
            }
            if (current && skip_reason && result.exit_code == skip_status) {
                while (!output.empty() && output.back() == '\n') {
                    output.pop_back();
                }
                all[*current].out = output.empty() ? output : output + '\n';
                skipped(*current, *skip_reason);
                ++pos;
                continue;
            }
            if (!current) {
                if (pos == batch_end && pos < slice_end) {
                    continue; // this batch ran to the end: start the next one
                }
                if (pos < slice_end) {
                    // Ended between tests (not a panic inside one): every remaining test fails.
                    for (; pos < slice_end; ++pos) {
                        all[items[pos]].err = result.err;
                        finish(items[pos], false, "", false);
                    }
                }
                break;
            }
            // The process died inside `*current`: the panic line is `file:line:col: Pxxxx: ...`.
            std::string err = result.err;
            if (err.find("crux-frame ") != std::string::npos) {
                std::string warning;
                try {
                    err = cp::symbolize_log(binary, err, warning);
                } catch (const std::exception& error) {
                    warning = error.what();
                }
            }
            std::string panic;
            for (size_t at = err.find(": P"); at != std::string::npos;
                 at = err.find(": P", at + 1)) {
                const auto code = err.substr(at + 2, 6);
                if (code.size() == 6 && code[5] == ':' &&
                    std::all_of(code.begin() + 1, code.begin() + 5,
                                [](char c) { return c >= '0' && c <= '9'; })) {
                    panic = code.substr(0, 5);
                    break;
                }
            }
            while (!output.empty() && output.back() == '\n') {
                output.pop_back();
            }
            all[*current].out = output.empty() ? output : output + '\n';
            all[*current].err = err;
            finish(*current, false, panic, false);
            ++pos;
        }
    };
    const size_t workers = opts.jobs > 0
                               ? std::min(opts.jobs, std::max<size_t>(1, parallel_pending.size()))
                               : crux::default_workers(parallel_pending.size());
    if (!parallel_pending.empty()) {
        if (workers <= 1) {
            run_slice(parallel_pending, 0, parallel_pending.size());
        } else {
            const size_t chunk = std::clamp<size_t>(parallel_pending.size() / (workers * 4), 1, 32);
            const size_t chunk_count = (parallel_pending.size() + chunk - 1) / chunk;
            const auto escaped = crux::run_pool(workers, chunk_count, [&](size_t chunk_idx) {
                const size_t begin = chunk_idx * chunk;
                const size_t end = std::min(begin + chunk, parallel_pending.size());
                run_slice(parallel_pending, begin, end);
                return true;
            });
            for (const auto& error : escaped) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
        }
    }
    if (!serial_pending.empty()) {
        run_slice(serial_pending, 0, serial_pending.size());
    }
    report.unit_tests.reserve(pending.size());
    for (const size_t index : pending) {
        report.unit_tests.push_back(std::move(all[index]));
    }
    report.phases.push_back({"unit_tests", elapsed(start), std::nullopt});
    size_t failed = 0, skips = 0;
    for (const auto& test : report.unit_tests) {
        failed += test.status == "fail" ? 1 : 0;
        skips += test.status == "skipped" ? 1 : 0;
    }
    if (live) {
        crux::progress::reset_counts(pending.size(), report.unit_tests.size());
        stage.reset(); // the plain `progress: tests` line, before the summary
        print_test_summary(report.unit_tests.size() - failed - skips, failed, skips,
                           Clock::now() - start, pending, labels, began, ended);
    }
    if (!report.json) {
        const auto p = crux::ansi_palette(report.color);
        const std::string summary_status =
            failed ? (std::string(p.red_bold) + "FAILED" + std::string(p.reset))
                   : (std::string(p.green_bold) + "ok" + std::string(p.reset));
        std::cout << "test result: " << summary_status << ". "
                  << report.unit_tests.size() - failed - skips << " passed; " << failed
                  << " failed; " << skips << " skipped; " << report.unit_filtered
                  << " filtered out\n";
    }
    if (failed) {
        if (opts.emit_failure) {
            report.emit(1, "PKG0010", std::to_string(failed) + " test(s) failed");
        }
        return 1;
    }
    return 0;
}
struct BenchEntry {
    std::string module, name;
    size_t index = 0;
};
struct BenchSampleRun {
    std::vector<double> ns_per_iter;
    uint64_t iters = 0, total_wall_ns = 0, total_cpu_ns = 0, bytes_per_iter = 0;
};
std::vector<BenchEntry> list_bench_entries(const fs::path& binary) {
    const auto listing =
        crux::capture_process({binary.string(), "--crux-bench-list"}, program_output_limit);
    if (listing.exit_code) {
        throw cp::Error("PKG0010", "bench binary did not list its benches: " + listing.err);
    }
    std::vector<BenchEntry> entries;
    std::istringstream lines(listing.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const auto tab = line.find('\t');
        if (tab == std::string::npos) {
            throw cp::Error("PKG0010", "bench binary listed a malformed line");
        }
        entries.push_back({line.substr(0, tab), line.substr(tab + 1), entries.size()});
    }
    return entries;
}
BenchSampleRun run_bench_process(const fs::path& binary, size_t index, size_t warmup_ms,
                                 size_t samples) {
    auto res = crux::capture_process(
        {binary.string(), "--crux-bench-run", std::to_string(index), "--warmup-ms",
         std::to_string(warmup_ms), "--samples", std::to_string(samples)},
        program_output_limit, false, 0, nullptr, nullptr, nullptr, nullptr, false, true);
    if (res.exit_code != 0) {
        throw cp::Error("PKG0010", "bench #" + std::to_string(index) + " failed: " + res.err);
    }
    BenchSampleRun out;
    std::istringstream lines(res.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.starts_with("crux-bench-sample ")) {
            std::istringstream ls(line.substr(18));
            size_t idx = 0;
            uint64_t iters = 0, wall = 0;
            if (ls >> idx >> iters >> wall && idx == index && iters > 0) {
                out.iters = iters;
                out.total_wall_ns += wall;
                out.ns_per_iter.push_back(static_cast<double>(wall) / static_cast<double>(iters));
            }
        } else if (line.starts_with("crux-bench-end ")) {
            std::istringstream ls(line.substr(15));
            size_t idx = 0;
            uint64_t cpu = 0, bpi = 0;
            if (ls >> idx >> cpu >> bpi && idx == index) {
                out.total_cpu_ns = cpu;
                out.bytes_per_iter = bpi;
            }
        }
    }
    if (out.ns_per_iter.empty()) {
        throw cp::Error("PKG0010", "bench #" + std::to_string(index) + " produced no samples");
    }
    return out;
}
double bench_median(std::vector<double> vals) {
    std::sort(vals.begin(), vals.end());
    const size_t n = vals.size();
    return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}
template <class Compile>
int run_benchmarks(Report& report, Compile& compile, bool& bench_build, const fs::path& build_root,
                   bool release, const std::string& filter, const fs::path& save_path,
                   const fs::path& ab_path, const std::optional<double>& max_ratio) {
    const auto& entry = report.graph->packages.at(report.graph->entry);
    const auto binary = build_root / (release ? "release" : "dev") / "bench" /
                        (entry.name + "-bench" + executable_suffix);
    bench_build = true;
    const int built = compile(*report.graph, binary);
    bench_build = false;
    if (built) {
        report.emit(built);
        return built;
    }
    if (!report.json && report.compiler) {
        relay(std::cout, report.compiler->out);
        relay(std::cerr, report.compiler->err);
    }
    report.compiler.reset();
    const auto all = list_bench_entries(binary);
    std::vector<BenchEntry> pending;
    for (const auto& e : all) {
        if (filter.empty() || (e.module + "::" + e.name).find(filter) != std::string::npos) {
            pending.push_back(e);
        }
    }
    std::vector<BenchEntry> ab_entries;
    if (!ab_path.empty()) {
        if (!fs::exists(ab_path)) {
            throw cp::Error("PKG0001", "--ab binary not found: " + ab_path.string());
        }
        ab_entries = list_bench_entries(ab_path);
    }
    report.bench_ran = true;
    bool ratio_exceeded = false;
    for (const auto& b : pending) {
        const auto run = run_bench_process(binary, b.index, 300, 25);
        std::vector<double> sorted = run.ns_per_iter;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        const double med = (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
        const size_t p95_idx = std::min(n - 1, (n * 95) / 100);
        const double p95 = sorted[p95_idx];
        const double min_v = sorted.front();
        std::vector<double> abs_dev;
        abs_dev.reserve(n);
        for (double x : sorted) {
            abs_dev.push_back(x >= med ? x - med : med - x);
        }
        const double mad = bench_median(std::move(abs_dev));
        const double cw = run.total_wall_ns > 0 ? static_cast<double>(run.total_cpu_ns) /
                                                      static_cast<double>(run.total_wall_ns)
                                                : 1.0;
        std::optional<double> mbps;
        if (run.bytes_per_iter > 0 && med > 0.0) {
            mbps = (static_cast<double>(run.bytes_per_iter) * 1000.0) / med;
        }
        BenchCaseResult row{b.module, b.name, n, run.iters, med, p95, min_v, mad, cw, mbps};
        if (cw < 0.9 && !report.json) {
            std::cerr << "crux: warning: bench " << b.module << "::" << b.name
                      << " cpu/wall = " << cw << " (< 0.9, possible machine contention)\n";
        }
        if (!ab_path.empty()) {
            const BenchEntry* other = nullptr;
            for (const auto& candidate : ab_entries) {
                if (candidate.module == b.module && candidate.name == b.name) {
                    other = &candidate;
                    break;
                }
            }
            if (!other) {
                for (const auto& candidate : ab_entries) {
                    if (candidate.name == b.name) {
                        other = &candidate;
                        break;
                    }
                }
            }
            if (!other) {
                throw cp::Error("PKG0010", "--ab binary has no matching bench '" + b.module +
                                               "::" + b.name + "'");
            }
            constexpr size_t rounds = 10;
            std::vector<double> ratios;
            ratios.reserve(rounds);
            for (size_t r = 0; r < rounds; ++r) {
                BenchSampleRun sa, sb;
                if ((r & 1) == 0) {
                    sa = run_bench_process(binary, b.index, 80, 5);
                    sb = run_bench_process(ab_path, other->index, 80, 5);
                } else {
                    sb = run_bench_process(ab_path, other->index, 80, 5);
                    sa = run_bench_process(binary, b.index, 80, 5);
                }
                const double ma = bench_median(sa.ns_per_iter);
                const double mb = bench_median(sb.ns_per_iter);
                if (mb > 0.0) {
                    ratios.push_back(ma / mb);
                }
            }
            if (!ratios.empty()) {
                std::sort(ratios.begin(), ratios.end());
                row.ratio_min = ratios.front();
                row.ratio_max = ratios.back();
                const size_t rn = ratios.size();
                row.ratio_median =
                    (rn % 2 == 1) ? ratios[rn / 2] : 0.5 * (ratios[rn / 2 - 1] + ratios[rn / 2]);
                if (max_ratio && *row.ratio_median > *max_ratio) {
                    ratio_exceeded = true;
                }
            }
        }
        if (!report.json) {
            std::cout << "bench " << row.module << "::" << row.name << " ... " << row.median_ns
                      << " ns/iter (p95=" << row.p95_ns << ", min=" << row.min_ns
                      << ", mad=" << row.mad_ns << ", cpu/wall=" << row.cpu_wall_ratio << ")";
            if (row.mb_per_sec) {
                std::cout << " [" << *row.mb_per_sec << " MB/s]";
            }
            if (row.ratio_median) {
                std::cout << " [A/B median=" << *row.ratio_median << "x, range=" << *row.ratio_min
                          << ".." << *row.ratio_max << "x]";
            }
            std::cout << '\n';
        }
        report.bench_cases.push_back(std::move(row));
    }
    if (!save_path.empty()) {
        std::ostringstream saved;
        saved << "{\"bench_cases\":[";
        for (size_t i = 0; i < report.bench_cases.size(); ++i) {
            const auto& b = report.bench_cases[i];
            if (i) {
                saved << ',';
            }
            saved << "{\"module\":" << crux::json_string(b.module)
                  << ",\"name\":" << crux::json_string(b.name) << ",\"samples\":" << b.samples
                  << ",\"iters_per_sample\":" << b.iters_per_sample
                  << ",\"median_ns\":" << b.median_ns << ",\"p95_ns\":" << b.p95_ns
                  << ",\"min_ns\":" << b.min_ns << ",\"mad_ns\":" << b.mad_ns
                  << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio << '}';
        }
        saved << "]}\n";
        crux::write_file(save_path, saved.str());
    }
    if (ratio_exceeded) {
        report.emit(1, "PKG0010", "benchmark A/B median ratio exceeded --max-ratio");
        return 1;
    }
    report.emit(0);
    return 0;
}
double elapsed(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}
std::string format_bytes(uintmax_t bytes) {
    if (bytes < 1024) {
        return std::to_string(bytes) + " B";
    }
    if (bytes < uintmax_t{1024} * 1024) {
        const auto tenths = (bytes * 10) / 1024;
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " KiB";
    }
    const auto tenths = (bytes * 10) / (uintmax_t{1024} * 1024);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MiB";
}
fs::path resolve_build_root(const fs::path& root, const std::string& cli_build_dir,
                            const std::optional<fs::path>& manifest_build_dir) {
    if (!cli_build_dir.empty()) {
        return fs::absolute(cli_build_dir).lexically_normal();
    }
    if (const auto env_build = crux::clynx_env("BUILD_DIR"); env_build && !env_build->empty()) {
        return fs::absolute(*env_build).lexically_normal();
    }
    if (manifest_build_dir && !manifest_build_dir->empty()) {
        return *manifest_build_dir;
    }
    return root / cp::state_dir_name(root) / "build";
}
fs::path find_compiler_binary() {
    if (const auto configured = crux::clynx_env("COMPILER"); configured && !configured->empty()) {
        // Keep the checked path when spawning. A bare executable name would
        // trigger a second search in CreateProcessW.
        const fs::path path = fs::absolute(*configured);
        if (fs::is_regular_file(path)) {
            return path;
        }
        throw cp::Error("PKG0002",
                        configured->c_str() + std::string(" is missing; check CLYNX_COMPILER"));
    }
    const auto dir = crux::executable_path().parent_path();
    const bool legacy = crux::invoked_as_legacy_crux();
    fs::path primary = dir / (std::string(legacy ? "cruxc" : "clynxc") + executable_suffix);
    if (fs::is_regular_file(primary)) {
        return primary;
    }
    const fs::path secondary = dir / (std::string(legacy ? "clynxc" : "cruxc") + executable_suffix);
    if (fs::is_regular_file(secondary)) {
        return secondary;
    }
    throw cp::Error("PKG0002", std::string(crux::invoked_brand_compiler()) +
                                   " is missing; install both executables from the same " +
                                   (legacy ? "Crux" : "Clynx") + " toolchain");
}
bool verified_sibling(const fs::path& compiler) {
    const auto dir = crux::executable_path().parent_path();
    return (crux::same_path(compiler, dir / (std::string("cruxc") + executable_suffix)) ||
            crux::same_path(compiler, dir / (std::string("clynxc") + executable_suffix))) &&
           crux::compiler_has_identity(compiler, CRUX_BUILD_ID);
}
void warn_if_legacy_cli(bool json, bool quiet) {
    static std::atomic<bool> warned{false};
    if (!json && !quiet && crux::should_warn_legacy_binary() && !warned.exchange(true)) {
        std::cerr << "warning: 'crux' is deprecated; use 'clynx' instead (run 'clynx migrate' "
                     "to update project files; set CLYNX_NO_DEPRECATION_WARNINGS=1 to silence)\n";
    }
}
int run_clean_command(const fs::path& manifest, const std::string& cli_build_dir,
                      const Report& report) {
    const auto root = cp::discover(manifest);
    size_t removed_files = 0;
    size_t removed_dirs = 0;
    uintmax_t removed_bytes = 0;
    const auto remove_dir_tree = [&](const fs::path& full) {
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(
                 full, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            std::error_code f_ec;
            if (entry.is_regular_file(f_ec) && !f_ec) {
                ++removed_files;
                const auto sz = fs::file_size(entry.path(), f_ec);
                if (!f_ec) {
                    removed_bytes += sz;
                }
            }
        }
        std::error_code rm_ec;
        fs::remove_all(full, rm_ec);
        if (rm_ec) {
            throw cp::Error("PKG0002", "cannot remove " + full.string() + ": " + rm_ec.message());
        }
        ++removed_dirs;
    };
    const auto clean_dir = [&](const fs::path& rel) {
        std::error_code ec;
        const auto full = root / rel;
        const auto status = fs::symlink_status(full, ec);
        if (ec || status.type() == fs::file_type::not_found) {
            return;
        }
        if (rel.has_parent_path()) {
            crux::require_no_links(root, rel.parent_path(), "clean artifact parent");
        }
        if (status.type() != fs::file_type::directory) {
            return;
        }
        remove_dir_tree(full);
    };
    const auto env_build = crux::clynx_env("BUILD_DIR");
    const bool cli_or_env_build = !cli_build_dir.empty() || (env_build && !env_build->empty());
    const auto state_dir = cp::state_dir_name(root);
    const auto effective_build_root = resolve_build_root(
        root, cli_build_dir, cli_or_env_build ? std::nullopt : cp::configured_build_dir(root));
    clean_dir(".clynx");
    clean_dir(".crux");
    clean_dir(fs::path("target") / "fuzz");
    clean_dir(fs::path("build") / "doc");
    if (!crux::same_path(effective_build_root, root / state_dir / "build") &&
        !crux::same_path(effective_build_root, root / state_dir) &&
        !crux::same_path(effective_build_root, root / ".clynx/build") &&
        !crux::same_path(effective_build_root, root / ".crux/build")) {
        std::error_code ec;
        const auto status = fs::symlink_status(effective_build_root, ec);
        if (!ec && status.type() != fs::file_type::not_found) {
            if (status.type() == fs::file_type::symlink) {
                throw cp::Error("PKG0003", "refusing to clean symlink build directory: " +
                                               effective_build_root.string());
            }
            if (status.type() == fs::file_type::directory) {
                std::error_code canon_ec;
                const auto canon_target = fs::weakly_canonical(effective_build_root, canon_ec);
                const auto rel_to_target = root.lexically_relative(canon_target);
                const bool is_ancestor_of_root = !rel_to_target.empty() &&
                                                 !rel_to_target.is_absolute() &&
                                                 *rel_to_target.begin() != "..";
                if (canon_ec || canon_target.empty() || crux::same_path(canon_target, root) ||
                    crux::same_path(canon_target, canon_target.root_path()) ||
                    crux::same_path(canon_target, root.root_path()) || is_ancestor_of_root) {
                    throw cp::Error("PKG0003", "refusing to clean unsafe build directory: " +
                                                   effective_build_root.string());
                }
                const auto inside = effective_build_root.lexically_relative(root);
                if (!inside.empty() && !inside.is_absolute() && *inside.begin() != "..") {
                    crux::require_no_links(root, inside, "clean build directory");
                }
                remove_dir_tree(effective_build_root);
            }
        }
    }
    for (const auto* parent : {"target", "build"}) {
        std::error_code ec;
        const auto p = root / parent;
        if (fs::symlink_status(p, ec).type() == fs::file_type::directory && fs::is_empty(p, ec) &&
            !ec) {
            fs::remove(p, ec);
        }
    }
    if (!report.json && !report.quiet) {
        const auto p = crux::ansi_palette(report.color);
        if (removed_files > 0 || removed_dirs > 0) {
            std::cerr << p.green_bold << "Cleaned" << p.reset << ' ' << removed_files
                      << " file(s) (" << format_bytes(removed_bytes) << ")\n";
        } else {
            std::cerr << "Nothing to clean\n";
        }
    }
    report.emit(0);
    return 0;
}
struct FixEdit {
    size_t start = 0;
    size_t end = 0;
    size_t line = 0;
    size_t column = 0;
    std::string replacement;
    std::string original_sha256;
    std::string code;
    std::string message;
};
int run_fix_command(const fs::path& root, const cp::Graph& graph,
                    const cp::FeatureSets& feature_sets,
                    const std::vector<std::string>& profile_chain,
                    const fs::path& custom_cache_root, bool custom_cache,
                    const crux::TargetDescription& selected, bool release, const std::string& cpu,
                    const std::vector<std::string>& target_features, const std::string& error_limit,
                    const std::string& borrow_scale, const std::string& priority_flag, bool dry_run,
                    const std::vector<std::pair<std::string, std::string>>& diag_environment,
                    Report& report) {
    const auto compiler = find_compiler_binary();
    const auto& entry = graph.packages.at(graph.entry);
    const auto state_dir = cp::state_dir_name(root);
    if (!custom_cache) {
        crux::require_no_links(root, fs::path(state_dir) / "compiler", "cache directory");
    }
    const auto cache_root = custom_cache ? custom_cache_root : (root / state_dir / "compiler");
    PlanFile plan(cp::source_plan(graph, feature_sets, profile_chain));
    std::vector<std::string> cmd{
        compiler.string(),  "check",        entry.entry.string(), "--source-plan",
        plan.path.string(), "--cache-root", cache_root.string(),  "--target",
        selected.name,      "--lint",       "--format",           "json"};
    if (release) {
        cmd.push_back("--release");
    }
    if (!cpu.empty()) {
        cmd.push_back("--cpu=" + cpu);
    }
    for (const auto& change : target_features) {
        cmd.push_back("--target-feature=" + change);
    }
    if (!error_limit.empty()) {
        cmd.insert(cmd.end(), {"--error-limit", error_limit});
    }
    if (!borrow_scale.empty()) {
        cmd.insert(cmd.end(), {"--borrow-work-scale", borrow_scale});
    }
    if (!priority_flag.empty()) {
        cmd.push_back("--priority=" + priority_flag);
    }
    const auto checked =
        crux::capture_process(cmd, SIZE_MAX, false, 0, nullptr, nullptr, &diag_environment);
    report.compiler = checked;

    const auto parsed = crux::lsp::parse_json(checked.out);
    const auto* status = parsed.string_at("status");
    const auto* diagnostics = parsed.get("diagnostics");
    if (!status || *status != "success" || !diagnostics || !diagnostics->is_array()) {
        if (!report.json && diagnostics && diagnostics->is_array()) {
            const auto p = crux::ansi_palette(report.color);
            for (const auto& diag : diagnostics->items()) {
                const auto* sev = diag.string_at("severity");
                if (!sev || *sev != "error") {
                    continue;
                }
                const auto* code = diag.string_at("code");
                const auto* msg = diag.string_at("message");
                const auto* span = diag.get("primary_span");
                const auto* file = span ? span->string_at("file") : nullptr;
                const auto line = span ? span->integer_at("start_line").value_or(0) : 0;
                const auto col = span ? span->integer_at("start_column").value_or(0) : 0;
                std::cerr << (file ? *file : std::string()) << ':' << line << ':' << col << ": "
                          << p.red_bold << "error " << (code ? *code : std::string()) << p.reset
                          << ": " << (msg ? *msg : std::string()) << '\n';
            }
        }
        // Clear compiler so Report::emit doesn't dump raw JSON to stdout in human mode.
        if (!report.json) {
            report.compiler.reset();
        }
        report.emit(1, "PKG0010", "cannot apply fixes while compilation errors exist");
        return 1;
    }

    const auto norm_root = fs::weakly_canonical(root);
    std::map<fs::path, std::vector<FixEdit>> by_file;
    for (const auto& diag : diagnostics->items()) {
        const auto* fixes = diag.get("fixes");
        if (!fixes || !fixes->is_array()) {
            continue;
        }
        const auto code = diag.string_at("code") ? *diag.string_at("code") : std::string();
        const auto msg = diag.string_at("message") ? *diag.string_at("message") : std::string();
        const auto* primary_span = diag.get("primary_span");
        const size_t primary_line = static_cast<size_t>(
            primary_span ? primary_span->integer_at("start_line").value_or(0) : 0);
        const size_t primary_col = static_cast<size_t>(
            primary_span ? primary_span->integer_at("start_column").value_or(0) : 0);
        for (const auto& fix : fixes->items()) {
            const auto* applicability = fix.string_at("applicability");
            if (applicability && *applicability != "machine_applicable") {
                continue;
            }
            const auto* edit_list = fix.get("edits");
            if (!edit_list || !edit_list->is_array()) {
                continue;
            }
            for (const auto& edit : edit_list->items()) {
                const auto* file = edit.string_at("file");
                const auto* repl = edit.string_at("replacement");
                const auto* orig_sha = edit.string_at("original_sha256");
                const auto start = edit.integer_at("start_byte");
                const auto end = edit.integer_at("end_byte");
                if (!file || !repl || !start || !end || *start < 0 || *end < *start) {
                    continue;
                }
                std::error_code ec;
                const auto abs_file = fs::weakly_canonical(fs::path(*file), ec);
                if (ec) {
                    continue;
                }
                const auto rel = abs_file.lexically_relative(norm_root);
                if (rel.empty() || *rel.begin() == "..") {
                    continue;
                }
                crux::require_no_links(root, rel, "fix target source");
                by_file[abs_file].push_back({static_cast<size_t>(*start), static_cast<size_t>(*end),
                                             primary_line, primary_col, *repl,
                                             orig_sha ? *orig_sha : std::string(), code, msg});
            }
        }
    }

    size_t total_fixes = 0;
    size_t modified_files = 0;
    const auto p = crux::ansi_palette(report.color);
    for (auto& [file_path, edits] : by_file) {
        const auto read = crux::read_bounded(file_path, crux::source_size_limit());
        if (read.status != crux::BoundedRead::Ok) {
            continue;
        }
        const std::string& text = read.text;
        const std::string file_sha = crux::sha256_hex(text);
        std::sort(edits.begin(), edits.end(), [](const FixEdit& a, const FixEdit& b) {
            return std::tie(a.start, a.end) < std::tie(b.start, b.end);
        });
        std::vector<FixEdit> kept;
        size_t last_end = 0;
        for (const auto& e : edits) {
            if (!e.original_sha256.empty() && e.original_sha256 != file_sha) {
                continue;
            }
            if (e.end > text.size() || e.start < last_end) {
                continue;
            }
            kept.push_back(e);
            last_end = e.end;
        }
        if (kept.empty()) {
            continue;
        }
        for (size_t i = 0; i < kept.size(); ++i) {
            if (!kept[i].replacement.empty()) {
                continue;
            }
            size_t line_start = kept[i].start;
            while (line_start > 0 && text[line_start - 1] != '\n') {
                --line_start;
            }
            bool blank_before = true;
            for (size_t k = line_start; k < kept[i].start; ++k) {
                if (text[k] != ' ' && text[k] != '\t') {
                    blank_before = false;
                    break;
                }
            }
            size_t line_end_pos = kept[i].end;
            while (line_end_pos < text.size() &&
                   (text[line_end_pos] == ' ' || text[line_end_pos] == '\t' ||
                    text[line_end_pos] == '\r')) {
                ++line_end_pos;
            }
            const bool own_line_after = line_end_pos == text.size() || text[line_end_pos] == '\n';
            if (blank_before && own_line_after) {
                const size_t new_end =
                    line_end_pos == text.size() ? line_end_pos : line_end_pos + 1;
                const bool ok_prev = i == 0 || line_start >= kept[i - 1].end;
                const bool ok_next = i + 1 == kept.size() || new_end <= kept[i + 1].start;
                if (ok_prev && ok_next) {
                    kept[i].start = line_start;
                    kept[i].end = new_end;
                }
            }
        }

        std::string updated = text;
        for (size_t i = kept.size(); i > 0; --i) {
            const auto& e = kept[i - 1];
            updated.replace(e.start, e.end - e.start, e.replacement);
        }
        if (updated != text) {
            total_fixes += kept.size();
            ++modified_files;
            const auto rel_str = file_path.lexically_relative(norm_root).generic_string();
            if (dry_run) {
                if (!report.json && !report.quiet) {
                    for (const auto& e : kept) {
                        std::cerr << p.cyan_bold << "would fix" << p.reset << ' ' << rel_str << ':'
                                  << e.line << ':' << e.column << ": [" << e.code << "] "
                                  << e.message << '\n';
                    }
                }
            } else {
                crux::replace_file(file_path, updated);
            }
        }
    }

    if (!report.json) {
        report.compiler.reset();
        if (!report.quiet) {
            if (dry_run) {
                std::cerr << p.cyan_bold << "Dry run:" << p.reset << " would apply " << total_fixes
                          << " fix(es) in " << modified_files << " file(s)\n";
            } else if (total_fixes > 0) {
                std::cerr << p.green_bold << "Fixed" << p.reset << ' ' << total_fixes
                          << " issue(s) in " << modified_files << " file(s)\n";
            } else {
                std::cerr << "No fixable issues found\n";
            }
        }
    }
    report.emit(0);
    return 0;
}
void help() {
    const std::string cli(crux::invoked_brand_cli());
    const std::string cc(crux::invoked_brand_compiler());
    const std::string title = crux::invoked_as_legacy_crux() ? "Crux" : "Clynx";
    std::cout
        << title << " project tool " CRUX_COMPILER_VERSION "\n"
        << "  " << cli << " new DIRECTORY [--lib]\n"
        << "  " << cli << " migrate [--dry-run] [--manifest-path PATH] [--format json]\n"
        << "  " << cli
        << " add ALIAS --path DIRECTORY | --git URL (--rev HASH | --tag TAG | --branch BRANCH | "
           "--version REQ) [--subdir DIR | --package PKG]\n"
        << "  " << cli << " update [ALIAS] [--manifest-path PATH] [--offline]\n"
        << "  " << cli
        << " fetch|check|build|run|test|plan [--manifest-path PATH] [--locked] [--offline]\n"
        << "  " << cli << " check [--lint] [--doc-check] [--test] [--deny-warnings]\n"
        << "  " << cli
        << " fix [--dry-run] [--manifest-path PATH] [--profile NAME] [--features A,B] "
           "[--release]\n"
        << "  " << cli << " clean [--manifest-path PATH] [--build-dir PATH]\n"
        << "  " << cli
        << " build|run [--release] [-o PATH] [--timings PATH.json] [-j N]  (codegen "
           "threads)\n"
        << "  " << cli
        << " build|run|test|bench|fuzz|clean [--build-dir PATH]  (override .clynx/build; "
           "env CLYNX_BUILD_DIR / CRUX_BUILD_DIR, or [build] dir)\n"
        << "  " << cli
        << " build|run [--copy-to PATH]  (copy built artifact and sidecars to DIR; or "
           "[build] copy_to)\n"
        << "  " << cli
        << " check|build|run [--deny-panic-from=SYM,..] [--panic-allowlist=FILE]  "
           "(export C fns that must not panic; default: [lib] deny-panic-from / "
           "panic-allowlist)\n"
        << "  " << cli
        << " check|build|run|test [--profile NAME] [--features A,B] "
           "[--no-default-features] [--all-features]  ([features], [profile.<name>] inherits)\n"
        << "  " << cli
        << " check|build|run|test [--error-limit N]  (per-file parser errors, 0 = "
           "unlimited)\n"
        << "  " << cli
        << " check|build|run|test [--borrow-work-scale N]  (borrow-check work budget per "
           "function x N, 0 = unlimited)\n"
        << "  " << cli
        << " build|run|test [--no-incremental]  (read no build cache: a clean-equivalent "
           "build; env CLYNX_NO_INCREMENTAL=1)\n"
        << "  " << cli
        << " check|build|run|test|bench|fuzz|doc [--cache-dir PATH]  (override "
           ".clynx/compiler and c-source cache root; env CLYNX_CACHE_DIR / CRUX_CACHE_DIR)\n"
        << "  " << cli
        << " build|run|test [--verify-incremental]  (then a clean shadow build in a temp "
           "dir; a differing object / executable is an error with a repro dump)\n"
        << "  " << cli
        << " build|run|test [--explain-cache]  (print cache hit/miss reasons to stderr)\n"
        << "  " << cli
        << " build|run|test [--dev-shared-deps|--no-dev-shared-deps]  (opt-in O0 dev builds: "
           "cache unchanged stdlib + vendored C in a shared library; CLYNX_DEV_SHARED_DEPS=1|0)\n"
        << "  " << cli
        << " test [FILTER] [--exclude FILTER]... [--tag TAG]... [--exclude-tag TAG]... "
           "[-j N] [--test-jobs N] [--fail-fast] [--release]  (`test` declarations run in "
           "parallel by default, then `@test::serial` tests and standalone tests/*.cx programs; "
           "zero means success; every test runs and each failure is summarized, --fail-fast "
           "stops at the first; FILTER / --exclude match a test's `module::name` or a program's "
           "file stem by substring, --tag skips the untagged programs)\n"
        << "  " << cli
        << " bench [FILTER] [--dev] [--ab OTHER_BIN] [--max-ratio R] [--save FILE] [--json]\n"
        << "  " << cli
        << " build|run|test [--debug[=none|lines|full]]  (debug info; bare = full; "
           "default: [profile.dev|release] debug, else dev full, release none)\n"
        << "  " << cli
        << " build|run|test [--opt-level=0|1|2|3]  (1 = fast-dev, 3 = O3; default: "
           "[profile.dev|release] opt-level, else dev 0, release 2)\n"
        << "  " << cli
        << " build|run|test [--lto=off|thin]  (default: [profile.dev|release] lto, else "
           "off)\n"
        << "  " << cli
        << " build|run|test [--sanitize=none|address]  (default: [profile.dev|release] "
           "sanitize, else none; "
        << cli << " capabilities lists the sets)\n"
        << "  " << cli
        << " fuzz MODULE::FN [--sanitize=fuzzer|address,fuzzer] [-- LIBFUZZER-ARGS]  "
           "(default address,fuzzer; corpus target/fuzz/MODULE.FN/corpus)\n"
        << "  " << cli
        << " bind-c --header H --module M --target T --out F  (C header -> Clynx "
           "bindings; "
        << cli << " bind-c --help)\n"
        << "  " << cli
        << " bind-c --vendor [--manifest-path PATH] [--target T]  ([c-import.*] outputs "
           "-> vendor/c-import, builds then need no libclang)\n"
        << "  " << cli
        << " symbolize EXE [LOG]  (panic trace -> function at file:line; LOG default "
           "stdin)\n"
        << "  " << cli
        << " explain CODE [--color=auto|always|never]  (explain a diagnostic code, e.g. "
           "E0202)\n"
        << "  " << cli << " doc [--out DIR] [--open]  (API doc site, default build/doc)\n"
        << "  " << cli
        << " fmt [FILE|DIR|@LIST]... [--check] [--config PATH]  (no operand = package)\n"
        << "  " << cli << " fmt --stdin --stdin-filepath PATH\n"
        << "  " << cli << " lsp [--stdio]  (language server over stdio; analysis only)\n"
        << "  " << cli << " capabilities [--format json]\n"
        << "  " << cc << " check|build FILE.cx  (direct standalone compiler)\n"
        << "  -q, --quiet / -v, --verbose  (suppress status output / print resolved config and "
           "commands)\n"
        << "  --color=auto|always|never / --diagnostic-style=auto|short|rich  (diagnostic output)\n"
        << "  --progress=auto|always|never  (build / run / test stage progress on stderr; default "
           "auto = a terminal only; CLYNX_PROGRESS)\n"
        << "  --priority=below-normal|normal|high  (OS scheduling priority; default below-normal "
           "on >2 CPUs: clears EcoQoS and lowers workers/linker, never the programs run / "
           "tested / benchmarked; normal leaves OS defaults "
           "untouched; high opts out of OS EcoQoS without altering an inherited lower priority "
           "class; CLYNX_PRIORITY)\n"
        << "Project machine reports embed compiler JSON as compiler_report_json; no human prose is "
           "parsed.\n";
}
// D70: the no-op check of `cruxc build` (src/noop.hpp, the same code cruxc runs first), run in
// this process with the request crux would pass: a hit spawns no compiler and reports what cruxc
// would have. Anything this cannot decide is a miss; cruxc then decides. Test-only:
// CRUX_INTERNAL_NOOP=spawn always spawns (the parity tests compare both decisions).
struct InProcessHit {
    crux::ProcessOutput output;
    fs::path executable;
};
std::optional<InProcessHit> noop_in_process(
    const fs::path& compiler, const std::string& plan_text, const fs::path& entry_source,
    const fs::path& cache_root, const fs::path& destination, const fs::path& timings_path,
    const std::string& option, const std::string& debug, const std::string& sanitize,
    const std::string& jobs, const std::string& borrow_scale, const crux::TargetDescription& target,
    bool json, const std::string& library, const std::string& header,
    const std::vector<std::string>& link_archives, bool link_cpp, const std::string& lto,
    const std::string& backend_key, bool dev_shared_deps, bool& checked_miss, bool explain_cache,
    std::string& explain_text) {
    checked_miss = false;
    explain_text.clear();
    try {
        if (crux::environment_value("CRUX_INTERNAL_NOOP") == std::optional<std::string>("spawn")) {
            return std::nullopt;
        }
        crux::NoopRequest request;
        request.toolchain = crux::noop_toolchain(compiler, CRUX_BUILD_ID);
        // As cruxc derives them from `build <entry> --source-plan P --cache-root C -o D`.
        request.source_path = fs::absolute(entry_source).lexically_normal().string();
        request.module_root = fs::path(request.source_path).parent_path();
        request.requested_output = fs::absolute(destination).lexically_normal();
        request.cache_root = cache_root;
        request.timings_path = timings_path;
        crux::Source diagnostics{"<source plan>", "", {}};
        const auto plan = crux::read_source_plan(diagnostics, "inputs.toml", &plan_text);
        request.source_plan = plan.get();
        request.target = &target;
        request.option = option;
        request.debug = debug;
        request.sanitize = sanitize;
        request.library = library;
        request.header = header;
        request.link_archives = link_archives;
        request.link_cpp = link_cpp;
        request.lto = lto;
        request.backend = backend_key;
        request.dev_shared_deps = dev_shared_deps;
        request.jobs = jobs.empty() ? 0 : crux::parse_count(jobs).value_or(0);
        if (!borrow_scale.empty()) {
            const auto scale = crux::parse_count(borrow_scale);
            if (!scale) {
                return std::nullopt;
            }
            request.borrow_work_scale = *scale;
        }
        if (!crux::noop_allowed(request)) {
            return std::nullopt;
        }
        crux::Timings timings;
        timings.origin = driver_start; // P2 a0: a hit's total_ms covers the driver too
        std::optional<crux::Digest> secret;
        std::optional<crux::BoundedRead> entry_read;
        const auto hit = crux::check_noop(request, timings, secret, entry_read,
                                          explain_cache ? &explain_text : nullptr);
        if (!hit) {
            checked_miss = true;
            return std::nullopt;
        }
        if (!timings_path.empty()) {
            crux::write_file(timings_path, timings.json(crux::llvm_library_mapped()));
        }
        auto [out, err] = crux::noop_hit_report(request, json, target.name, hit->output);
        if (explain_cache && !explain_text.empty()) {
            err += explain_text;
        }
#ifdef _WIN32
        // cruxc writes its report through text-mode stdout / stderr: captured, lines end CRLF.
        for (auto* text : {&out, &err}) {
            std::string translated;
            for (char c : *text) {
                if (c == '\n') {
                    translated += '\r';
                }
                translated += c;
            }
            *text = std::move(translated);
        }
#endif
        return InProcessHit{{0, std::move(out), std::move(err)}, hit->output};
    } catch (...) {
        return std::nullopt;
    }
}
} // namespace
int run_project(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "fmt") {
        return crux::run_formatter(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "explain") {
        return crux::run_explain(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "lsp") {
        return crux::lsp::run_language_server(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "bind-c" &&
        (argc < 3 || std::string_view(argv[2]) != "--vendor")) {
        // R6a.9 (D984): the only path that loads libclang (`--vendor` is a project command).
        return crux::bind_c::run_bind_c(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "symbolize") {
        // H1.6 (D85): `crux symbolize <exe> [<log>]` (log default stdin) -> symbolized log.
        if (argc < 3 || argc > 4) {
            std::cerr << "usage: crux symbolize <exe> [<log>]\n";
            return 2;
        }
        try {
            // H1.6b (D524): the log is bounded (file or stdin), read in chunks up to the cap.
            // Bytes in, bytes out: non-frame lines (CRLF included) pass through unchanged.
#ifdef _WIN32
            _setmode(_fileno(stdin), _O_BINARY);
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            std::string log;
            std::ifstream file;
            if (argc == 4) {
                file.open(argv[3], std::ios::binary);
                if (!file) {
                    throw std::runtime_error(std::string("cannot read ") + argv[3]);
                }
            }
            std::istream& in = argc == 4 ? static_cast<std::istream&>(file) : std::cin;
            std::array<char, 65536> chunk{};
            while (in) {
                in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                log.append(chunk.data(), static_cast<size_t>(in.gcount()));
                if (log.size() > cp::symbolize_limits::log) {
                    throw std::runtime_error(
                        "log over " + std::to_string(cp::symbolize_limits::log >> 20) + " MiB");
                }
            }
            std::string warning;
            std::cout << cp::symbolize_log(fs::path(argv[2]), log, warning);
            std::cout.flush();
            if (!warning.empty()) {
                std::cerr << "crux: warning: " << warning << '\n';
            }
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "crux: error: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc >= 2 && std::string_view(argv[1]) == "daemon") {
        try {
            const std::string sub = argc >= 3 ? std::string(argv[2]) : std::string();
            if (sub != "status" && sub != "stop" && sub != "start") {
                std::cerr << "usage: " << crux::invoked_brand_cli()
                          << " daemon start [--idle-timeout=N] [--max-rss-mib=M] | status "
                             "[--format json] | stop\n";
                return 1;
            }
            const auto compiler = find_compiler_binary();
            const bool sibling = verified_sibling(compiler);
            if (sub == "status") {
                bool json = false;
                for (int i = 3; i < argc; ++i) {
                    const std::string_view arg(argv[i]);
                    if ((arg == "--format" && i + 1 < argc &&
                         std::string_view(argv[i + 1]) == "json") ||
                        arg == "--json") {
                        json = true;
                    }
                }
                if (sibling) {
                    const auto workers = crux::daemon_query_all_status(CRUX_BUILD_ID, compiler);
                    if (json) {
                        std::cout << crux::format_daemon_status_json(
                            workers, CRUX_BUILD_ID,
                            crux::daemon_endpoint_address(CRUX_BUILD_ID, compiler));
                    } else {
                        std::cout << crux::format_daemon_status_human(workers);
                    }
                    return workers.empty() ? 1 : 0;
                }
                std::vector<std::string> cmd{compiler.string(), "--daemon-status"};
                for (int i = 3; i < argc; ++i) {
                    cmd.emplace_back(argv[i]);
                }
                const auto res = crux::capture_process(cmd);
                relay(std::cout, res.out);
                relay(std::cerr, res.err);
                return res.exit_code;
            }
            if (sub == "stop") {
                if (sibling) {
                    const uint32_t stopped = crux::daemon_request_stop_all(CRUX_BUILD_ID, compiler);
                    if (stopped == 0) {
                        std::cout << "Daemon not running\n";
                    } else if (stopped == 1) {
                        std::cout << "Daemon stopped\n";
                    } else {
                        std::cout << "Daemon stopped (" << stopped << " workers)\n";
                    }
                    return 0;
                }
                const auto res = crux::capture_process({compiler.string(), "--daemon-stop"});
                relay(std::cout, res.out);
                relay(std::cerr, res.err);
                return res.exit_code;
            }
            // `crux daemon start [--idle-timeout=N] [--max-rss-mib=M]`
            std::optional<uint64_t> idle_secs;
            std::optional<uint64_t> max_rss_mib;
            for (int i = 3; i < argc; ++i) {
                const std::string_view arg(argv[i]);
                if (arg.starts_with("--idle-timeout=")) {
                    idle_secs = crux::parse_count(std::string(arg.substr(15)));
                    if (!idle_secs) {
                        std::cerr << "crux: error: --idle-timeout takes a positive integer\n";
                        return 1;
                    }
                } else if (arg.starts_with("--max-rss-mib=")) {
                    max_rss_mib = crux::parse_count(std::string(arg.substr(14)));
                    if (!max_rss_mib) {
                        std::cerr << "crux: error: --max-rss-mib takes a positive integer\n";
                        return 1;
                    }
                } else {
                    std::cerr << "crux: error: unknown daemon start option: " << arg << '\n';
                    return 1;
                }
            }
            if (sibling) {
                if (!crux::daemon_start_detached(compiler, CRUX_BUILD_ID, idle_secs, max_rss_mib,
                                                 0)) {
                    std::cerr << "crux: error: compiler daemon did not become ready in time\n";
                    return 1;
                }
                const auto workers = crux::daemon_query_all_status(CRUX_BUILD_ID, compiler);
                std::cout << crux::format_daemon_status_human(workers);
                return 0;
            }
            // Unverified pair: use the selected compiler's own management CLI.
            auto check_running = [&]() {
                return crux::capture_process({compiler.string(), "--daemon-status"});
            };
            if (auto st = check_running(); st.exit_code == 0) {
                relay(std::cout, st.out);
                return 0;
            }
            if (!crux::daemon_spawn_server_process(compiler, idle_secs, max_rss_mib, 0)) {
                std::cerr << "crux: error: failed to start compiler daemon\n";
                return 1;
            }
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
            while (std::chrono::steady_clock::now() < deadline) {
                if (auto st = check_running(); st.exit_code == 0) {
                    relay(std::cout, st.out);
                    return 0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::cerr << "crux: error: compiler daemon did not become ready in time\n";
            return 1;
        } catch (const std::exception& error) {
            std::cerr << "crux: error: " << error.what() << '\n';
            return 1;
        }
    }
    const crux::progress::Session progress_session; // every exit clears the progress line
    Report report;
    report.command = argc > 1 ? argv[1] : "help";
    for (int i = 2; i < argc; ++i) {
        if ((i + 1 < argc && std::string_view(argv[i]) == "--format" &&
             std::string_view(argv[i + 1]) == "json") ||
            std::string_view(argv[i]) == "--json") {
            report.json = true;
        }
    }
    try {
        fs::path manifest = fs::current_path(), output, path, timings, doc_out;
        std::vector<std::string> positional, fuzz_arguments;
        bool release = false, library = false, open_site = false, passthrough = false;
        bool lint_check = false, doc_check = false, check_tests = false, deny_warnings = false,
             dry_run = false, quiet = false, verbose = false;
        std::string color_flag, diagnostic_style_flag;
        // R6a.9e slice 3 (D792): `crux bind-c --vendor` generates every [c-import.*] of the
        // root package and commits the outputs under vendor/c-import.
        bool vendor = false;
        // H5.3a slice 1: build profile + root package feature selection.
        std::string profile;
        std::vector<std::string> requested_features;
        bool no_default_features = false, all_features = false;
        // P2 b8 (TOOLCHAIN.md "Incremental builds"): passed to cruxc; either skips the driver's
        // own input-manifest no-op (CRUX_NO_INCREMENTAL is inherited and read by both).
        bool no_incremental = false;
        bool explain_cache = false;
        // `crux test --fail-fast`: stop at the first failing unit-test run or tests/*.cx program
        // (default: run them all, then summarize every failure).
        bool fail_fast = false;
        std::optional<bool> daemon_flag;
        // CRUX_VERIFY_INCREMENTAL is the flag's alias: it must also skip the in-process no-op, or
        // the stale no-op hit it exists to catch is never compared.
        const auto verify_environment = crux::clynx_env("VERIFY_INCREMENTAL").value_or("");
        bool verify_incremental = !verify_environment.empty() && verify_environment != "0";
        std::string target = host, error_limit, jobs, test_jobs_str, borrow_scale, debug, sanitize,
                    cache_dir, build_dir, copy_to;
        std::vector<std::string> test_excludes, test_include_tags, test_exclude_tags;
        std::string opt_level; // P2 a6 (D-P2.35): `--opt-level=0|1|2|3`; wins over the manifest
        std::string lto;       // R10.3: `--lto=off|thin`; wins over the manifest
        std::string backend;   // Phase 5A: `--backend=auto|fast|llvm`
        std::optional<bool>
            dev_shared_deps_flag; // Phase 8B: `--dev-shared-deps|--no-dev-shared-deps`
        std::string git_url, git_rev, git_tag, git_branch, git_version, git_subdir, git_package;
        bool has_git_url = false, has_git_rev = false, has_git_tag = false, has_git_branch = false,
             has_git_version = false, has_git_subdir = false, has_git_package = false;
        // RF2.d.5 (F-040): forwarded to cruxc; the flags win over `[lib]` deny-panic-from /
        // panic-allowlist.
        std::vector<std::string> deny_panic_from;
        fs::path panic_allowlist;
        // `--progress=auto|always|never` (progress.hpp): this driver's own line (`crux test`)
        // and, through CRUX_PROGRESS, cruxc's stages.
        std::string progress_flag;
        std::string priority_flag;
        fs::path bench_save, bench_ab;
        std::optional<double> bench_max_ratio;
        bool bench_dev = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (passthrough) {
                fuzz_arguments.push_back(arg);
                continue;
            }
            if (arg == "--") {
                // Slice 5e: the rest goes to the libFuzzer binary (`crux fuzz` only).
                passthrough = true;
                continue;
            }
            auto value = [&]() -> std::string {
                if (i + 1 == argc) {
                    throw cp::Error("PKG0001", "missing value after " + arg);
                }
                return argv[++i];
            };
            if (arg == "--format") {
                const auto format = value();
                if (format != "json" && format != "human") {
                    throw cp::Error("PKG0001", "supported formats are human and json");
                }
                report.json = format == "json";
            } else if (arg == "--json") {
                report.json = true;
            } else if (arg == "--dev") {
                bench_dev = true;
            } else if (arg == "--save") {
                bench_save = value();
            } else if (arg == "--ab") {
                bench_ab = value();
            } else if (arg == "--max-ratio") {
                const auto s_val = value();
                try {
                    size_t pos = 0;
                    const double r = std::stod(s_val, &pos);
                    if (pos != s_val.size() || !(r > 0.0)) {
                        throw cp::Error("PKG0001", "--max-ratio takes a positive number");
                    }
                    bench_max_ratio = r;
                } catch (const cp::Error&) {
                    throw;
                } catch (...) {
                    throw cp::Error("PKG0001", "--max-ratio takes a positive number");
                }
            } else if (arg == "--manifest-path") {
                manifest = value();
            } else if (arg == "--locked") {
                report.locked = true;
            } else if (arg == "--offline") {
                report.offline = true;
            } else if (arg == "--release") {
                release = true;
            } else if (arg == "--profile") {
                // H5.3a: dev, release or a root [profile.<name>] (resolved once the graph loads).
                profile = value();
                if (!crux::valid_build_name(profile)) {
                    throw cp::Error("PKG0001", "--profile takes a profile name");
                }
                if (profile == "release") {
                    release = true;
                }
            } else if (arg == "--features") {
                // H5.3a: comma-separated root package features (validated against [features]).
                std::string list = value();
                for (size_t at = 0; at <= list.size();) {
                    const auto comma = std::min(list.find(',', at), list.size());
                    requested_features.push_back(list.substr(at, comma - at));
                    if (!crux::valid_build_name(requested_features.back()) ||
                        requested_features.size() > crux::max_build_features) {
                        throw cp::Error("PKG0001", "--features takes comma-separated feature "
                                                   "names");
                    }
                    at = comma + 1;
                }
            } else if (arg == "--no-default-features") {
                no_default_features = true;
            } else if (arg == "--all-features") {
                all_features = true;
            } else if (arg == "--debug" || arg.starts_with("--debug=")) {
                // H1.3a: `--debug` = full; the flag wins over the manifest profile.
                debug = arg == "--debug" ? "full" : arg.substr(8);
                if (debug != "none" && debug != "lines" && debug != "full") {
                    throw cp::Error("PKG0001", "--debug takes none, lines or full");
                }
            } else if (arg.starts_with("--opt-level=")) {
                opt_level = arg.substr(12);
                if (opt_level != "0" && opt_level != "1" && opt_level != "2" && opt_level != "3") {
                    throw cp::Error("PKG0001", "--opt-level takes 0, 1, 2 or 3");
                }
            } else if (arg.starts_with("--lto=")) {
                lto = arg.substr(6);
                if (lto != "off" && lto != "thin") {
                    throw cp::Error("PKG0001", "--lto takes off or thin");
                }
            } else if (arg.starts_with("--backend=")) {
                backend = arg.substr(10);
                if (backend != "auto" && backend != "fast" && backend != "llvm") {
                    throw cp::Error("PKG0001", "--backend takes auto, fast or llvm");
                }
            } else if (arg.starts_with("--sanitize=")) {
                // H1.5 slice 5c (D515): a cruxc set name or `none` (off); wins over the
                // manifest profile. Which sets build is cruxc's call (E0816); value never echoed.
                const auto set = crux::sanitizer_set(std::string_view(arg).substr(11));
                if (!set && arg.substr(11) != "none") {
                    throw cp::Error("PKG0001",
                                    "--sanitize takes " + crux::sanitizer_choices(true, false));
                }
                sanitize = set ? *set : std::string("none");
            } else if (arg == "--vendor" && report.command == "bind-c" && i == 2) {
                vendor = true;
            } else if (arg.starts_with("--deny-panic-from=")) {
                for (size_t at = 18; at <= arg.size();) {
                    const auto comma = std::min(arg.find(',', at), arg.size());
                    auto symbol = arg.substr(at, comma - at);
                    at = comma + 1;
                    if (!cp::valid_c_symbol(symbol) ||
                        deny_panic_from.size() >= cp::max_panic_entries) {
                        throw cp::Error("PKG0001", "--deny-panic-from takes at most " +
                                                       std::to_string(cp::max_panic_entries) +
                                                       " comma-separated `export C fn` symbols");
                    }
                    if (std::find(deny_panic_from.begin(), deny_panic_from.end(), symbol) ==
                        deny_panic_from.end()) {
                        deny_panic_from.push_back(std::move(symbol));
                    }
                }
            } else if (arg.starts_with("--panic-allowlist=")) {
                if (arg.size() == 18) {
                    throw cp::Error("PKG0001", "--panic-allowlist takes a file");
                }
                panic_allowlist = fs::absolute(arg.substr(18));
            } else if (arg == "--lib") {
                library = true;
            } else if (arg == "--target") {
                target = value();
            } else if (arg == "--error-limit") {
                error_limit = value();
                if (!crux::parse_count(error_limit)) {
                    throw cp::Error("PKG0001",
                                    "--error-limit takes a decimal count (0 = unlimited)");
                }
            } else if (arg == "--no-incremental") {
                no_incremental = true;
            } else if (arg == "--explain-cache") {
                explain_cache = true;
            } else if (arg == "--fail-fast") {
                fail_fast = true;
            } else if (arg == "--daemon") {
                daemon_flag = true;
            } else if (arg == "--no-daemon") {
                daemon_flag = false;
            } else if (arg == "--dev-shared-deps") {
                dev_shared_deps_flag = true;
            } else if (arg == "--no-dev-shared-deps") {
                dev_shared_deps_flag = false;
            } else if (arg == "--verify-incremental") {
                verify_incremental = true;
            } else if (arg == "--borrow-work-scale") {
                borrow_scale = value();
                if (!crux::parse_count(borrow_scale)) {
                    throw cp::Error(
                        "PKG0001",
                        "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
                }
            } else if (arg == "-j") {
                jobs = value();
                const auto count = crux::parse_count(jobs);
                if (!count || *count == 0) {
                    throw cp::Error("PKG0001", "-j takes a positive decimal thread count");
                }
            } else if (arg == "--test-jobs" || arg.starts_with("--test-jobs=")) {
                test_jobs_str = arg == "--test-jobs" ? value() : arg.substr(12);
                const auto count = crux::parse_count(test_jobs_str);
                if (!count || *count == 0) {
                    throw cp::Error("PKG0001", "--test-jobs takes a positive decimal thread count");
                }
            } else if (arg == "--exclude" || arg.starts_with("--exclude=")) {
                const auto excluded = arg == "--exclude" ? value() : arg.substr(10);
                if (excluded.empty()) {
                    throw cp::Error("PKG0001", "--exclude takes a non-empty filter");
                }
                test_excludes.push_back(excluded);
            } else if (arg == "--tag" || arg.starts_with("--tag=") || arg == "--exclude-tag" ||
                       arg.starts_with("--exclude-tag=")) {
                const bool excluding = arg == "--exclude-tag" || arg.starts_with("--exclude-tag=");
                const auto eq = arg.find('=');
                const std::string raw = eq == std::string::npos ? value() : arg.substr(eq + 1);
                if (!excluding && report.command == "add") {
                    git_tag = raw;
                    has_git_tag = true;
                    continue;
                }
                if (raw.empty()) {
                    throw cp::Error("PKG0001", std::string(excluding ? "--exclude-tag" : "--tag") +
                                                   " takes comma-separated tag names");
                }
                auto& dest = excluding ? test_exclude_tags : test_include_tags;
                for (size_t at = 0; at <= raw.size();) {
                    const auto comma = std::min(raw.find(',', at), raw.size());
                    const auto tag = raw.substr(at, comma - at);
                    if (!valid_test_tag(tag)) {
                        throw cp::Error(
                            "PKG0001",
                            std::string(excluding ? "--exclude-tag" : "--tag") +
                                " takes comma-separated tags (1-64 ASCII a-z, A-Z, 0-9, _, ., -)");
                    }
                    dest.push_back(tag);
                    at = comma + 1;
                }
            } else if (arg == "-o") {
                output = value();
            } else if (arg == "--cache-dir") {
                cache_dir = value();
                if (cache_dir.empty()) {
                    throw cp::Error("PKG0001", "--cache-dir takes a directory");
                }
            } else if (arg == "--build-dir" || arg.starts_with("--build-dir=")) {
                build_dir = arg == "--build-dir" ? value() : arg.substr(12);
                if (build_dir.empty()) {
                    throw cp::Error("PKG0001", "--build-dir takes a directory");
                }
            } else if (arg == "--copy-to" || arg.starts_with("--copy-to=")) {
                copy_to = arg == "--copy-to" ? value() : arg.substr(10);
                if (copy_to.empty()) {
                    throw cp::Error("PKG0001", "--copy-to takes a directory");
                }
            } else if (arg == "--timings") {
                timings = value();
            } else if (arg == "--path") {
                path = value();
            } else if (arg == "--git" || arg.starts_with("--git=")) {
                git_url = arg == "--git" ? value() : arg.substr(6);
                has_git_url = true;
            } else if (arg == "--rev" || arg.starts_with("--rev=")) {
                git_rev = arg == "--rev" ? value() : arg.substr(6);
                has_git_rev = true;
            } else if (arg == "--branch" || arg.starts_with("--branch=")) {
                git_branch = arg == "--branch" ? value() : arg.substr(9);
                has_git_branch = true;
            } else if (arg == "--version" || arg.starts_with("--version=")) {
                git_version = arg == "--version" ? value() : arg.substr(10);
                has_git_version = true;
            } else if (arg == "--subdir" || arg.starts_with("--subdir=")) {
                git_subdir = arg == "--subdir" ? value() : arg.substr(9);
                has_git_subdir = true;
            } else if (arg == "--package" || arg.starts_with("--package=")) {
                git_package = arg == "--package" ? value() : arg.substr(10);
                has_git_package = true;
            } else if (arg == "--out") {
                doc_out = value();
            } else if (arg == "--open") {
                open_site = true;
            } else if (arg == "--lint") {
                lint_check = true;
            } else if (arg == "--deny-warnings") {
                deny_warnings = true;
            } else if (arg == "--doc-check") {
                doc_check = true;
            } else if (arg == "--test") {
                check_tests = true;
            } else if (arg == "--dry-run") {
                dry_run = true;
            } else if (arg == "-q" || arg == "--quiet") {
                quiet = true;
            } else if (arg == "-v" || arg == "--verbose") {
                verbose = true;
            } else if (arg.starts_with("--color=")) {
                color_flag = arg.substr(8);
                if (!crux::valid_color_value(color_flag)) {
                    throw cp::Error("PKG0001", "--color takes auto, always or never");
                }
            } else if (arg.starts_with("--diagnostic-style=")) {
                diagnostic_style_flag = arg.substr(19);
                if (!crux::valid_diagnostic_style(diagnostic_style_flag)) {
                    throw cp::Error("PKG0001", "--diagnostic-style takes auto, short or rich");
                }
            } else if (arg.starts_with("--progress=")) {
                progress_flag = arg.substr(11);
                if (!crux::progress::valid_value(progress_flag)) {
                    throw cp::Error("PKG0001", "--progress takes auto, always or never");
                }
            } else if (arg.starts_with("--priority=")) {
                priority_flag = arg.substr(11);
                if (!crux::valid_process_priority(priority_flag)) {
                    throw cp::Error("PKG0001", "--priority takes below-normal, normal or high");
                }
            } else if (arg.starts_with('-')) {
                throw cp::Error("PKG0001", "unknown option: " + arg);
            } else {
                positional.push_back(arg);
            }
        }
        if (report.command == "help" || report.command == "--help" || report.command == "-h") {
            help();
            return 0;
        }
        if (quiet && verbose) {
            throw cp::Error("PKG0001", "--quiet and --verbose cannot be combined");
        }
        const bool use_color = crux::resolve_color(color_flag, report.json);
        const bool use_rich =
            crux::resolve_rich_style(diagnostic_style_flag, color_flag, report.json);
        report.color = use_color;
        report.quiet = quiet;
        if (report.command != "bench" || !priority_flag.empty()) {
            crux::set_process_priority(crux::resolve_process_priority(priority_flag));
        }
        warn_if_legacy_cli(report.json, report.quiet);
        // The terminal line is drawn on the console device: while a child runs, this
        // process's stderr points at the capture file (capture_process).
        const auto progress_mode = (quiet && progress_flag.empty())
                                       ? crux::progress::Mode::off
                                       : crux::progress::resolve(progress_flag, report.json)
                                             .value_or(crux::progress::Mode::off);
        if (!crux::progress::start(progress_mode, progress_mode == crux::progress::Mode::tty)) {
            crux::progress::start(crux::progress::Mode::off);
        }
        // Compiler child inherits the decision (its stderr is captured, so it cannot see the
        // terminal).
        const std::vector<std::pair<std::string, std::string>> progress_environment{
            {"CLYNX_PROGRESS", crux::progress::enabled() ? "always" : "never"},
            {"CRUX_PROGRESS", crux::progress::enabled() ? "always" : "never"},
            {"CRUX_INTERNAL_PROGRESS_CONSOLE",
             crux::progress::mode() == crux::progress::Mode::tty ? "1" : ""}};
        const std::vector<std::pair<std::string, std::string>> diag_environment{
            {"CLYNX_COLOR", use_color ? "always" : "never"},
            {"CRUX_COLOR", use_color ? "always" : "never"},
            {"CLYNX_DIAGNOSTIC_STYLE", use_rich ? "rich" : "short"},
            {"CRUX_DIAGNOSTIC_STYLE", use_rich ? "rich" : "short"},
            {"CLYNX_NO_DEPRECATION_WARNINGS", "1"}};
        if (report.command == "--version") {
            if (crux::invoked_as_legacy_crux()) {
                std::cout << "crux " CRUX_COMPILER_VERSION "\n";
            } else {
                std::cout << "clynx " CRUX_COMPILER_VERSION " (formerly Crux)\n";
            }
            return 0;
        }
        const auto* selected = crux::find_target(target);
        if (!selected) {
            throw cp::Error("PKG0901", "unknown target profile: " + target);
        }
        report.target = selected;
        if (report.command == "capabilities") {
            std::cout
                << "{\"schema_version\":\"1.0\",\"component\":\"" << crux::invoked_brand_cli()
                << "\",\"tool_version\":"
                   "\"" CRUX_COMPILER_VERSION "\",\"compiler\":\""
                << crux::invoked_brand_compiler()
                << "\",\"commands\":[\"new\",\"migrate\",\"add\",\"fetch\",\"check\","
                   "\"fix\",\"build\",\"run\",\"test\",\"bench\",\"fuzz\",\"clean\",\"plan\","
                   "\"doc\",\"fmt\",\"lsp\",\"symbolize\",\"explain\",\"bind-c\",\"update\","
                   "\"capabilities\"],"
                   "\"sources\":{\"path\":\"supported\",\"git\":\"supported\",\"registry\":"
                   "\"unsupported\"},"
                   "\"unsupported\":[\"native_recipes\",\"C_ABI_execution\",\"binding_"
                   "generation\",\"upstream_adapters\",\"system_providers\",\"prebuilt_"
                   "artifacts\",\"publishing\",\"semantic_queries\","
                   "\"standalone_library_artifacts\"],"
                   "\"formatter\":{\"engine\":\"shared_frontend\",\"syntax\":\"implemented_parser_"
                   "subset\",\"semantic_checking\":false},"
                   "\"language_server\":{\"transport\":\"stdio\",\"features\":[\"diagnostics\","
                   "\"document_symbols\",\"hover\",\"definition\",\"completion\",\"formatting\","
                   "\"range_"
                   "formatting\"],"
                   "\"code_generation\":false},"
                   "\"scheduler\":\"serial\",\"target_model\":"
                << crux::target_description_json(*selected)
                // H1.5 slice 5c: `--sanitize=` sets the paired cruxc builds for this target.
                << ",\"sanitizers\":"
                << crux::sanitizers_json(*selected)
                // H1.7: the --debug= levels crux forwards (dev default full, D298).
                << ",\"debug_info\":[\"none\",\"lines\",\"full\"]"
                << ",\"cross_target_checking\":true,\"cross_compilation\":\"native_builds_"
                   "unsupported\"}\n";
            return 0;
        }
        const bool fuzz = report.command == "fuzz";
        const bool bench_cmd = report.command == "bench";
        if (bench_cmd && !bench_dev && profile.empty()) {
            release = true;
        }
        if ((report.command == "build" || report.command == "run" || report.command == "test" ||
             bench_cmd || fuzz) &&
            !crux::native_target_available(*selected)) {
            throw cp::Error("PKG0901",
                            "target is unavailable in this native host toolchain: " + target);
        }
        const bool executable_command = report.command == "build" || report.command == "run";
        const bool build_dir_command = executable_command || report.command == "test" ||
                                       bench_cmd || fuzz || report.command == "clean";
        if ((library && report.command != "new") ||
            ((!path.empty() || has_git_url || has_git_rev || has_git_tag || has_git_branch ||
              has_git_version || has_git_subdir || has_git_package) &&
             report.command != "add") ||
            ((!output.empty() || !timings.empty()) && !executable_command) ||
            (!build_dir.empty() && !build_dir_command) ||
            (!copy_to.empty() && !executable_command) ||
            ((!deny_panic_from.empty() || !panic_allowlist.empty()) && !executable_command &&
             report.command != "check") ||
            (!panic_allowlist.empty() && deny_panic_from.empty()) ||
            ((lint_check || doc_check || check_tests || deny_warnings) &&
             report.command != "check") ||
            (dry_run && report.command != "fix" && report.command != "migrate") ||
            (report.command == "migrate" &&
             (report.locked || report.offline || (!target.empty() && target != host) ||
              !error_limit.empty() || !borrow_scale.empty() || !jobs.empty() || no_incremental ||
              verify_incremental || !cache_dir.empty() || release || !profile.empty() ||
              !requested_features.empty() || no_default_features || all_features)) ||
            (report.command == "clean" &&
             (report.locked || report.offline || (!target.empty() && target != host) ||
              !error_limit.empty() || !borrow_scale.empty() || !jobs.empty() || no_incremental ||
              verify_incremental || !cache_dir.empty())) ||
            (report.command == "fix" && (no_incremental || verify_incremental || !jobs.empty())) ||
            // RF2.d.6 (F-043): `crux check --release` / `--profile release` checks as the
            // release build does (cruxc check --release; the panic gate sees release lowering).
            ((release && report.command != "check" && report.command != "fix" &&
              !executable_command && report.command != "test" && !bench_cmd && !fuzz) ||
             ((!profile.empty() || !requested_features.empty() || no_default_features ||
               all_features) &&
              report.command == "clean") ||
             ((!debug.empty() || !sanitize.empty() || !opt_level.empty() || !lto.empty() ||
               !backend.empty() || dev_shared_deps_flag.has_value()) &&
              !executable_command && report.command != "test" && !bench_cmd && !fuzz)) ||
            ((bench_dev || !bench_save.empty() || !bench_ab.empty() || bench_max_ratio) &&
             !bench_cmd) ||
            (bench_max_ratio && bench_ab.empty()) || (passthrough && !fuzz) ||
            ((!doc_out.empty() || open_site) && report.command != "doc") ||
            (!cache_dir.empty() && !executable_command && report.command != "check" &&
             report.command != "fix" && report.command != "test" && !bench_cmd && !fuzz &&
             report.command != "doc") ||
            ((!test_jobs_str.empty() || !test_excludes.empty() || !test_include_tags.empty() ||
              !test_exclude_tags.empty() || fail_fast) &&
             report.command != "test") ||
            (explain_cache && !executable_command && report.command != "test" && !bench_cmd &&
             !fuzz)) {
            throw cp::Error("PKG0001", "option does not apply to the requested command");
        }
        std::string effective_cache_dir = cache_dir;
        if (effective_cache_dir.empty()) {
            if (const auto env_cache = crux::clynx_env("CACHE_DIR");
                env_cache && !env_cache->empty()) {
                effective_cache_dir = *env_cache;
            }
        }
        const bool custom_cache = !effective_cache_dir.empty();
        const fs::path custom_cache_root =
            custom_cache ? fs::absolute(effective_cache_dir).lexically_normal() : fs::path();
        // Slice 5e (D518): a fuzzer build has no `main` (libFuzzer owns it) and needs a target,
        // so fuzzer sets build only through `crux fuzz`; `crux fuzz` takes only fuzzer sets.
        const bool fuzzer_flag = sanitize.find("fuzzer") != std::string::npos;
        if (fuzzer_flag && !fuzz) {
            throw cp::Error("PKG0001", "fuzzer sanitizer sets build only through "
                                       "`crux fuzz MODULE::FN`");
        }
        if (fuzz && !sanitize.empty() && !fuzzer_flag) {
            throw cp::Error("PKG0001", "crux fuzz takes --sanitize=fuzzer or address,fuzzer");
        }
        std::string fuzz_target, fuzz_directory;
        if (fuzz) {
            // `<module>::<fn>` of identifier characters (it names a directory under target/fuzz).
            // The directory name spells each `::` as `.` (`:` is not a Windows file name char).
            const auto& name = positional.size() == 1 ? positional[0] : std::string();
            for (size_t k = 0; k < name.size(); ++k) {
                const bool scope = name.compare(k, 2, "::") == 0;
                fuzz_directory += scope ? '.' : name[k];
                k += scope ? 1 : 0;
            }
            bool valid = fuzz_directory.find('.') != std::string::npos &&
                         fuzz_directory.front() != '.' && fuzz_directory.back() != '.' &&
                         fuzz_directory.find("..") == std::string::npos;
            for (char c : fuzz_directory) {
                valid =
                    valid && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.');
            }
            if (!valid) {
                throw cp::Error("PKG0001", "fuzz requires one target MODULE::FN");
            }
            fuzz_target = name;
            positional.clear();
        }
        if (report.command == "new") {
            if (positional.size() != 1 || report.locked) {
                throw cp::Error("PKG0001", "new requires one destination and cannot use --locked");
            }
            cp::create(fs::absolute(positional[0]).lexically_normal(), library,
                       !crux::invoked_as_legacy_crux());
            report.emit(0);
            return 0;
        }
        if (report.command == "migrate") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "migrate takes no positional arguments");
            }
            const auto root = cp::discover(manifest);
            const auto migrated = cp::migrate(root, dry_run);
            if (report.json) {
                auto steps = crux::lsp::Json::array();
                for (const auto& step : migrated.steps) {
                    steps.push(crux::lsp::Json::object()
                                   .set("kind", crux::lsp::Json::string(step.kind))
                                   .set("from", crux::lsp::Json::string(step.from))
                                   .set("to", crux::lsp::Json::string(step.to))
                                   .set("note", crux::lsp::Json::string(step.note)));
                }
                auto warnings = crux::lsp::Json::array();
                for (const auto& w : migrated.warnings) {
                    warnings.push(crux::lsp::Json::string(w));
                }
                std::cout << crux::lsp::Json::object()
                                 .set("status", crux::lsp::Json::string("success"))
                                 .set("command", crux::lsp::Json::string("migrate"))
                                 .set("dry_run", crux::lsp::Json::boolean(migrated.dry_run))
                                 .set("root", crux::lsp::Json::string(migrated.root.string()))
                                 .set("steps", std::move(steps))
                                 .set("warnings", std::move(warnings))
                                 .dump()
                          << '\n';
            } else {
                for (const auto& w : migrated.warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
                if (!report.quiet) {
                    const auto p = crux::ansi_palette(report.color);
                    if (migrated.steps.empty()) {
                        std::cerr << "Already migrated to Clynx (" << migrated.root.string()
                                  << "; .cx files unchanged)\n";
                    } else {
                        for (const auto& step : migrated.steps) {
                            std::cout << (dry_run ? "[dry-run] " : "") << step.note << " ("
                                      << step.from << ")\n";
                        }
                        std::cerr << (dry_run ? p.cyan_bold : p.green_bold)
                                  << (dry_run ? "Dry run:" : "Migrated") << p.reset << ' '
                                  << migrated.steps.size() << " item(s) under "
                                  << migrated.root.string()
                                  << " (.cx files unchanged; CRUX_* env vars remain supported as "
                                     "fallback)\n";
                    }
                }
            }
            return 0;
        }
        if (report.command == "add") {
            const bool empty_git_arg =
                (has_git_url && git_url.empty()) || (has_git_rev && git_rev.empty()) ||
                (has_git_tag && git_tag.empty()) || (has_git_branch && git_branch.empty()) ||
                (has_git_version && git_version.empty()) ||
                (has_git_subdir && git_subdir.empty()) || (has_git_package && git_package.empty());
            if (positional.size() != 1 || empty_git_arg || path.empty() == !has_git_url) {
                throw cp::Error(
                    "PKG0001",
                    "add requires an alias and either --path DIRECTORY or --git URL "
                    "[--rev H | --tag T | --branch B | --version V] [--subdir D | --package P]");
            }
            fs::path logical_root;
            const auto root = cp::discover(manifest, &logical_root);
            cp::add_dependency(
                root, positional[0],
                {path, git_url, git_rev, git_tag, git_branch, git_version, git_subdir, git_package},
                report.locked, report.offline, logical_root);
            report.graph = cp::resolve(root, report.locked, true, report.offline, logical_root);
            report.emit(0);
            return 0;
        }
        if (report.command == "update") {
            // D-B19: a lock rewrite by definition, so --locked contradicts it.
            if (positional.size() > 1 || report.locked) {
                throw cp::Error("PKG0001", "update takes at most one dependency alias and cannot "
                                           "use --locked");
            }
            fs::path logical_root;
            const auto root = cp::discover(manifest, &logical_root);
            report.graph = cp::update(root, positional.empty() ? std::string() : positional[0],
                                      report.offline, logical_root);
            if (!report.quiet && report.json) {
                for (const auto& w : report.graph->warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "clean") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "clean takes no positional arguments");
            }
            return run_clean_command(manifest, build_dir, report);
        }
        static const std::set<std::string> graph_commands = {
            "fetch", "check", "fix", "build", "run", "test", "bench", "plan", "doc", "fuzz"};
        if (report.command == "bind-c" && !vendor) {
            throw cp::Error("PKG0001", "crux bind-c project mode is crux bind-c --vendor");
        }
        // L3 (D639): `crux test [FILTER]` runs the tests whose name contains FILTER.
        std::string test_filter;
        if ((report.command == "test" || report.command == "bench") && positional.size() == 1) {
            test_filter = positional[0];
            positional.clear();
        }
        if ((!graph_commands.contains(report.command) && !vendor) || !positional.empty()) {
            throw cp::Error("PKG0901", "command is not implemented; consult crux capabilities");
        }
        fs::path logical_root;
        const auto root = cp::discover(manifest, &logical_root);
        const bool prepare = report.command == "fetch" || report.command == "build" ||
                             report.command == "run" || report.command == "test" || bench_cmd ||
                             fuzz || vendor;
        // D-B20: a workspace root without [package] only fetches (the lock of every member);
        // refused before resolve, which would write crux.lock first.
        if (report.command != "fetch" && cp::virtual_workspace_root(root)) {
            throw cp::Error("PKG0001", report.command +
                                           " needs a package; run it in a workspace member "
                                           "(--manifest-path MEMBER/crux.toml)");
        }
        auto start = std::chrono::steady_clock::now();
        report.graph = cp::resolve(root, report.locked, prepare, report.offline, logical_root);
        // H5.3a: the root package's profile chain (custom profiles inherit dev / release,
        // D-H5.7) and every package's feature set (slice 2: dependents' requests + the CLI's
        // root choice, closed over [features] entries); both reach cruxc in plan v2.
        std::vector<std::string> profile_chain;
        cp::FeatureSets feature_sets;
        {
            const auto& own = report.graph->packages.at(report.graph->entry);
            if (!profile.empty() && profile != "dev" && profile != "release") {
                const auto found = own.profile_inherits.find(profile);
                if (found == own.profile_inherits.end()) {
                    throw cp::Error("PKG0001", "--profile names no profile of the root package");
                }
                release = found->second == "release";
                profile_chain = {profile, found->second};
            }
            feature_sets = cp::resolve_features(
                *report.graph, {requested_features, !no_default_features, all_features});
        }
        report.phases.push_back(
            {report.graph->reused_lock ? "locked_graph_validation" : "local_resolution",
             elapsed(start), report.graph->reused_lock});
        if (report.command == "fetch") {
            const auto cs_fetch = cp::prepare_c_sources(
                *report.graph, feature_sets, *selected,
                profile_chain.empty() ? (release ? "release" : "dev") : profile_chain.front(),
                release ? 2 : 0, release ? "none" : "full",
                report.offline ? cp::GitFetch::offline : cp::GitFetch::allowed, false);
            cp::record_c_source_lock(root, cs_fetch.lock_rows, report.locked);
            report.emit(0);
            return 0;
        }
        for (const auto& [id, package] : report.graph->packages) {
            if (id != report.graph->entry &&
                (!package.build_dir.empty() || !package.copy_to.empty())) {
                throw cp::Error("PKG0001", "[build] is root package only; dependency " +
                                               package.name + " sets it");
            }
        }
        const auto& entry_build_pkg = report.graph->packages.at(report.graph->entry);
        const fs::path effective_build_root =
            resolve_build_root(root, build_dir,
                               entry_build_pkg.build_dir_path.empty()
                                   ? std::nullopt
                                   : std::optional<fs::path>(entry_build_pkg.build_dir_path));
        const fs::path effective_copy_to = !copy_to.empty()
                                               ? fs::absolute(copy_to).lexically_normal()
                                               : entry_build_pkg.copy_to_path;
        if (report.command == "plan") {
            report.emit(0);
            return 0;
        }
        // VG G3a (PK.2): prepare active [c-source.*] entries across the package graph.
        const auto& cs_entry_pkg = report.graph->packages.at(report.graph->entry);
        const int cs_manifest_opt =
            release ? cs_entry_pkg.opt_level_release : cs_entry_pkg.opt_level_dev;
        const int cs_opt = !opt_level.empty()     ? (opt_level[0] - '0')
                           : cs_manifest_opt >= 0 ? cs_manifest_opt
                                                  : (release ? 2 : 0);
        const auto& cs_manifest_dbg = release ? cs_entry_pkg.debug_release : cs_entry_pkg.debug_dev;
        const std::string cs_dbg = !debug.empty()             ? debug
                                   : !cs_manifest_dbg.empty() ? cs_manifest_dbg
                                   : release                  ? "none"
                                                              : "full";
        const auto cs_build = cp::prepare_c_sources(
            *report.graph, feature_sets, *selected,
            profile_chain.empty() ? (release ? "release" : "dev") : profile_chain.front(), cs_opt,
            cs_dbg,
            !prepare         ? cp::GitFetch::unprepared
            : report.offline ? cp::GitFetch::offline
                             : cp::GitFetch::allowed,
            prepare, custom_cache ? &custom_cache_root : nullptr);
        if (prepare || !cs_build.lock_rows.empty()) {
            cp::record_c_source_lock(root, cs_build.lock_rows, report.locked);
        }
        // R6a.9e: build / run / test / fuzz run bind-c for each `[c-import.*]` (its manifest
        // cache makes an unchanged header a no-op that never loads libclang); check / doc only
        // read the cache.
        if (prepare) {
            generate_c_imports(report.graph->packages.at(report.graph->entry), *selected,
                               report.locked, vendor, cs_build.synthetic_c_imports);
        } else if (report.locked) {
            check_c_import_lock(report.graph->packages.at(report.graph->entry), *selected);
        }
        if (vendor) {
            report.emit(0);
            return 0;
        }
        cp::attach_c_imports(*report.graph, cs_build.synthetic_c_imports);
        const auto compiler = find_compiler_binary();
        // RF1.h (F-002, D-B6): a library package (entry `lib.cx`, the `clynx new --lib` layout)
        // has no `main`, so `build` checks it (no executable) instead of failing E0107.
        // RF2.a2 (library-output.md): a `[lib]` table makes `build` link that library instead.
        const auto& root_package = report.graph->packages.at(report.graph->entry);
        const std::string& lib_kind = root_package.lib_kind;
        if (!lib_kind.empty() && (report.command == "run" || report.command == "fuzz")) {
            throw cp::Error("PKG0001", "a [lib] package builds a library: " +
                                           std::string(crux::invoked_brand_cli()) + " " +
                                           report.command + " has nothing to run");
        }
        const bool library_build =
            report.command == "build" && lib_kind.empty() && root_package.entry.stem() == "lib";
        if (library_build && (!output.empty() || !timings.empty() || !copy_to.empty())) {
            throw cp::Error("PKG0001", "a library package builds no executable (build checks it): "
                                       "-o / --timings / --copy-to do not apply");
        }
        // CI.2 (project-link-inputs.md): every package's `[target.<selected>] libraries`, split
        // into system names and project library files found in its own confined
        // `library-dirs`; resolved once, before any cruxc starts (PKG0001 spawns none), and
        // the files' digests recorded in / checked against the lock. Commands that link only:
        // check / fetch / a library package's check never read link inputs.
        cp::LinkInputs project_links;
        if (prepare && report.command != "fetch" && !library_build) {
            const auto links_state_dir = cp::state_dir_name(root);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(links_state_dir) / "compiler",
                                       "cache directory");
            }
            project_links = cp::resolve_link_inputs(
                *report.graph, *selected,
                custom_cache ? custom_cache_root : (root / links_state_dir / "compiler"));
            cp::record_link_library_lock(root, *report.graph, selected->name, project_links.files,
                                         report.locked);
            for (const auto& linked : project_links.files) {
                if (linked.dynamic_crt) {
                    // D-CI2-5: lld-link takes both CRTs without an error; say so, once.
                    std::cerr << "warning: [target." << selected->name << "] libraries "
                              << linked.name
                              << " was built for the dynamic C runtime (/MD, msvcrt) but "
                                 "programs link the static one (/MT, libcmt); the executable "
                                 "would carry both. Rebuild it /MT (Rust: -C "
                                 "target-feature=+crt-static)\n";
                }
            }
        }
        // L3 (D639): set while compile() builds or checks the `--test` or `--bench` binary.
        bool unit_tests = check_tests;
        bool bench_build = false;
        const auto root_state_dir = cp::state_dir_name(root);
        struct CompileResult {
            std::optional<crux::ProcessOutput> compiler;
            std::optional<crux::ProcessOutput> program;
            std::vector<Phase> phases;
            std::vector<std::string> copied_artifacts;
            int exit_code = 0;
        };
        std::mutex verbose_mu;
        const std::vector<std::pair<std::string, std::string>> suppressed_progress_environment{
            {"CLYNX_PROGRESS", "never"},
            {"CRUX_PROGRESS", "never"},
            {"CRUX_INTERNAL_PROGRESS_CONSOLE", ""}};
        auto compile_into = [&](const cp::Graph& graph, fs::path destination,
                                const cp::FeatureSets& active_features, bool is_unit_tests,
                                bool is_bench_build, bool suppress_tty_progress, CompileResult& out,
                                uint32_t daemon_pool_slot = 0) {
            out = CompileResult{};
            const bool checking = report.command == "check" || library_build;
            const auto& entry = graph.packages.at(graph.entry);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(root_state_dir) / "compiler",
                                       "cache directory");
            }
            const auto plan_text = cp::source_plan(graph, active_features, profile_chain);
            const auto cache_root =
                custom_cache ? custom_cache_root : (root / root_state_dir / "compiler");
            auto guard_metadata = [&](const fs::path& written, const char* what) {
                for (const auto& [id, package] : graph.packages) {
                    (void)id;
                    if (crux::same_path(written, package.root / "clynx.toml") ||
                        crux::same_path(written, package.root / "clynx.lock") ||
                        crux::same_path(written, package.root / "crux.toml") ||
                        crux::same_path(written, package.root / "crux.lock")) {
                        throw cp::Error("PKG0003",
                                        std::string(what) +
                                            " must not overwrite package metadata or a linked "
                                            "alias of it");
                    }
                }
            };
            fs::path report_path;
            // Parallel `tests/*.cx` runs share `compile_into`; never pass a shared timings path
            // across `crux test` workers.
            if (!timings.empty() && report.command != "test") {
                report_path = fs::absolute(timings);
                guard_metadata(report_path, "timings report");
            }
            // RF2.a2: the root's `[lib]` kind on `crux build` (never the test/bench runners).
            const std::string library_kind =
                report.command == "build" && !is_unit_tests && !is_bench_build ? entry.lib_kind
                                                                               : std::string();
            if (library_kind == "reloadable" && release) {
                throw cp::Error("PKG0001",
                                "[lib] kind = \"reloadable\" is dev-only and cannot be built "
                                "with --release");
            }
            const bool windows_target = std::string_view(selected->os) == "windows";
            // RF2.b1: `[lib] header` (inside the package, project.cpp) -> `--emit-header`.
            std::string header;
            if (!library_kind.empty() && !entry.lib_header.empty()) {
                header = fs::absolute(entry.lib_header).lexically_normal().string();
                guard_metadata(header, "C header");
            }
            if (!checking) {
                if (destination.empty() && !library_kind.empty()) {
                    const auto& stem = entry.lib_name.empty() ? entry.name : entry.lib_name;
                    const bool shared = library_kind == "shared" || library_kind == "reloadable";
                    destination =
                        effective_build_root /
                        (profile_chain.empty() ? (release ? "release" : "dev")
                                               : profile_chain.front()) /
                        ((windows_target ? "" : "lib") + stem +
                         (windows_target ? (shared ? ".dll" : ".lib") : (shared ? ".so" : ".a")));
                } else if (destination.empty() && fuzz) {
                    destination = effective_build_root / (release ? "fuzz-release" : "fuzz-dev") /
                                  (fuzz_directory + executable_suffix);
                } else if (destination.empty()) {
                    // H5.3a slice 2: a custom profile builds into its own directory.
                    destination = effective_build_root /
                                  (profile_chain.empty() ? (release ? "release" : "dev")
                                                         : profile_chain.front()) /
                                  (entry.name + executable_suffix);
                }
                destination = fs::absolute(destination).lexically_normal();
                // Default (and test) products under state dir: refuse a planted link there before
                // compiler creates, locks or replaces anything through it.
                const auto inside = destination.lexically_relative(root);
                if (!inside.empty() &&
                    (*inside.begin() == ".clynx" || *inside.begin() == ".crux")) {
                    crux::require_no_links(root, inside.parent_path(), "build output directory");
                }
                guard_metadata(destination, "output");
                if (!destination.parent_path().empty()) {
                    fs::create_directories(destination.parent_path());
                }
            }
            // H1.3a: the flag wins, else the root package's profile, else the profile default:
            // dev = full, release = none (D79, flipped at H1.4 once the budgets held: D298).
            const auto& profiles = report.graph->packages.at(report.graph->entry);
            const auto& manifest_debug = release ? profiles.debug_release : profiles.debug_dev;
            const std::string debug_level = !debug.empty()            ? debug
                                            : !manifest_debug.empty() ? manifest_debug
                                            : release                 ? "none"
                                                                      : "full";
            // P2 a6 (D-P2.35): the same order for the optimization level: flag, else the
            // profile's opt-level, else dev 0 / release 2. The default forwards nothing (the
            // cruxc command line stays as before a6); `check` never forwards it.
            const int manifest_opt = release ? profiles.opt_level_release : profiles.opt_level_dev;
            const int default_opt = release ? 2 : 0;
            const int opt = !opt_level.empty()  ? opt_level[0] - '0'
                            : manifest_opt >= 0 ? manifest_opt
                                                : default_opt;
            const auto& manifest_lto = release ? profiles.lto_release : profiles.lto_dev;
            const std::string lto_mode = !lto.empty()            ? lto
                                         : !manifest_lto.empty() ? manifest_lto
                                                                 : "off";
            const std::string effective_lto =
                (lto_mode == "thin" && opt >= 1) ? "thin" : std::string();
            // H1.5 slice 5c: the same order for the sanitizer set; default off. `check` never
            // forwards it (cruxc check: E0005), like a manifest debug level (D505).
            const auto& manifest_sanitize =
                release ? profiles.sanitize_release : profiles.sanitize_dev;
            std::string sanitize_set = !sanitize.empty() ? sanitize : manifest_sanitize;
            if (sanitize_set == "none" || checking) {
                sanitize_set.clear();
            }
            // Slice 5e (D518): `crux fuzz` = flag, else a fuzzer profile set, else
            // address,fuzzer; a profile fuzzer set never reaches build / run / test.
            const bool fuzzer_set = sanitize_set.find("fuzzer") != std::string::npos;
            if (fuzz && !fuzzer_set) {
                sanitize_set = "address,fuzzer";
            } else if (!fuzz && fuzzer_set) {
                throw cp::Error("PKG0001", "fuzzer sanitizer sets build only through "
                                           "`crux fuzz MODULE::FN`");
            }
            // The key cruxc derives for a fuzzer build (D516), for the in-process no-op check.
            std::string sanitize_key =
                fuzz ? sanitize_set + " target=" + fuzz_target : sanitize_set;
            std::vector<std::string> test_modules;
            if (is_unit_tests || is_bench_build) {
                const std::string tag = is_bench_build ? "bench" : "test";
                sanitize_key += sanitize_key.empty() ? tag : " " + tag;
                // Modules nothing imports still run their tests/benches: cruxc loads each as well.
                test_modules = test_module_names(entry);
                if (!test_modules.empty()) {
                    std::string joined;
                    for (const auto& name : test_modules) {
                        joined += name + '\n';
                    }
                    sanitize_key += ":" + crux::fingerprint(joined).substr(0, 16);
                }
            }
            // R6a.8 (D988): every package's `[target.<selected>] libraries`, each name once, go
            // to cruxc as `--link-lib=`; the list keys objects, no-op manifest and link (as cruxc
            // keys it), so editing it rebuilds. `check` links nothing.
            // CI.2: project_links (resolved once below the graph, before any cruxc) splits them
            // into system names and confined project library files.
            std::vector<std::string> link_libraries;
            if (!checking) {
                link_libraries = project_links.system;
                for (const auto& library : cs_build.link_libraries) {
                    if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
                        link_libraries.end()) {
                        link_libraries.push_back(library);
                    }
                }
                if (link_libraries.size() > crux::max_link_libraries) {
                    throw cp::Error("PKG0001", "the package graph names more than " +
                                                   std::to_string(crux::max_link_libraries) +
                                                   " libraries for target " + selected->name);
                }
                if (const auto key = crux::link_libraries_key(link_libraries); !key.empty()) {
                    sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
                }
            }
            std::vector<std::string> link_archives;
            if (!checking) {
                for (const auto& archive : cs_build.archives) {
                    link_archives.push_back(archive.string());
                }
                // CI.2 (D-CI2-1): a project library goes on the link line as its canonical
                // path, the file resolve_link_inputs confined and digested; cruxc keys its
                // bytes (link identity + no-op manifest), so a rebuilt library relinks.
                for (const auto& library : project_links.files) {
                    link_archives.push_back(library.file.string());
                }
                if (link_archives.size() > crux::max_link_archives) {
                    throw cp::Error("PKG0001",
                                    "more than " + std::to_string(crux::max_link_archives) +
                                        " [c-source] archives and project libraries to link");
                }
                if (cs_build.used_cpp) {
                    sanitize_key += (sanitize_key.empty() ? "" : " ") + std::string("cpp=1");
                }
            }
            // H5.2 (D-H5.3): the root package's `[target.<selected>] cpu` / `features` only.
            std::string cpu;
            std::vector<std::string> target_features;
            for (const auto& [id, package] : report.graph->packages) {
                const bool root_pkg = id == report.graph->entry;
                if (!root_pkg && (!package.cpus.empty() || !package.target_features.empty())) {
                    throw cp::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                               "dependency " +
                                                   package.name + " sets them");
                }
                if (const auto found = package.cpus.find(selected->name);
                    root_pkg && found != package.cpus.end()) {
                    cpu = found->second;
                }
                if (const auto found = package.target_features.find(selected->name);
                    root_pkg && found != package.target_features.end()) {
                    target_features = found->second;
                }
            }
            // H5.2: the CPU / feature changes are keyed as cruxc keys them (H5.3a slice 2:
            // profiles + features travel in the plan, keyed per unit by condition_inputs).
            if (const auto key = crux::target_config_key(crux::build_config(
                    *selected, {}, release, {}, {}, false, cpu, target_features));
                !key.empty()) {
                sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
            }
            // RF2.a2: keyed as cruxc --lib keys it (its side products: library_products_missing).
            if (!library_kind.empty()) {
                sanitize_key +=
                    (sanitize_key.empty() ? "" : " ") + crux::library_key(library_kind, header);
            }
            // D70: the no-op check cruxc would run first, run here: a hit spawns no compiler.
            // RF2.d.5: a gated build never takes the fast path (cruxc refuses it too): the
            // previous, ungated build never ran the gate.
            const bool panic_gated =
                !is_unit_tests && !is_bench_build && !fuzz &&
                !(deny_panic_from.empty() ? entry.lib_deny_panic_from : deny_panic_from).empty();
            if (verbose && !report.json) {
                const std::lock_guard<std::mutex> lock(verbose_mu);
                const crux::progress::Hold quiet_progress;
                const auto& effective_profile = profile_chain.empty()
                                                    ? std::string(release ? "release" : "dev")
                                                    : profile_chain.front();
                std::cerr << "[crux] target=" << selected->name << " profile=" << effective_profile
                          << " opt=" << opt << " debug=" << debug_level << " lto=" << lto_mode
                          << '\n';
            }
            auto phase_start = std::chrono::steady_clock::now();
            bool noop_missed = false;
            std::string noop_explain;
            const std::string effective_backend_arg =
                !backend.empty() ? backend : crux::backend_from_environment();
            if (effective_backend_arg != "auto" && effective_backend_arg != "fast" &&
                effective_backend_arg != "llvm") {
                throw cp::Error("PKG0001", "--backend takes auto, fast or llvm");
            }
            const std::string effective_backend_key =
                crux::resolve_backend_key(effective_backend_arg, crux::opt_option(opt), debug_level,
                                          !sanitize_set.empty(), library_kind, *selected, false);
            const bool effective_dev_shared_deps =
                crux::resolve_dev_shared_deps(dev_shared_deps_flag, opt, library_kind, sanitize_set,
                                              no_incremental, verify_incremental, *selected);
            if (!checking && !panic_gated && !no_incremental && !verify_incremental &&
                verified_sibling(compiler)) {
                if (auto hit = noop_in_process(
                        compiler, plan_text, entry.entry, cache_root, destination, report_path,
                        crux::opt_option(opt), debug_level, sanitize_key, jobs, borrow_scale,
                        *selected, report.json, library_kind, header, link_archives,
                        cs_build.used_cpp, effective_lto, effective_backend_key,
                        effective_dev_shared_deps, noop_missed, explain_cache, noop_explain);
                    hit && verified_sibling(compiler)) {
                    out.compiler = std::move(hit->output);
                    out.phases.push_back({"input_manifest", elapsed(phase_start), true});
                    destination = hit->executable;
                    if (verbose && !report.json) {
                        const std::lock_guard<std::mutex> lock(verbose_mu);
                        const crux::progress::Hold quiet_progress;
                        std::cerr << "[crux] cache hit (no-op): " << destination.string() << '\n';
                    }
                }
            } else if (explain_cache && !checking) {
                noop_explain = no_incremental
                                   ? "[cache] noop skipped: --no-incremental\n"
                                   : "[cache] noop skipped: fast path disabled by build options\n";
            }
            if (!out.compiler) {
                PlanFile plan(plan_text);
                std::optional<PlanFile> module_list;
                std::vector<std::string> command{compiler.string(),    checking ? "check" : "build",
                                                 entry.entry.string(), "--source-plan",
                                                 plan.path.string(),   "--cache-root",
                                                 cache_root.string(),  "--target",
                                                 selected->name};
                if (report.json) {
                    command.insert(command.end(), {"--format", "json"});
                }
                if (checking && lint_check) {
                    command.push_back("--lint");
                }
                if (checking && deny_warnings) {
                    command.push_back("--deny-warnings");
                }
                if (checking && doc_check) {
                    command.push_back("--doc-check");
                }
                if (verbose && !report.json) {
                    command.push_back("--verbose");
                }
                if (release) {
                    command.push_back("--release");
                }
                if (opt != default_opt && !checking) {
                    command.push_back("--opt-level=" + std::to_string(opt));
                }
                if (!effective_lto.empty() && !checking) {
                    command.push_back("--lto=" + effective_lto);
                }
                if (!backend.empty() && !checking) {
                    command.push_back("--backend=" + backend);
                }
                if (dev_shared_deps_flag.has_value() && !checking) {
                    command.push_back(*dev_shared_deps_flag ? "--dev-shared-deps"
                                                            : "--no-dev-shared-deps");
                }
                if (!cpu.empty()) {
                    command.push_back("--cpu=" + cpu); // H5.2
                }
                for (const auto& change : target_features) {
                    command.push_back("--target-feature=" + change);
                }
                // Debug off forwards nothing: the cruxc command line stays as before H1.3.
                // The option gate rejects `check --debug`, but a manifest `[profile.dev] debug`
                // still reaches here on `crux check`: cruxc check takes no --debug (E0005).
                if (debug_level != "none" && !checking) {
                    command.push_back("--debug=" + debug_level);
                }
                // Sanitize off forwards nothing (the cruxc command line stays as before 5c).
                if (!sanitize_set.empty()) {
                    command.push_back("--sanitize=" + sanitize_set);
                }
                for (const auto& library : link_libraries) {
                    command.push_back("--link-lib=" + library); // R6a.8
                }
                for (const auto& archive : link_archives) {
                    command.push_back("--link-archive=" + archive); // VG G3a
                }
                if (!checking && cs_build.used_cpp) {
                    command.push_back("--link-cpp"); // VG G3b
                }
                if (fuzz) {
                    command.push_back("--fuzz-target=" + fuzz_target);
                }
                // RF2.d.5 (F-040): the panic gate, flags first, else the root's [lib] fields.
                if (!is_unit_tests && !is_bench_build && !fuzz) {
                    const bool flags = !deny_panic_from.empty();
                    const auto& entries = flags ? deny_panic_from : entry.lib_deny_panic_from;
                    if (!entries.empty()) {
                        std::string listed;
                        for (const auto& symbol : entries) {
                            listed += (listed.empty() ? "" : ",") + symbol;
                        }
                        command.push_back("--deny-panic-from=" + listed);
                        const auto& allowlist = flags ? panic_allowlist : entry.lib_panic_allowlist;
                        if (!allowlist.empty()) {
                            command.push_back("--panic-allowlist=" + allowlist.string());
                        }
                    }
                }
                if (!library_kind.empty()) {
                    command.insert(command.end(), {"--lib", library_kind}); // RF2.a2
                    if (!header.empty()) {
                        command.insert(command.end(), {"--emit-header", header}); // RF2.b1
                    }
                }
                if (is_unit_tests || is_bench_build) {
                    command.push_back(is_bench_build ? "--bench" : "--test");
                    if (!test_modules.empty()) {
                        std::string listed;
                        for (const auto& name : test_modules) {
                            listed += name + '\n';
                        }
                        module_list.emplace(listed);
                        command.insert(command.end(),
                                       {"--test-modules", module_list->path.string()});
                    }
                }
                if (!report_path.empty()) {
                    command.insert(command.end(), {"--timings", report_path.string()});
                }
                if (!error_limit.empty()) {
                    command.insert(command.end(), {"--error-limit", error_limit});
                }
                if (!borrow_scale.empty()) {
                    command.insert(command.end(), {"--borrow-work-scale", borrow_scale});
                }
                if (no_incremental && !checking) {
                    command.push_back("--no-incremental");
                }
                if (explain_cache && !checking) {
                    command.push_back("--explain-cache");
                }
                if (verify_incremental && !checking) {
                    command.push_back("--verify-incremental");
                }
                if (!jobs.empty() && !checking) {
                    command.insert(command.end(), {"-j", jobs});
                }
                if (!priority_flag.empty()) {
                    command.push_back("--priority=" + priority_flag);
                }
                // Re-read per invocation. A project can run multiple builds, and
                // even a replacement with identical metadata invalidates both shortcuts.
                const bool compiler_matches_toolchain = verified_sibling(compiler);
                if (!compiler_matches_toolchain) {
                    command.push_back("--no-daemon");
                    noop_missed = false;
                    noop_explain.clear();
                } else if (daemon_flag) {
                    command.push_back(*daemon_flag ? "--daemon" : "--no-daemon");
                }
                if (!checking) {
                    command.insert(command.end(), {"-o", destination.string()});
                }
                phase_start = std::chrono::steady_clock::now();
                // P2 a0: the timings report's clock starts at this driver's start; cruxc records
                // the driver's work so far as stage `driver` (the spawn lands in untimed_ms).
                std::vector<std::pair<std::string, std::string>> origin;
                if (!report_path.empty()) {
                    origin.emplace_back("CRUX_INTERNAL_TIMINGS_ORIGIN",
                                        crux::Timings::driver_origin(driver_start));
                }
                // P2 b1: the no-op check above ran to a miss on these inputs; cruxc skips its
                // own copy of it (a wrong hint only costs a rebuild, never a stale hit).
                if (noop_missed) {
                    origin.emplace_back("CRUX_INTERNAL_NOOP_CHECKED", "miss");
                }
                const auto& child_progress =
                    suppress_tty_progress ? suppressed_progress_environment : progress_environment;
                origin.insert(origin.end(), child_progress.begin(), child_progress.end());
                origin.insert(origin.end(), diag_environment.begin(), diag_environment.end());
                std::optional<crux::progress::Hold> compiler_draws;
                if (!suppress_tty_progress) {
                    compiler_draws.emplace(); // cruxc owns the line meanwhile
                }
                if (verbose && !report.json) {
                    const std::lock_guard<std::mutex> lock(verbose_mu);
                    const crux::progress::Hold quiet_progress;
                    std::cerr << "[crux] running:";
                    for (const auto& part : command) {
                        std::cerr << ' ' << part;
                    }
                    std::cerr << '\n';
                }
                // Phase 6B: direct `crux -> daemon` IPC eliminates the middle `cruxc.exe` spawn.
                const bool want_daemon =
                    daemon_flag.value_or(crux::daemon_env_enabled().value_or(false));
                const bool try_direct_daemon = want_daemon && compiler_matches_toolchain &&
                                               !crux::daemon_should_bypass(command);
                bool used_direct_daemon = false;
                if (try_direct_daemon) {
                    std::vector<std::pair<std::string, std::string>> daemon_env = origin;
                    if (!suppress_tty_progress &&
                        crux::progress::mode() == crux::progress::Mode::tty) {
                        // A detached daemon has no attached console; suppress TTY progress lines
                        // rather than letting `\r` updates land in captured stderr.
                        for (auto& [k, v] : daemon_env) {
                            if (k == "CLYNX_PROGRESS" || k == "CRUX_PROGRESS") {
                                v = "never";
                            } else if (k == "CRUX_INTERNAL_PROGRESS_CONSOLE") {
                                v.clear();
                            }
                        }
                    }
                    auto req = crux::build_daemon_compile_req(command, daemon_env, true);
                    crux::DaemonCompileResp resp;
                    if (crux::daemon_try_compile(CRUX_BUILD_ID, compiler, std::move(req), resp,
                                                 true, daemon_pool_slot)) {
                        out.compiler =
                            crux::ProcessOutput{resp.exit_code, std::move(resp.stdout_bytes),
                                                std::move(resp.stderr_bytes), false};
                        used_direct_daemon = true;
                    }
                }
                if (!used_direct_daemon) {
                    std::vector<std::string> fallback_command = command;
                    if (try_direct_daemon) {
                        // Direct IPC failed or timed out: pass `--no-daemon` so the fallback
                        // `cruxc` executes directly instead of double-attempting the daemon.
                        fallback_command.erase(std::remove(fallback_command.begin() + 1,
                                                           fallback_command.end(), "--daemon"),
                                               fallback_command.end());
                        fallback_command.push_back("--no-daemon");
                    }
                    const std::vector<std::string> drop_hint{"CRUX_INTERNAL_NOOP_CHECKED"};
                    out.compiler = crux::capture_process(
                        fallback_command, SIZE_MAX, false, 0, nullptr,
                        compiler_matches_toolchain ? nullptr : &drop_hint, &origin);
                }
                if (explain_cache && !noop_explain.empty()) {
#ifdef _WIN32
                    std::string translated;
                    for (char c : noop_explain) {
                        if (c == '\n') {
                            translated += '\r';
                        }
                        translated += c;
                    }
                    out.compiler->err = translated + out.compiler->err;
#else
                    out.compiler->err = noop_explain + out.compiler->err;
#endif
                }
                out.phases.push_back({checking ? "compiler_check" : "compiler_build_and_link",
                                      elapsed(phase_start), std::nullopt});
            }
            if (out.compiler->exit_code) {
                out.exit_code = out.compiler->exit_code;
                return out.exit_code;
            }
            if (is_unit_tests || is_bench_build) {
                out.exit_code = 0;
                return 0; // L3 / G1b: run_unit_tests / run_benchmarks drives the binary
            }
            if (executable_command && !checking && !fuzz && !effective_copy_to.empty()) {
                const auto inside_copy = effective_copy_to.lexically_relative(root);
                if (!inside_copy.empty() && *inside_copy.begin() == ".crux") {
                    crux::require_no_links(root, inside_copy, "copy_to directory");
                }
                std::error_code dir_ec;
                fs::create_directories(effective_copy_to, dir_ec);
                if (dir_ec || !fs::is_directory(effective_copy_to, dir_ec)) {
                    throw cp::Error("PKG0002", "cannot create copy_to directory: " +
                                                   effective_copy_to.string());
                }
                const auto copy_artifact = [&](const fs::path& src, const char* what) {
                    std::error_code src_ec;
                    if (src.empty() || !fs::is_regular_file(src, src_ec) || src_ec) {
                        return;
                    }
                    const fs::path dst_file =
                        (effective_copy_to / src.filename()).lexically_normal();
                    if (crux::same_path(src, dst_file)) {
                        return;
                    }
                    guard_metadata(dst_file, what);
                    const fs::path staged =
                        effective_copy_to / ("." + dst_file.filename().string() + ".crux-copy.tmp");
                    std::error_code copy_ec;
                    fs::copy_file(src, staged, fs::copy_options::overwrite_existing, copy_ec);
                    if (copy_ec) {
                        std::error_code ignored;
                        fs::remove(staged, ignored);
                        throw cp::Error("PKG0002", "cannot copy " + src.string() + " to " +
                                                       dst_file.string() + ": " +
                                                       copy_ec.message());
                    }
                    crux::publish_file(staged, dst_file);
                    out.copied_artifacts.push_back(dst_file.string());
                    if (verbose && !report.json) {
                        const std::lock_guard<std::mutex> lock(verbose_mu);
                        const crux::progress::Hold quiet_progress;
                        std::cerr << "[crux] copied " << dst_file.string() << '\n';
                    }
                };
                out.copied_artifacts.clear();
                // Validate and stage any dev-shared-deps runtime BEFORE publishing `destination`
                // so a failed check never leaves an orphan EXE without its DLL, and verify the
                // digest on the staged temp file to close any check-then-use TOCTOU window.
                struct StagedDevDepsCopy {
                    fs::path staged;
                    fs::path dst_file;
                };
                std::optional<StagedDevDepsCopy> staged_dev_deps;
                if (effective_dev_shared_deps) {
                    const fs::path slot =
                        crux::cache_slot(fs::absolute(entry.entry).lexically_normal().string(),
                                         fs::absolute(destination).lexically_normal(),
                                         crux::opt_option(opt), false, sanitize_key, effective_lto);
                    const fs::path slot_dir = cache_root / slot;
                    crux::require_no_links(slot_dir, fs::path("dev-deps-sidecar"),
                                           "dev-deps sidecar");
                    const auto sc = crux::read_bounded(slot_dir / "dev-deps-sidecar", 512);
                    if (sc.status != crux::BoundedRead::Ok) {
                        throw cp::Error(
                            "PKG0002", "cannot copy dev-shared-deps runtime: missing or unreadable "
                                       "dev-deps-sidecar");
                    }
                    const auto secret = crux::cache_secret();
                    const auto parsed = crux::parse_dev_deps_sidecar(secret, sc.text);
                    if (!parsed) {
                        throw cp::Error("PKG0002",
                                        "cannot copy dev-shared-deps runtime: invalid or tampered "
                                        "dev-deps-sidecar");
                    }
                    if (parsed->has_runtime) {
                        const fs::path rt_src = destination.parent_path() / parsed->filename;
                        crux::require_no_links(destination.parent_path(),
                                               fs::path(parsed->filename),
                                               "dev-shared-deps runtime");
                        std::error_code src_ec;
                        if (!fs::is_regular_file(rt_src, src_ec) || src_ec) {
                            throw cp::Error(
                                "PKG0002",
                                "cannot copy dev-shared-deps runtime: missing adjacent runtime "
                                "library '" +
                                    parsed->filename + "'");
                        }
                        const fs::path rt_dst =
                            (effective_copy_to / rt_src.filename()).lexically_normal();
                        if (!crux::same_path(rt_src, rt_dst)) {
                            guard_metadata(rt_dst, "copy dev-shared-deps runtime");
                            const fs::path rt_staged =
                                effective_copy_to /
                                ("." + rt_dst.filename().string() + ".crux-copy.tmp");
                            std::error_code copy_ec;
                            fs::copy_file(rt_src, rt_staged, fs::copy_options::overwrite_existing,
                                          copy_ec);
                            if (copy_ec) {
                                std::error_code ignored;
                                fs::remove(rt_staged, ignored);
                                throw cp::Error("PKG0002", "cannot copy " + rt_src.string() +
                                                               " to " + rt_dst.string() + ": " +
                                                               copy_ec.message());
                            }
                            constexpr uint64_t dev_deps_copy_max_bytes = uint64_t{512} << 20;
                            const auto actual = crux::file_product_digest(secret, rt_staged,
                                                                          dev_deps_copy_max_bytes);
                            if (!actual || actual->size != parsed->digest.size ||
                                !crux::digest_equal(actual->digest, parsed->digest.digest)) {
                                std::error_code ignored;
                                fs::remove(rt_staged, ignored);
                                throw cp::Error(
                                    "PKG0002",
                                    "cannot copy dev-shared-deps runtime: adjacent runtime "
                                    "library '" +
                                        parsed->filename + "' failed integrity verification");
                            }
                            staged_dev_deps = StagedDevDepsCopy{rt_staged, rt_dst};
                        } else {
                            constexpr uint64_t dev_deps_copy_max_bytes = uint64_t{512} << 20;
                            const auto actual =
                                crux::file_product_digest(secret, rt_src, dev_deps_copy_max_bytes);
                            if (!actual || actual->size != parsed->digest.size ||
                                !crux::digest_equal(actual->digest, parsed->digest.digest)) {
                                throw cp::Error(
                                    "PKG0002",
                                    "cannot copy dev-shared-deps runtime: adjacent runtime "
                                    "library '" +
                                        parsed->filename + "' failed integrity verification");
                            }
                        }
                    }
                }
                try {
                    copy_artifact(destination, "copy output");
                    if (!header.empty()) {
                        copy_artifact(fs::path(header), "copy C header");
                    }
                    const auto ext = destination.extension();
                    if (ext == ".dll") {
                        auto implib = destination;
                        implib.replace_extension(".lib");
                        copy_artifact(implib, "copy import library");
                    }
                    if (ext == ".exe" || ext == ".dll") {
                        auto pdb = destination;
                        pdb.replace_extension(".pdb");
                        copy_artifact(pdb, "copy PDB");
                    }
                    if (staged_dev_deps) {
                        crux::publish_file(staged_dev_deps->staged, staged_dev_deps->dst_file);
                        out.copied_artifacts.push_back(staged_dev_deps->dst_file.string());
                        if (verbose && !report.json) {
                            const std::lock_guard<std::mutex> lock(verbose_mu);
                            const crux::progress::Hold quiet_progress;
                            std::cerr << "[crux] copied " << staged_dev_deps->dst_file.string()
                                      << '\n';
                        }
                    }
                } catch (...) {
                    if (staged_dev_deps) {
                        std::error_code ignored;
                        fs::remove(staged_dev_deps->staged, ignored);
                    }
                    throw;
                }
            }
            if (report.command == "run" || report.command == "test") {
                phase_start = std::chrono::steady_clock::now();
                out.program =
                    crux::capture_process({destination.string()}, program_output_limit, false, 0,
                                          nullptr, nullptr, nullptr, nullptr, false, true);
                out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                // H1.6 (D85): a panic trace in stderr is symbolized against the exe just run.
                if (out.program->err.find("crux-frame ") != std::string::npos) {
                    std::string warning;
                    try {
                        out.program->err =
                            cp::symbolize_log(destination, out.program->err, warning);
                    } catch (const std::exception& error) {
                        warning = error.what();
                    }
                    if (!warning.empty()) {
                        out.program->err += "crux: warning: " + warning + "\n";
                    }
                }
                out.exit_code = out.program->exit_code;
                return out.exit_code;
            }
            if (fuzz) {
                // Slice 5e (D518): libFuzzer keeps its corpus in target/fuzz/<M.F>/corpus and
                // writes findings (crash-<sha1>) to target/fuzz/<M.F>/artifacts/; a finding is a
                // non-zero exit. The user's `-- args` follow ours (libFuzzer: last flag wins).
                const auto base = root / "target" / "fuzz" / fuzz_directory;
                const auto inside = fs::path("target") / "fuzz" / fuzz_directory;
                crux::require_no_links(root, inside, "fuzz directory");
                fs::create_directories(base / "corpus");
                fs::create_directories(base / "artifacts");
                crux::require_no_links(root, inside / "corpus", "fuzz corpus directory");
                crux::require_no_links(root, inside / "artifacts", "fuzz artifact directory");
                std::vector<std::string> run{destination.string(),
                                             "-artifact_prefix=" +
                                                 ((base / "artifacts").string() + "/")};
                run.insert(run.end(), fuzz_arguments.begin(), fuzz_arguments.end());
                run.push_back((base / "corpus").string());
                phase_start = std::chrono::steady_clock::now();
                if (report.json) {
                    // The envelope carries the output; keep its tail (the final crash report).
                    out.program = crux::capture_process(run, program_output_limit, true, 0, nullptr,
                                                        nullptr, nullptr, nullptr, false, true);
                    out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                    out.exit_code = out.program->exit_code;
                    return out.exit_code;
                }
                // Text: the fuzzer inherits stdout / stderr, so its progress shows live and
                // Ctrl-C loses nothing. The build output prints first, then is not re-emitted.
                relay(std::cout, out.compiler->out);
                relay(std::cerr, out.compiler->err);
                out.compiler.reset();
                std::cout.flush();
                std::cerr.flush();
                std::fflush(nullptr);
                InterruptGuard interrupt;
                const int code = crux::process(run);
                out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                out.exit_code = code;
                return code;
            }
            out.exit_code = 0;
            return 0;
        };
        auto compile = [&](const cp::Graph& graph, fs::path destination) {
            CompileResult local;
            const int code = compile_into(graph, std::move(destination), feature_sets, unit_tests,
                                          bench_build, false, local);
            report.compiler = std::move(local.compiler);
            report.program = std::move(local.program);
            report.phases.insert(report.phases.end(), std::make_move_iterator(local.phases.begin()),
                                 std::make_move_iterator(local.phases.end()));
            if (executable_command) {
                report.copied_artifacts = std::move(local.copied_artifacts);
            }
            return code;
        };
        if (report.command == "doc") {
            const auto& graph = *report.graph;
            const auto& entry = graph.packages.at(graph.entry);
            const auto doc_state_dir = cp::state_dir_name(root);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(doc_state_dir) / "compiler",
                                       "cache directory");
            }
            const auto cache_root =
                custom_cache ? custom_cache_root : (root / doc_state_dir / "compiler");
            const auto site = (doc_out.empty() ? root / "build" / "doc" : fs::absolute(doc_out))
                                  .lexically_normal();
            PlanFile plan(cp::source_plan(graph, feature_sets, profile_chain));
            std::vector<std::string> command{compiler.string(),
                                             "doc",
                                             entry.entry.string(),
                                             "--source-plan",
                                             plan.path.string(),
                                             "--cache-root",
                                             cache_root.string(),
                                             "--target",
                                             selected->name,
                                             "--format",
                                             "html",
                                             "--out",
                                             site.string()};
            if (!error_limit.empty()) {
                command.insert(command.end(), {"--error-limit", error_limit});
            }
            if (!priority_flag.empty()) {
                command.push_back("--priority=" + priority_flag);
            }
            start = std::chrono::steady_clock::now();
            report.compiler = crux::capture_process(command, SIZE_MAX, false, 0, nullptr, nullptr,
                                                    &diag_environment);
            report.phases.push_back({"compiler_doc", elapsed(start), std::nullopt});
            const int code = report.compiler->exit_code;
            if (code == 0 && open_site) {
                // Hand index.html to the desktop's default browser, detached (never waited on).
#ifdef _WIN32
                const std::string opener = "explorer.exe";
#elif defined(__APPLE__)
                const std::string opener = "open";
#else
                const std::string opener = "xdg-open";
#endif
                // No desktop opener: the site is written; the path is in the report.
                (void)open_detached(opener, (site / "index.html").string());
            }
            report.emit(code);
            return code;
        }
        if (report.command == "test") {
            const size_t test_workers = !test_jobs_str.empty()
                                            ? *crux::parse_count(test_jobs_str)
                                            : (!jobs.empty() ? *crux::parse_count(jobs) : 0);
            if (test_workers > 0) {
                crux::set_frontend_jobs(test_workers);
            }
            const UnitTestOptions test_options{test_filter,       test_excludes, test_include_tags,
                                               test_exclude_tags, test_workers,  fail_fast};
            // Unit-test failures (not a failed build) let the tests/*.cx programs run too, unless
            // `--fail-fast`; every failure is then reported once, at the end.
            size_t unit_failed = 0;
            if (const int code = run_unit_tests(report, compile, unit_tests, effective_build_root,
                                                release, test_options)) {
                if (fail_fast || !report.unit_ran) {
                    return code;
                }
                unit_failed = static_cast<size_t>(
                    std::count_if(report.unit_tests.begin(), report.unit_tests.end(),
                                  [](const auto& test) { return test.status == "fail"; }));
            }
            std::vector<fs::path> files;
            if (fs::is_directory(root / "tests")) {
                for (const auto& file : fs::directory_iterator(root / "tests")) {
                    if (file.is_regular_file() && file.path().extension() == ".cx") {
                        files.push_back(file.path());
                    }
                }
            }
            std::sort(files.begin(), files.end());
            // A program's test name is its file stem (`tests/smoke.cx` -> `smoke`): FILTER and
            // `--exclude` match it by substring like a unit test's `module::name`, and as it has
            // no tags, `--tag` leaves it out. Filtered programs are not built.
            const size_t programs_filtered =
                static_cast<size_t>(std::erase_if(files, [&](const fs::path& file) {
                    const std::string name = file.stem().string();
                    if (!test_include_tags.empty() || name.find(test_filter) == std::string::npos) {
                        return true;
                    }
                    return std::any_of(test_excludes.begin(), test_excludes.end(),
                                       [&](const std::string& excluded) {
                                           return name.find(excluded) != std::string::npos;
                                       });
                }));
            // The import alias of the package is its name with '-' read as '_' (`my-lib` ->
            // `my_lib`); a name that is no identifier even then (`2d`, a keyword) gets no alias.
            const std::string& package_name = report.graph->packages.at(report.graph->entry).name;
            std::string import_alias = package_name;
            std::replace(import_alias.begin(), import_alias.end(), '-', '_');
            const bool valid_import_alias = cp::valid_alias(import_alias);
            if (!valid_import_alias && !files.empty()) {
                std::cerr << "crux: warning: package name '" << package_name
                          << "' is not an import alias, so tests/*.cx cannot import the package "
                             "by name\n";
            }
            if (!files.empty()) {
                report.compiler.reset();
                report.program.reset();
                cp::FeatureSets test_feature_sets = feature_sets;
                {
                    const auto& own = report.graph->packages.at(report.graph->entry);
                    if (const auto found = feature_sets.find(own.id); found != feature_sets.end()) {
                        test_feature_sets[own.id + "_tests"] = found->second;
                    }
                }
                const auto tests_dir =
                    fs::absolute(effective_build_root / (release ? "release" : "dev") / "tests")
                        .lexically_normal();
                const auto inside_tests = tests_dir.lexically_relative(root);
                if (!inside_tests.empty() &&
                    (*inside_tests.begin() == ".clynx" || *inside_tests.begin() == ".crux")) {
                    crux::require_no_links(root, inside_tests, "build output directory");
                }
                fs::create_directories(tests_dir);
                const size_t integration_workers =
                    test_workers > 0 ? std::min(test_workers, std::max<size_t>(1, files.size()))
                                     : crux::default_workers(files.size());
                const bool parallel_integration = files.size() > 1 && integration_workers > 1;
                const uint32_t daemon_pool_size =
                    parallel_integration
                        ? std::min<uint32_t>(crux::resolve_daemon_max_workers(),
                                             static_cast<uint32_t>(std::min<size_t>(
                                                 integration_workers, files.size())))
                        : 1U;
                const bool tty_progress =
                    parallel_integration && crux::progress::mode() == crux::progress::Mode::tty;
                struct IntegrationOutcome {
                    bool completed = false;
                    CompileResult result;
                    std::string rel_path;
                };
                std::vector<IntegrationOutcome> outcomes(files.size());
                std::vector<std::string> labels;
                std::optional<crux::progress::Scope> stage;
                if (tty_progress) {
                    labels.reserve(files.size());
                    for (const auto& file : files) {
                        labels.push_back(fs::relative(file, root).generic_string());
                    }
                    stage.emplace(crux::progress::Stage::tests, files.size());
                }
                std::mutex flush_mu;
                size_t next_to_flush = 0;
                bool stopped_at_failure = false;
                const auto flush_ordered = [&] {
                    if (report.json) {
                        return;
                    }
                    while (!stopped_at_failure && next_to_flush < files.size() &&
                           outcomes[next_to_flush].completed) {
                        const auto& res = outcomes[next_to_flush].result;
                        {
                            const std::lock_guard<std::mutex> io_lock(verbose_mu);
                            const crux::progress::Hold hold;
                            if (res.compiler) {
                                if (!report.quiet || res.exit_code != 0) {
                                    relay(std::cout, res.compiler->out);
                                }
                                relay(std::cerr, res.compiler->err);
                            }
                            if (res.program) {
                                relay(std::cout, res.program->out);
                                relay(std::cerr, res.program->err);
                            }
                            // One status line per program, like `test module::name ... ok`.
                            if (res.exit_code != 0 || !report.quiet) {
                                const auto p = crux::ansi_palette(report.color);
                                std::cout << "program " << outcomes[next_to_flush].rel_path
                                          << " ... ";
                                if (res.exit_code == 0) {
                                    std::cout << p.green_bold << "ok" << p.reset << '\n';
                                } else {
                                    std::cout
                                        << p.red_bold << "FAILED" << p.reset
                                        << (res.program
                                                ? " (exit " + std::to_string(res.exit_code) + ")"
                                                : std::string(" (build)"))
                                        << '\n';
                                }
                            }
                            std::cout.flush();
                            std::cerr.flush();
                        }
                        ++next_to_flush;
                        if (res.exit_code != 0 && fail_fast) {
                            stopped_at_failure = true;
                        }
                    }
                };
                const auto escaped =
                    crux::run_pool(integration_workers, files.size(), [&](size_t idx) {
                        const auto& file = files[idx];
                        // RF1.h (F-001, D-B6): each tests/*.cx program is the entry of its own
                        // package, a copy of the root package (source root, profiles, libraries,
                        // features kept) that also depends on the root package under its package
                        // name, so a test imports the library by name (`import rhift;`) like a
                        // downstream consumer.
                        auto graph = *report.graph;
                        const auto& own = graph.packages.at(graph.entry);
                        cp::Package program = own;
                        program.id = own.id + "_tests";
                        program.name = own.name + "-tests";
                        program.entry = file;
                        if (valid_import_alias && !own.dependencies.contains(import_alias)) {
                            program.dependencies.emplace(import_alias, own.id);
                        }
                        graph.entry = program.id;
                        graph.packages.emplace(program.id, std::move(program));
                        const auto destination =
                            tests_dir / (file.stem().string() + executable_suffix);
                        if (tty_progress) {
                            crux::progress::working_on(&labels[idx]);
                        }
                        auto& outcome = outcomes[idx];
                        const uint32_t pool_slot =
                            daemon_pool_size > 1 ? static_cast<uint32_t>(idx % daemon_pool_size)
                                                 : 0U;
                        const int code =
                            compile_into(graph, destination, test_feature_sets, false, false,
                                         tty_progress, outcome.result, pool_slot);
                        outcome.rel_path = fs::relative(file, root).generic_string();
                        {
                            const std::lock_guard<std::mutex> lock(flush_mu);
                            outcome.completed = true;
                            if (tty_progress) {
                                if (code != 0) {
                                    crux::progress::add(crux::progress::state.failed);
                                }
                                crux::progress::advance();
                            }
                            flush_ordered();
                        }
                        // A failed program stops the pool (no higher index starts) only with
                        // `--fail-fast`; by default every program runs and is reported.
                        return code == 0 || !fail_fast;
                    });
                stage.reset();
                // (index, exit code) of each failed program, in file order.
                std::vector<std::pair<size_t, int>> failures;
                for (size_t idx = 0; idx < files.size(); ++idx) {
                    if (escaped[idx]) {
                        std::rethrow_exception(escaped[idx]);
                    }
                    auto& outcome = outcomes[idx];
                    auto& res = outcome.result;
                    report.phases.insert(report.phases.end(),
                                         std::make_move_iterator(res.phases.begin()),
                                         std::make_move_iterator(res.phases.end()));
                    report.tests.push_back(
                        {outcome.rel_path, res.exit_code, res.compiler ? res.compiler->out : "",
                         res.program ? res.program->out : "", res.program ? res.program->err : "",
                         res.program && res.program->truncated});
                    // JSON: the report's own compiler / program are the first failure's (else
                    // the last program's).
                    if (report.json && failures.empty()) {
                        report.compiler = std::move(res.compiler);
                        report.program = std::move(res.program);
                    }
                    if (res.exit_code != 0) {
                        if (fail_fast) {
                            report.emit(res.exit_code, "PKG0010",
                                        "test failed: " + files[idx].filename().string());
                            return res.exit_code;
                        }
                        failures.emplace_back(idx, res.exit_code);
                    }
                }
                if (!report.json) {
                    const auto p = crux::ansi_palette(report.color);
                    std::cout << "program result: "
                              << (failures.empty() ? std::string(p.green_bold) + "ok"
                                                   : std::string(p.red_bold) + "FAILED")
                              << p.reset << ". " << files.size() - failures.size() << " passed; "
                              << failures.size() << " failed; " << programs_filtered
                              << " filtered out\n";
                    for (const auto& [idx, code] : failures) {
                        std::cout << "  failed: " << outcomes[idx].rel_path << " (exit " << code
                                  << ")\n";
                    }
                }
                if (!failures.empty() || unit_failed) {
                    // Exit code: 1 for failed unit tests (as before), else the first failed
                    // program's own nonzero exit code.
                    const int code = unit_failed ? 1 : failures.front().second;
                    std::string message;
                    if (unit_failed) {
                        message = std::to_string(unit_failed) + " test(s) failed";
                    }
                    if (failures.size() == 1) {
                        message += (message.empty() ? "" : "; ") + std::string("test failed: ") +
                                   files[failures.front().first].filename().string();
                    } else if (!failures.empty()) {
                        message += (message.empty() ? "" : "; ") + std::to_string(failures.size()) +
                                   " test programs failed:";
                        for (size_t i = 0; i < failures.size(); ++i) {
                            message +=
                                (i ? ", " : " ") + files[failures[i].first].filename().string();
                        }
                    }
                    report.emit(code, "PKG0010", message);
                    return code;
                }
            } else if (programs_filtered && !report.json) {
                std::cout << "program result: ok. 0 passed; 0 failed; " << programs_filtered
                          << " filtered out\n";
            }
            if (unit_failed) {
                report.emit(1, "PKG0010", std::to_string(unit_failed) + " test(s) failed");
                return 1;
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "bench") {
            return run_benchmarks(
                report, compile, bench_build, effective_build_root, release, test_filter,
                bench_save.empty() ? fs::path() : fs::absolute(bench_save),
                bench_ab.empty() ? fs::path() : fs::absolute(bench_ab), bench_max_ratio);
        }
        if (report.command == "fix") {
            std::string fix_cpu;
            std::vector<std::string> fix_target_features;
            for (const auto& [id, package] : report.graph->packages) {
                const bool root_pkg = id == report.graph->entry;
                if (!root_pkg && (!package.cpus.empty() || !package.target_features.empty())) {
                    throw cp::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                               "dependency " +
                                                   package.name + " sets them");
                }
                if (const auto found = package.cpus.find(selected->name);
                    root_pkg && found != package.cpus.end()) {
                    fix_cpu = found->second;
                }
                if (const auto found = package.target_features.find(selected->name);
                    root_pkg && found != package.target_features.end()) {
                    fix_target_features = found->second;
                }
            }
            return run_fix_command(root, *report.graph, feature_sets, profile_chain,
                                   custom_cache_root, custom_cache, *selected, release, fix_cpu,
                                   fix_target_features, error_limit, borrow_scale, priority_flag,
                                   dry_run, diag_environment, report);
        }
        const int code = compile(*report.graph, output);
        report.emit(code);
        return code;
    } catch (const cp::Error& error) {
        report.emit(1, error.code, error.what());
        return 1;
    } catch (const std::exception& error) {
        report.emit(1, "PKG0002", error.what());
        return 1;
    } catch (...) {
        report.emit(1, "PKG0002", "unexpected project-tool failure");
        return 1;
    }
}

int main(int argc, char** argv) {
    crux::set_invoked_program(argc > 0 ? argv[0] : "");
    driver_start = std::chrono::steady_clock::now();
    crux::tune_process();
    try {
        // `crux fmt` parses in process: run every command on the frontend stack (stack.hpp).
        return crux::run_on_frontend_stack([&] { return run_project(argc, argv); });
    } catch (const std::exception& error) {
        std::fprintf(stderr, "crux: fatal error: %s\n", error.what());
    } catch (...) {
        std::fputs("crux: unknown fatal error\n", stderr);
    }
    return 1;
}
