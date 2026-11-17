#include "build_id.hpp"
#include "config.hpp"
#include "coval.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace fs = std::filesystem;
using namespace coval;
namespace {
const char* const host = host_target().name;
constexpr char runtime[] = R"C(#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
_Noreturn void coval_panic(const char* category, const char* file, unsigned line, unsigned column) {
    fprintf(stderr, "%s:%u:%u: %s\n", file, line, column, category);
    fflush(stderr);
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}
#if COVAL_TRACE_RESOURCES
typedef union {
    long double alignment;
    void* pointer_alignment;
    struct { uint64_t id; } info;
} CovalHeader;
static uint64_t next_resource;
#endif
void* coval_allocate(size_t bytes, const char* type, const char* file, unsigned line, unsigned column) {
    if (!bytes) { bytes = 1; }
#if COVAL_TRACE_RESOURCES
    if (bytes > SIZE_MAX - sizeof(CovalHeader) || next_resource == UINT64_MAX) {
        coval_panic("P0005: allocation failed", file, line, column);
    }
    CovalHeader* header = malloc(sizeof(CovalHeader) + bytes);
    if (!header) { coval_panic("P0005: allocation failed", file, line, column); }
    header->info.id = ++next_resource;
    fprintf(stderr, "coval.alloc %llu %s\n", (unsigned long long)header->info.id, type);
    return header + 1;
#else
    (void)type;
    void* pointer = malloc(bytes);
    if (!pointer) { coval_panic("P0005: allocation failed", file, line, column); }
    return pointer;
#endif
}
void coval_deallocate(void* pointer, const char* type) {
#if COVAL_TRACE_RESOURCES
    CovalHeader* header = (CovalHeader*)pointer - 1;
    fprintf(stderr, "coval.free %llu %s\n", (unsigned long long)header->info.id, type);
    free(header);
#else
    (void)type;
    free(pointer);
#endif
}
void coval_note_drop(const char* type) {
#if COVAL_TRACE_RESOURCES
    fprintf(stderr, "coval.drop %s\n", type);
#else
    (void)type;
#endif
}
)C";
void help() {
    std::cout << "Coval " COVAL_COMPILER_VERSION " (LLVM " COVAL_LLVM_VERSION ")\n"
                 "  covalc check FILE.coval [--format json]\n"
                 "  covalc build FILE.coval [-o PATH] [--release] [--format json]\n"
                 "  covalc run FILE.coval [--release]\n"
                 "  covalc capabilities [--format json]\n"
                 "Options: --module-root DIRECTORY or --source-plan INPUTS.toml, --cache-root "
                 "DIRECTORY, --target "
              << host << ", --timings PATH.json, --trace-resources\n";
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
        << "{\"schema_version\":\"0.1\",\"compiler_version\":\"" COVAL_COMPILER_VERSION
           "\",\"language_version\":\"" COVAL_LANGUAGE_VERSION "\","
           "\"stage\":\"M0/M1/M2 partial\",\"llvm_version\":\"" COVAL_LLVM_VERSION "\",\"host\":"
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
           "\"shared_slices\"],"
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
           "\"syntax_addendum_version\":\"" COVAL_SYNTAX_ADDENDUM_VERSION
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
           "\"formatter\":{\"command\":\"coval "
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
std::optional<std::string> environment_value(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    size_t size = 0;
    auto status = _dupenv_s(&value, &size, name);
    std::unique_ptr<char, decltype(&std::free)> storage(value, &std::free);
    if (status) {
        throw std::runtime_error("cannot inspect compiler environment");
    }
#else
    const char* value = std::getenv(name);
#endif
    return value ? std::optional<std::string>{value} : std::nullopt;
}
struct Timings {
    std::map<std::string, double> stages;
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
        out << "{\"schema_version\":\"0.1\",\"cache_hit\":" << (hit ? "true" : "false")
            << ",\"runtime_cache_hit\":" << (runtime_hit ? "true" : "false")
            << ",\"milliseconds\":{";
        size_t i = 0;
        for (const auto& [name, ms] : stages) {
            out << (i++ ? "," : "") << json_string(name) << ':' << ms;
        }
        return out.str() + "}}\n";
    }
};

} // namespace
static int run_compiler(int argc, char** argv) {
    bool json = false, release = false, trace_resources = false;
    std::string command = argc > 1 ? argv[1] : "help", target = host;
    fs::path input, output, timings_path, module_root, source_plan_path;
    fs::path cache_root = fs::path(".coval") / "compiler";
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
            std::cout << "covalc " COVAL_COMPILER_VERSION "\n";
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
            source.fail("E0005", "provide a .coval source file; use coval for manifest builds",
                        {0, 0});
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
        timings.measure("read", [&] { source.text = read_file(input); });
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
            output = fs::path(".coval") / "build" /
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
        fs::path clang_path = COVAL_CLANG_PATH;
        if (!fs::exists(clang_path)) {
            source.fail("E9000",
                        "pinned Clang is missing; reconfigure Coval with LLVM " COVAL_LLVM_VERSION,
                        {0, 0});
        }
        // Build-time hash of the compiler sources and build settings (see scripts/build_id.cmake).
        const std::string compiler_identity = COVAL_BUILD_ID;
        std::string toolchain =
            std::string(COVAL_LLVM_VERSION) + "\n" + clang_path.string() + "\n" +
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
        const fs::path linker_path = COVAL_LLD_PATH;
        if (!linker_path.empty()) {
            if (!fs::is_regular_file(linker_path)) {
                source.fail("E9000", "configured LLD is missing; reconfigure the compiler", {0, 0});
            }
            toolchain +=
                "\nlinker=" + linker_path.string() + '\n' +
                std::to_string(fs::last_write_time(linker_path).time_since_epoch().count());
        }
        std::string key = "coval-cache-2\n" + toolchain + "\n" + triple + "\n" + option + "\n" +
                          fs::canonical(module_root).string() + "\n" + output.string() + "\n" +
                          program_inputs(program) + "\n" + runtime +
                          "\ntrace=" + (trace_resources ? "1" : "0");
        auto cache = fs::absolute(cache_root / "cache" /
                                  fingerprint(source.path + output.string() + option));
        fs::create_directories(cache);
        auto ir = cache / "module.ll", object = cache / "module.o", key_file = cache / "inputs",
             artifact_file = cache / "artifacts";
        auto runtime_context = "coval-runtime-2\n" + toolchain + '\n' + triple + '\n' + option +
                               '\n' + runtime + "\ntrace=" + (trace_resources ? "1" : "0");
        // The panic runtime depends only on its context, so builds share one slot per context
        // under the cache root. Ambient include overrides are never cached: they compile into
        // the per-build directory and leave the shared slot untouched.
        const auto runtime_slot =
            ambient_includes ? cache
                             : fs::absolute(cache_root / "runtime" / fingerprint(runtime_context));
        fs::create_directories(runtime_slot);
        auto runtime_source = runtime_slot / "panic.c", runtime_object = runtime_slot / "panic.o",
             runtime_dependencies = runtime_slot / "panic.d",
             runtime_inputs = runtime_slot / "runtime-inputs";
        timings.runtime_hit = timings.measure("runtime_cache_validation", [&] {
            if (ambient_includes || !fs::is_regular_file(runtime_inputs)) {
                return false;
            }
            auto record = runtime_record(runtime_dependencies, runtime_object, runtime_context);
            return record && read_file(runtime_inputs) == *record;
        });
        const bool hit = timings.measure("artifact_validation", [&] {
            if (!fs::exists(key_file) || !fs::exists(artifact_file) || !fs::exists(output) ||
                !fs::exists(object) || !fs::exists(runtime_object) || !fs::exists(ir)) {
                return false;
            }
            return timings.runtime_hit && read_file(key_file) == key &&
                   read_file(artifact_file) ==
                       fingerprint(read_file(output)) + fingerprint(read_file(object)) +
                           fingerprint(read_file(runtime_object)) + fingerprint(read_file(ir));
        });
        if (!hit) {
            active = "code_generation";
            timings.measure("llvm_ir", [&] { write_file(ir, llvm_ir(program, trace_resources)); });
            int status = timings.measure("object_generation", [&] {
                return process({clang_path.string(), "-Wno-override-module", "-target", triple,
                                option, "-x", "ir", "-c", ir.string(), "-o", object.string()});
            });
            if (status) {
                source.fail("E9001", "LLVM object generation failed; see toolchain diagnostics",
                            {0, 0});
            }
            if (!timings.runtime_hit) {
                // Staged outputs are renamed into the slot so readers never see partial files.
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
                host_paths(runtime_args, COVAL_HOST_INCLUDE, "-isystem");
                runtime_args.push_back(std::string("-DCOVAL_TRACE_RESOURCES=") +
                                       (trace_resources ? "1" : "0"));
                status =
                    timings.measure("runtime_compilation", [&] { return process(runtime_args); });
                if (status) {
                    source.fail("E9001",
                                "panic runtime compilation failed; check host C headers/toolchain",
                                {0, 0});
                }
                // Invalidate the record before replacing the files it describes.
                fs::remove(runtime_inputs);
                publish_file(staged_object, runtime_object);
                publish_file(staged_dependencies, runtime_dependencies);
                auto record = runtime_record(runtime_dependencies, runtime_object, runtime_context);
                if (record) {
                    replace_file(runtime_inputs, *record);
                }
            }
            checks[active] = "passed";
            active = "link";
            std::vector<std::string> link_args = {
                clang_path.string(),     "-target", triple,         object.string(),
                runtime_object.string(), "-o",      output.string()};
#ifdef _WIN32
            link_args.push_back("-fuse-ld=lld");
            link_args.push_back("-Wl,/OPT:REF");
#else
            if (!linker_path.empty()) {
                link_args.push_back("--ld-path=" + linker_path.string());
            }
            link_args.push_back("-Wl,--gc-sections");
#endif
            host_paths(link_args, COVAL_HOST_LIB, "-L");
            status = timings.measure("link", [&] { return process(link_args); });
            if (status) {
                source.fail("E9002",
                            "native link failed; install/configure the host C SDK and linker",
                            {0, 0});
            }
            write_file(key_file, key);
            write_file(artifact_file,
                       fingerprint(read_file(output)) + fingerprint(read_file(object)) +
                           fingerprint(read_file(runtime_object)) + fingerprint(read_file(ir)));
        } else {
            timings.hit = true;
        }
        checks["code_generation"] = "passed";
        checks["link"] = "passed";
        active.clear();
        std::ostringstream metadata;
        metadata << "{\"schema_version\":\"0.1\",\"source_fingerprint\":"
                 << json_string(fingerprint(source.text)) << ",\"public_interface_fingerprint\":"
                 << json_string(fingerprint(interface_text(entry_module)))
                 << ",\"target\":" << json_string(triple)
                 << ",\"target_model\":" << target_description_json(*selected)
                 << ",\"optimization\":" << json_string(option)
                 << ",\"llvm_version\":\"" COVAL_LLVM_VERSION "\",\"output\":"
                 << json_string(output.string()) << ",\"modules\":[";
        for (size_t i = 0; i < program.units.size(); ++i) {
            const auto& unit = *program.units[i];
            metadata << (i ? "," : "") << "{\"name\":" << json_string(unit.module.name)
                     << ",\"file\":" << json_string(unit.source->path)
                     << ",\"source_fingerprint\":" << json_string(fingerprint(unit.source->text))
                     << ",\"public_interface_fingerprint\":"
                     << json_string(fingerprint(interface_text(unit.module)))
                     << ",\"inactive_spans\":[";
            for (size_t j = 0; j < unit.inactive_spans.size(); ++j) {
                metadata << (j ? "," : "") << "{\"start_byte\":" << unit.inactive_spans[j].start
                         << ",\"end_byte\":" << unit.inactive_spans[j].end << '}';
            }
            metadata << "]}";
        }
        metadata << "]}\n";
        write_file(cache / "metadata.json", metadata.str());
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
        return run_compiler(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "covalc: fatal error: %s\n", error.what());
    } catch (...) {
        std::fputs("covalc: unknown fatal error\n", stderr);
    }
    return 1;
}
