#include "build_id.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "stack.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace crux;
namespace {
const char* const host = host_target().name;
constexpr char runtime[] = R"C(#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
_Noreturn void crux_panic(const char* category, const char* file, unsigned line, unsigned column) {
    fprintf(stderr, "%s:%u:%u: %s\n", file, line, column, category);
    fflush(stderr);
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}
#if CRUX_TRACE_RESOURCES
typedef union {
    long double alignment;
    void* pointer_alignment;
    struct { uint64_t id; } info;
} CruxHeader;
static uint64_t next_resource;
#endif
void* crux_allocate(size_t bytes, const char* type, const char* file, unsigned line, unsigned column) {
    if (!bytes) { bytes = 1; }
#if CRUX_TRACE_RESOURCES
    if (bytes > SIZE_MAX - sizeof(CruxHeader) || next_resource == UINT64_MAX) {
        crux_panic("P0005: allocation failed", file, line, column);
    }
    CruxHeader* header = malloc(sizeof(CruxHeader) + bytes);
    if (!header) { crux_panic("P0005: allocation failed", file, line, column); }
    header->info.id = ++next_resource;
    fprintf(stderr, "crux.alloc %llu %s\n", (unsigned long long)header->info.id, type);
    return header + 1;
#else
    (void)type;
    void* pointer = malloc(bytes);
    if (!pointer) { crux_panic("P0005: allocation failed", file, line, column); }
    return pointer;
#endif
}
void crux_deallocate(void* pointer, const char* type) {
#if CRUX_TRACE_RESOURCES
    CruxHeader* header = (CruxHeader*)pointer - 1;
    fprintf(stderr, "crux.free %llu %s\n", (unsigned long long)header->info.id, type);
    free(header);
#else
    (void)type;
    free(pointer);
#endif
}
void crux_note_drop(const char* type) {
#if CRUX_TRACE_RESOURCES
    fprintf(stderr, "crux.drop %s\n", type);
#else
    (void)type;
#endif
}
)C";
void help() {
    std::cout << "Crux " CRUX_COMPILER_VERSION " (LLVM " CRUX_LLVM_VERSION ")\n"
                 "  cruxc check FILE.cx [--format json]\n"
                 "  cruxc build FILE.cx [-o PATH] [--release] [--format json]\n"
                 "  cruxc run FILE.cx [--release]\n"
                 "  cruxc capabilities [--format json]\n"
                 "Options: --module-root DIRECTORY or --source-plan INPUTS.toml, --cache-root "
                 "DIRECTORY, --target "
              << host
              << ", --timings PATH.json, --trace-resources, --error-limit N (per-file parser "
                 "errors, default "
              << default_error_limit << ", 0 = unlimited)\n";
}
std::string target_capabilities() {
    std::string result = "[";
    std::vector<const TargetDescription*> ordered{&host_target()};
    for (const auto& target : target_descriptions()) {
        if (std::string_view(target.name) != host) {
            ordered.push_back(&target);
        }
    }
    for (size_t i = 0; i < ordered.size(); ++i) {
        auto description = target_description_json(*ordered[i]);
        description.pop_back();
        if (i) {
            result += ',';
        }
        result +=
            description + ",\"triple\":" + json_string(ordered[i]->llvm_triple) +
            ",\"code_generation\":" +
            json_string(native_target_available(*ordered[i]) ? "host_only" : "analysis_only") +
            ",\"native_execution\":" +
            json_string(native_target_available(*ordered[i]) ? "available_requires_host_C_toolchain"
                                                             : "unavailable") +
            ",\"standard_library\":\"none\"}";
    }
    return result + ']';
}
void capabilities(const TargetDescription& selected) {
    std::cout
        << "{\"schema_version\":\"0.1\",\"compiler_version\":\"" CRUX_COMPILER_VERSION
           "\",\"language_version\":\"" CRUX_LANGUAGE_VERSION "\","
           "\"stage\":\"M0/M1/M2 partial\",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"host\":"
        << json_string(host)
        << ","
           "\"commands\":[\"check\",\"build\",\"run\",\"capabilities\"],"
           "\"features\":[\"local_modules\",\"import_aliases\",\"module_privacy\",\"scalar_"
           "functions\",\"integer_types\",\"floating_types\",\"pointer_width_integers\",\"inline_"
           "hints\",\"bool\",\"locals\",\"scalar_constants\",\"if\",\"while\",\"for\",\"break_"
           "continue\",\"checked_arithmetic\",\"checked_numeric_casts\",\"json_diagnostics\","
           "\"object_generation\",\"native_linking\",\"whole_source_cache\",\"value_structs\","
           "\"contextual_initializers\",\"field_privacy\",\"copyable_aggregates\",\"optional_"
           "values\","
           "\"optional_default\",\"optional_if_let\",\"optional_null_comparison\",\"type_"
           "grouping\",\"shared_references\",\"exclusive_references\",\"reference_loans\","
           "\"reference_moves\",\"native_methods\",\"receiver_borrows\",\"reference_"
           "parameters\",\"owning_allocations\",\"resource_moves\",\"automatic_cleanup\","
           "\"owned_fields\",\"owned_optionals\",\"resource_tracing\",\"custom_destructors\","
           "\"deferred_calls\",\"destructor_replacement_effects\",\"tagged_enums\",\"enum_"
           "payloads\",\"exhaustive_enum_matching\",\"typed_results\",\"fails_sugar\","
           "\"try_propagation\",\"result_obligations\",\"partial_construction_cleanup\","
           "\"nested_results\",\"optional_results\",\"result_aggregate_fields\","
           "\"explicit_source_plans\",\"configurable_compiler_cache\",\"pub_visibility\","
           "\"module_qualification\",\"returned_borrows\",\"returned_borrow_from\","
           "\"optional_returned_borrows\",\"borrowed_enum_matching\","
           "\"borrowed_enum_payload_references\",\"borrowed_result_payloads\","
           "\"borrowed_result_parameters\",\"borrowed_error_propagation\",\"symbol_imports\","
           "\"symbol_import_aliases\",\"target_conditions\",\"conditional_imports\",\"cross_target_"
           "checking\",\"fixed_arrays\",\"array_literals\",\"checked_indexing\","
           "\"shared_slices\",\"repeat_literals\",\"constant_lengths\",\"mutable_slices\","
           "\"subslicing\",\"type_aliases\"],"
           "\"supported_seed_cases\":[\"scalar_arithmetic\",\"constant_overflow\",\"runtime_"
           "overflow\",\"contextual_struct_literal\",\"missing_field\",\"null_requires_optional\","
           "\"optional_default\",\"exclusive_borrow\",\"conflicting_borrows\",\"borrowed_return_"
           "forbidden\","
           "\"borrowed_field_forbidden\",\"optional_reference_grouping\",\"reference_to_optional_"
           "grouping\",\"use_after_move\",\"duplicate_ownership_argument\","
           "\"explicit_ownership_transfer\",\"branch_dependent_move\",\"deferred_call\",\"defer_"
           "retains_borrow\",\"fallible_propagation\",\"unhandled_result\",\"error_type_mismatch\"]"
           ","
           "\"supported_c_interop_seed_cases\":[],\"c_interop_checkpoints\":{\"M3a\":"
           "\"unsupported\",\"M3b\":\"unsupported\",\"M3c\":\"unsupported\"},"
           "\"syntax_addendum_version\":\"" CRUX_SYNTAX_ADDENDUM_VERSION
           "\",\"supported_syntax_seed_cases\":[\"inline_hint_preserves_overflow_checks\","
           "\"ordinary_function_also_valid_without_inline\",\"inline_hint_preserves_results\","
           "\"named_assignment_requires_move\",\"named_argument_requires_move\","
           "\"named_return_requires_move\",\"explicit_owner_transfer\",\"fresh_temporary_needs_no_"
           "move\","
           "\"use_after_explicit_move_rejected\"],"
           "\"unsupported\":[\"cyclic_imports\",\"interfaces\",\"partial_"
           "moves\","
           "\"nested_reference_storage\",\"loop_carried_reborrow_cycles\",\"optional_match\","
           "\"result_owned_storage\",\"borrowed_result_handling\","
           "\"value_match_block_arms\",\"enum_methods\","
           "\"strings_arrays\",\"c_"
           "abi\",\"generics\",\"threads_async\",\"packages\",\"compiler_format_command\","
           "\"queries\",\"cross_"
           "compilation\",\"annotations\",\"annotation_generation\",\"anonymous_functions\","
           "\"closures\",\"owned_callbacks\"],"
           "\"unsupported_details\":{\"borrowed_result_handling\":\"Borrowing Result storage "
           "itself (&Result) remains unsupported; references carried by value in Result are "
           "supported.\",\"annotations\":\"General user-defined annotations remain unsupported; "
           "built-in target annotations are supported.\","
           "\"cross_compilation\":\"Cross-target checking is available; nonhost native builds "
           "remain unsupported.\"},"
           "\"formatter\":{\"command\":\"crux "
           "fmt\",\"engine\":\"shared_frontend\",\"syntax\":\"implemented_parser_subset\"},"
           "\"target_model\":"
        << target_description_json(selected)
        << ",\"builtin_annotations\":[\"target::os\",\"target::arch\",\"target::family\"],"
           "\"targets\":"
        << target_capabilities()
        << ","
           "\"ownership_analysis\":\"intraprocedural_loans_resource_moves_and_cleanup\","
           "\"conservative_analysis_diagnostic\":\"E0902\",\"parser_recovery\":\"statements_and_"
           "declarations\",\"cache_scope\":\"whole_local_module_graph\"}\n";
}
void host_paths(std::vector<std::string>& arguments, const std::string& paths,
                const std::string& flag) {
#ifdef _WIN32
    std::istringstream input(paths);
    std::string path;
    while (std::getline(input, path, ';')) {
        if (!path.empty()) {
            arguments.push_back(flag);
            arguments.push_back(path);
        }
    }
#else
    (void)arguments;
    (void)paths;
    (void)flag;
#endif
}
// Emptied on creation (a crashed run may have left files) and removed on scope exit.
struct ScratchDirectory {
    fs::path path;
    explicit ScratchDirectory(fs::path directory) : path(std::move(directory)) {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~ScratchDirectory() {
        try {
            (void)remove_tree_or_warn(path);
        } catch (...) {
            // Best-effort cleanup; the next lock holder empties the directory again.
            std::fputs("cruxc: warning: could not remove cache staging directory\n", stderr);
        }
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;
};
// "<pid>-<counter>": unique among live processes and among one process's staged files.
std::string unique_suffix() {
    static unsigned long long counter = 0;
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(_getpid());
#else
    const auto pid = static_cast<unsigned long long>(getpid());
#endif
    return std::to_string(pid) + "-" + std::to_string(++counter);
}
// Removes a staged file unless it was already renamed into place.
struct RemoveOnExit {
    fs::path path;
    explicit RemoveOnExit(fs::path file) : path(std::move(file)) {
        fs::remove(path);
    }
    ~RemoveOnExit() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
    RemoveOnExit(const RemoveOnExit&) = delete;
    RemoveOnExit& operator=(const RemoveOnExit&) = delete;
};
// Deterministic work counters for the perf gate (scripts/perf_gate.py): equal inputs and cache
// state give equal values on every run, machine and checkout directory.
struct Counters {
    uint64_t functions_lowered = 0; // `define`s in the emitted module (helpers included)
    uint64_t ir_instructions = 0;   // instruction lines inside those definitions
    uint64_t cgus_built = 0;        // codegen units lowered + compiled this build
    uint64_t cgus_reused = 0;       // codegen units taken from the cache
    uint64_t processes_spawned = 0; // child processes started (not the program `run` executes)
    // Bytes of compiler-determined content fingerprinted: module sources, interfaces and IR.
    // Native artifacts (object, executable, runtime: host toolchain + SDK) and key strings
    // (paths, environment) are hashed too but vary per host / directory, so are not counted.
    uint64_t bytes_hashed = 0;
    void count_ir(const std::string& ir) {
        bool body = false;
        for (size_t at = 0; at < ir.size();) {
            auto end = ir.find('\n', at);
            if (end == std::string::npos) {
                end = ir.size();
            }
            const std::string_view line(ir.data() + at, end - at);
            if (line.starts_with("define ")) {
                ++functions_lowered;
                body = true;
            } else if (line == "}") {
                body = false;
            } else if (body && line.starts_with("  ") && !line.starts_with("  ;")) {
                ++ir_instructions;
            }
            at = end + 1;
        }
    }
};
// Test-only (perf gate tests): CRUX_INTERNAL_SLOW_LLVM_IR_MS=N (decimal, <= 600000) makes the
// llvm_ir stage busy-wait N ms. A spin, not a sleep: the gate compares child-tree CPU time, which
// a sleeping process would not raise. Anything else (empty, non-digits, too large) is ignored.
uint64_t slow_llvm_ir_ms() {
    constexpr uint64_t ceiling = 600000;
    const auto raw = environment_value("CRUX_INTERNAL_SLOW_LLVM_IR_MS");
    if (!raw || raw->empty() || raw->size() > 6) {
        return 0;
    }
    uint64_t value = 0;
    for (char c : *raw) {
        if (c < '0' || c > '9') {
            return 0;
        }
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    return value <= ceiling ? value : 0;
}
void spin_for(uint64_t milliseconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    volatile uint64_t sink = 0;
    while (std::chrono::steady_clock::now() < until) {
        sink = sink + 1;
    }
}
struct Timings {
    std::map<std::string, double> stages;
    Counters counters;
    bool hit = false;
    bool runtime_hit = false;
    template <class F> auto measure(const std::string& name, F action) {
        auto before = std::chrono::steady_clock::now();
        if constexpr (std::is_void_v<decltype(action())>) {
            action();
            stages[name] =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
        } else {
            auto result = action();
            stages[name] =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
            return result;
        }
    }
    std::string json() const {
        std::ostringstream out;
        out << "{\"schema_version\":\"0.2\",\"cache_hit\":" << (hit ? "true" : "false")
            << ",\"runtime_cache_hit\":" << (runtime_hit ? "true" : "false")
            << ",\"milliseconds\":{";
        size_t i = 0;
        for (const auto& [name, ms] : stages) {
            out << (i++ ? "," : "") << json_string(name) << ':' << ms;
        }
        const auto& c = counters;
        out << "},\"counters\":{\"functions_lowered\":" << c.functions_lowered
            << ",\"ir_instructions\":" << c.ir_instructions << ",\"cgus_built\":" << c.cgus_built
            << ",\"cgus_reused\":" << c.cgus_reused
            << ",\"processes_spawned\":" << c.processes_spawned
            << ",\"bytes_hashed\":" << c.bytes_hashed;
        return out.str() + "}}\n";
    }
};

} // namespace
static int run_compiler(int argc, char** argv) {
    bool json = false, release = false, trace_resources = false;
    std::string command = argc > 1 ? argv[1] : "help", target = host;
    fs::path input, output, timings_path, module_root, source_plan_path;
    fs::path cache_root = fs::path(".crux") / "compiler";
    Source source{"<command>", "", {}};
    std::map<std::string, std::string> checks = {
        {"syntax", "not_run"}, {"types", "not_run"}, {"ownership", "not_run"}};
    Timings timings;
    std::string active;
    // Detect JSON preference even if an earlier argument is invalid.
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--format" && std::string(argv[i + 1]) == "json") {
            json = true;
        }
    }
    try {
        static const std::set<std::string> known_commands = {
            "help", "--help", "-h", "--version", "capabilities", "check", "build", "run"};
        if (!known_commands.contains(command)) {
            source.fail("E0901", "command '" + command + "' is not implemented; use capabilities",
                        {0, 0});
        }
        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 >= argc) {
                    source.fail("E0005", "missing value after " + arg, {0, 0});
                }
                return argv[++i];
            };
            if (arg == "--format") {
                auto f = value();
                if (f != "json" && f != "human") {
                    source.fail("E0005", "format must be json or human", {0, 0});
                }
                json = f == "json";
            } else if (arg == "--release") {
                release = true;
            } else if (arg == "--trace-resources") {
                trace_resources = true;
            } else if (arg == "-o" || arg == "--output") {
                output = value();
            } else if (arg == "--timings") {
                timings_path = value();
            } else if (arg == "--module-root") {
                module_root = value();
            } else if (arg == "--source-plan") {
                source_plan_path = value();
            } else if (arg == "--cache-root") {
                cache_root = value();
            } else if (arg == "--target") {
                target = value();
            } else if (arg == "--error-limit") {
                const auto limit = parse_count(value());
                if (!limit) {
                    source.fail("E0005", "--error-limit takes a decimal count (0 = unlimited)",
                                {0, 0});
                }
                set_error_limit(*limit);
            } else if (arg.starts_with('-')) {
                source.fail("E0005", "unknown option '" + arg + "'", {0, 0});
            } else if (input.empty()) {
                input = arg;
            } else {
                source.fail("E0005", "only one source input is supported", {0, 0});
            }
        }
        if (command == "help" || command == "--help" || command == "-h") {
            help();
            return 0;
        }
        if (command == "--version") {
            std::cout << "cruxc " CRUX_COMPILER_VERSION "\n";
            return 0;
        }
        if (command == "capabilities") {
            if (!input.empty()) {
                source.fail("E0005", "capabilities takes no source input", {0, 0});
            }
            const auto* selected = find_target(target);
            if (!selected) {
                source.fail("E0901", "unknown target profile '" + target + "'", {0, 0});
            }
            capabilities(*selected);
            return 0;
        }
        if (command != "check" && command != "build" && command != "run") {
            source.fail("E0901", "command '" + command + "' is not implemented; use capabilities",
                        {0, 0});
        }
        if (command == "run" && json) {
            source.fail(
                "E0005",
                "run has process output; use build --format json followed by the executable",
                {0, 0});
        }
        if (input.empty()) {
            source.fail("E0005", "provide a .cx source file; use crux for manifest builds", {0, 0});
        }
        source.path = fs::absolute(input).lexically_normal().string();
        const auto* selected = find_target(target);
        if (!selected) {
            source.fail("E0901", "unknown target profile '" + target + "'", {0, 0});
        }
        if (command != "check" && !native_target_available(*selected)) {
            source.fail("E0901",
                        "native build backend for target '" + target +
                            "' is unavailable; use check for cross-target analysis",
                        {0, 0});
        }
        const char* const triple = selected->llvm_triple;
        auto entry =
            timings.measure("read", [&] { return read_bounded(input, source_size_limit()); });
        if (entry.status == BoundedRead::TooLarge) {
            source.fail("E0002", "source exceeds " + source_size_limit_text(), {0, 0});
        }
        if (entry.status == BoundedRead::NotRegular) {
            source.fail("E0005", "source input must be a regular file", {0, 0});
        }
        if (entry.status != BoundedRead::Ok) {
            throw std::runtime_error("cannot read " + input.string());
        }
        source.text = std::move(entry.text);
        active = "syntax";
        auto tokens = timings.measure("lex", [&] {
            source.validate();
            return lex(source);
        });
        auto module = timings.measure("parse", [&] { return parse(source, tokens); });
        if (!source.diagnostics.empty()) {
            throw Stop{};
        }
        std::unique_ptr<SourcePlan> source_plan;
        if (!source_plan_path.empty()) {
            if (!module_root.empty()) {
                source.fail("E0005", "--source-plan and --module-root cannot be combined", {0, 0});
            }
            source_plan = read_source_plan(source, source_plan_path);
        }
        if (module_root.empty()) {
            module_root = fs::path(source.path).parent_path();
        }
        auto program = timings.measure("load_modules", [&] {
            return load_program(source, std::move(module), module_root,
                                source_plan ? &*source_plan : nullptr, *selected);
        });
        checks[active] = "passed";
        const auto& entry_module = program.units[0]->module;
        auto protects_input = [&](const fs::path& destination) {
            if (!source_plan_path.empty() && same_path(destination, source_plan_path)) {
                return true;
            }
            if (source_plan) {
                for (const auto& [id, package] : source_plan->packages) {
                    (void)id;
                    if (!package.entry.empty() && same_path(destination, package.entry)) {
                        return true;
                    }
                }
            }
            for (const auto& unit : program.units) {
                if (same_path(destination, unit->source->path)) {
                    return true;
                }
            }
            return false;
        };
        if (!timings_path.empty() && protects_input(timings_path)) {
            source.fail("E0005", "timings must not overwrite an input source", {0, 0});
        }
        active = "types";
        timings.measure("resolve_and_typecheck", [&] { check(program, command != "check"); });
        checks[active] = "passed";
        active = "ownership";
        timings.measure("reference_loans", [&] { check_borrows(program); });
        checks[active] = "passed";
        active.clear();
        if (command == "check") {
            source.report(json, checks, "check", target);
            if (!timings_path.empty()) {
                write_file(timings_path, timings.json());
            }
            return 0;
        }
        checks["code_generation"] = "not_run";
        checks["link"] = "not_run";
        if (output.empty()) {
            output = fs::path(".crux") / "build" /
                     (entry_module.name +
#ifdef _WIN32
                      ".exe"
#else
                      ""
#endif
                     );
        }
        output = fs::absolute(output).lexically_normal();
        if (protects_input(output)) {
            source.fail("E0005", "output must not overwrite an input source", {0, 0});
        }
        if (!timings_path.empty() && same_path(output, timings_path)) {
            source.fail("E0005", "executable and timings destinations must differ", {0, 0});
        }
        if (!output.parent_path().empty()) {
            fs::create_directories(output.parent_path());
        }
        std::string option = release ? "-O2" : "-O0";
        fs::path clang_path = CRUX_CLANG_PATH;
        if (!fs::exists(clang_path)) {
            source.fail("E9000",
                        "pinned Clang is missing; reconfigure Crux with LLVM " CRUX_LLVM_VERSION,
                        {0, 0});
        }
        // Build-time hash of the compiler sources and build settings (see scripts/build_id.cmake).
        const std::string compiler_identity = CRUX_BUILD_ID;
        std::string toolchain =
            std::string(CRUX_LLVM_VERSION) + "\n" + clang_path.string() + "\n" +
            std::to_string(fs::last_write_time(clang_path).time_since_epoch().count()) + "\n" +
            compiler_identity;
        std::string environment;
        bool ambient_includes = false;
        for (const auto* name :
             {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "COMPILER_PATH",
              "GCC_EXEC_PREFIX", "LIBRARY_PATH", "LIB", "LIBPATH", "INCLUDE", "CL", "_CL_"}) {
            auto value = environment_value(name);
            environment += std::string(name) + '=' + (value ? fingerprint(*value) : "unset") + '\n';
            if (value && !value->empty() &&
                (std::string_view(name) == "CPATH" || std::string_view(name) == "C_INCLUDE_PATH" ||
                 std::string_view(name) == "CPLUS_INCLUDE_PATH" ||
                 std::string_view(name) == "OBJC_INCLUDE_PATH")) {
                ambient_includes = true;
            }
        }
        toolchain += "\nenvironment=" + fingerprint(environment);
        const fs::path linker_path = CRUX_LLD_PATH;
        if (!linker_path.empty()) {
            if (!fs::is_regular_file(linker_path)) {
                source.fail("E9000", "configured LLD is missing; reconfigure the compiler", {0, 0});
            }
            toolchain +=
                "\nlinker=" + linker_path.string() + '\n' +
                std::to_string(fs::last_write_time(linker_path).time_since_epoch().count());
        }
        std::string key = "crux-cache-3\n" + toolchain + "\n" + triple + "\n" + option + "\n" +
                          fs::canonical(module_root).string() + "\n" + output.string() + "\n" +
                          program_inputs(program) + "\n" + runtime +
                          "\ntrace=" + (trace_resources ? "1" : "0");
        // Concurrency protocol: every build writing `output` holds that output's lock while it
        // validates, builds and publishes, so its per-output cache directories are never shared
        // with a concurrent writer. The output lock lives beside the output, not under the cache
        // root: builds with different --cache-root values (or working directories) that write
        // the same output must still serialize. Locks are always taken output first, then
        // runtime slot.
        const auto lock_directory = fs::absolute(cache_root / "locks");
        std::optional<FileLock> output_lock;
        output_lock.emplace(fs::absolute(output).parent_path() /
                            ("." + output.filename().string() + ".crux-lock"));
        auto cache = fs::absolute(cache_root / "cache" /
                                  fingerprint(source.path + '\n' + output.string() + '\n' + option +
                                              "\ntrace=" + (trace_resources ? "1" : "0")));
        fs::create_directories(cache);
        auto ir = cache / "module.ll", object = cache / "module.o", key_file = cache / "inputs",
             artifact_file = cache / "artifacts";
        // Per-run scratch space: everything is produced here (or beside the output) and renamed
        // into place, so an interrupted build leaves no partially written artifact behind.
        std::optional<ScratchDirectory> staging_scope;
        staging_scope.emplace(cache / "staging");
        const auto& staging = *staging_scope;
        auto runtime_context = "crux-runtime-3\n" + toolchain + '\n' + triple + '\n' + option +
                               '\n' + runtime + "\ntrace=" + (trace_resources ? "1" : "0");
        const auto runtime_id = fingerprint(runtime_context);
        // The panic runtime depends only on its context, so builds share one slot per context
        // under the cache root. Ambient include overrides are never cached: they compile into
        // the per-build directory and leave the shared slot untouched.
        const auto runtime_slot =
            ambient_includes ? cache : fs::absolute(cache_root / "runtime" / runtime_id);
        auto runtime_source = runtime_slot / "panic.c", runtime_object = runtime_slot / "panic.o",
             runtime_dependencies = runtime_slot / "panic.d",
             runtime_inputs = runtime_slot / "runtime-inputs";
        // Links and fingerprints use a private copy, so a concurrent slot refresh can never
        // swap the object between validation and link (or block a rename on Windows).
        const auto runtime_copy = staging.path / "panic.o";
        int status = 0;
        {
            std::optional<FileLock> runtime_lock;
            if (!ambient_includes) {
                runtime_lock.emplace(lock_directory / ("runtime-" + runtime_id + ".lock"));
            }
            fs::create_directories(runtime_slot);
            timings.runtime_hit = timings.measure("runtime_cache_validation", [&] {
                if (ambient_includes || !fs::is_regular_file(runtime_inputs)) {
                    return false;
                }
                auto record = runtime_record(runtime_dependencies, runtime_object, runtime_context);
                return record && read_file(runtime_inputs) == *record;
            });
            if (!timings.runtime_hit) {
                active = "code_generation";
                // Invalidate the record before replacing the files it describes; staged outputs
                // are renamed into the slot so no reader ever sees a partial file.
                fs::remove(runtime_inputs);
                auto staged_object = runtime_object, staged_dependencies = runtime_dependencies;
                staged_object += ".staged";
                staged_dependencies += ".staged";
                replace_file(runtime_source, runtime);
                std::vector<std::string> runtime_args = {clang_path.string(),
                                                         "-target",
                                                         triple,
                                                         option,
                                                         "-ffunction-sections",
                                                         "-fdata-sections",
                                                         "-c",
                                                         runtime_source.string(),
                                                         "-MD",
                                                         "-MF",
                                                         staged_dependencies.string(),
                                                         "-o",
                                                         staged_object.string()};
                host_paths(runtime_args, CRUX_HOST_INCLUDE, "-isystem");
                runtime_args.push_back(std::string("-DCRUX_TRACE_RESOURCES=") +
                                       (trace_resources ? "1" : "0"));
                ++timings.counters.processes_spawned;
                status =
                    timings.measure("runtime_compilation", [&] { return process(runtime_args); });
                if (status) {
                    source.fail("E9001",
                                "panic runtime compilation failed; check host C headers/toolchain",
                                {0, 0});
                }
                publish_file(staged_object, runtime_object);
                publish_file(staged_dependencies, runtime_dependencies);
                auto record = runtime_record(runtime_dependencies, runtime_object, runtime_context);
                if (record) {
                    replace_file(runtime_inputs, *record);
                }
            }
            fs::copy_file(runtime_object, runtime_copy, fs::copy_options::overwrite_existing);
        }
        // Streamed: artifacts have no size limit (a large executable must not fail every build).
        auto artifacts = [&] {
            timings.counters.bytes_hashed += fs::file_size(ir);
            return file_fingerprint(output) + file_fingerprint(object) +
                   file_fingerprint(runtime_copy) + file_fingerprint(ir);
        };
        // A fault-injected build always regenerates, so a cached success can never hide it.
        const auto fault = ir_fault(environment_value("CRUX_INTERNAL_IR_FAULT"));
        const bool hit = timings.measure("artifact_validation", [&] {
            if (fault != IrFault::None || !timings.runtime_hit || !fs::is_regular_file(key_file) ||
                !fs::is_regular_file(artifact_file) || !fs::is_regular_file(output) ||
                !fs::is_regular_file(object) || !fs::is_regular_file(ir)) {
                return false;
            }
            // The key embeds every source byte, so it is as large as the program: read at most
            // its own size (a longer record is a miss), never a fixed cap that large programs
            // would exceed.
            const auto recorded = read_bounded(key_file, key.size());
            return recorded.status == BoundedRead::Ok && recorded.text == key &&
                   read_file(artifact_file) == artifacts();
        });
        if (!hit) {
            active = "code_generation";
            // Invalidate the key before touching anything it vouches for; it is written last.
            fs::remove(key_file);
            const auto staged_ir = staging.path / "module.ll",
                       staged_object = staging.path / "module.o";
            // Linked beside the output so the final rename stays on one volume. The name is
            // unique per process and build, so no other writer (or a leftover entry) can collide.
            const RemoveOnExit staged_output(output.parent_path() /
                                             ("." + output.stem().string() + ".crux-staged-" +
                                              unique_suffix() + output.extension().string()));
            ++timings.counters.cgus_built;
            timings.measure("llvm_ir", [&] {
                auto ir_text = llvm_ir(
                    program, {trace_resources, fault == IrFault::Type, fault == IrFault::Width});
                spin_for(slow_llvm_ir_ms());
                inject_ir_fault(ir_text, fault);
                timings.counters.count_ir(ir_text);
                write_file(staged_ir, ir_text);
            });
            ++timings.counters.processes_spawned;
            status = timings.measure("object_generation", [&] {
                return process({clang_path.string(), "-Wno-override-module", "-target", triple,
                                option, "-x", "ir", "-c", staged_ir.string(), "-o",
                                staged_object.string()});
            });
            if (status) {
                // Classify by a verify-only re-run: an LLVM rejection of the module is a
                // compiler bug (E9000), anything else a toolchain failure (E9001). Either way
                // the module is kept, bounded, as the slot's one failed-module.ll.
                const auto dump = failed_ir_path(cache);
                bool rejected = false;
                std::string excerpt;
                try {
                    // Output goes to the null device: a write that can fail would turn valid
                    // IR into an error exit.
#ifdef _WIN32
                    const std::string null_device = "NUL";
#else
                    const std::string null_device = "/dev/null";
#endif
                    ++timings.counters.processes_spawned;
                    const auto verify = capture_process(
                        {clang_path.string(), "-Wno-override-module", "-target", triple, "-x", "ir",
                         "-S", "-emit-llvm", staged_ir.string(), "-o", null_device},
                        size_t{64} * 1024);
                    rejected = llvm_rejected_ir(verify);
                    excerpt =
                        ir_error_excerpt(verify.err, staged_ir.string(), dump.filename().string());
                } catch (const std::exception&) {
                    // A verify run that cannot start gives no verdict: a toolchain failure.
                    rejected = false;
                }
                std::string saved;
                try {
                    save_failed_ir(staged_ir, dump);
                    saved = "; IR saved to " + dump.string();
                } catch (const std::exception& error) {
                    saved = std::string("; IR not saved: ") + error.what();
                }
                if (rejected) {
                    source.fail("E9000",
                                "internal compiler error: LLVM rejected the generated IR: " +
                                    (excerpt.empty() ? std::string("no diagnostic") : excerpt) +
                                    saved + "; please report",
                                {0, 0});
                }
                source.fail("E9001",
                            "LLVM object generation failed; see toolchain diagnostics" + saved,
                            {0, 0});
            }
            checks[active] = "passed";
            active = "link";
            std::vector<std::string> link_args = {clang_path.string(),
                                                  "-target",
                                                  triple,
                                                  staged_object.string(),
                                                  runtime_copy.string(),
                                                  "-o",
                                                  staged_output.path.string()};
#ifdef _WIN32
            link_args.push_back("-fuse-ld=lld");
            link_args.push_back("-Wl,/OPT:REF");
            // An 8 MiB main stack, the Linux/macOS default: values up to the 1 MiB storage
            // limit live in frames. Overflow still faults on the guard page (__chkstk probes).
            link_args.push_back("-Wl,/STACK:8388608");
#else
            if (!linker_path.empty()) {
                link_args.push_back("--ld-path=" + linker_path.string());
            }
            link_args.push_back("-Wl,--gc-sections");
#endif
            host_paths(link_args, CRUX_HOST_LIB, "-L");
            ++timings.counters.processes_spawned;
            status = timings.measure("link", [&] { return process(link_args); });
            if (status) {
                source.fail("E9002",
                            "native link failed; install/configure the host C SDK and linker",
                            {0, 0});
            }
            // Record what this build produced, fingerprinted before publication: re-reading the
            // published paths afterwards could fingerprint another writer's file.
            timings.counters.bytes_hashed += fs::file_size(staged_ir);
            const auto produced = file_fingerprint(staged_output.path) +
                                  file_fingerprint(staged_object) + file_fingerprint(runtime_copy) +
                                  file_fingerprint(staged_ir);
            publish_file(staged_ir, ir);
            publish_file(staged_object, object);
            publish_file(staged_output.path, output);
            replace_file(artifact_file, produced);
            // A good build retires the slot's earlier failed module.
            std::error_code ignored;
            fs::remove(failed_ir_path(cache), ignored);
        } else {
            timings.hit = true;
            ++timings.counters.cgus_reused;
        }
        checks["code_generation"] = "passed";
        checks["link"] = "passed";
        active.clear();
        // Content hashes (sources, interfaces) count toward the bytes_hashed counter.
        auto content_fingerprint = [&](const std::string& text) {
            timings.counters.bytes_hashed += text.size();
            return fingerprint(text);
        };
        std::ostringstream metadata;
        metadata << "{\"schema_version\":\"0.1\",\"source_fingerprint\":"
                 << json_string(content_fingerprint(source.text))
                 << ",\"public_interface_fingerprint\":"
                 << json_string(content_fingerprint(interface_text(entry_module)))
                 << ",\"target\":" << json_string(triple)
                 << ",\"target_model\":" << target_description_json(*selected)
                 << ",\"optimization\":" << json_string(option)
                 << ",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"output\":"
                 << json_string(output.string()) << ",\"modules\":[";
        for (size_t i = 0; i < program.units.size(); ++i) {
            const auto& unit = *program.units[i];
            metadata << (i ? "," : "") << "{\"name\":" << json_string(unit.module.name)
                     << ",\"file\":" << json_string(unit.source->path) << ",\"source_fingerprint\":"
                     << json_string(content_fingerprint(unit.source->text))
                     << ",\"public_interface_fingerprint\":"
                     << json_string(content_fingerprint(interface_text(unit.module)))
                     << ",\"inactive_spans\":[";
            for (size_t j = 0; j < unit.inactive_spans.size(); ++j) {
                metadata << (j ? "," : "") << "{\"start_byte\":" << unit.inactive_spans[j].start
                         << ",\"end_byte\":" << unit.inactive_spans[j].end << '}';
            }
            metadata << "]}";
        }
        metadata << "]}\n";
        replace_file(cache / "metadata.json", metadata.str());
        if (!hit) {
            replace_file(key_file, key);
        }
        // Scratch space belongs to the lock holder: remove it before releasing the lock.
        staging_scope.reset();
        output_lock.reset();
        if (!timings_path.empty()) {
            write_file(timings_path, timings.json());
        }
        source.report(json, checks, "build", target);
        if (command == "run") {
            return process({output.string()});
        }
        if (!json) {
            std::cout << "Built " << output.string() << (hit ? " (cache hit)" : "") << '\n';
        }
        return 0;
    } catch (const Stop&) {
        if (!active.empty()) {
            checks[active] =
                !source.diagnostics.empty() && (source.diagnostics.back().code == "E0901" ||
                                                source.diagnostics.back().code == "E0902")
                    ? "unsupported"
                    : "failed";
        }
    } catch (const std::exception& e) {
        source.diagnostics.push_back({"E9000", e.what(), {0, 0}, std::nullopt});
        if (!active.empty()) {
            checks[active] = "failed";
        }
    }
    source.report(json, checks, command == "check" ? "check" : "build", target);
    return 1;
}

int main(int argc, char** argv) {
    try {
        // The whole invocation, destructors included, runs on the frontend stack (stack.hpp).
        return crux::run_on_frontend_stack([&] { return run_compiler(argc, argv); });
    } catch (const std::exception& error) {
        std::fprintf(stderr, "cruxc: fatal error: %s\n", error.what());
    } catch (...) {
        std::fputs("cruxc: unknown fatal error\n", stderr);
    }
    return 1;
}
