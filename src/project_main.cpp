#include "config.hpp"
#include "formatter.hpp"
#include "project.hpp"

#include <chrono>
#include <cstdio>
#include <random>

namespace cp = coval::project;
namespace fs = std::filesystem;
namespace {
#ifdef _WIN32
constexpr const char* executable_suffix = ".exe";
#else
constexpr const char* executable_suffix = "";
#endif
const char* const host = coval::host_target().name;
class PlanFile {
    fs::path directory;

  public:
    fs::path path;
    explicit PlanFile(const std::string& data) {
        std::random_device random;
        for (size_t attempt = 0; attempt < 16; ++attempt) {
            directory = fs::temp_directory_path() / ("coval-inputs-" + std::to_string(random()) +
                                                     '-' + std::to_string(random()));
            if (fs::create_directory(directory)) {
                path = directory / "inputs.toml";
                coval::write_file(path, data);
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
};
struct Report {
    std::string command;
    bool json = false, locked = false, offline = false;
    const coval::TargetDescription* target = &coval::host_target();
    std::vector<Phase> phases;
    std::optional<cp::Graph> graph;
    std::optional<coval::ProcessOutput> compiler, program;
    std::vector<TestResult> tests;
    void emit(int code, const std::string& diagnostic = {}, const std::string& message = {}) const {
        if (!json) {
            if (compiler) {
                std::cout << compiler->out;
                std::cerr << compiler->err;
            }
            if (program) {
                std::cout << program->out;
                std::cerr << program->err;
            }
            if (!diagnostic.empty()) {
                std::cerr << diagnostic << ": " << message << '\n';
            }
            return;
        }
        std::cout << "{\"schema_version\":\"1.0\",\"component\":\"coval\",\"tool_version\":"
                     "\"" COVAL_COMPILER_VERSION "\",\"command\":"
                  << coval::json_string(command)
                  << ",\"status\":" << coval::json_string(code == 0 ? "success" : "error")
                  << ",\"exit_code\":" << code << ",\"offline\":" << (offline ? "true" : "false")
                  << ",\"target_model\":" << coval::target_description_json(*target)
                  << ",\"locked\":" << (locked ? "true" : "false") << ",\"phases\":[";
        bool first = true;
        for (const auto& phase : phases) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"name\":" << coval::json_string(phase.name)
                      << ",\"milliseconds\":" << phase.milliseconds << ",\"cache_hit\":"
                      << (phase.cache_hit ? (*phase.cache_hit ? "true" : "false") : "null") << '}';
        }
        std::cout << "],\"packages\":" << (graph ? cp::graph_json(*graph) : "[]");
        if (compiler) {
            std::cout << ",\"compiler_report_json\":" << coval::json_string(compiler->out)
                      << ",\"compiler_stderr\":" << coval::json_string(compiler->err)
                      << ",\"compiler_output_truncated\":"
                      << (compiler->truncated ? "true" : "false");
        }
        if (program) {
            std::cout << ",\"program_stdout\":" << coval::json_string(program->out)
                      << ",\"program_stderr\":" << coval::json_string(program->err);
        }
        std::cout << ",\"tests\":[";
        first = true;
        for (const auto& test : tests) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"path\":" << coval::json_string(test.path)
                      << ",\"exit_code\":" << test.exit_code
                      << ",\"compiler_report_json\":" << coval::json_string(test.compiler_json)
                      << ",\"stdout\":" << coval::json_string(test.out)
                      << ",\"stderr\":" << coval::json_string(test.err) << '}';
        }
        std::cout << "],\"diagnostics\":[";
        if (!diagnostic.empty()) {
            std::cout << "{\"code\":" << coval::json_string(diagnostic)
                      << ",\"message\":" << coval::json_string(message) << '}';
        }
        std::cout << "]}\n";
    }
};
double elapsed(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}
void help() {
    std::cout
        << "Coval project tool " COVAL_COMPILER_VERSION "\n"
           "  coval new DIRECTORY [--lib]\n"
           "  coval add ALIAS --path DIRECTORY\n"
           "  coval fetch|check|build|run|test|plan [--manifest-path PATH] [--locked] [--offline]\n"
           "  coval build|run [--release] [-o PATH]\n"
           "  coval test [--release]  (standalone tests/*.coval programs; zero means success)\n"
           "  coval migrate [DIRECTORY]  (explicit legacy format migration)\n"
           "  coval fmt FILE... [--check] [--config PATH]\n"
           "  coval fmt --stdin --stdin-filepath PATH\n"
           "  coval capabilities [--format json]\n"
           "  covalc check|build FILE.coval  (direct standalone compiler)\n"
           "Project machine reports embed compiler JSON as compiler_report_json; no human prose is "
           "parsed.\n";
}
} // namespace
int run_project(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "fmt") {
        return coval::run_formatter(argc - 1, argv + 1);
    }
    Report report;
    report.command = argc > 1 ? argv[1] : "help";
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::string_view(argv[i]) == "--format" && std::string_view(argv[i + 1]) == "json") {
            report.json = true;
        }
    }
    try {
        fs::path manifest = fs::current_path(), output, path;
        std::vector<std::string> positional;
        bool release = false, library = false;
        std::string target = host;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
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
            } else if (arg == "--manifest-path") {
                manifest = value();
            } else if (arg == "--locked") {
                report.locked = true;
            } else if (arg == "--offline") {
                report.offline = true;
            } else if (arg == "--release") {
                release = true;
            } else if (arg == "--lib") {
                library = true;
            } else if (arg == "--target") {
                target = value();
            } else if (arg == "-o") {
                output = value();
            } else if (arg == "--path") {
                path = value();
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
        if (report.command == "--version") {
            std::cout << "coval " COVAL_COMPILER_VERSION "\n";
            return 0;
        }
        const auto* selected = coval::find_target(target);
        if (!selected) {
            throw cp::Error("PKG0901", "unknown target profile: " + target);
        }
        report.target = selected;
        if (report.command == "capabilities") {
            std::cout
                << "{\"schema_version\":\"1.0\",\"component\":\"coval\",\"tool_version\":"
                   "\"" COVAL_COMPILER_VERSION
                   "\",\"compiler\":\"covalc\",\"commands\":[\"new\",\"add\",\"fetch\",\"check\","
                   "\"build\",\"run\",\"test\",\"plan\",\"migrate\",\"fmt\",\"capabilities\"],"
                   "\"sources\":{\"path\":\"supported\",\"git\":\"unsupported\",\"registry\":"
                   "\"unsupported\"},"
                   "\"unsupported\":[\"native_recipes\",\"C_ABI_execution\",\"binding_"
                   "generation\",\"upstream_adapters\",\"system_providers\",\"prebuilt_"
                   "artifacts\",\"publishing\",\"semantic_queries\","
                   "\"standalone_library_artifacts\"],"
                   "\"formatter\":{\"engine\":\"shared_frontend\",\"syntax\":\"implemented_parser_"
                   "subset\",\"semantic_checking\":false},"
                   "\"scheduler\":\"serial\",\"target_model\":"
                << coval::target_description_json(*selected)
                << ",\"cross_target_checking\":true,\"cross_compilation\":\"native_builds_"
                   "unsupported\"}\n";
            return 0;
        }
        if ((report.command == "build" || report.command == "run" || report.command == "test") &&
            !coval::native_target_available(*selected)) {
            throw cp::Error("PKG0901",
                            "target is unavailable in this native host toolchain: " + target);
        }
        const bool executable_command = report.command == "build" || report.command == "run";
        if ((library && report.command != "new") || (!path.empty() && report.command != "add") ||
            (!output.empty() && !executable_command) ||
            (release && !executable_command && report.command != "test")) {
            throw cp::Error("PKG0001", "option does not apply to the requested command");
        }
        if (report.command == "new") {
            if (positional.size() != 1 || report.locked) {
                throw cp::Error("PKG0001", "new requires one destination and cannot use --locked");
            }
            cp::create(fs::absolute(positional[0]).lexically_normal(), library);
            report.emit(0);
            return 0;
        }
        if (report.command == "migrate") {
            if (positional.size() > 1 || report.locked) {
                throw cp::Error("PKG0007", "migrate takes at most one root and explicitly writes "
                                           "formats; --locked is not applicable");
            }
            const auto root =
                positional.empty() ? fs::current_path() : fs::absolute(positional.at(0));
            cp::migrate(root);
            report.emit(0);
            return 0;
        }
        if (report.command == "add") {
            if (positional.size() != 1 || path.empty()) {
                throw cp::Error("PKG0001", "add requires an alias and --path DIRECTORY");
            }
            const auto root = cp::discover(manifest);
            cp::add_dependency(root, positional[0], path, report.locked);
            report.graph = cp::resolve(root, report.locked, true);
            report.emit(0);
            return 0;
        }
        static const std::set<std::string> graph_commands = {"fetch", "check", "build",
                                                             "run",   "test",  "plan"};
        if (!graph_commands.contains(report.command) || !positional.empty()) {
            throw cp::Error("PKG0901", "command is not implemented; consult coval capabilities");
        }
        const auto root = cp::discover(manifest);
        const bool prepare = report.command == "fetch" || report.command == "build" ||
                             report.command == "run" || report.command == "test";
        auto start = std::chrono::steady_clock::now();
        report.graph = cp::resolve(root, report.locked, prepare);
        report.phases.push_back(
            {report.graph->reused_lock ? "locked_graph_validation" : "local_resolution",
             elapsed(start), report.graph->reused_lock});
        if (report.command == "fetch" || report.command == "plan") {
            report.emit(0);
            return 0;
        }
        auto compiler =
            coval::executable_path().parent_path() / (std::string("covalc") + executable_suffix);
        if (!fs::is_regular_file(compiler)) {
            throw cp::Error(
                "PKG0002",
                "covalc is missing; install both executables from the same Coval toolchain");
        }
        auto compile = [&](const cp::Graph& graph, fs::path destination) {
            const auto& entry = graph.packages.at(graph.entry);
            PlanFile plan(cp::source_plan(graph));
            std::vector<std::string> command{compiler.string(),
                                             report.command == "check" ? "check" : "build",
                                             entry.entry.string(),
                                             "--source-plan",
                                             plan.path.string(),
                                             "--cache-root",
                                             (root / ".coval/compiler").string(),
                                             "--target",
                                             selected->name};
            if (report.json) {
                command.insert(command.end(), {"--format", "json"});
            }
            if (release) {
                command.push_back("--release");
            }
            if (report.command != "check") {
                if (destination.empty()) {
                    destination = root / ".coval/build" / (release ? "release" : "dev") /
                                  (entry.name + executable_suffix);
                }
                destination = fs::absolute(destination);
                for (const auto& [id, package] : graph.packages) {
                    (void)id;
                    if (coval::same_path(destination, package.root / "coval.toml") ||
                        coval::same_path(destination, package.root / "coval.lock") ||
                        coval::same_path(destination, package.root / "cairn.toml") ||
                        coval::same_path(destination, package.root / "cairn.lock")) {
                        throw cp::Error(
                            "PKG0003",
                            "output must not overwrite package metadata or a linked alias of it");
                    }
                }
                command.insert(command.end(), {"-o", destination.string()});
            }
            start = std::chrono::steady_clock::now();
            report.compiler = coval::capture_process(command);
            report.phases.push_back(
                {report.command == "check" ? "compiler_check" : "compiler_build_and_link",
                 elapsed(start), std::nullopt});
            if (report.compiler->exit_code) {
                return report.compiler->exit_code;
            }
            if (report.command == "run" || report.command == "test") {
                start = std::chrono::steady_clock::now();
                report.program = coval::capture_process({destination.string()});
                report.phases.push_back({"execution", elapsed(start), std::nullopt});
                return report.program->exit_code;
            }
            return 0;
        };
        if (report.command == "test") {
            std::vector<fs::path> files;
            if (fs::is_directory(root / "tests")) {
                for (const auto& file : fs::directory_iterator(root / "tests")) {
                    if (file.is_regular_file() && file.path().extension() == ".crn") {
                        throw cp::Error("PKG0003", "legacy test sources require coval migrate");
                    }
                    if (file.is_regular_file() && file.path().extension() == ".coval") {
                        files.push_back(file.path());
                    }
                }
            }
            if (files.size() > 128) {
                throw cp::Error("PKG0001", "test count exceeds the prototype limit of 128");
            }
            std::sort(files.begin(), files.end());
            for (const auto& file : files) {
                auto graph = *report.graph;
                graph.packages.at(graph.entry).entry = file;
                report.compiler.reset();
                report.program.reset();
                const auto destination = root / ".coval/build" / (release ? "release" : "dev") /
                                         "tests" / (file.stem().string() + executable_suffix);
                const int code = compile(graph, destination);
                report.tests.push_back({fs::relative(file, root).generic_string(), code,
                                        report.compiler ? report.compiler->out : "",
                                        report.program ? report.program->out : "",
                                        report.program ? report.program->err : ""});
                if (!report.json) {
                    report.emit(code);
                    report.compiler.reset();
                    report.program.reset();
                }
                if (code) {
                    report.emit(code, "PKG0010", "test failed: " + file.filename().string());
                    return code;
                }
            }
            report.emit(0);
            return 0;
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
    try {
        return run_project(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "coval: fatal error: %s\n", error.what());
    } catch (...) {
        std::fputs("coval: unknown fatal error\n", stderr);
    }
    return 1;
}
