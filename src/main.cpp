#include "build_cache.hpp"
#include "build_id.hpp"
#include "codegen/cgu.hpp"
#include "codegen/emit.hpp"
#include "codegen/link.hpp"
#include "codegen/llvm_api.hpp"
#include "codegen/llvm_sink.hpp"
#include "codegen/pool.hpp"
#include "codegen/sink_check.hpp"
#include "config.hpp"
#include "crash.hpp"
#include "crux.hpp"
#include "runtime_embed.hpp"
#include "stack.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <set>
#include <string_view>
#include <tuple>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

// Sanitized builds (clang __has_feature, gcc __SANITIZE_*) exit through the normal return path.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CRUX_NO_FAST_EXIT 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CRUX_NO_FAST_EXIT 1
#endif
#endif
#ifndef CRUX_NO_FAST_EXIT
#define CRUX_NO_FAST_EXIT 0
#endif

namespace fs = std::filesystem;
using namespace crux;
namespace {
const char* const host = host_target().name;
void help() {
    std::cout << "Crux " CRUX_COMPILER_VERSION " (LLVM " CRUX_LLVM_VERSION ")\n"
                 "  cruxc check FILE.cx [--format json]\n"
                 "  cruxc build FILE.cx [-o PATH] [--release] [--format json]\n"
                 "  cruxc run FILE.cx [--release]\n"
                 "  cruxc capabilities [--format json]\n"
                 "Options: --module-root DIRECTORY or --source-plan INPUTS.toml, --cache-root "
                 "DIRECTORY, --target "
              << host
              << ", --timings PATH.json, --trace-resources, --emit-llvm (keep the cache slot's "
                 "ir/<cgu>.ll), --error-limit N (per-file parser "
                 "errors, default "
              << default_error_limit
              << ", 0 = unlimited), -j N (codegen threads, default: one per hardware "
                 "thread)\n";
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
           "\"object_generation\",\"native_linking\",\"module_incremental_cache\",\"value_"
           "structs\","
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
           "\"subslicing\",\"type_aliases\",\"inprocess_llvm\",\"parallel_codegen\"],"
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
// One LLVM context and the module built in it (in-process codegen, P1b 11a): the module is
// disposed before its context, on every path.
struct LlvmModule {
    explicit LlvmModule(const LlvmApi& llvm) : api(llvm), context(llvm.LLVMContextCreate()) {}
    ~LlvmModule() {
        if (module) {
            api.LLVMDisposeModule(module);
        }
        api.LLVMContextDispose(context);
    }
    LlvmModule(const LlvmModule&) = delete;
    LlvmModule& operator=(const LlvmModule&) = delete;
    const LlvmApi& api;
    LLVMContextRef context;
    LLVMModuleRef module = nullptr;
};
// A copy of `text` as an LLVM memory buffer named `name` (diagnostics cite it), freed on exit.
struct LlvmBuffer {
    LlvmBuffer(const LlvmApi& llvm, const std::string& text, const std::string& name)
        : api(llvm), buffer(llvm.LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(),
                                                                           name.c_str())) {}
    ~LlvmBuffer() {
        api.LLVMDisposeMemoryBuffer(buffer);
    }
    LlvmBuffer(const LlvmBuffer&) = delete;
    LlvmBuffer& operator=(const LlvmBuffer&) = delete;
    const LlvmApi& api;
    LLVMMemoryBufferRef buffer;
};
// Takes an LLVM-allocated message (LLVMDisposeMessage).
std::string take_llvm_message(const LlvmApi& api, char* message) {
    std::string text = message ? message : "no diagnostic";
    if (message) {
        api.LLVMDisposeMessage(message);
    }
    return text;
}
// Deterministic work counters for the perf gate (scripts/perf_gate.py): equal inputs and cache
// state give equal values on every run, machine and checkout directory.
struct Counters {
    uint64_t functions_lowered = 0; // `define`s in the emitted module (helpers included)
    uint64_t ir_instructions = 0;   // instruction lines inside those definitions
    uint64_t cgus_built = 0;        // codegen units lowered + compiled this build
    uint64_t cgus_reused = 0;       // codegen units taken from the cache
    uint64_t processes_spawned = 0; // child processes started (not the program `run` executes)
    // Bytes of compiler-determined content fingerprinted: module sources, interfaces and (under
    // --emit-llvm) IR.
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
    // A stage measured more than once (llvm_ir / object_generation once per CGU) sums its runs.
    template <class F> auto measure(const std::string& name, F action) {
        auto before = std::chrono::steady_clock::now();
        if constexpr (std::is_void_v<decltype(action())>) {
            action();
            stages[name] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
        } else {
            auto result = action();
            stages[name] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
            return result;
        }
    }
    std::string json() const {
        std::ostringstream out;
        out << "{\"schema_version\":\"0.2\",\"cache_hit\":" << (hit ? "true" : "false")
            << ",\"llvm_loaded\":" << (llvm_loaded() ? "true" : "false") << ",\"milliseconds\":{";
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
    bool json = false, release = false, trace_resources = false, emit_llvm = false;
    std::string command = argc > 1 ? argv[1] : "help", target = host;
    fs::path input, output, timings_path, module_root, source_plan_path;
    fs::path cache_root = fs::path(".crux") / "compiler";
    Source source{"<command>", "", {}};
    std::map<std::string, std::string> checks = {
        {"syntax", "not_run"}, {"types", "not_run"}, {"ownership", "not_run"}};
    Timings timings;
    std::string active;
    // -j: codegen worker threads (D37); 0 = default_workers (one per hardware thread).
    size_t jobs = 0;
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
            } else if (arg == "--emit-llvm") {
                emit_llvm = true;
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
            } else if (arg == "-j") {
                const auto count = parse_count(value());
                if (!count || *count == 0) {
                    source.fail("E0005", "-j takes a positive decimal thread count", {0, 0});
                }
                jobs = *count;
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
        std::string_view runtime_bytes;
        if (command != "check") {
            runtime_bytes = embedded_runtime(selected->llvm_triple, release, trace_resources);
            if (runtime_bytes.empty()) {
                source.fail("E9000",
                            "this compiler embeds no panic runtime for target '" + target +
                                "'; rebuild the compiler on that host",
                            {0, 0});
            }
        }
        const char* const triple = selected->llvm_triple;
        // P1c 15: the source plan, the toolchain identity and the cache layout are settled
        // before the frontend: the no-op fast path (D42) needs them, and a hit skips the
        // frontend entirely. Failures that used to be reported after the frontend still are.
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
        const std::string option = release ? "-O2" : "-O0";
        const auto fault = ir_fault(environment_value("CRUX_INTERNAL_IR_FAULT"));
        std::string llvm_identity, toolchain, runtime_context, link_identity;
        const std::string compiler_identity = CRUX_BUILD_ID;
        bool llvm_missing = false, linker_missing = false;
        if (command != "check") {
            // Code generation runs in process (fast-builds P1b 11a): the configured LLVM library is
            // the code generator. Its path, size and mtime identify it without loading it (a cache
            // hit never maps LLVM, D19), so the key names the configured version, not
            // LLVMGetVersion; a loaded library of another major version fails on first use.
            const fs::path llvm_library = CRUX_LLVM_LIBRARY;
            std::error_code unreadable;
            const auto llvm_size = fs::file_size(llvm_library, unreadable);
            const auto llvm_time =
                unreadable ? fs::file_time_type{} : fs::last_write_time(llvm_library, unreadable);
            llvm_missing = static_cast<bool>(unreadable);
            // D41: the code generator's identity keys every CGU object; the link-side toolchain
            // below (environment, linker, runtime) only the executable record.
            llvm_identity = std::string(CRUX_LLVM_VERSION) + "\n" + llvm_library.string() + "\n" +
                            std::to_string(llvm_size) + "\n" +
                            std::to_string(llvm_time.time_since_epoch().count());
            toolchain = llvm_identity + "\n" + compiler_identity;
            std::string environment;
            for (const auto* name :
                 {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
                  "COMPILER_PATH", "GCC_EXEC_PREFIX", "LIBRARY_PATH", "LIB", "LIBPATH", "INCLUDE",
                  "CL", "_CL_",
                  // lld-link reads extra options from these, like cl.exe from CL / _CL_.
                  "LINK", "_LINK_"}) {
                auto value = environment_value(name);
                environment +=
                    std::string(name) + '=' + (value ? fingerprint(*value) : "unset") + '\n';
            }
            toolchain += "\nenvironment=" + fingerprint(environment);
            const fs::path linker_path = CRUX_LINKER_PATH;
            linker_missing = !fs::is_regular_file(linker_path);
            if (!linker_missing) {
                toolchain +=
                    "\nlinker=" + linker_path.string() + '\n' +
                    std::to_string(fs::last_write_time(linker_path).time_since_epoch().count());
            }
            // The panic runtime is precompiled into this compiler (runtime_embed.hpp); its bytes
            // are keyed by content, so no runtime cache slot exists (crux-runtime-3 slots are
            // ignored).
            runtime_context = "crux-runtime-4\n" + fingerprint(runtime_bytes);
            // What the executable is linked with besides the CGU objects (D40 executable record).
            link_identity = "crux-link-1\n" + toolchain + "\n" + triple + "\n" + option + "\n" +
                            runtime_context;
        }
        const auto slot_for = [&](const fs::path& destination) {
            return fs::path("cache") /
                   fingerprint("crux-cache-5\n" + source.path + '\n' + destination.string() + '\n' +
                               option + "\ntrace=" + (trace_resources ? "1" : "0"));
        };
        // The default cache root is relative to the working directory, possibly an untrusted
        // checkout that ships `.crux` (or anything below it) as a link: staging is emptied with
        // remove_all and artifacts are renamed into the slot, so a link anywhere on the way
        // would delete or write outside the tree, and a linked slot would be read as a cache.
        // Refuse before anything is created, read or removed there. A relative root is checked
        // from its first component; an absolute (user-chosen) root from its own last component.
        // The slot's ir/ directory (--emit-llvm, D35) and the object store `objects/` (D40) are
        // written through the same way.
        const auto check_cache_links = [&](const fs::path& slot) {
            for (const auto& leaf : {slot / "staging", slot / "ir", fs::path("objects")}) {
                auto root = cache_root.lexically_normal();
                if (!root.has_filename() && root.has_relative_path()) {
                    root = root.parent_path(); // "dir/" -> "dir"
                }
                if (root.is_relative()) {
                    require_no_links({}, root / leaf, "cache directory");
                } else if (root.has_relative_path()) {
                    require_no_links(root.parent_path(), root.filename() / leaf, "cache directory");
                } else {
                    require_no_links(root, leaf, "cache directory");
                }
            }
        };
        std::optional<FileLock> output_lock;
        std::optional<Digest> secret_value;
        // D42 / D64: the request's input manifest: per source, explicit output (none = the
        // default output, recorded in the manifest), options. With -o it shares the CGU slot.
        const auto requested_output =
            output.empty() ? fs::path{} : fs::absolute(output).lexically_normal();
        const auto request_slot = slot_for(requested_output);
        const auto input_manifest_file = fs::absolute(cache_root / request_slot / "input-manifest");
        // Everything outside the sources that shapes the build: toolchain (compiler, LLVM,
        // environment, linker), runtime, target, options, the source plan as resolved, roots.
        const auto input_context_fields = [&] {
            std::vector<std::string> fields{"crux-input-1",
                                            toolchain,
                                            runtime_context,
                                            triple,
                                            target_description_json(*selected),
                                            option,
                                            trace_resources ? "trace" : "",
                                            source.path,
                                            fs::absolute(module_root).lexically_normal().string(),
                                            requested_output.string(),
                                            requested_output.empty() ? fs::current_path().string()
                                                                     : std::string(),
                                            fs::absolute(cache_root).lexically_normal().string()};
            for (const auto* name :
                 {"CRUX_INTERNAL_SOURCE_LIMIT", "CRUX_INTERNAL_METADATA_LIMIT",
                  "CRUX_INTERNAL_LINK_RSP_THRESHOLD", "CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT"}) {
                fields.push_back(environment_value(name).value_or("\x01unset"));
            }
            if (source_plan) {
                fields.push_back(source_plan->identity);
                fields.push_back(source_plan->entry_package);
                for (const auto& [id, package] : source_plan->packages) {
                    fields.push_back(id);
                    fields.push_back(package.root.string());
                    fields.push_back(package.source_root.string());
                    fields.push_back(package.entry.string());
                    fields.push_back(package.label);
                    for (const auto& [alias, target_id] : package.dependencies) {
                        std::string dependency = alias;
                        dependency += '=';
                        dependency += target_id;
                        fields.push_back(std::move(dependency));
                    }
                    fields.push_back("\x01end");
                }
            } else {
                fields.push_back("\x01no plan");
            }
            return fields;
        };
        std::optional<BoundedRead> entry_read; // the fast path's read, reused by the frontend
        fs::path hit_output;
        uint64_t hit_cgus = 0;
        // Fault-injected and --emit-llvm builds never use the store (D41, D59), nor this.
        const bool input_fast_path = command != "check" && !emit_llvm && fault == IrFault::None &&
                                     !environment_value("CRUX_INTERNAL_IR_FAULT_CGU") &&
                                     !environment_value("CRUX_INTERNAL_CACHE_FAULT") &&
                                     !llvm_missing && !linker_missing;
        const bool input_hit = input_fast_path && timings.measure("input_manifest", [&] {
            try {
                secret_value = cache_secret();
                const auto& secret = *secret_value;
                check_cache_links(request_slot);
                const auto recorded =
                    read_input_manifest(secret, input_manifest_file, input_manifest_size_bound());
                if (!recorded || !digest_equal(recorded->context,
                                               input_context(secret, input_context_fields()))) {
                    return false;
                }
                const fs::path recorded_output(recorded->output);
                if (requested_output.empty()) {
                    // The default output (named after the entry module, whose bytes are checked
                    // below): refuse a planted link as the slow path does.
                    require_no_links({}, fs::path(".crux") / "build", "build output directory");
                } else if (recorded_output != requested_output) {
                    return false;
                }
                // Inputs: every source read (keyed digest, size), then every probe replayed.
                entry_read = read_bounded(input, source_size_limit());
                const auto& first = recorded->files.front();
                if (entry_read->status != BoundedRead::Ok || first.path != source.path ||
                    first.size != entry_read->text.size() ||
                    !digest_equal(first.digest, product_digest(secret, entry_read->text))) {
                    return false;
                }
                // The other sources and the probes are independent reads: checked on the worker
                // pool (-j), stopping at the first difference (100k: ~1400 probes, ~200 files).
                const size_t other_files = recorded->files.size() - 1;
                const size_t items = other_files + recorded->probes.size();
                std::atomic<bool> unchanged{true};
                const auto escaped = run_pool(
                    jobs ? std::min(jobs, items) : default_workers(items), items, [&](size_t item) {
                        bool equal = false;
                        if (item < other_files) {
                            const auto& file = recorded->files[item + 1];
                            const auto now =
                                file_product_digest(secret, file.path, source_size_limit());
                            equal = now && now->size == file.size &&
                                    digest_equal(now->digest, file.digest);
                        } else {
                            const auto& probe = recorded->probes[item - other_files];
                            equal = evaluate_probe(probe) == probe.result;
                        }
                        if (!equal) {
                            unchanged = false;
                        }
                        return equal;
                    });
                if (!unchanged || std::any_of(escaped.begin(), escaped.end(),
                                              [](const auto& error) { return error != nullptr; })) {
                    return false;
                }
                // Deterministic work counter: a hit hashed every recorded source once (a miss
                // stops at a thread-order-dependent point and counts none of it).
                for (const auto& file : recorded->files) {
                    timings.counters.bytes_hashed += file.size;
                }
                // The destinations this build would refuse (the slow path reports them).
                const auto protects = [&](const fs::path& destination) {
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
                    for (const auto& file : recorded->files) {
                        if (same_path(destination, file.path)) {
                            return true;
                        }
                    }
                    return false;
                };
                if (!timings_path.empty() &&
                    (protects(timings_path) || same_path(recorded_output, timings_path))) {
                    return false;
                }
                // Products, under the output lock: the executable and the CGU manifest it was
                // linked under are the ones this manifest vouches for.
                output_lock.emplace(recorded_output.parent_path() /
                                    ("." + recorded_output.filename().string() + ".crux-lock"));
                const auto executable = file_product_digest(secret, recorded_output, UINT64_MAX);
                if (!executable || !digest_equal(executable->digest, recorded->executable)) {
                    output_lock.reset();
                    return false;
                }
                const auto slot_now = slot_for(recorded_output);
                check_cache_links(slot_now);
                const auto cgu_manifest =
                    read_bounded(fs::absolute(cache_root / slot_now / "manifest"),
                                 manifest_size_bound(manifest_read_entries(recorded->cgu_count)));
                if (cgu_manifest.status != BoundedRead::Ok ||
                    !digest_equal(product_digest(secret, cgu_manifest.text),
                                  recorded->cgu_manifest)) {
                    output_lock.reset();
                    return false;
                }
                // A hit is never an --emit-llvm build (D59): IR an earlier one left describes
                // another build.
                std::error_code stale_ir;
                fs::remove_all(fs::absolute(cache_root / slot_now / "ir"), stale_ir);
                hit_output = recorded_output;
                hit_cgus = recorded->cgu_count;
                return true;
            } catch (const std::exception&) {
                // Anything unexpected is a miss: the slow path reports real errors.
                output_lock.reset();
                return false;
            }
        });
        if (input_hit) {
            // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never
            // loaded); every check passed when the manifest was written and its inputs are equal.
            for (const auto* name : {"syntax", "types", "ownership", "code_generation", "link"}) {
                checks[name] = "passed";
            }
            timings.hit = true;
            timings.counters.cgus_reused += hit_cgus;
            output_lock.reset();
            if (!timings_path.empty()) {
                write_file(timings_path, timings.json());
            }
            source.report(json, checks, "build", target);
            if (command == "run") {
                return process({hit_output.string()});
            }
            if (!json) {
                std::cout << "Built " << hit_output.string() << " (cache hit)\n";
            }
            return 0;
        }
        auto entry = timings.measure("read", [&] {
            return entry_read ? std::move(*entry_read) : read_bounded(input, source_size_limit());
        });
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
            // The working directory may be an untrusted checkout: a planted `.crux` link must
            // not redirect the output, its lock or staged link products elsewhere.
            require_no_links({}, output.parent_path(), "build output directory");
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
        // Reported here, after the frontend and the output checks, as before the fast path
        // existed: the probes above only set the flags (a missing one also disables the fast
        // path, whose key would not match anyway).
        if (llvm_missing) {
            source.fail(
                "E9000",
                "configured LLVM library is missing; reconfigure Crux with LLVM " CRUX_LLVM_VERSION,
                {0, 0});
        }
        if (linker_missing) {
            source.fail("E9000", "configured linker is missing; reconfigure the compiler", {0, 0});
        }
        // Concurrency protocol: every build writing `output` holds that output's lock while it
        // validates, builds and publishes, so its per-output cache directories are never shared
        // with a concurrent writer. The output lock lives beside the output, not under the cache
        // root: builds with different --cache-root values (or working directories) that write
        // the same output must still serialize.
        // crux-cache-5 (P1c 14b): the slot holds the CGU manifest (D40), metadata.json, ir/ and
        // staging; objects live in the shared store `objects/`. Slots of crux-cache-4 (one
        // whole-program key, cgu-<i>.o per slot) are orphaned by the new name.
        const auto slot = slot_for(output);
        check_cache_links(slot);
        output_lock.emplace(fs::absolute(output).parent_path() /
                            ("." + output.filename().string() + ".crux-lock"));
        auto cache = fs::absolute(cache_root / slot);
        fs::create_directories(cache);
        const auto object_directory = fs::absolute(cache_root / "objects");
        fs::create_directories(object_directory);
        // D33: one object per CGU, and under --emit-llvm one `ir/<i>.ll` each (D35).
        const auto cgus = partition(program, release);
        const size_t cgu_count = cgus.cgus.size();
        const auto object_name = [](size_t i) { return "cgu-" + std::to_string(i) + ".o"; };
        const auto ir_name = [](size_t i) { return std::to_string(i) + ".ll"; };
        auto ir_directory = cache / "ir", manifest_file = cache / "manifest",
             runtime_object = cache / "panic.o";
        // Per-run scratch space: everything is produced here (or beside the output) and renamed
        // into place, so an interrupted build leaves no partially written artifact behind.
        std::optional<ScratchDirectory> staging_scope;
        staging_scope.emplace(cache / "staging");
        const auto& staging = *staging_scope;
        int status = 0;
        // D41: fault-injected builds never read or write the store (a cached success can never
        // hide a fault). D59: --emit-llvm builds neither: the IR text comes from lowering, so
        // every CGU is rebuilt.
        const bool use_store = fault == IrFault::None && !emit_llvm;
        const auto secret = secret_value ? *secret_value : cache_secret();
        const ObjectStore store(object_directory, secret);
        std::vector<Digest> keys, digests(cgu_count);
        std::vector<uint64_t> sizes(cgu_count, 0);
        // Where each CGU's object is for the link: the store (reused) or staging (built).
        std::vector<fs::path> objects(cgu_count);
        std::vector<bool> reused(cgu_count, false);
        std::vector<size_t> misses;
        // The slot's previous manifest (verified), if any: its earlier entries are carried into
        // the new one (D60), so reverting an edit reuses the objects built before it.
        std::optional<Manifest> manifest;
        const bool hit = timings.measure("artifact_validation", [&] {
            keys = cgu_keys(secret,
                            {compiler_identity, llvm_identity, target_description_json(*selected),
                             triple, release, trace_resources, emit_llvm},
                            program, cgus, &timings.counters.bytes_hashed);
            if (use_store) {
                manifest = read_manifest(secret, manifest_file, manifest_read_entries(cgu_count));
            }
            std::map<Digest, const ManifestEntry*> recorded;
            if (manifest) {
                for (const auto& entry : manifest->cgus) {
                    recorded.emplace(entry.key, &entry);
                }
            }
            // Every reused object is re-hashed against its MAC'd record (no mtime trust).
            for (size_t i = 0; i < cgu_count; ++i) {
                const auto found = recorded.find(keys[i]);
                if (found != recorded.end() &&
                    store.get(keys[i], found->second->digest, found->second->size)) {
                    reused[i] = true;
                    digests[i] = found->second->digest;
                    sizes[i] = found->second->size;
                    objects[i] = store.path(keys[i]);
                } else {
                    misses.push_back(i);
                }
            }
            if (!misses.empty() || !manifest) {
                return false;
            }
            // Every object reused: the executable is current only if its record (link
            // identity, these keys in link order, its bytes) is the one the manifest vouches for.
            const auto record = executable_record(secret, link_identity, keys, output);
            return record && digest_equal(*record, manifest->executable);
        });
        // The record of the executable this build linked (none on a hit).
        std::optional<Digest> linked;
        if (!hit) {
            active = "code_generation";
            // staged_ir: scratch for a rejected CGU's text (reject); the --emit-llvm texts go
            // to staging/ir/<i>.ll, the objects to staging/cgu-<i>.o.
            const auto staged_ir = staging.path / "module.ll", staged_irs = staging.path / "ir",
                       staged_runtime = staging.path / "panic.o";
            if (emit_llvm) {
                fs::create_directories(staged_irs);
            }
            // Linked beside the output so the final rename stays on one volume. The name is
            // unique per process and build, so no other writer (or a leftover entry) can collide.
            const RemoveOnExit staged_output(output.parent_path() /
                                             ("." + output.stem().string() + ".crux-staged-" +
                                              unique_suffix() + output.extension().string()));
            const LoweringOptions lowering_options{
                trace_resources, fault == IrFault::Type, fault == IrFault::Width,
                fault == IrFault::Verify, fault == IrFault::LlvmFatal};
            const bool check_sinks_enabled =
                environment_value("CRUX_INTERNAL_SINK_CHECK") == std::optional<std::string>("1");
            // A module LLVM rejects is a compiler bug (E9000): reported with a bounded excerpt,
            // its text (TextSink: the built module discards local names) kept, bounded, as the
            // slot's one failed-module.ll.
            const auto reject = [&](const std::string& diagnostic, const std::string& text) {
                const auto dump = failed_ir_path(cache);
                std::string saved;
                try {
                    write_file(staged_ir, text);
                    save_failed_ir(staged_ir, dump);
                    saved = "; IR saved to " + dump.string();
                } catch (const std::exception& error) {
                    saved = std::string("; IR not saved: ") + error.what();
                }
                const auto excerpt =
                    ir_error_excerpt(diagnostic, staged_ir.string(), dump.filename().string());
                source.fail("E9000",
                            "internal compiler error: LLVM rejected the generated IR: " +
                                (excerpt.empty() ? std::string("no diagnostic") : excerpt) + saved +
                                "; please report",
                            {0, 0});
            };
            // D24: from here to the object, an LLVM fatal error or a crash ends the process with
            // this E9001 report, formatted now so the handlers only write it.
            const auto report_text = [&](const std::string& message) {
                auto failed = checks;
                failed[active] = "failed";
                source.diagnostics.push_back({"E9001", message, {0, 0}, std::nullopt});
                std::ostringstream text;
                source.report(json, failed, "build", target, text, text);
                source.diagnostics.pop_back();
                return text.str();
            };
            CrashEnvelope envelope;
            envelope.fd = json ? 1 : 2;
            envelope.json = json;
            envelope.crash = report_text(
                "internal compiler error: compiler crashed during code generation; please report");
            const std::string reason_mark = "@crux-llvm-reason@";
            const auto fatal = report_text("internal compiler error: LLVM failed: " + reason_mark +
                                           "; please report");
            const auto reason_at = fatal.find(reason_mark);
            envelope.fatal_prefix = fatal.substr(0, reason_at);
            envelope.fatal_suffix = fatal.substr(reason_at + reason_mark.size());
            // Nothing to build (every object reused, the executable stale or missing): link
            // only, without loading LLVM.
            std::optional<CrashGuard> crash_guard;
            std::optional<LlvmFatalScope> fatal_scope;
            if (!misses.empty()) {
                crash_guard.emplace(std::move(envelope));
                // One fatal-error scope over every CGU (LLVM keeps one handler per process).
                fatal_scope.emplace(llvm_api());
                // P1c 13 (D37): the missed CGUs lowered, verified and emitted on a pool, one
                // LLVM context, module and target machine per CGU. Before it starts, everything
                // the workers share is settled here: the Program's lowering memos, LLVM's target
                // registry, the fatal handler and the crash guard (each worker joins it).
                // Results are taken in CGU order after the join, so the first error reported is
                // the lowest CGU's, and stage times (summed per CGU) and counters do not depend
                // on the thread count.
                settle_lowering_memos(program);
                initialize_llvm_target(triple);
            }
            // Test-only: CRUX_INTERNAL_IR_FAULT_CGU=k moves the llvm-fatal / llvm-crash /
            // llvm-abort fault into CGU k (an index past the last injects nothing). Default:
            // llvm-fatal in the entry CGU, crash and abort in CGU 0.
            size_t crash_cgu = 0;
            size_t fatal_cgu =
                static_cast<size_t>(std::find_if(cgus.cgus.begin(), cgus.cgus.end(),
                                                 [](const Cgu& unit) { return unit.entry; }) -
                                    cgus.cgus.begin());
            if (const auto chosen = environment_value("CRUX_INTERNAL_IR_FAULT_CGU")) {
                if (const auto index = parse_count(*chosen)) {
                    crash_cgu = fatal_cgu = *index;
                }
            }
            struct CguOutcome {
                bool ran = false;
                lowering::IrCounts counts;
                std::string parse_error, verify_error, faulted_text, sink_mismatch, emit_error;
                double llvm_ir_ms = 0, sink_check_ms = 0, object_generation_ms = 0;
                Digest digest{};
                uint64_t size = 0;
            };
            std::vector<CguOutcome> outcomes(cgu_count);
            const auto options_for = [&](size_t cgu) {
                auto options = lowering_options;
                options.fatal_fault = fault == IrFault::LlvmFatal && cgu == fatal_cgu;
                return options;
            };
            const auto elapsed_ms = [](std::chrono::steady_clock::time_point since) {
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                 since)
                    .count();
            };
            // One CGU, on a worker: writes only outcomes[cgu] and its own staged files. Returns
            // false at the CGU's first failure (the driver reports it after the join).
            const auto build_cgu = [&](size_t cgu) {
                auto& outcome = outcomes[cgu];
                outcome.ran = true;
                const auto options = options_for(cgu);
                std::optional<LlvmModule> built;
                auto started = std::chrono::steady_clock::now();
                {
                    built.emplace(llvm_api());
                    const auto& api = built->api;
                    if (fault == IrFault::Text && cgu == 0) {
                        // ir-text: the first CGU's TextSink text with a parse error appended goes
                        // through LLVM's IR parser under the staged module's name, in a context
                        // that keeps names (the parser refuses one that discards them).
                        outcome.faulted_text = llvm_ir(program, cgus, cgu, options);
                        inject_ir_fault(outcome.faulted_text, fault);
                        const LlvmBuffer buffer(api, outcome.faulted_text, staged_ir.string());
                        char* message = nullptr;
                        if (api.LLVMParseIRInContext2(built->context, buffer.buffer, &built->module,
                                                      &message)) {
                            outcome.parse_error = take_llvm_message(api, message);
                        }
                    } else {
                        built->module = lower_to_llvm(program, cgus, cgu, options, built->context,
                                                      false, &outcome.counts);
                    }
                    // Once per build: in the first CGU it rebuilds (reused ones never lower).
                    if (cgu == misses.front()) {
                        spin_for(slow_llvm_ir_ms());
                    }
                    if (built->module) {
                        char* message = nullptr;
                        if (api.LLVMVerifyModule(built->module, LLVMReturnStatusAction, &message)) {
                            outcome.verify_error = take_llvm_message(api, message);
                        } else if (message) {
                            api.LLVMDisposeMessage(message);
                        }
                    }
                    if (emit_llvm && outcome.parse_error.empty() && outcome.verify_error.empty()) {
                        write_file(staged_irs / ir_name(cgu), llvm_ir(program, cgus, cgu, options));
                    }
                }
                outcome.llvm_ir_ms = elapsed_ms(started);
                if (!outcome.parse_error.empty() || !outcome.verify_error.empty()) {
                    return false;
                }
                if (check_sinks_enabled) {
                    // Test-only (ctest ir-sink-equivalence, D22): the LlvmSink must build what
                    // the TextSink prints, and the builder must count what the text holds.
                    started = std::chrono::steady_clock::now();
                    auto text = llvm_ir(program, cgus, cgu, options);
                    Counters printed;
                    printed.count_ir(text);
                    if (printed.functions_lowered != outcome.counts.functions ||
                        printed.ir_instructions != outcome.counts.instructions) {
                        outcome.sink_mismatch =
                            "IR counts differ: text " + std::to_string(printed.functions_lowered) +
                            " defines, " + std::to_string(printed.ir_instructions) +
                            " instructions vs builder " + std::to_string(outcome.counts.functions) +
                            ", " + std::to_string(outcome.counts.instructions);
                    } else {
                        inject_sink_fault(text, fault);
                        outcome.sink_mismatch = check_sinks(program, cgus, cgu, options, text);
                    }
                    outcome.sink_check_ms = elapsed_ms(started);
                    if (!outcome.sink_mismatch.empty()) {
                        return false;
                    }
                }
                started = std::chrono::steady_clock::now();
                if (fault == IrFault::LlvmCrash && cgu == crash_cgu) {
                    raise_crash_for_test();
                }
                if (fault == IrFault::LlvmAbort && cgu == crash_cgu) {
                    abort_for_test();
                }
                const auto emitted = emit_object(built->module, {triple, release, true});
                if (emitted.error.empty()) {
                    write_file(staging.path / object_name(cgu), emitted.object);
                    outcome.digest = product_digest(secret, emitted.object);
                    outcome.size = emitted.object.size();
                }
                outcome.emit_error = emitted.error;
                built.reset();
                outcome.object_generation_ms = elapsed_ms(started);
                return outcome.emit_error.empty();
            };
            if (!misses.empty()) {
                const size_t workers =
                    jobs ? std::min(jobs, misses.size()) : default_workers(misses.size());
                std::vector<std::exception_ptr> escaped;
                timings.measure("cgu_codegen", [&] {
                    escaped = run_pool(workers, misses.size(),
                                       [&](size_t miss) { return build_cgu(misses[miss]); });
                });
                for (size_t miss = 0; miss < misses.size(); ++miss) {
                    const size_t cgu = misses[miss];
                    const auto& outcome = outcomes[cgu];
                    timings.stages["llvm_ir"] += outcome.llvm_ir_ms;
                    timings.stages["object_generation"] += outcome.object_generation_ms;
                    if (check_sinks_enabled) {
                        timings.stages["sink_check"] += outcome.sink_check_ms;
                    }
                    if (escaped[miss]) {
                        std::rethrow_exception(escaped[miss]);
                    }
                    timings.counters.functions_lowered += outcome.counts.functions;
                    timings.counters.ir_instructions += outcome.counts.instructions;
                    if (!outcome.parse_error.empty()) {
                        reject(outcome.parse_error, outcome.faulted_text);
                    }
                    if (!outcome.verify_error.empty()) {
                        reject("error: " + outcome.verify_error,
                               llvm_ir(program, cgus, cgu, options_for(cgu)));
                    }
                    if (!outcome.sink_mismatch.empty()) {
                        // A disagreement is a compiler bug whatever its class; a class the audit
                        // already knows is named so it never reads as a new one.
                        const auto known = known_sink_difference(outcome.sink_mismatch);
                        std::string message = "internal compiler error: IR sinks disagree: ";
                        if (!known.empty()) {
                            message += "known " + known + ": ";
                        }
                        message += outcome.sink_mismatch;
                        message += "; please report";
                        source.fail("E9000", message, {0, 0});
                    }
                    if (!outcome.emit_error.empty()) {
                        fatal_scope.reset();
                        crash_guard.reset();
                        source.fail("E9001", "LLVM object generation failed: " + outcome.emit_error,
                                    {0, 0});
                    }
                    if (!outcome.ran) {
                        // Unreachable: a CGU is skipped only above a failed one, reported above.
                        source.fail("E9000",
                                    "internal compiler error: CGU " + std::to_string(cgu) +
                                        " was not built; please report",
                                    {0, 0});
                    }
                    digests[cgu] = outcome.digest;
                    sizes[cgu] = outcome.size;
                    objects[cgu] = staging.path / object_name(cgu);
                    ++timings.counters.cgus_built;
                }
            }
            fatal_scope.reset();
            crash_guard.reset();
            // Built objects go to the store (D40) before the link; one that cannot be stored
            // is linked from staging.
            if (use_store) {
                for (const size_t cgu : misses) {
                    objects[cgu] = store.put(keys[cgu], objects[cgu], digests[cgu], sizes[cgu]);
                }
            }
            timings.counters.cgus_reused += cgu_count - misses.size();
            checks[active] = "passed";
            active = "link";
            std::vector<std::string> link_inputs;
            link_inputs.reserve(cgu_count + 1);
            for (const auto& object : objects) {
                link_inputs.push_back(object.string());
            }
            // The embedded runtime goes to the private staging directory: no shared slot, so no
            // lock, and nothing another process can swap or damage between write and link.
            write_file(staged_runtime, runtime_bytes);
            link_inputs.push_back(staged_runtime.string());
            // Over ~300 objects the line can pass Windows' 32767-character limit: link_command
            // then moves it to a response file in staging (link-checked, under the output lock).
            const auto link_args =
                link_command(link_inputs, staged_output.path, staging.path / "link.rsp");
            ++timings.counters.processes_spawned;
            status = timings.measure("link", [&] { return process(link_args); });
            if (status) {
                source.fail(
                    "E9002",
                    "native link failed; the link line (linker, libraries, C runtime and SDK "
                    "paths) was captured when the compiler was configured: after a "
                    "C SDK or toolchain update, reconfigure and rebuild the compiler",
                    {0, 0});
            }
            // The executable record, taken before publication: re-reading the published path
            // afterwards could hash another writer's file.
            linked = executable_record(secret, link_identity, keys, staged_output.path);
            if (!linked) {
                throw std::runtime_error("cannot read the linked executable " +
                                         staged_output.path.string());
            }
            std::error_code ignored;
            // Files of a CGU index this build does not have (an earlier build of the slot had
            // more CGUs): `<prefix><n><suffix>` with n >= cgu_count.
            const auto remove_stale = [&](const fs::path& directory, const std::string& prefix,
                                          const std::string& suffix) {
                std::vector<fs::path> stale;
                for (const auto& entry : fs::directory_iterator(directory, ignored)) {
                    const auto name = entry.path().filename().string();
                    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
                        !name.ends_with(suffix)) {
                        continue;
                    }
                    const auto digits =
                        name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
                    if (!std::all_of(digits.begin(), digits.end(),
                                     [](char c) { return c >= '0' && c <= '9'; }) ||
                        digits.size() > 18 || std::stoull(digits) >= cgu_count) {
                        stale.push_back(entry.path());
                    }
                }
                for (const auto& file : stale) {
                    fs::remove(file, ignored);
                }
            };
            if (emit_llvm) {
                fs::create_directories(ir_directory);
                for (size_t i = 0; i < cgu_count; ++i) {
                    publish_file(staged_irs / ir_name(i), ir_directory / ir_name(i));
                }
                remove_stale(ir_directory, "", ".ll");
            } else {
                // No ir/ unless asked for: an older one would describe another build.
                fs::remove_all(ir_directory, ignored);
            }
            // Kept in the slot (unrecorded: the executable record covers its content) for
            // link-only experiments.
            publish_file(staged_runtime, runtime_object);
            publish_file(staged_output.path, output);
            // A good build retires the slot's earlier failed module.
            fs::remove(failed_ir_path(cache), ignored);
        } else {
            timings.hit = true;
            timings.counters.cgus_reused += cgu_count;
            // A hit is never an --emit-llvm build (D59): IR an earlier one left describes
            // another build.
            std::error_code stale_ir;
            fs::remove_all(ir_directory, stale_ir);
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
        metadata << "{\"schema_version\":\"0.2\",\"source_fingerprint\":"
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
        // 0.2 (P1c 14b): per CGU, in CGU order: name (module, `#<bucket>` when split, D36;
        // `<program>` for the whole-program CGU), store key, object digest, whether reused.
        metadata << "],\"cgus\":[";
        for (size_t i = 0; i < cgu_count; ++i) {
            const auto& cgu = cgus.cgus[i];
            std::string name =
                cgu.whole_program ? std::string("<program>") : program.units[cgu.unit]->module.name;
            if (cgu.buckets > 1) {
                name += '#' + std::to_string(cgu.bucket);
            }
            metadata << (i ? "," : "") << "{\"name\":" << json_string(name) << ",\"key\":\""
                     << to_hex(keys[i]) << "\",\"digest\":\"" << to_hex(digests[i])
                     << "\",\"reused\":" << (reused[i] ? "true" : "false") << '}';
        }
        metadata << "]}\n";
        replace_file(cache / "metadata.json", metadata.str());
        if (linked && use_store) {
            // Written last (D40): it vouches only for objects already in the store and the
            // executable already published; an interrupted build leaves the old manifest, whose
            // records then fail verification and only cause rebuilds.
            // Test hook (P1c 14c): die here like a killed build, no cleanup (staging stays).
            if (environment_value("CRUX_INTERNAL_CACHE_FAULT") == "before-manifest") {
                std::fflush(nullptr);
                std::_Exit(75);
            }
            std::vector<ManifestEntry> current;
            current.reserve(cgu_count);
            for (size_t i = 0; i < cgu_count; ++i) {
                current.push_back({keys[i], digests[i], sizes[i]});
            }
            // The test-only CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT lowers the bound, so the
            // not-written branch below runs on a small program.
            static const size_t entry_limit =
                internal_lowered_limit("CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT", manifest_entry_limit);
            const auto text =
                cgu_count > entry_limit
                    ? std::nullopt
                    : format_manifest(
                          secret, next_manifest(current, *linked, manifest ? &*manifest : nullptr));
            if (text) {
                replace_file(manifest_file, *text);
            } else {
                // Over manifest_entry_limit CGUs no manifest can be read back: the stale one is
                // removed (it can only cause misses) and every build of this program rebuilds.
                std::error_code ignored;
                fs::remove(manifest_file, ignored);
                std::fprintf(stderr,
                             "cruxc: note: %zu code generation units exceed the build cache "
                             "manifest limit (%zu); no objects are reused for this program\n",
                             cgu_count, entry_limit);
            }
        }
        // P1c 15 (D42): the input manifest, written last: it vouches for the CGU manifest and
        // the executable now on disk. Builds that bypass the store leave none behind.
        {
            if (request_slot != slot) {
                check_cache_links(request_slot);
            }
            std::optional<std::string> text;
            const auto cgu_manifest =
                read_bounded(manifest_file, manifest_size_bound(manifest_read_entries(cgu_count)));
            const auto executable = file_product_digest(secret, output, UINT64_MAX);
            if (use_store && cgu_manifest.status == BoundedRead::Ok && executable) {
                InputManifest record;
                record.context = input_context(secret, input_context_fields());
                record.output = output.string();
                record.cgu_manifest = product_digest(secret, cgu_manifest.text);
                record.cgu_count = cgu_count;
                record.executable = executable->digest;
                record.files.reserve(program.units.size());
                for (const auto& unit : program.units) {
                    const auto& text_now = unit->source->text;
                    timings.counters.bytes_hashed += text_now.size();
                    record.files.push_back(
                        {unit->source->path, text_now.size(), product_digest(secret, text_now)});
                }
                // The loader asks the same question many times (every importer probes its
                // imports): one record per distinct (kind, path, other, result), first-seen order.
                std::set<std::tuple<char, std::string_view, std::string_view, std::string_view>>
                    seen;
                for (const auto& probe : program.inputs_log) {
                    if (seen.emplace(static_cast<char>(probe.kind), probe.path, probe.other,
                                     probe.result)
                            .second) {
                        record.probes.push_back(probe);
                    }
                }
                text = format_input_manifest(secret, record, input_manifest_size_bound());
            }
            if (text) {
                fs::create_directories(input_manifest_file.parent_path());
                replace_file(input_manifest_file, *text);
            } else {
                std::error_code ignored;
                fs::remove(input_manifest_file, ignored);
            }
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
        // Everything is on disk and the lock is released: end the process without destroying the
        // program, token and module tables (about 50 ms on a 100k-line build, P1c 13 G9).
        // Not in sanitized builds: _Exit skips the sanitizer finalizers (TSan's exit 66 on a
        // report, ASan/LSan's leak check), which would blind G10 and the asan suite on exactly
        // the path where the CGU pool runs. A normal return keeps them.
#if CRUX_NO_FAST_EXIT
        return 0;
#else
        std::cout.flush();
        std::fflush(nullptr);
        std::_Exit(0);
#endif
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
