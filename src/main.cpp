#include "analysis_session.hpp"
#include "annotations.hpp"
#include "borrow_facts.hpp"
#include "build_cache.hpp"
#include "build_id.hpp"
#include "c_header.hpp"
#include "codegen/cgu.hpp"
#include "codegen/emit.hpp"
#include "codegen/fast_x64.hpp"
#include "codegen/link.hpp"
#include "codegen/llvm_api.hpp"
#include "codegen/llvm_sink.hpp"
#include "codegen/lto.hpp"
#include "codegen/panic_gate.hpp"
#include "codegen/pool.hpp"
#include "codegen/reachability.hpp"
#include "codegen/sink_check.hpp"
#include "config.hpp"
#include "crash.hpp"
#include "crux.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "diagnostic_render.hpp"
#include "doc/check.hpp"
#include "doc/html.hpp"
#include "doc/model.hpp"
#include "frontend_cx/bridge.hpp"
#include "natvis.hpp"
#include "noop.hpp"
#include "process_tuning.hpp"
#include "progress.hpp"
#include "runtime_embed.hpp"
#include "stack.hpp"
#include "stage_timer.hpp"
#include "std_snapshot.hpp"
#include "stdlib_cache.hpp"
#include "summary.hpp"
#include "verify_incremental.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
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
struct CoffSummaryCache {
    std::mutex mu;
    std::unordered_map<std::string, CoffSymbolSummary> entries;
    static constexpr size_t max_entries = 512;

    std::optional<CoffSymbolSummary> get(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = entries.find(key);
        if (it == entries.end()) {
            return std::nullopt;
        }
        return it->second;
    }
    void put(const std::string& key, const CoffSymbolSummary& summary) {
        const std::lock_guard<std::mutex> lock(mu);
        if (entries.size() >= max_entries) {
            entries.clear();
        }
        entries.emplace(key, summary);
    }
    void evict() {
        const std::lock_guard<std::mutex> lock(mu);
        entries.clear();
    }
};

CoffSummaryCache& coff_summary_cache() {
    static CoffSummaryCache cache;
    static std::once_flag once;
    std::call_once(once,
                   [] { daemon_register_extra_evict_hook([] { coff_summary_cache().evict(); }); });
    return cache;
}

bool inspect_coff_cached(const std::string& cache_key, const fs::path& path, uint64_t max_bytes,
                         bool is_archive, CoffSymbolSummary& out) {
    if (!cache_key.empty()) {
        if (auto hit = coff_summary_cache().get(cache_key)) {
            out = std::move(*hit);
            return true;
        }
    }
    const auto read = read_bounded(path, static_cast<size_t>(max_bytes));
    if (read.status != BoundedRead::Ok) {
        return false;
    }
    const bool ok =
        is_archive ? inspect_coff_archive(read.text, out) : inspect_coff_object(read.text, out);
    if (ok && !cache_key.empty()) {
        coff_summary_cache().put(cache_key, out);
    }
    return ok;
}

const char* const host = host_target().name;
void help() {
    const std::string cc(crux::invoked_brand_compiler());
    const std::string cli(crux::invoked_brand_cli());
    const std::string title = crux::invoked_as_legacy_crux() ? "Crux" : "Clynx";
    std::cout << title << " " CRUX_COMPILER_VERSION " (LLVM " CRUX_LLVM_VERSION ")\n"
              << "  " << cc
              << " check FILE.cx [--format json] [--doc-check] [--lint] [--deny-warnings] "
                 "[--std-root DIR]\n"
              << "  " << cc << " doc FILE.cx [--format json] [--out PATH.json] [--std-root DIR]\n"
              << "  " << cc << " doc FILE.cx --format html --out DIR [--std-root DIR]\n"
              << "  " << cc << " build FILE.cx [-o PATH] [--release] [--format json]\n"
              << "  " << cc << " run FILE.cx [--release]\n"
              << "  " << cc
              << " build|run FILE.cx [--opt-level=0|1|2|3] (default 0, 2 with --release; "
                 "1 = fast-dev, 3 = O3)\n"
              << "  " << cc
              << " build|run FILE.cx [--lto=off|thin] (ThinLTO bitcode + cross-CGU link; "
                 "optimizing builds)\n"
              << "  " << cc
              << " build|run FILE.cx [--backend=auto|fast|llvm] (O0 codegen backend; default "
                 "auto = fast x86_64 with LLVM fallback; CLYNX_BACKEND)\n"
              << "  " << cc
              << " build|run FILE.cx [--dev-shared-deps|--no-dev-shared-deps] (opt-in O0 dev "
                 "builds: cache unchanged stdlib + vendored C in a shared library; "
                 "CLYNX_DEV_SHARED_DEPS=1|0)\n"
              << "  " << cc
              << " build|run FILE.cx [--debug=none|lines|full] "
                 "[--remap-path-prefix=FROM=TO]...\n"
              << "  " << cc
              << " build|run FILE.cx [--sanitize=address|fuzzer|address,fuzzer|thread] "
                 "[--fuzz-target=FN]\n"
              << "  " << cc
              << " build|run FILE.cx [--unsafe-checks=on|off] (P0008 raw pointer checks; "
                 "default on, off with --release)\n"
              << "  " << cc
              << " check|build|run FILE.cx [--deny-panic-from=SYM,..]... "
                 "[--panic-allowlist=FILE] (export C fns that must not panic)\n"
              << "  " << cc
              << " check|build|run FILE.cx [--profile=NAME] [--feature=NAME]... "
                 "[--declare-feature=NAME]... (@build::profile / @build::feature)\n"
              << "  " << cc
              << " check|build|run FILE.cx [--cpu=x86-64-v3|native] [--target-feature=+a,-b]... "
                 "(@target::feature; target-cpu / target-features)\n"
              << "  " << cc << " capabilities [--format json]\n"
              << "Options: --module-root DIRECTORY or --source-plan INPUTS.toml, --cache-root "
                 "DIRECTORY, --target "
              << host
              << ", --timings PATH.json, --emit-layout PATH.json (record layouts), "
                 "--trace-resources, --emit-llvm (keep the cache slot's "
                 "ir/<cgu>.ll), --emit-obj (build: one object per CGU into the -o directory, "
                 "no link; any --target), --lib shared|static (build: a library of the "
                 "`export C fn`s, no main), --emit-header PATH.h (with --lib: their C "
                 "header), --error-limit N (per-file parser "
                 "errors, default "
              << default_error_limit
              << ", 0 = unlimited), --borrow-work-scale N (borrow-check work budget per "
                 "function x N, default "
              << default_borrow_work_scale
              << ", 0 = unlimited), -j N (codegen threads, default: one per hardware "
                 "thread), --no-incremental (build: read no cache, like a clean build; "
                 "CLYNX_NO_INCREMENTAL=1), --verify-incremental (build: then a clean shadow "
                 "build in a temp dir, objects + executable compared; CLYNX_VERIFY_INCREMENTAL=1), "
                 "--explain-cache (build/run: print cache hit/miss reasons to stderr), "
                 "--frontend=cxx|crux|clynx (default crux/clynx for check/build/run, cxx in doc; "
                 "CLYNX_FRONTEND), "
                 "--progress=auto|always|never (stage progress on stderr; default auto = a "
                 "terminal only; CLYNX_PROGRESS), "
                 "--color=auto|always|never (ANSI colors on stderr; default auto; CLYNX_COLOR, "
                 "NO_COLOR), "
                 "--diagnostic-style=auto|short|rich (snippet style on stderr; default auto; "
                 "CLYNX_DIAGNOSTIC_STYLE), "
                 "--priority=below-normal|normal|high (OS scheduling priority; default "
                 "below-normal on >2 CPUs: clears EcoQoS and lowers workers/linker; normal leaves "
                 "OS defaults untouched; high opts out of OS EcoQoS without altering an inherited "
                 "lower priority class; CLYNX_PRIORITY), "
                 "--daemon / --no-daemon (use or bypass the resident compiler daemon; "
                 "CLYNX_DAEMON=1|0), --daemon-serve [--idle-timeout=N] [--max-rss-mib=M], "
                 "--daemon-status, --daemon-stop, "
                 "-v/--verbose (CLI: "
              << cli << ")\n";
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
            json_string(native_target_available(*ordered[i]) ? "host_only" : "codegen_only") +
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
           "\"returned_borrow_from_list\",\"optional_returned_borrows\",\"borrowed_enum_matching\","
           "\"borrowed_enum_payload_references\",\"borrowed_result_payloads\","
           "\"borrowed_result_parameters\",\"borrowed_error_propagation\",\"symbol_imports\","
           "\"symbol_import_aliases\",\"target_conditions\",\"conditional_imports\",\"cross_target_"
           "checking\",\"fixed_arrays\",\"array_literals\",\"checked_indexing\","
           "\"shared_slices\",\"repeat_literals\",\"constant_lengths\",\"mutable_slices\","
           "\"subslicing\",\"type_aliases\",\"inprocess_llvm\",\"parallel_codegen\",\"int128\","
           "\"wrapping_operators\",\"interfaces\",\"conformance_lists\","
           "\"conformance_statements\",\"associated_types\",\"qualified_conformance_members\","
           "\"interface_bounds\",\"interface_references\",\"static_interface_functions\","
           "\"generic_functions\",\"generic_structs\",\"generic_enums\",\"const_generics\","
           "\"allocators\",\"collections\",\"owned_text\",\"json\",\"json_typed\"],"
           "\"supported_seed_cases\":[\"scalar_arithmetic\",\"constant_overflow\",\"runtime_"
           "overflow\",\"contextual_struct_literal\",\"missing_field\",\"null_requires_optional\","
           "\"optional_default\",\"exclusive_borrow\",\"conflicting_borrows\",\"borrowed_return_"
           "forbidden\","
           "\"borrowed_field_forbidden\",\"optional_reference_grouping\",\"reference_to_optional_"
           "grouping\",\"use_after_move\",\"duplicate_ownership_argument\","
           "\"explicit_ownership_transfer\",\"branch_dependent_move\",\"deferred_call\",\"defer_"
           "retains_borrow\",\"raw_pointer_dereference_requires_unsafe\",\"fallible_propagation\","
           "\"unhandled_result\",\"error_type_mismatch\",\"generic_cannot_hide_borrowed_storage\"]"
           ","
           "\"supported_c_interop_seed_cases\":[],\"c_interop_checkpoints\":{\"M3a\":"
           "\"partial\",\"M3b\":\"unsupported\",\"M3c\":\"unsupported\"},"
           "\"syntax_addendum_version\":\"" CRUX_SYNTAX_ADDENDUM_VERSION
           "\",\"supported_syntax_seed_cases\":[\"inline_hint_preserves_overflow_checks\","
           "\"ordinary_function_also_valid_without_inline\",\"inline_hint_preserves_results\","
           "\"named_assignment_requires_move\",\"named_argument_requires_move\","
           "\"named_return_requires_move\",\"explicit_owner_transfer\",\"fresh_temporary_needs_no_"
           "move\","
           "\"use_after_explicit_move_rejected\",\"declared_interface_static_dispatch\","
           "\"mutable_interface_receiver\",\"multiple_compatible_interfaces\","
           "\"matching_methods_do_not_imply_conformance\",\"missing_interface_method\","
           "\"incompatible_receiver_capability\",\"incompatible_shared_method_name\","
           "\"public_interface_method_visibility\",\"duplicate_conformance\","
           "\"conformance_list_module_method\",\"legacy_impl_block_rejected\","
           "\"interface_call_preserves_explicit_transfer\"],"
           "\"unsupported\":[\"cyclic_imports\",\"partial_"
           "moves\","
           "\"nested_reference_storage\",\"loop_carried_reborrow_cycles\",\"optional_match\","
           "\"result_owned_storage\",\"borrowed_result_handling\","
           "\"value_match_block_arms\",\"enum_methods\","
           "\"strings_arrays\",\"c_"
           "abi\",\"generic_const_parameters\",\"threads_async\",\"packages\",\"compiler_format_"
           "command\","
           "\"queries\",\"cross_"
           "compilation\",\"annotations\",\"annotation_generation\",\"anonymous_functions\","
           "\"closures\",\"owned_callbacks\"],"
           "\"unsupported_details\":{\"borrowed_result_handling\":\"Borrowing Result storage "
           "itself (&Result) remains unsupported; references carried by value in Result are "
           "supported.\",\"annotations\":\"General user-defined annotations remain unsupported; "
           "built-in target annotations are supported; built-in layout directives are parsed and "
           "checked, then refused (E0901) until their layout engine lands.\","
           "\"generic_const_parameters\":\"Integer const generic parameters on functions, "
           "structs, enums and methods are supported (including inference from array lengths); "
           "const parameters on type aliases and interfaces wait.\","
           "\"cross_compilation\":\"Cross-target checking is available; nonhost native builds "
           "remain unsupported.\",\"closures\":\"Partial: non-capturing literals as fn(A): R, "
           "borrowing closures as locals (Fn / FnMut by body) and F: Fn(A): R / FnMut(A): R "
           "bounds on generic fns (static dispatch), &Fn(A): R / &mut FnMut(A): R references "
           "(vtable dispatch, also meeting Fn bounds), captures of shared borrows (self, "
           "slices, shared ref structs), &mut captures (reborrowed shared or exclusive by body) "
           "and closures nested in closures (chaining outer captures) are supported, as are "
           "[move x] capture lists (owned env, FnOnce by body, called by value) and "
           "F: FnOnce(A): R bounds (any closure, call by value) and own Fn(A): R / "
           "own FnMut / own FnOnce through new fn [move x] (all-owned env, vtable call + "
           "drop; a consuming closure as own FnOnce via a by-pointer thunk), fn pointers and "
           "bounded &F as &Fn (thunk / per-instance vtable), captures in generic fns (closure "
           "fn + env per instance, boxed too), closures calling captured closures (FnMut / "
           "FnOnce / bounded F); &FnOnce and borrowing a noncopyable ref struct (an FnMut "
           "closure) without move wait.\"},"
           "\"formatter\":{\"command\":\"crux "
           "fmt\",\"engine\":\"shared_frontend\",\"syntax\":\"implemented_parser_subset\"},"
           "\"target_model\":"
        << target_description_json(selected)
        << ",\"builtin_annotations\":" << annotations::capabilities_json() << ",\"targets\":"
        << target_capabilities()
        // H1.5 slice 5c: the --sanitize= sets this compiler builds for the selected target.
        << ",\"sanitizers\":"
        << sanitizers_json(selected)
        // H1.7: the --debug= levels (H1.1-H1.3; DWARF on ELF, CodeView + PDB on Windows).
        << ",\"debug_info\":[\"none\",\"lines\",\"full\"],"
           // H2.4a (D581): --unsafe-checks settings and which P0008 checks they cover.
           "\"unsafe_checks\":{\"settings\":[\"on\",\"off\"],\"default\":{\"O0\":\"on\",\"O2\":"
           "\"off\"},\"checks\":[\"alignment\",\"zero_address\",\"address_overflow\","
           "\"overlap\",\"slice_length\"]},"
           "\"ownership_analysis\":\"intraprocedural_loans_resource_moves_and_cleanup\","
           "\"conservative_analysis_diagnostic\":\"E0902\",\"parser_recovery\":\"statements_and_"
           "declarations\",\"semantic_recovery\":\"declarations\",\"cache_scope\":\"whole_local_"
           "module_graph\"}\n";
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
// D507: where `output` is linked before publication. The PDB of a Windows debug link records the
// staged executable and PDB paths, and /Brepro derives the exe's PDB GUID and timestamps from the
// PDB, so a per-process name made every debug rebuild differ. The caller holds the output lock
// (keyed by the output's file name, which this name embeds), so a fixed name has no other cruxc
// writer: a regular file there is our own leftover and is removed. Anything else there (a
// directory, a link, a file that cannot be removed) falls back to a name unique to this process.
// The PDB name is appended to the staged prefix, never derived with replace_extension: for an
// output without an extension that would name `.<stem>.pdb`, a file this build does not own.
struct StagedLink {
    fs::path executable, pdb;
};
StagedLink staged_link_output(const fs::path& output) {
    const auto parent = output.parent_path();
    const auto ext = output.extension().string();
    const auto stem = "." + output.filename().string() + ".crux-staged-";
    StagedLink fixed{parent / (stem + "link" + ext), parent / (stem + "link.pdb")};
    const auto clear = [](const fs::path& path) {
        std::error_code error;
        const auto status = fs::symlink_status(path, error);
        if (status.type() == fs::file_type::not_found) {
            return true;
        }
        return !error && status.type() == fs::file_type::regular && fs::remove(path, error) &&
               !error;
    };
    if (clear(fixed.executable) && clear(fixed.pdb)) {
        return fixed;
    }
    std::fprintf(stderr,
                 "cruxc: note: %s is occupied; linking under a per-process name, so this build "
                 "is not reproducible\n",
                 fixed.executable.filename().string().c_str());
    const auto unique = stem + unique_suffix();
    return {parent / (unique + ext), parent / (unique + ".pdb")};
}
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
// H1.5 slice 5d (D83, D516): the `--fuzz-target=<fn>` function: `fn <fn>(data: Slice<u8>)` in the
// root module, returning nothing; nullptr when there is none.
// Slice 5e (D518): `<module>::<fn>` (what `crux fuzz` passes) names the same function when
// <module> is the root module's name (`a.b` spelled `a::b`); another module is refused.
const Function* fuzz_target_function(const Program& program, std::string_view name) {
    // In a package build the root's name carries the package id (`<id>.<declared>`, modules.cpp):
    // the declared name is what the user writes.
    const auto& unit = *program.units[0];
    const auto& root = unit.module;
    if (const auto split = name.rfind("::"); split != std::string_view::npos) {
        std::string_view declared = root.name;
        const std::string prefix = unit.package_id + '.';
        if (!unit.package_id.empty() && declared.starts_with(prefix)) {
            declared.remove_prefix(prefix.size());
        }
        std::string spelled;
        for (char c : declared) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        if (name.substr(0, split) != spelled) {
            return nullptr;
        }
        name = name.substr(split + 2);
    }
    for (const auto& f : root.functions) {
        // A generic fn has no body of its own to call until c4 lowers instances (D115).
        if (f.name != name || !f.generics.empty()) {
            continue;
        }
        const bool takes_bytes = f.parameters.size() == 1 && f.parameters[0].type.slice() &&
                                 f.parameters[0].type.form == Type::SharedReference &&
                                 f.parameters[0].type.element->element &&
                                 f.parameters[0].type.element->element->form == Type::Named &&
                                 f.parameters[0].type.element->element->name == "u8";
        return takes_bytes && f.result.form == Type::Named && f.result.name == "void" ? &f
                                                                                      : nullptr;
    }
    return nullptr;
}
// Takes an LLVM-allocated message (LLVMDisposeMessage).
std::string take_llvm_message(const LlvmApi& api, char* message) {
    std::string text = message ? message : "no diagnostic";
    if (message) {
        api.LLVMDisposeMessage(message);
    }
    return text;
}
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
// P2 b4: set once a build met a stale summary; its rerun records summaries but reads none.
bool& summaries_retry() {
    static bool retry = false;
    return retry;
}
// Test-only (R3d.5): one JSON line per borrow fact, `{"kind":"move"|"loan", ...}`, byte spans.
void write_borrow_facts(const std::string& path, const BorrowFacts& facts) {
    const auto span = [](Span s) {
        return "[" + std::to_string(s.start) + "," + std::to_string(s.end) + "]";
    };
    std::string text;
    for (const auto& move : facts.moves) {
        text += "{\"kind\":\"move\",\"file\":" + json_string(move.source->path) +
                ",\"site\":" + span(move.site) + ",\"value\":" + span(move.value) +
                ",\"certain\":" + (move.certain ? "true" : "false") + "}\n";
    }
    for (const auto& loan : facts.loans) {
        text += "{\"kind\":\"loan\",\"file\":" + json_string(loan.source->path) +
                ",\"taken\":" + span(loan.taken) + ",\"mut\":" + (loan.mut ? "true" : "false") +
                ",\"live\":" + std::to_string(loan.live.size()) + "}\n";
    }
    write_file(path, text);
}

} // namespace
static int run_compiler(int argc, char** argv) {
    bool json = false, release = false, trace_resources = false, emit_llvm = false,
         emit_obj = false, doc_check = false, lint_check = false, deny_warnings = false;
    std::string command = argc > 1 ? argv[1] : "help", target = host;
    fs::path input, output, timings_path, module_root, source_plan_path, doc_out, std_root,
        layout_path;
    bool human_format = false, html_format = false, doc_command = false;
    fs::path cache_root = fs::path(".crux") / "compiler";
    Source source{"<command>", "", {}};
    std::map<std::string, std::string> checks = {
        {"syntax", "not_run"}, {"types", "not_run"}, {"ownership", "not_run"}};
    Timings timings;
    // P2 a0: under the crux driver the report's clock starts at the driver's start; the
    // frontend's nested timers (loader, checker phases) add to this build's stages.
    timings.adopt_driver_origin();
    active_stages = &timings.stages;
    struct ActiveStagesReset {
        ActiveStagesReset() = default;
        ActiveStagesReset(const ActiveStagesReset&) = delete;
        ActiveStagesReset& operator=(const ActiveStagesReset&) = delete;
        ~ActiveStagesReset() {
            active_stages = nullptr;
        }
    } active_stages_reset;
    std::string active;
    // -j: codegen worker threads (D37); 0 = default_workers (one per hardware thread).
    size_t jobs = 0;
    auto debug_level = LoweringOptions::Debug::None;
    // H1.5: `--sanitize=` set (empty = off); slice 5d: `--fuzz-target=` (fuzzer sets only).
    std::string sanitize, fuzz_target;
    // RF2.a1 (library-output.md): `--lib shared|static`; empty = executable.
    std::string library_kind;
    // RF2.b1: `--emit-header PATH` (with --lib): the C header of the exports.
    fs::path header_path;
    std::string header_text;
    // The header's ABI symbol (c_header.hpp): defined by the library, keyed into its CGUs.
    std::string header_abi_symbol;
    // R6a.8: `--link-lib=NAME` system libraries, in first-use order.
    std::vector<std::string> link_libraries;
    // VG G3a/G3b: `--link-archive=PATH` static archives and `--link-cpp`.
    std::vector<std::string> link_archives;
    bool link_cpp = false;
    // L3 (D639): `--test` builds the test runner executable (LoweringOptions::test).
    bool test_build = false;
    // VG (G1b): `--bench` builds the bench runner executable (LoweringOptions::bench).
    bool bench_build = false;
    // P2 b8 kill switch: `--no-incremental` / CRUX_NO_INCREMENTAL=1 reads no cache (input-manifest
    // no-op, module summaries, CGU manifest), so every CGU is built and linked as a clean build
    // would; the records are still written.
    bool no_incremental = incremental_disabled_by_environment();
    // P3.7 (D-P3.17, D-P3.14): `--frontend=cxx|crux|clynx`, else CLYNX_FRONTEND / CRUX_FRONTEND,
    // else `crux` for check/build/run (`doc` and `cruxc0` stay on `cxx`).
    auto default_frontend = [&]() -> std::string {
        if (const auto env = clynx_env("FRONTEND"); env && !env->empty()) {
            std::string normalized = *env == "clynx" ? std::string("crux") : *env;
            if (!frontend_cx::linked() && normalized == "crux") {
                return "cxx";
            }
            return normalized;
        }
        return frontend_cx::linked() && command != "doc" ? "crux" : "cxx";
    };
    std::string frontend = default_frontend();
    // `--test-modules FILE`: root-package modules (one logical name per line) the entry may
    // never import, loaded anyway so their tests run.
    std::string test_modules_path;
    std::vector<std::string> test_modules;
    // H2.4a (D581): `--unsafe-checks=on|off`; unset = on at O0, off at O2 (--release).
    // P2 a6 (D-P2.35): `--opt-level=0|1|2|3`; unset = 2 with --release, else 0. The level picks
    // the code generator's recipe; --release keeps picking the profile (unsafe-checks default,
    // source-plan chain, @build::profile).
    int opt_level = -1;
    std::string lto;
    std::string backend = backend_from_environment();
    bool backend_flag_set = false;
    std::optional<bool> dev_shared_deps_flag;
    std::optional<bool> unsafe_checks_flag;
    // R6a-5: `--deny-panic-from=SYM,..` / `--panic-allowlist=FILE` (codegen/panic_gate.hpp).
    PanicGateOptions panic_gate;
    // H5.3b: `--profile=NAME` (custom names inherit release with --release, else dev) and
    // `--feature=NAME` (single-file builds: declares + enables, D-H5.12).
    std::string profile;
    std::vector<std::string> features;
    // `--declare-feature=NAME`: declared, off; any one makes undeclared names E0804 (D-C303).
    std::vector<std::string> declared_features;
    // H5.2: `--cpu=NAME` and `--target-feature=+a,-b` (repeatable, in order).
    std::string cpu;
    std::vector<std::string> target_feature_changes;
    std::vector<std::pair<std::string, std::string>> remap;
    // `--progress=auto|always|never` (progress.hpp); empty = CRUX_PROGRESS, else auto.
    std::string progress_flag;
    std::string color_flag;
    std::string diagnostic_style_flag;
    std::string priority_flag;
    bool verbose = false;
    bool explain_cache = false;
    const progress::Session progress_session; // every exit clears the progress line
    // Detect JSON/color/style preferences even if an earlier argument is invalid.
    for (int i = 2; i < argc; ++i) {
        const std::string_view opt(argv[i]);
        if (opt == "--format" && i + 1 < argc && std::string_view(argv[i + 1]) == "json") {
            json = true;
        } else if (opt.starts_with("--color=") && valid_color_value(opt.substr(8))) {
            color_flag = std::string(opt.substr(8));
        } else if (opt.starts_with("--diagnostic-style=") &&
                   valid_diagnostic_style(opt.substr(19))) {
            diagnostic_style_flag = std::string(opt.substr(19));
        }
    }
    set_diagnostic_color(resolve_color(color_flag, json));
    set_diagnostic_style(resolve_rich_style(diagnostic_style_flag, color_flag, json));
    if (!json && should_warn_legacy_binary()) {
        std::cerr << "warning: 'cruxc' is deprecated; use 'clynxc' instead (set "
                     "CLYNX_NO_DEPRECATION_WARNINGS=1 to silence)\n";
    }
    try {
        static const std::set<std::string> known_commands = {
            "help", "--help", "-h", "--version", "capabilities", "check", "build", "run", "doc"};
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
                if (f != "json" && f != "human" && f != "html") {
                    source.fail("E0005", "format must be json, human or html", {0, 0});
                }
                json = f == "json";
                html_format = f == "html";
                human_format = f == "human";
            } else if (arg == "--out") {
                doc_out = value();
            } else if (arg == "--release") {
                release = true;
            } else if (arg == "--doc-check") {
                doc_check = true;
            } else if (arg == "--lint") {
                lint_check = true;
            } else if (arg == "--deny-warnings") {
                deny_warnings = true;
            } else if (arg == "--trace-resources") {
                trace_resources = true;
            } else if (arg == "--emit-llvm") {
                emit_llvm = true;
            } else if (arg == "--emit-obj") {
                emit_obj = true;
            } else if (arg.starts_with("--debug=")) {
                // H1.1 internal flag (D294): not in help until H1.3 adds the manifest setting.
                const auto level = arg.substr(8);
                if (level == "none") {
                    debug_level = LoweringOptions::Debug::None;
                } else if (level == "lines") {
                    debug_level = LoweringOptions::Debug::Lines;
                } else if (level == "full") {
                    debug_level = LoweringOptions::Debug::Full;
                } else {
                    source.fail("E0005", "--debug must be none, lines or full", {0, 0});
                }
            } else if (arg.starts_with("--sanitize=")) {
                // H1.5 (D508): the set names; which ones build is checked per target below.
                const auto set = sanitizer_set(std::string_view(arg).substr(11));
                if (!set) {
                    source.fail("E0005", "--sanitize must be " + sanitizer_choices(false, false),
                                {0, 0});
                }
                sanitize = *set;
            } else if (arg.starts_with("--link-lib=")) {
                // R6a.8 (D988): a bare system library name (never a flag or path); repeats
                // collapse, at most max_link_libraries.
                const auto library = arg.substr(11);
                if (!valid_link_library(library)) {
                    source.fail("E0005",
                                "--link-lib takes a bare library name: ASCII letters, digits, '_', "
                                "'.', '+' or '-', not starting with '-' or '.'",
                                {0, 0});
                }
                if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
                    link_libraries.end()) {
                    link_libraries.push_back(library);
                }
                if (link_libraries.size() > max_link_libraries) {
                    source.fail("E0005",
                                "at most " + std::to_string(max_link_libraries) + " --link-lib",
                                {0, 0});
                }
            } else if (arg.starts_with("--link-archive=")) {
                const auto archive = arg.substr(15);
                // CI.2: an absolute path only (crux passes canonical ones), so the linker does not
                // read it as an option (`-x`) or a response file (`@x`). On a Windows host a
                // `//server/share` path is absolute too, yet lld-link reads a leading `/` as an
                // option: refused there (crux passes the `\\server\share` form). A cross-host
                // COFF link of a POSIX `/path` relies on lld-link's own file fallback.
                bool option_like = false;
#ifdef _WIN32
                option_like = archive.starts_with('/');
#endif
                if (archive.empty() || option_like || !fs::path(archive).is_absolute()) {
                    source.fail("E0005", "--link-archive requires an absolute file path", {0, 0});
                }
                if (std::find(link_archives.begin(), link_archives.end(), archive) ==
                    link_archives.end()) {
                    link_archives.push_back(archive);
                }
                if (link_archives.size() > max_link_archives) {
                    source.fail("E0005",
                                "at most " + std::to_string(max_link_archives) +
                                    " --link-archive entries",
                                {0, 0});
                }
            } else if (arg == "--link-cpp") {
                link_cpp = true;
            } else if (arg.starts_with("--cpu=")) {
                cpu = arg.substr(6);
            } else if (arg.starts_with("--target-feature=")) {
                for (size_t at = 17; at <= arg.size();) {
                    const auto comma = std::min(arg.find(',', at), arg.size());
                    target_feature_changes.push_back(arg.substr(at, comma - at));
                    at = comma + 1;
                    if (target_feature_changes.size() > max_target_feature_changes) {
                        break; // reported by target_config_error
                    }
                }
            } else if (arg.starts_with("--profile=")) {
                profile = arg.substr(10);
                if (!valid_build_name(profile)) {
                    source.fail("E0005",
                                "--profile takes a name of 1 to 64 lowercase ASCII letters, "
                                "digits, '_' or '-'",
                                {0, 0});
                }
            } else if (arg.starts_with("--feature=") || arg.starts_with("--declare-feature=")) {
                const bool enable = arg.starts_with("--feature=");
                auto& list = enable ? features : declared_features;
                auto feature = arg.substr(enable ? 10 : 18);
                if (!valid_build_name(feature)) {
                    source.fail("E0005",
                                "--feature takes a name of 1 to 64 lowercase ASCII letters, "
                                "digits, '_' or '-'",
                                {0, 0});
                }
                if (std::find(list.begin(), list.end(), feature) == list.end()) {
                    list.push_back(std::move(feature));
                }
                if (list.size() > max_build_features) {
                    source.fail("E0005",
                                "at most " + std::to_string(max_build_features) + " --feature",
                                {0, 0});
                }
            } else if (arg.starts_with("--frontend=")) {
                frontend = arg.substr(11);
            } else if (arg.starts_with("--opt-level=")) {
                const auto level = arg.substr(12);
                if (level != "0" && level != "1" && level != "2" && level != "3") {
                    source.fail("E0005", "--opt-level must be 0, 1, 2 or 3", {0, 0});
                }
                opt_level = level[0] - '0';
            } else if (arg.starts_with("--lto=")) {
                lto = arg.substr(6);
                if (lto != "off" && lto != "thin") {
                    source.fail("E0005", "--lto must be off or thin", {0, 0});
                }
            } else if (arg.starts_with("--backend=")) {
                backend = arg.substr(10);
                backend_flag_set = true;
                if (backend != "auto" && backend != "fast" && backend != "llvm") {
                    source.fail("E0005", "--backend must be auto, fast or llvm", {0, 0});
                }
            } else if (arg.starts_with("--unsafe-checks=")) {
                const auto setting = arg.substr(16);
                if (setting != "on" && setting != "off") {
                    source.fail("E0005", "--unsafe-checks must be on or off", {0, 0});
                }
                unsafe_checks_flag = setting == "on";
            } else if (arg.starts_with("--deny-panic-from=")) {
                auto& entries = panic_gate.entries;
                for (size_t at = 18; at <= arg.size();) {
                    const auto comma = std::min(arg.find(',', at), arg.size());
                    auto entry = arg.substr(at, comma - at);
                    at = comma + 1;
                    if (entry.empty()) {
                        source.fail("E0005", "--deny-panic-from takes `export C fn` symbols",
                                    {0, 0});
                    }
                    if (std::find(entries.begin(), entries.end(), entry) == entries.end()) {
                        entries.push_back(std::move(entry));
                    }
                }
            } else if (arg.starts_with("--panic-allowlist=")) {
                panic_gate.allowlist_path = arg.substr(18);
                if (panic_gate.allowlist_path.empty()) {
                    source.fail("E0005", "--panic-allowlist takes a file", {0, 0});
                }
            } else if (arg.starts_with("--fuzz-target=")) {
                fuzz_target = arg.substr(14);
                if (fuzz_target.empty()) {
                    source.fail("E0005", "--fuzz-target takes a function name", {0, 0});
                }
            } else if (arg.starts_with("--remap-path-prefix=")) {
                const auto pair = arg.substr(20);
                const auto split = pair.find('=');
                if (split == std::string::npos || split == 0) {
                    source.fail("E0005", "--remap-path-prefix takes FROM=TO", {0, 0});
                }
                remap.emplace_back(pair.substr(0, split), pair.substr(split + 1));
            } else if (arg == "--lib") {
                library_kind = value();
                if (library_kind != "shared" && library_kind != "static" &&
                    library_kind != "reloadable") {
                    source.fail("E0005", "--lib takes shared, static, or reloadable", {0, 0});
                }
            } else if (arg == "--emit-header") {
                header_path = fs::absolute(value()).lexically_normal();
            } else if (arg == "--test") {
                test_build = true;
            } else if (arg == "--bench") {
                bench_build = true;
            } else if (arg == "--no-incremental") {
                no_incremental = true;
            } else if (arg == "--verify-incremental") {
                // main() takes it off a build's arguments (verify_incremental.hpp).
                source.fail("E0005", "--verify-incremental works with build only", {0, 0});
            } else if (arg == "--test-modules") {
                test_modules_path = value();
            } else if (arg == "-o" || arg == "--output") {
                output = value();
            } else if (arg == "--timings") {
                timings_path = value();
            } else if (arg == "--emit-layout") {
                layout_path = value(); // H3.1b3 (D703): layout oracle input (D-C54)
            } else if (arg == "--module-root") {
                module_root = value();
            } else if (arg == "--std-root") {
                std_root = value();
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
            } else if (arg == "--borrow-work-scale") {
                const auto scale = parse_count(value());
                if (!scale) {
                    source.fail("E0005",
                                "--borrow-work-scale takes a decimal multiplier (0 = unlimited)",
                                {0, 0});
                }
                set_borrow_work_scale(*scale);
            } else if (arg == "-j") {
                const auto count = parse_count(value());
                if (!count || *count == 0) {
                    source.fail("E0005", "-j takes a positive decimal thread count", {0, 0});
                }
                jobs = *count;
                set_frontend_jobs(jobs); // P2 b3: the loader's prefetch too
            } else if (arg.starts_with("--progress=")) {
                progress_flag = arg.substr(11);
                if (!progress::valid_value(progress_flag)) {
                    source.fail("E0005", "--progress takes auto, always or never", {0, 0});
                }
            } else if (arg.starts_with("--color=")) {
                color_flag = arg.substr(8);
                if (!valid_color_value(color_flag)) {
                    source.fail("E0005", "--color takes auto, always or never", {0, 0});
                }
            } else if (arg.starts_with("--diagnostic-style=")) {
                diagnostic_style_flag = arg.substr(19);
                if (!valid_diagnostic_style(diagnostic_style_flag)) {
                    source.fail("E0005", "--diagnostic-style takes auto, short or rich", {0, 0});
                }
            } else if (arg.starts_with("--priority=")) {
                priority_flag = arg.substr(11);
                if (!valid_process_priority(priority_flag)) {
                    source.fail("E0005", "--priority takes below-normal, normal or high", {0, 0});
                }
            } else if (arg == "-v" || arg == "--verbose") {
                verbose = true;
            } else if (arg == "--explain-cache") {
                explain_cache = true;
            } else if (arg == "--daemon" || arg == "--no-daemon") {
                // Handled in main() before run_compiler; accepted here for fallback/bypass paths.
            } else if (arg == "--dev-shared-deps") {
                dev_shared_deps_flag = true;
            } else if (arg == "--no-dev-shared-deps") {
                dev_shared_deps_flag = false;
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
            if (invoked_as_legacy_crux()) {
                std::cout << "cruxc " CRUX_COMPILER_VERSION "\n";
            } else {
                std::cout << "clynxc " CRUX_COMPILER_VERSION " (formerly Crux)\n";
            }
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
        set_process_priority(resolve_process_priority(priority_flag));
        if (command == "doc") {
            // `doc` = check + doc checks (always on, D309), then the doc JSON (crux-doc.md
            // "Model + JSON"). `--format` names the doc output; diagnostics go to stderr as
            // human text so stdout carries only the JSON (D318).
            if (human_format || !output.empty()) {
                source.fail("E0005",
                            "doc writes JSON (--format json, --out PATH) or a site (--format "
                            "html --out DIR)",
                            {0, 0});
            }
            if (html_format && doc_out.empty()) {
                source.fail("E0005", "--format html needs --out DIR", {0, 0});
            }
            doc_command = doc_check = true;
            json = false;
            command = "check";
        } else if (!doc_out.empty()) {
            source.fail("E0005", "--out is a doc option (cruxc doc FILE --out PATH.json)", {0, 0});
        } else if (html_format) {
            source.fail("E0005", "--format html is a doc option (cruxc doc FILE --format html)",
                        {0, 0});
        }
        if (command != "check" && command != "build" && command != "run") {
            source.fail("E0901", "command '" + command + "' is not implemented; use capabilities",
                        {0, 0});
        }
        if (doc_check && command != "check") {
            source.fail("E0005", "--doc-check is a check option (cruxc check FILE --doc-check)",
                        {0, 0});
        }
        if (lint_check && command != "check") {
            source.fail("E0005", "--lint is a check option (cruxc check FILE --lint)", {0, 0});
        }
        if (deny_warnings && command != "check") {
            source.fail("E0005",
                        "--deny-warnings is a check option (cruxc check FILE --deny-warnings)",
                        {0, 0});
        }
        if (explain_cache && command != "build" && command != "run") {
            source.fail("E0005", "--explain-cache is a build/run option", {0, 0});
        }
        if (command == "check" && debug_level != LoweringOptions::Debug::None) {
            source.fail("E0005", "--debug is a build option (check emits no code)", {0, 0});
        }
        if (command == "check" && opt_level >= 0) {
            source.fail("E0005", "--opt-level is a build option (check emits no code)", {0, 0});
        }
        if (command == "check" && !lto.empty()) {
            source.fail("E0005", "--lto is a build option (check emits no code)", {0, 0});
        }
        if (command == "check" && backend_flag_set) {
            source.fail("E0005", "--backend is a build option (check emits no code)", {0, 0});
        }
        if (command == "check" && dev_shared_deps_flag.has_value()) {
            source.fail("E0005", "--dev-shared-deps is a build option (check links nothing)",
                        {0, 0});
        }
        if (backend != "auto" && backend != "fast" && backend != "llvm") {
            source.fail("E0005", "--backend / CLYNX_BACKEND must be auto, fast or llvm", {0, 0});
        }
        if (command == "check" && !sanitize.empty()) {
            source.fail("E0005", "--sanitize is a build option (check emits no code)", {0, 0});
        }
        if (command == "check" && (!link_libraries.empty() || !link_archives.empty() || link_cpp)) {
            source.fail("E0005",
                        "--link-lib/--link-archive are build options (check links nothing)",
                        {0, 0});
        }
        // H7.0b (D919): objects only, so the commands that link or run refuse it.
        if (emit_obj && command != "build") {
            source.fail("E0005", "--emit-obj is a build option (objects, no link or run)", {0, 0});
        }
        if (test_build && bench_build) {
            source.fail("E0005", "--test and --bench cannot be combined", {0, 0});
        }
        // RF2.a1 (D-C379): a library is a build mode; nothing to run, no test / fuzz entry.
        const bool library = !library_kind.empty();
        if (library &&
            (command != "build" || emit_obj || test_build || bench_build || !sanitize.empty())) {
            source.fail("E0005",
                        "--lib is a build option and takes no --emit-obj, --test, --bench or "
                        "--sanitize",
                        {0, 0});
        }
        if (!header_path.empty() && !library) {
            source.fail("E0005", "--emit-header needs --lib shared|static|reloadable", {0, 0});
        }
        if (library_kind == "reloadable" && release) {
            source.fail("E0005", "--lib reloadable is dev-only and cannot be used with --release",
                        {0, 0});
        }
        if (frontend == "clynx") {
            frontend = "crux";
        }
        if (frontend != "cxx" && frontend != "crux") {
            source.fail("E0005", "--frontend / CLYNX_FRONTEND must be cxx, clynx, or crux", {0, 0});
        }
        if (frontend == "crux" && !frontend_cx::linked()) {
            source.fail("E0005",
                        "--frontend=crux needs a cruxc built with the Crux frontend "
                        "(CRUX_FRONTEND_CX=ON)",
                        {0, 0});
        }
        if (emit_obj && (emit_llvm || !sanitize.empty() || test_build || bench_build)) {
            source.fail(
                "E0005",
                "--emit-obj takes no --emit-llvm, --sanitize, --test or --bench (objects only)",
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
        // Under `crux` (stderr captured) the driver decides: CRUX_PROGRESS=always plus
        // CRUX_INTERNAL_PROGRESS_CONSOLE=1 = draw on the terminal itself. Test-only: =stderr =
        // draw the terminal line on stderr anyway, at every stage start.
        if (const auto mode = progress::resolve(progress_flag, json)) {
            const auto console_value = environment_value("CRUX_INTERNAL_PROGRESS_CONSOLE");
            const bool plain = *mode == progress::Mode::plain;
            const bool console = plain && console_value.value_or("") == "1";
            const bool on_stderr = plain && console_value.value_or("") == "stderr";
            progress::draw_at_begin(on_stderr);
            progress::start(console || on_stderr ? progress::Mode::tty : *mode, console);
        }
        set_diagnostic_color(resolve_color(color_flag, json));
        set_diagnostic_style(resolve_rich_style(diagnostic_style_flag, color_flag, json));
        source.path = fs::absolute(input).lexically_normal().string();
        const auto* selected = find_target(target);
        if (!selected) {
            source.fail("E0901", "unknown target profile '" + target + "'", {0, 0});
        }
        if (profile == "release") {
            release = true;
        }
        if (opt_level < 0) {
            opt_level = release ? 2 : 0;
        }
        // P2 a6: every code-generation choice (CGU strategy + copies, runtime variant, keys,
        // recipe) follows the level, not the profile.
        const bool optimize = opt_level > 0;
        const bool thin_lto = (lto == "thin") && optimize;
        const std::string lto_key = thin_lto ? std::string("thin") : std::string();
        const bool dev_shared_deps_active =
            resolve_dev_shared_deps(dev_shared_deps_flag, opt_level, library_kind, sanitize,
                                    no_incremental, false, *selected);
        if (const auto error = target_config_error(*selected, cpu, target_feature_changes);
            !error.empty()) {
            source.fail("E0005", "--cpu / --target-feature: " + error, {0, 0});
        }
        // H5.3a slice 2: a plan (crux) carries the profile chain and every package's features
        // (schema 2); the single-file flags would contradict it.
        if (!source_plan_path.empty() &&
            (!profile.empty() || !features.empty() || !declared_features.empty())) {
            source.fail("E0005",
                        "--profile / --feature / --declare-feature are single-file options; a "
                        "source plan carries the profile and package features",
                        {0, 0});
        }
        BuildConfig build = build_config(*selected, profile, release, features, declared_features,
                                         !source_plan_path.empty(), cpu, target_feature_changes);
        build.test_build = test_build;
        // H7.0b: every profile has a code generator (`codegen_only`); only the host links.
        if (command != "check" && !emit_obj && !native_target_available(*selected)) {
            source.fail("E0901",
                        "native build backend for target '" + target +
                            "' is unavailable; use check for cross-target analysis or build "
                            "--emit-obj for its objects",
                        {0, 0});
        }
        // H1.5 slice 5d (D516): a fuzzer build needs its target; only a fuzzer build takes one.
        const bool fuzzer = sanitize.find("fuzzer") != std::string::npos;
        if (fuzzer != !fuzz_target.empty()) {
            source.fail("E0005",
                        fuzzer ? "--sanitize=" + sanitize + " needs --fuzz-target=FN"
                               : std::string("--fuzz-target needs --sanitize=fuzzer or "
                                             "--sanitize=address,fuzzer"),
                        {0, 0});
        }
        const bool address_sanitizer = sanitize.find("address") != std::string::npos;
        // R8.2 (D-R8.11): `thread` builds only where buildable_sanitizers lists it (Linux).
        const bool thread_sanitizer = sanitize == "thread";
        // Windows links the ASan DLL (D510); Linux links the static runtime (slice 5b, D512).
        if (!sanitize.empty()) {
            const auto buildable = buildable_sanitizers(*selected);
            if (std::find(buildable.begin(), buildable.end(), sanitize) == buildable.end()) {
                source.fail("E0816",
                            "--sanitize=" + sanitize + " is not available for target '" + target +
                                "' on this compiler",
                            {0, 0});
            }
        }
        // The set as it enters keys, slot, link identity and the no-op context (D509): a fuzzer
        // build's shim calls its target, so the target is part of it (D516).
        std::string sanitize_key =
            fuzz_target.empty() ? sanitize : sanitize + " target=" + fuzz_target;
        // L3 (D639): a test build lowers the tests and its own entry: keyed apart.
        if (!test_modules_path.empty()) {
            if (!test_build && !bench_build) {
                source.fail("E0005", "--test-modules needs --test or --bench", {0, 0});
            }
            auto listed = read_bounded(test_modules_path, metadata_size_limit());
            if (listed.status != BoundedRead::Ok || listed.text.size() > metadata_size_limit()) {
                source.fail("E0005", "cannot read the --test-modules list", {0, 0});
            }
            std::istringstream lines(listed.text);
            for (std::string line; std::getline(lines, line);) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (!line.empty()) {
                    test_modules.push_back(line);
                }
            }
        }
        if (test_build || bench_build) {
            const std::string tag = bench_build ? "bench" : "test";
            sanitize_key += sanitize_key.empty() ? tag : " " + tag;
            if (!test_modules.empty()) {
                // The extra modules change what is built, and a new file is no logged input.
                std::string joined;
                for (const auto& name : test_modules) {
                    joined += name + '\n';
                }
                sanitize_key += ":" + fingerprint(joined).substr(0, 16);
            }
        }
        // R6a.8 (D988): the libraries shape the link; keyed like the driver (project_main)
        // keys them for its in-process no-op check. None -> keys unchanged.
        if (const auto key = link_libraries_key(link_libraries); !key.empty()) {
            sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
        }
        // H5.2: a CPU / feature change shapes every object (CGU keys, slot, no-op). H5.3a
        // slice 2: profiles + package features are not keyed here: each unit's CGU key hashes
        // the evaluations its selection read (condition_inputs), the no-op record the plan / the
        // single-file flags (request.conditions).
        if (const auto key = target_config_key(build); !key.empty()) {
            sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
        }
        // RF2.a2: the library kind shapes objects (dllexport) and the link (slot, no-op record,
        // as crux keys it for its in-process check). Executables keep their keys.
        if (library) {
            sanitize_key +=
                (sanitize_key.empty() ? "" : " ") + library_key(library_kind, header_path.string());
        }
        // H2.4a (D581): the checks shape every CGU's object, so a setting other than the
        // optimization level's default is keyed (CGU keys + no-op manifest); the default keeps
        // the keys it always had.
        const bool unsafe_checks = unsafe_checks_flag.value_or(!release);
        const std::string unsafe_checks_key =
            unsafe_checks == !release ? std::string() : (unsafe_checks ? "on" : "off");
        std::string_view runtime_bytes, int128_bytes;
        // --emit-obj links nothing, so it needs no embedded runtime (any profile, D919).
        if (command != "check" && !emit_obj) {
            runtime_bytes = embedded_runtime(selected->llvm_triple, optimize, trace_resources,
                                             address_sanitizer, thread_sanitizer);
            int128_bytes = embedded_int128(selected->llvm_triple);
            if (runtime_bytes.empty() || int128_bytes.empty()) {
                const std::string missing = runtime_bytes.empty() && int128_bytes.empty()
                                                ? "panic runtime or int128 helpers"
                                            : runtime_bytes.empty() ? "panic runtime"
                                                                    : "int128 helpers";
                source.fail("E9000",
                            "this compiler embeds no " + missing + " for target '" + target +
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
            if (!source_plan->profiles.empty()) {
                // The chain base picks the optimization level crux passes as --release; a
                // plan whose base disagrees with the flag would key and build the wrong mode.
                if ((source_plan->profiles.back() == "release") != release) {
                    source.fail("E0005",
                                release
                                    ? "--release contradicts the source plan's dev profile chain"
                                    : "the source plan's release profile chain needs --release",
                                {0, 0});
                }
                build.profiles = source_plan->profiles;
            }
            for (const auto& [id, package] : source_plan->packages) {
                build.packages.push_back({id, package.features, package.declared_features});
            }
            std::sort(build.packages.begin(), build.packages.end(),
                      [](const BuildConfig::PackageFeatures& left,
                         const BuildConfig::PackageFeatures& right) { return left.id < right.id; });
        }
        if (module_root.empty()) {
            module_root = fs::path(source.path).parent_path();
        }
        const std::string option = opt_option(opt_level);
        const std::string debug_name = debug_level == LoweringOptions::Debug::Full    ? "full"
                                       : debug_level == LoweringOptions::Debug::Lines ? "lines"
                                                                                      : "none";
        const std::string backend_key = resolve_backend_key(
            backend, option, debug_name, !sanitize.empty(), library_kind, *selected, emit_llvm);
        std::string remap_text;
        for (const auto& [from, to] : remap) {
            remap_text += from;
            remap_text += '=';
            remap_text += to;
            remap_text += '\n';
        }
        const auto fault = ir_fault(environment_value("CRUX_INTERNAL_IR_FAULT"));
        std::string llvm_identity, toolchain, runtime_fp, int128_fp, runtime_context, link_identity;
        // D-P3.7: the frontend joins the compiler identity (summary context, CGU keys, link
        // identity), so cxx and crux builds never share cache entries.
        const std::string compiler_identity = CRUX_BUILD_ID "\nfrontend=" + frontend;
        // The build environment as crux reads it before spawning this compiler (D70 / D71).
        NoopRequest request;
        request.toolchain = noop_toolchain(executable_path());
        const bool llvm_missing = command != "check" && request.toolchain.llvm_missing;
        const bool linker_missing = command != "check" && request.toolchain.linker_missing;
        if (command != "check") {
            // D41: the code generator's identity keys every CGU object; the link-side toolchain
            // below (environment, linker, runtime) only the executable record.
            llvm_identity = request.toolchain.llvm;
            toolchain = llvm_identity + "\n" + compiler_identity;
            toolchain += "\nenvironment=" + request.toolchain.environment;
            if (!linker_missing) {
                toolchain += "\nlinker=" + request.toolchain.linker;
            }
            // The panic runtime is precompiled into this compiler (runtime_embed.hpp); its bytes
            // are keyed by content, so no runtime cache slot exists (crux-runtime-3 slots are
            // ignored). crux-runtime-5 (H1.7): the H1.5 variant set (ASan runtimes) + the H1.6
            // trace printer. crux-runtime-6 (R1d step 2, D531): + the int128 helper archive.
            // crux-runtime-7 (H7.2): that archive (builtins.a) gains the f16 / bf16 helpers.
            // crux-runtime-8 (H7.7, D920): + the crux_math_* functions (vendored LLVM libc).
            runtime_fp = fingerprint(runtime_bytes);
            int128_fp = fingerprint(int128_bytes);
            runtime_context = "crux-runtime-8\n" + runtime_fp + "\n" + int128_fp;
            // What the executable is linked with besides the CGU objects (D40 executable record).
            // H1.1 (D76): the debug level shapes the link (Windows /DEBUG + PDB).
            // crux-link-3: H1.6b /PDBSOURCEPATH (D523) changes the PDB.
            // crux-link-4 (VG G3a/G3b): + [c-source] archives and C++ runtime flag.
            // crux-link-6 (Phase 4B): fast dev link tuning (O0 NOICF, Windows lldignoreenv +
            // winsysroot, and pre-archived stdlib bundles).
            // crux-link-7 (Phase 5A): fast_x64 vs LLVM backend isolation.
            link_identity = "crux-link-7\n" + toolchain + "\n" + triple + "\n" + option + "\n" +
                            runtime_context + "\ndebug=" + debug_name + "\nbackend=" + backend_key;
            if (environment_value("CRUX_INTERNAL_STD_BUNDLE") ==
                std::optional<std::string>("off")) {
                link_identity += "\nstd_bundle=off";
            }
            if (library) {
                link_identity += "\nlibrary=" + library_kind; // RF2.a1: another link line
            }
            // D-C37: the test-only vendored metadata / root overrides change what is linked.
            for (const char* name : {"CRUX_INTERNAL_VENDOR_LINKS", "CRUX_INTERNAL_VENDOR_ROOT"}) {
                if (const auto value = environment_value(name); value && !value->empty()) {
                    link_identity += std::string("\n") + name + "=" + *value;
                }
            }
            if (!sanitize.empty()) {
                // H1.5 (D509): the ASan link arguments + runtime DLL shape the executable.
                link_identity += "\nsanitize=" + sanitize_key + "\n" + asan_runtime_dll().string();
            }
            if (!link_libraries.empty()) {
                link_identity += "\n" + link_libraries_key(link_libraries); // R6a.8
            }
            for (const auto& archive : link_archives) {
                std::error_code ec;
                const auto abs = fs::weakly_canonical(fs::path(archive), ec);
                if (ec || !fs::is_regular_file(abs, ec)) {
                    source.fail("E9002", "missing --link-archive file: " + archive, {0, 0});
                }
                link_identity += "\narchive=" + archive + ":" + file_fingerprint(abs);
            }
            if (link_cpp) {
                link_identity += "\ncpp=1";
            }
            if (!lto_key.empty()) {
                link_identity += "\nlto=" + lto_key;
            }
            if (dev_shared_deps_active) {
                link_identity += "\ndev_shared_deps=1";
            }
        }
        const auto slot_for = [&](const fs::path& destination) {
            return cache_slot(source.path, destination, option, trace_resources, sanitize_key,
                              lto_key);
        };
        std::optional<FileLock> output_lock;
        std::optional<Digest> secret_value;
        // D42 / D64: the request's input manifest: per source, explicit output (none = the
        // default output, recorded in the manifest), options. With -o it shares the CGU slot.
        request.source_path = source.path;
        request.module_root = module_root;
        request.requested_output =
            output.empty() ? fs::path{} : fs::absolute(output).lexically_normal();
        request.cache_root = cache_root;
        request.timings_path = timings_path;
        request.source_plan_path = source_plan_path;
        request.source_plan = source_plan.get();
        request.target = selected;
        request.option = option;
        request.trace = trace_resources;
        request.debug = debug_name;
        request.remap = remap_text;
        request.sanitize = sanitize_key;
        request.frontend = frontend;
        request.unsafe_checks = unsafe_checks_key;
        if (!source_plan) {
            request.conditions = build_conditions_key(build); // with a plan: in its identity
        }
        request.jobs = jobs;
        request.borrow_work_scale = borrow_work_scale();
        // H1.3a: debug level + remap are input-manifest context fields (crux-input-3), so debug
        // builds take the no-op too and a level change is a miss.
        std::optional<BoundedRead> entry_read; // the fast path's read, reused by the frontend
        // --emit-llvm builds never use the store (D59), nor this; the rest is noop_allowed.
        // R6a-5: the panic gate is no part of the request identity, so a gated build never takes
        // the fast path (a hit would skip the gate the previous, ungated build never ran).
        // RF2.a2: a library build keys its kind (sanitize_key); its side products are checked
        // by kind (library_products_missing).
        request.library = library_kind;
        request.header = header_path.string();
        request.link_archives = link_archives;
        request.link_cpp = link_cpp;
        request.lto = lto_key;
        request.backend = backend_key;
        request.dev_shared_deps = dev_shared_deps_active;
        const auto request_slot = slot_for(request.requested_output);
        const auto input_manifest_file = noop_manifest_file(request);
        // P2 b1: `crux build` ran this same check in its own process to a miss just before
        // spawning cruxc: not repeated here. Removed, so nothing cruxc spawns inherits it.
        const bool noop_checked =
            environment_value("CRUX_INTERNAL_NOOP_CHECKED") == std::optional<std::string>("miss");
        if (noop_checked) {
#ifdef _WIN32
            _putenv_s("CRUX_INTERNAL_NOOP_CHECKED", "");
#else
            ::unsetenv("CRUX_INTERNAL_NOOP_CHECKED");
#endif
        }
        const bool input_fast_path =
            !noop_checked && !no_incremental && command != "check" && !emit_llvm && !emit_obj &&
            layout_path.empty() && panic_gate.entries.empty() &&
            panic_gate.allowlist_path.empty() && fault == IrFault::None && noop_allowed(request);
        std::string noop_explain;
        const auto input_hit = input_fast_path
                                   ? check_noop(request, timings, secret_value, entry_read,
                                                explain_cache ? &noop_explain : nullptr)
                                   : std::nullopt;
        if (explain_cache && !noop_explain.empty()) {
            const progress::Hold quiet;
            std::cerr << noop_explain;
        } else if (explain_cache && !input_fast_path && !noop_checked &&
                   (command == "build" || command == "run")) {
            const progress::Hold quiet;
            std::cerr << (no_incremental
                              ? "[cache] noop skipped: --no-incremental\n"
                              : "[cache] noop skipped: fast path disabled by build options or "
                                "environment\n");
        }
        if (input_hit) {
            // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never
            // loaded); every check passed when the manifest was written and its inputs are equal.
            if (!timings_path.empty()) {
                write_file(timings_path, timings.json(llvm_loaded()));
            }
            if (const auto record = environment_value("CRUX_INTERNAL_BUILD_RECORD");
                record && !record->empty()) {
                write_file(*record, build_record_header(fs::absolute(input_hit->output), true));
            }
            const auto [out, err] = noop_hit_report(request, json, target, input_hit->output);
            std::cout << out;
            std::cerr << err;
            if (command == "run") {
                return process({input_hit->output.string()});
            }
            return 0;
        }
        if (build.cpu == "native") {
            const auto& api = llvm_api();
            if (char* name = api.LLVMGetHostCPUName()) {
                build.resolved_cpu = name;
                api.LLVMDisposeMessage(name);
            }
            if (build.resolved_cpu.empty()) {
                build.resolved_cpu = default_target_cpu(*selected);
            }
            if (char* feats = api.LLVMGetHostCPUFeatures()) {
                build.resolved_features = feats;
                api.LLVMDisposeMessage(feats);
            }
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
        if (frontend == "crux") {
            // P3.0: the ABI handshake + selftest, then P3.1's lexer hook (every later file lex,
            // the entry's first, runs the Crux lexer; the rest of the frontend is still C++). A
            // Crux panic inside the handshake ends the process with this E9000 report (D-P3.18).
            timings.measure("cx.start", [&] {
                auto failed = checks;
                failed[active] = "failed";
                source.diagnostics.push_back(
                    {"E9000",
                     "internal compiler error: the Crux frontend panicked; please report",
                     {0, 0},
                     std::nullopt});
                std::ostringstream text;
                source.report(json, failed, command, target, text, text);
                source.diagnostics.pop_back();
                frontend_cx::start(source, text.str(), json);
                frontend_cx::install_lexer();
                frontend_cx::install_parser();
                frontend_cx::install_resolver();
                frontend_cx::install_checker();
                frontend_cx::install_borrow_checker();
            });
        }
        auto tokens = timings.measure("lex", [&] {
            source.validate();
            return lex(source);
        });
        auto module = timings.measure("parse", [&] { return parse(source, tokens); });
        // Recovered syntax errors: what parsed still loads and type-checks (D203, D227).
        const bool syntax_failed = !source.diagnostics.empty();
        if (source_plan) {
            register_package_names(*source_plan); // D237: the CLI holds one plan
        }
        // L3: a root-package module nothing imports still has its tests run; the entry gets a
        // synthetic import of each (the editor workspace entry does the same).
        for (size_t i = 0; i < test_modules.size(); ++i) {
            Import import;
            import.path = test_modules[i];
            import.alias = "__crux_t" + std::to_string(i);
            module.imports.push_back(std::move(import));
        }
        // Phase 3A: global shared precompiled stdlib cache (strictly `shipped_std` units only;
        // disabled under `--no-incremental`, `--verify-incremental`, or `CLYNX_STD_CACHE=off`).
        std::optional<StdlibCache> std_cache;
        Digest std_ctx_key{};
        auto ensure_std_cache = [&](const Digest& sec) {
            if (!std_cache) {
                std_cache.emplace(resolve_stdlib_cache_dir(no_incremental, false), sec);
            }
        };
        auto make_std_summary_context = [&]() {
            std::string ctx =
                "crux-std-summary-ctx-5\n" + compiler_identity + "\nfrontend=" + frontend +
                "\nbackend=" + backend_key + "\nllvm=" + std::to_string(llvm_identity.size()) +
                ':' + llvm_identity + "\n" + target_description_json(*selected) +
                "\ncpu=" + build.resolved_cpu + "\nfeatures=" + build.resolved_features +
                "\ntarget-config=" + target_config_key(build) +
                "\nconditions=" + build_conditions_key(build) +
                "\nerror-limit=" + std::to_string(error_limit()) + "\ncommand=" + command +
                (test_build ? " test" : "") + (bench_build ? " bench" : "") + "\nprofiles=";
            for (const auto& p : build.profiles) {
                ctx += p;
                ctx += ',';
            }
            ctx += "\nsanitize=" + sanitize_key + "\nunsafe=" + unsafe_checks_key +
                   "\nrelease=" + (optimize ? o2_cgus_name(o2_cgus()) : "0") + "\nopt=" + option +
                   (lto_key.empty() ? std::string() : "\nlto=" + lto_key) +
                   "\ndebug=" + debug_name + "\nremap=" + std::to_string(remap_text.size()) + ':' +
                   remap_text + "\ntrace=" + (trace_resources ? "1" : "0") + "\ninstances=" +
                   (instance_placement() == InstancePlacement::owned ? "owned" : "copies") +
                   "\nborrow-work-scale=" + std::to_string(request.borrow_work_scale);
            for (const auto* name :
                 {"CRUX_INTERNAL_SOURCE_LIMIT", "CRUX_INTERNAL_METADATA_LIMIT",
                  "CRUX_INTERNAL_EMBED_LIMIT", "CRUX_INTERNAL_LINK_RSP_THRESHOLD",
                  "CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT", "CRUX_INTERNAL_STACK_SIZE",
                  "CRUX_INTERNAL_STACK_THREAD", "CRUX_INTERNAL_VENDOR_LINKS",
                  "CRUX_INTERNAL_VENDOR_ROOT", "CRUX_INTERNAL_BORROW_SMALL"}) {
                const auto val = environment_value(name).value_or("\x01unset");
                ctx += '\n' + std::to_string(val.size()) + ':' + val;
            }
            return ctx;
        };
        const bool dump_active = !environment_value("CRUX_INTERNAL_DUMP").value_or("").empty();
        const bool force_cx_tables =
            environment_value("CRUX_INTERNAL_FORCE_CX_TABLES") == std::optional<std::string>("1");
        const bool root_has_async = std::any_of(module.functions.begin(), module.functions.end(),
                                                [](const Function& f) { return f.async_function; });
        const bool root_has_conds =
            !module.target_conditions.empty() || !module.condition_blocks.empty() ||
            std::any_of(module.imports.begin(), module.imports.end(),
                        [](const Import& imp) { return !imp.target_conditions.empty(); });
        const bool is_exec = command != "check" && !test_build && !bench_build && !library;
        const bool warm_program_eligible =
            daemon_is_server_process() && (command == "build" || command == "check") &&
            !syntax_failed && !no_incremental && !summaries_retry() && fault == IrFault::None &&
            !dump_active && !force_cx_tables && !library && !test_build && !bench_build &&
            !emit_llvm && !emit_obj && layout_path.empty() && !lint_check && !doc_check &&
            !doc_command && !fuzzer && panic_gate.entries.empty() &&
            panic_gate.allowlist_path.empty() && test_modules_path.empty() &&
            !environment_value("CRUX_INTERNAL_BORROW_FACTS") && module.embeds.empty() &&
            !root_has_async && !root_has_conds;
        daemon_set_active_frontend(frontend);
        std::string warm_program_key;
        if (warm_program_eligible) {
            Hasher kh;
            kh.update("clynx-warm-program-4\n");
            const auto add_field = [&](std::string_view v) {
                kh.update(std::to_string(v.size())).update(":").update(v).update("\n");
            };
            add_field(backend_key);
            add_field(source.path);
            add_field(module_root.string());
            add_field(std_root.string());
            add_field(selected->name);
            add_field(target_description_json(*selected));
            add_field(build_conditions_key(build));
            std::string profiles_key;
            for (const auto& p : build.profiles) {
                profiles_key += p;
                profiles_key += ',';
            }
            add_field(profiles_key);
            add_field(build.resolved_cpu);
            add_field(build.resolved_features);
            add_field(source_plan ? source_plan->identity : std::string());
            add_field(command);
            add_field(frontend);
            add_field(std::to_string(request.borrow_work_scale));
            add_field(std::to_string(error_limit()));
            add_field(option);
            add_field(o2_cgus_name(o2_cgus()));
            add_field(instance_placement() == InstancePlacement::owned ? "owned" : "copies");
            add_field(debug_name);
            add_field(remap_text);
            add_field(trace_resources ? "1" : "0");
            add_field(sanitize_key);
            add_field(unsafe_checks_key);
            add_field(lto_key);
            add_field(fs::absolute(cache_root).lexically_normal().string());
            add_field(clynx_env("STD_CACHE").value_or(""));
            add_field(environment_value("CRUX_INTERNAL_SUMMARIES").value_or(""));
            add_field(environment_value("CRUX_INTERNAL_BORROW_SMALL").value_or(""));
            add_field(dev_shared_deps_active ? "dev_shared_deps=1" : "dev_shared_deps=0");
            warm_program_key = kh.hex_digest();
        }

        // Phase 4A + 6B + 7A: Attempt daemon warm incremental recheck against a cached checked
        // Program for root-only edits, ANY user non-root plain-body edits, or zero-dirty rechecks.
        // On any root or non-root error BEFORE `partition()`, scrub/roll back partial state and
        // return the clean baseline to `WarmProgramCache` so `edit -> error -> fix` stays warm
        // (`modules_checked == 1`).
        auto capture_unit_warnings = [](const Program& prog, const Source& root_src,
                                        std::vector<std::vector<Diagnostic>>& out_units,
                                        std::vector<Diagnostic>& out_extra) {
            const size_t n = prog.units.size();
            out_units.assign(n, {});
            out_extra.clear();
            std::unordered_map<std::string, size_t> unit_order;
            unit_order.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                unit_order.emplace(prog.units[i]->source->path, i);
            }
            for (const auto& w : root_src.warnings) {
                if (!w.location || w.location->file == root_src.path) {
                    if (n > 0) {
                        out_units[0].push_back(w);
                    }
                } else {
                    const auto it = unit_order.find(w.location->file);
                    if (it != unit_order.end()) {
                        out_units[it->second].push_back(w);
                    } else {
                        out_extra.push_back(w);
                    }
                }
            }
            for (size_t i = 1; i < n; ++i) {
                for (const auto& w : prog.units[i]->source->warnings) {
                    out_units[i].push_back(w);
                }
            }
        };
        auto append_non_root_warnings = [](Source& root_src, const WarmProgramEntry& entry) {
            for (size_t i = 1; i < entry.unit_warnings.size(); ++i) {
                if (!entry.unit_warnings[i].empty()) {
                    root_src.warnings.insert(root_src.warnings.end(),
                                             entry.unit_warnings[i].begin(),
                                             entry.unit_warnings[i].end());
                }
            }
            if (!entry.extra_non_root_warnings.empty()) {
                root_src.warnings.insert(root_src.warnings.end(),
                                         entry.extra_non_root_warnings.begin(),
                                         entry.extra_non_root_warnings.end());
            }
        };
        auto unit_has_skipped_body = [](const Unit& u) {
            return std::any_of(u.module.functions.begin(), u.module.functions.end(),
                               [](const Function& f) { return f.summary_skipped; });
        };
        std::unique_ptr<WarmProgramEntry> warm_entry;
        bool used_warm_program = false;
        bool warm_root_dirty = false;
        std::vector<size_t> warm_dirty_units;
        if (warm_program_eligible) {
            if (auto candidate = daemon_take_warm_program(warm_program_key)) {
                auto try_return_warm_candidate = [&](std::unique_ptr<WarmProgramEntry>& cand,
                                                     bool root_was_installed) {
                    if (!cand || !cand->program || !cand->root_source ||
                        cand->program->units.empty() || cand->program->partition_mutated_async ||
                        cand->program->instances_forgotten || cand->program->reclaim_failed ||
                        cand->program->snapshot_reclaim_failed) {
                        cand.reset();
                        return;
                    }
                    if (!root_was_installed && !cand->root_stubbed &&
                        !cand->program->phases_complete) {
                        cand.reset();
                        return;
                    }
                    for (size_t i = 1; i < cand->program->units.size(); ++i) {
                        if (!cand->program->units[i]->source->diagnostics.empty()) {
                            cand.reset();
                            return;
                        }
                    }
                    try {
                        if (root_was_installed) {
                            forget_root_checking(*cand->program);
                            if (cand->program->instances_forgotten ||
                                cand->program->reclaim_failed ||
                                cand->program->snapshot_reclaim_failed) {
                                cand.reset();
                                return;
                            }
                            auto& root_unit = *cand->program->units[0];
                            Module clean_stub;
                            clean_stub.name = std::move(root_unit.module.name);
                            clean_stub.imports = std::move(root_unit.module.imports);
                            root_unit.module = std::move(clean_stub);
                            root_unit.inactive_spans.clear();
                            root_unit.implicit_import_uses.clear();
                            root_unit.source = cand->root_source.get();
                            cand->root_stubbed = true;
                        } else {
                            cand->program->units[0]->source = cand->root_source.get();
                        }
                        cand->program->body_summaries = nullptr;
                        daemon_store_warm_program(std::move(cand));
                    } catch (...) {
                        cand.reset();
                    }
                };
                const size_t val_workers = jobs ? jobs : default_workers(64);
                WarmProgramDiff diff;
                bool blocker_clear = true;
                timings.measure("load_modules", [&] {
                    if (daemon_diff_warm_program(*candidate, source, source_size_limit(),
                                                 val_workers, diff) &&
                        diff.root_dirty) {
                        blocker_clear = root_blocker(*candidate->program, module, source_plan.get(),
                                                     source.text.size())
                                            .empty();
                    }
                });
                if (diff.usable) {
                    for (const auto& [u, st, ref_ns] : diff.refreshed_stamps) {
                        if (u >= 1 && u - 1 < candidate->non_root_stamps.size()) {
                            candidate->non_root_stamps[u - 1].stat = st;
                            candidate->non_root_stamps[u - 1].stored_at_ns = ref_ns;
                        }
                    }
                    if (candidate->unit_warnings.size() != candidate->program->units.size()) {
                        candidate->unit_warnings.resize(candidate->program->units.size());
                    }
                    if (diff.root_dirty && !blocker_clear) {
                        // Non-root units & probes remain valid; only the root's
                        // imports/name/budgets differed. Keep the untouched warm baseline for the
                        // next request.
                        try_return_warm_candidate(candidate, false);
                    } else if (!diff.root_dirty && diff.dirty_non_root.empty()) {
                        // Zero units changed (e.g. repeated `crux check` or `touch` on non-root).
                        candidate->program->units[0]->source = &source;
                        checks["syntax"] = "passed";
                        checks["types"] = "passed";
                        checks["ownership"] = "passed";
                        active.clear();
                        timings.counters.modules_checked = 0;
                        source.warnings = candidate->unit_warnings[0];
                        append_non_root_warnings(source, *candidate);
                        warm_entry = std::move(candidate);
                        used_warm_program = true;
                        daemon_note_cache_hit();
                    } else {
                        // Phase 7A: If any non-root user units changed, attempt isolated plain-body
                        // recheck first (preserves clean baseline on syntax/interface/check
                        // error!).
                        bool non_root_ok = true;
                        std::vector<size_t> checked_non_root;
                        if (!diff.dirty_non_root.empty()) {
                            candidate->program->units[0]->source = &source;
                            std::vector<DirtyUnitInput> dirty_inputs;
                            dirty_inputs.reserve(diff.dirty_non_root.size());
                            for (auto& d : diff.dirty_non_root) {
                                DirtyUnitInput inp;
                                inp.unit_index = d.unit_index;
                                inp.source_text = std::move(d.source_text);
                                if (d.stat.file_id_lo != 0 || d.stat.file_id_hi != 0) {
                                    inp.read_stat = d.stat;
                                }
                                dirty_inputs.push_back(std::move(inp));
                            }
                            double nr_resolve_ms = 0.0;
                            double nr_borrow_ms = 0.0;
                            const auto nr = recheck_non_root_bodies(
                                *candidate->program, dirty_inputs, is_exec,
                                timings.counters.borrow_work, &nr_resolve_ms, &nr_borrow_ms);
                            if (nr.syntax_or_check_error) {
                                if (diff.root_dirty) {
                                    // Both root and non-root changed: fall back cleanly so full
                                    // check produces exact `--no-daemon` diagnostics & phase order
                                    // while preserving the rolled-back warm baseline in cache.
                                    source.diagnostics.clear();
                                    try_return_warm_candidate(candidate, false);
                                    non_root_ok = false;
                                } else {
                                    // Dirty non-root unit had a type/borrow error; diagnostics are
                                    // in `source.diagnostics` and `candidate->program` was rolled
                                    // back!
                                    checks["syntax"] = "passed";
                                    if (nr.failed_in_borrow) {
                                        checks["types"] = "passed";
                                        active = "ownership";
                                    } else {
                                        active = "types";
                                    }
                                    try_return_warm_candidate(candidate, false);
                                    throw Stop{};
                                }
                            } else if (!nr.applied || nr.fallback_full) {
                                // Declaration/interface/side-effect change or syntax error: keep
                                // the untouched warm baseline in cache and fall back to full check.
                                try_return_warm_candidate(candidate, false);
                                non_root_ok = false;
                            } else {
                                timings.stages["resolve_and_typecheck"] += nr_resolve_ms;
                                timings.stages["reference_loans"] += nr_borrow_ms;
                                checked_non_root = nr.checked_units;
                                for (const size_t u : checked_non_root) {
                                    candidate->unit_warnings[u] =
                                        candidate->program->units[u]->source->warnings;
                                    if (u < candidate->unit_had_skipped_bodies.size() &&
                                        !unit_has_skipped_body(*candidate->program->units[u])) {
                                        candidate->unit_had_skipped_bodies[u] = 0;
                                    }
                                }
                            }
                        }

                        if (non_root_ok && !diff.root_dirty) {
                            // Pure non-root plain-body hit: root (`units[0]`) did NOT change!
                            checks["syntax"] = "passed";
                            checks["types"] = "passed";
                            checks["ownership"] = "passed";
                            active.clear();
                            timings.counters.modules_checked = checked_non_root.size();
                            source.warnings = candidate->unit_warnings[0];
                            append_non_root_warnings(source, *candidate);
                            warm_dirty_units = std::move(checked_non_root);
                            warm_entry = std::move(candidate);
                            used_warm_program = true;
                            daemon_note_cache_hit();
                        } else if (non_root_ok && diff.root_dirty) {
                            // If non-root units were also updated, refresh their stamps & caches so
                            // `try_return_warm_candidate` remains consistent if root recheck fails.
                            bool stamps_ok = true;
                            for (const size_t u : checked_non_root) {
                                if (u >= 1 && u - 1 < candidate->non_root_stamps.size()) {
                                    if (!daemon_capture_single_warm_stamp(
                                            *candidate->program->units[u], source_size_limit(),
                                            candidate->non_root_stamps[u - 1])) {
                                        stamps_ok = false;
                                    }
                                }
                                if (u < candidate->unit_inputs.size()) {
                                    candidate->unit_inputs[u] = unit_input_digest(
                                        *candidate->program, u, &timings.counters.bytes_hashed);
                                }
                                if (u < candidate->source_fingerprints.size()) {
                                    candidate->source_fingerprints[u] =
                                        fingerprint(candidate->program->units[u]->source->text);
                                }
                                if (u < candidate->source_digests.size()) {
                                    candidate->source_digests[u] =
                                        product_digest(candidate->secret,
                                                       candidate->program->units[u]->source->text);
                                }
                            }
                            checks["syntax"] = "passed";
                            active = "types";
                            std::vector<Span> inactive;
                            bool root_installed = false;
                            bool needs_full = false;
                            bool stopped = false;
                            try {
                                // Run prepare_root BEFORE forget_root_checking so an invalid
                                // `@target::...` error in root leaves `candidate->program`
                                // completely untouched!
                                prepare_root(source, module, source_plan.get(), build, inactive);
                                forget_root_checking(*candidate->program);
                                install_root(*candidate->program, source, std::move(module),
                                             std::move(inactive));
                                root_installed = true;
                                refuse_std_only(*candidate->program->units[0]);
                                timings.measure("resolve_and_typecheck", [&] {
                                    recheck_root(*candidate->program, is_exec, needs_full);
                                });
                            } catch (const Stop&) {
                                stopped = true;
                            }
                            bool non_root_diag = false;
                            for (size_t i = 1; i < candidate->program->units.size(); ++i) {
                                if (!candidate->program->units[i]->source->diagnostics.empty()) {
                                    non_root_diag = true;
                                    break;
                                }
                            }
                            const bool hit_budget =
                                std::any_of(source.diagnostics.begin(), source.diagnostics.end(),
                                            [](const Diagnostic& d) { return d.code == "E0002"; });
                            if (candidate->program->snapshot_reclaim_failed) {
                                needs_full = true;
                            }
                            if (stopped && !needs_full && !non_root_diag && !hit_budget) {
                                if (stamps_ok) {
                                    try_return_warm_candidate(candidate, root_installed);
                                }
                                throw Stop{};
                            }
                            if (!stopped && !needs_full && !non_root_diag && !hit_budget) {
                                checks["types"] = "passed";
                                active = "ownership";
                                try {
                                    timings.measure("reference_loans", [&] {
                                        check_borrows(*candidate->program,
                                                      timings.counters.borrow_work, true);
                                    });
                                    async_transform(*candidate->program, true);
                                } catch (const Stop&) {
                                    if (stamps_ok) {
                                        try_return_warm_candidate(candidate, true);
                                    }
                                    throw;
                                }
                                checks["ownership"] = "passed";
                                active.clear();
                                candidate->root_stubbed = false;
                                candidate->unit_warnings[0] = source.warnings;
                                append_non_root_warnings(source, *candidate);
                                warm_root_dirty = true;
                                warm_dirty_units.push_back(0);
                                warm_dirty_units.insert(warm_dirty_units.end(),
                                                        checked_non_root.begin(),
                                                        checked_non_root.end());
                                timings.counters.modules_checked = warm_dirty_units.size();
                                warm_entry = std::move(candidate);
                                used_warm_program = true;
                                module = Module{};
                                daemon_note_cache_hit();
                            } else {
                                // Fall back cleanly to a full load + check from the freshly parsed
                                // root.
                                source.diagnostics.clear();
                                source.warnings.clear();
                                checks["types"] = "not_run";
                                active = "syntax";
                                candidate.reset();
                                auto fresh_tokens = lex(source);
                                module = parse(source, fresh_tokens);
                            }
                        }
                    }
                }
            }
        }

        // Phase 8A: binary precompiled checked-stdlib snapshot (`std.cxmod`) inside
        // `CLYNX_STD_CACHE` (eliminates redundant stdlib parse, check, and borrow-check on
        // cold and direct non-daemon builds).
        const bool std_snapshot_want =
            !used_warm_program && std_snapshot_enabled() && !no_incremental && !summaries_retry() &&
            !syntax_failed && fault == IrFault::None && !dump_active && !force_cx_tables &&
            layout_path.empty() && !lint_check && !doc_check && !doc_command &&
            !environment_value("CRUX_INTERNAL_BORROW_FACTS");
        fs::path std_root_canon;
        Digest std_snap_ctx_digest{};
        Digest std_snap_key{};
        std::optional<StdSnapshot> std_snapshot;
        if (std_snapshot_want) {
            std::error_code std_ec;
            auto canon = fs::weakly_canonical(fs::path(CRUX_STDLIB_DIR), std_ec);
            if (!std_ec && fs::is_directory(canon, std_ec)) {
                std_root_canon = std::move(canon);
            }
            if (!std_root_canon.empty()) {
                const Digest sec = secret_value ? *secret_value : cache_secret();
                secret_value = sec;
                ensure_std_cache(sec);
                const std::string std_ctx_str = make_std_summary_context();
                std_ctx_key = StdlibCache::summary_context_key(sec, std_ctx_str);
                std_snap_ctx_digest = std_snapshot_context_digest(std_ctx_str, std_root_canon);
                // Key `.cxmod` filename by `std_snap_ctx_digest` (which binds `std_root_canon`) so
                // distinct worktrees sharing `CLYNX_STD_CACHE` never overwrite each other's
                // snapshot.
                std_snap_key = StdlibCache::summary_context_key(
                    sec, std::string_view(reinterpret_cast<const char*>(std_snap_ctx_digest.data()),
                                          hash_size));
                if (std_cache && std_cache->enabled()) {
                    timings.measure("load_modules.std_snapshot", [&] {
                        std_snapshot = std_cache->load_snapshot(std_snap_key, std_snap_ctx_digest);
                    });
                }
            }
        }
        // P2 b4 (src/summary.hpp): module summaries on builds that reach the CGU store; every
        // mode that reads checked bodies elsewhere (layout / lint / docs / header / emit-obj /
        // panic gate / borrow facts / O2's whole-program CGU) runs without them. P2 a4b
        // (D-P2.32): --release too, keeping the bodies O2 per-module CGUs copied checked.
        std::optional<BodySummaries> summaries;
        const auto summary_file = fs::absolute(cache_root / request_slot / "summaries");
        const auto summary_size_file = fs::absolute(cache_root / request_slot / "summaries.size");
        if (!used_warm_program && command != "check" && !(optimize && o2_cgus() == O2Cgus::whole) &&
            !emit_obj && !emit_llvm && fault == IrFault::None && !library && header_path.empty() &&
            layout_path.empty() && !lint_check && !doc_check && !doc_command && !fuzzer &&
            panic_gate.entries.empty() && panic_gate.allowlist_path.empty() &&
            test_modules_path.empty() && !environment_value("CRUX_INTERNAL_BORROW_FACTS") &&
            environment_value("CRUX_INTERNAL_SUMMARIES") != "off") {
            summaries.emplace();
            summaries->read = !summaries_retry() && !no_incremental; // still recorded
            summaries->context =
                compiler_identity + "\n" + target_description_json(*selected) +
                "\ncommand=" + command + (test_build ? " test" : "") +
                (bench_build ? " bench" : "") + "\nconditions=" + build_conditions_key(build) +
                "\nsanitize=" + sanitize_key + "\nunsafe=" + unsafe_checks_key +
                "\nrelease=" + (optimize ? o2_cgus_name(o2_cgus()) : "0") +
                (opt_level == 1 || opt_level == 3 ? "\nopt=" + option : std::string()) +
                (lto_key.empty() ? std::string() : "\nlto=" + lto_key);
            // Every input-manifest context field too (borrow-work-scale, limits, stack size):
            // what can change a check's outcome must change the prediction.
            for (const auto& field : noop_context_fields(request)) {
                summaries->context += '\n' + std::to_string(field.size()) + ':' + field;
            }
            summaries->secret = secret_value ? *secret_value : cache_secret();
            summaries->std_context = make_std_summary_context();
            ensure_std_cache(summaries->secret);
            std_ctx_key =
                StdlibCache::summary_context_key(summaries->secret, summaries->std_context);
            // Slice 2: read before the load, so recorded body spans can skip lexing.
            if (summaries->read) {
                timings.measure("summary_read", [&] {
                    check_cache_links(cache_root, request_slot);
                    if (auto cached_sum =
                            daemon_lookup_summary_file(summary_file, summaries->secret)) {
                        summaries->loaded = std::move(*cached_sum);
                    } else if (auto file = read_summaries(summaries->secret, summary_file,
                                                          summary_size_file)) {
                        daemon_store_summary_file(summary_file, summaries->secret, *file);
                        summaries->loaded = std::move(*file);
                    }
                    // When `std.cxmod` snapshot is active, leave `std_loaded` off so any
                    // unhydrated stdlib units check with complete bodies and publish a 100%
                    // self-contained snapshot (avoiding partial/skipped bodies in `std.cxmod`).
                    if (std_cache && std_cache->enabled() && !std_snapshot_want) {
                        if (auto std_sum = std_cache->load_summaries(std_ctx_key)) {
                            summaries->std_loaded = std::move(*std_sum);
                        }
                    }
                });
            }
            summaries->index();
        }
        Program program;
        size_t std_hydrated_units = 0;
        if (used_warm_program) {
            program = std::move(*warm_entry->program);
        } else {
            program = timings.measure("load_modules", [&] {
                Program loaded = load_program(source, std::move(module), module_root,
                                              source_plan ? &*source_plan : nullptr, build,
                                              summaries ? &*summaries : nullptr,
                                              std_snapshot ? &*std_snapshot : nullptr);
                if (std_snapshot) {
                    const bool any_attempted = std::ranges::any_of(
                        loaded.units, [](const auto& u) { return u && u->snapshot_hydrated; });
                    {
                        StageScope hydrate_scope("load_modules.std_hydrate");
                        std_hydrated_units = hydrate_std_snapshot_program(loaded, *std_snapshot);
                    }
                    if (any_attempted && std_hydrated_units == 0) {
                        // A stdlib file changed on disk or a fixup failed: reload cleanly from
                        // disk so no partially-hydrated AST reaches `check()`. Clear cached
                        // `Source*` keys before destroying `loaded` to prevent pointer-ABA reuse.
                        if (summaries) {
                            summaries->clear_source_keys();
                        }
                        std_snapshot.reset();
                        auto fresh_tokens = lex(source);
                        auto fresh_root = parse(source, fresh_tokens);
                        for (size_t i = 0; i < test_modules.size(); ++i) {
                            Import imp;
                            imp.path = test_modules[i];
                            imp.alias = "__crux_t" + std::to_string(i);
                            fresh_root.imports.push_back(std::move(imp));
                        }
                        loaded = load_program(source, std::move(fresh_root), module_root,
                                              source_plan ? &*source_plan : nullptr, build,
                                              summaries ? &*summaries : nullptr, nullptr);
                    } else if (std_hydrated_units > 0) {
                        timings.counters.std_snapshot_hit = 1;
                    }
                }
                return loaded;
            });
            if (explain_cache && std_snapshot_want && std_cache && std_cache->enabled()) {
                const progress::Hold quiet;
                if (std_hydrated_units > 0) {
                    std::cerr << "[cache] std snapshot hit: " << std_hydrated_units
                              << " stdlib units hydrated\n";
                } else {
                    std::cerr << "[cache] std snapshot miss\n";
                }
            }
            // P3.3: CRUX_INTERNAL_DUMP=resolve:<path> (frontend_diff.py --mode resolve).
            dump_resolution(program, source_plan ? &*source_plan : nullptr, source);
            if (summaries) {
                summaries->begin(program);
                program.body_summaries = &*summaries;
            }
            checks[active] = syntax_failed ? "failed" : "passed";
        }
        // P2 a2b: cache input file identities and size buckets across output_guard calls so
        // checking timings, layout, doc pages and output avoids per-unit weakly_canonical walks.
        struct GuardEntry {
            fs::path path;
            bool probed = false;
            bool exists = false;
            std::optional<FileIdentity> id;
            std::optional<fs::path> weak;
        };
        struct {
            bool ready = false;
            bool sizes_ready = false;
            std::vector<GuardEntry> always;
            std::unordered_map<uintmax_t, std::vector<size_t>> units_by_size;
            std::vector<std::optional<FileIdentity>> unit_ids;
            std::vector<uint8_t> unit_probed;
        } output_guard_cache;
        auto protects_input = [&](const fs::path& destination) {
            StageScope guard("output_guard");
            if (!output_guard_cache.ready) {
                output_guard_cache.ready = true;
                std::unordered_set<std::string> seen;
                auto add_always = [&](const fs::path& path) {
                    if (!path.empty() && seen.insert(path.string()).second) {
                        output_guard_cache.always.push_back(
                            GuardEntry{path, false, false, std::nullopt, std::nullopt});
                    }
                };
                add_always(source_plan_path);
                if (source_plan) {
                    for (const auto& [id, package] : source_plan->packages) {
                        (void)id;
                        add_always(package.entry);
                    }
                }
                add_always(program.units.front()->source->path);
            }
            auto probe_always = [&](GuardEntry& entry) {
                if (!entry.probed) {
                    entry.probed = true;
                    std::error_code entry_ec;
                    entry.exists = fs::exists(entry.path, entry_ec) && !entry_ec;
                    if (entry.exists) {
                        entry.id = file_identity(entry.path);
                    }
                }
            };
            std::error_code dest_ec;
            const auto dest_status = fs::status(destination, dest_ec);
            const bool dest_exists = !dest_ec && fs::exists(dest_status);
            if (!dest_exists) {
                std::optional<fs::path> dest_weak;
                for (auto& entry : output_guard_cache.always) {
                    probe_always(entry);
                    if (entry.exists) {
                        continue;
                    }
                    if (!dest_weak) {
                        dest_weak = fs::weakly_canonical(destination);
                    }
                    if (!entry.weak) {
                        entry.weak = fs::weakly_canonical(entry.path);
                    }
                    if (*dest_weak == *entry.weak) {
                        return true;
                    }
                }
                return false;
            }
            const auto dest_id = file_identity(destination);
            for (auto& entry : output_guard_cache.always) {
                probe_always(entry);
                if (!entry.exists) {
                    continue;
                }
                if (dest_id && entry.id) {
                    if (*dest_id == *entry.id) {
                        return true;
                    }
                } else if (same_path(destination, entry.path)) {
                    return true;
                }
            }
            std::error_code size_ec;
            const auto size = fs::is_regular_file(dest_status)
                                  ? std::optional<uintmax_t>{fs::file_size(destination, size_ec)}
                                  : std::nullopt;
            if (!size || size_ec || program.units.size() <= 1) {
                return false;
            }
            if (!output_guard_cache.sizes_ready) {
                output_guard_cache.sizes_ready = true;
                output_guard_cache.unit_ids.resize(program.units.size());
                output_guard_cache.unit_probed.resize(program.units.size(), 0);
                for (size_t i = 1; i < program.units.size(); ++i) {
                    output_guard_cache.units_by_size[program.units[i]->source->text.size()]
                        .push_back(i);
                }
            }
            const auto bucket = output_guard_cache.units_by_size.find(*size);
            if (bucket == output_guard_cache.units_by_size.end()) {
                return false;
            }
            for (const size_t idx : bucket->second) {
                if (!output_guard_cache.unit_probed[idx]) {
                    output_guard_cache.unit_probed[idx] = 1;
                    output_guard_cache.unit_ids[idx] =
                        file_identity(program.units[idx]->source->path);
                }
                if (dest_id && output_guard_cache.unit_ids[idx]) {
                    if (*dest_id == *output_guard_cache.unit_ids[idx]) {
                        return true;
                    }
                } else if (same_path(destination, program.units[idx]->source->path)) {
                    return true;
                }
            }
            return false;
        };
        if (!timings_path.empty() && protects_input(timings_path)) {
            source.fail("E0005", "timings must not overwrite an input source", {0, 0});
        }
        if (!layout_path.empty() && protects_input(layout_path)) {
            source.fail("E0005", "layout report must not overwrite an input source", {0, 0});
        }
        if (!used_warm_program) {
            active = "types";
            program.library_build = library;
            bool has_entry_main = !is_exec;
            if (is_exec && !program.units.empty()) {
                for (const auto& f : program.units[0]->module.functions) {
                    if (f.name == "main") {
                        has_entry_main = f.generics.empty() && f.parameters.empty() &&
                                         (f.result.name.empty() || f.result.name == "void" ||
                                          f.result.name == "i32");
                        break;
                    }
                }
            }
            // Explicit overlay policy:
            // - Standalone-eligible `--frontend=crux` builds run `cx.check` + `cx.import` to let
            //   Crux rehydrate declarations and bodies directly without running C++ `check()`.
            // - Non-standalone programs (anything using interfaces, conformances, type aliases,
            //   associated definitions, async/const fns, etc. — including almost all `std`
            //   programs) fall back to C++ `check()` anyway because `can_rehydrate_standalone()`
            //   rejects them and leaves `Program` unmutated. By default we skip that redundant
            //   `cx.check` + `cx.import` round-trip so C++ `check()` runs directly without wasted
            //   work.
            // - Setting `CRUX_INTERNAL_FORCE_CX_TABLES=1` forces both `cx.check` and the post-check
            //   `cx.import` overlay path (tested for differential parity so the overlay stays
            //   green).
            const bool standalone_eligible =
                std_hydrated_units == 0 && !dump_active && !syntax_failed && !library &&
                !test_build && !bench_build && has_entry_main && layout_path.empty() &&
                !lint_check && !doc_check && !doc_command && panic_gate.entries.empty() &&
                panic_gate.allowlist_path.empty() &&
                !environment_value("CRUX_INTERNAL_BORROW_FACTS") &&
                (force_cx_tables || frontend_cx::can_potentially_rehydrate_standalone(program));
            const bool want_crux_tables = frontend == "crux" && command != "check" &&
                                          command != "doc" &&
                                          (force_cx_tables || standalone_eligible);
            const bool crux_standalone = want_crux_tables && standalone_eligible;
            bool rehydrated = false;
            if (crux_standalone) {
                const progress::Scope check_stage(progress::Stage::check, program.units.size());
                timings.measure("resolve_and_typecheck", [&] {
                    {
                        StageScope decl_scope("resolve_and_typecheck.declare");
                        timings.measure("cx.check", [&] {
                            std::string error;
                            if (!prepare_program_tables(program, error)) {
                                source.fail("E9000",
                                            "internal compiler error: Crux frontend checker " +
                                                error + "; please report",
                                            {0, 0});
                            }
                        });
                    }
                    {
                        StageScope body_scope("resolve_and_typecheck.bodies");
                        timings.measure("cx.import", [&] {
                            std::string error;
                            if (!rehydrate_program_from_crux(program, error)) {
                                source.fail("E9000",
                                            "internal compiler error: Crux program import " +
                                                error + "; please report",
                                            {0, 0});
                            }
                        });
                    }
                    rehydrated = program.phases_complete;
                    if (rehydrated) {
                        for (size_t i = 0; i < program.units.size(); ++i) {
                            progress::advance();
                        }
                    }
                });
                if (!rehydrated) {
                    try {
                        timings.measure("resolve_and_typecheck", [&] { check(program, is_exec); });
                    } catch (const Stop&) {
                        if (!(std_hydrated_units > 0 && program.snapshot_reclaim_failed)) {
                            throw;
                        }
                    }
                }
            } else {
                if (want_crux_tables) {
                    timings.measure("cx.check", [&] {
                        std::string error;
                        if (!prepare_program_tables(program, error)) {
                            source.fail("E9000",
                                        "internal compiler error: Crux frontend checker " + error +
                                            "; please report",
                                        {0, 0});
                        }
                    });
                }
                try {
                    timings.measure("resolve_and_typecheck", [&] { check(program, is_exec); });
                } catch (const Stop&) {
                    if (!(std_hydrated_units > 0 && program.snapshot_reclaim_failed)) {
                        throw;
                    }
                }
            }
            // Phase 8A: if a non-hydrated unit triggered a parametric trait mismatch against a
            // hydrated stdlib parametric instance, cleanly fall back to a full load + check!
            if (std_hydrated_units > 0 && program.snapshot_reclaim_failed) {
                source.diagnostics.clear();
                source.warnings.clear();
                std_hydrated_units = 0;
                timings.counters.std_snapshot_hit = 0;
                std_snapshot.reset();
                if (summaries) {
                    summaries->clear_source_keys();
                }
                auto fresh_tokens = lex(source);
                auto fresh_root = parse(source, fresh_tokens);
                for (size_t i = 0; i < test_modules.size(); ++i) {
                    Import imp;
                    imp.path = test_modules[i];
                    imp.alias = "__crux_t" + std::to_string(i);
                    fresh_root.imports.push_back(std::move(imp));
                }
                program = timings.measure("load_modules", [&] {
                    return load_program(source, std::move(fresh_root), module_root,
                                        source_plan ? &*source_plan : nullptr, build,
                                        summaries ? &*summaries : nullptr, nullptr);
                });
                dump_resolution(program, source_plan ? &*source_plan : nullptr, source);
                if (summaries) {
                    summaries->begin(program);
                    program.body_summaries = &*summaries;
                }
                program.library_build = library;
                timings.measure("resolve_and_typecheck", [&] { check(program, is_exec); });
            }
            timings.counters.modules_checked = program.units.size() - std_hydrated_units;
            if (library && !syntax_failed) {
                // RF2.a1 (D-C379): one root, one artifact kind; a library has no entry shim.
                for (const auto& f : program.units[0]->module.functions) {
                    if (f.name == "main") {
                        source.fail("E0005",
                                    "a --lib root must not define fn main (one root builds one "
                                    "artifact: drop main or build an executable)",
                                    f.span);
                    }
                }
                // RF2.b1 (D-C382): generated from the checked program; written after the link.
                if (!header_path.empty()) {
                    auto header = c_header(
                        program, {header_path.filename().string(), library_kind == "shared"});
                    header_text = std::move(header.text);
                    header_abi_symbol = std::move(header.abi_symbol);
                }
            }
            if (syntax_failed) {
                // Types covered only what parsed: `partial` (a type error there makes it `failed`,
                // above); an incomplete file is never borrow-checked or lowered (D227, D267).
                checks[active] = "partial";
                active.clear();
                throw Stop{};
            }
            if (want_crux_tables && !rehydrated && (!crux_standalone || force_cx_tables)) {
                timings.measure("cx.import", [&] {
                    std::string error;
                    if (!rehydrate_program_from_crux(program, error)) {
                        source.fail("E9000",
                                    "internal compiler error: Crux program import " + error +
                                        "; please report",
                                    {0, 0});
                    }
                });
            }
            checks[active] = "passed";
            active = "ownership";
            timings.measure("reference_loans", [&] {
                // Test-only (R3d.5 contract test): CRUX_INTERNAL_BORROW_FACTS=<file> writes the
                // borrow facts (borrow_facts.hpp) as JSON lines, also when the check fails.
                const auto facts_file = environment_value("CRUX_INTERNAL_BORROW_FACTS");
                if (!facts_file) {
                    check_borrows(program, timings.counters.borrow_work);
                    return;
                }
                BorrowFacts facts;
                const auto write = [&] { write_borrow_facts(*facts_file, facts); };
                try {
                    check_borrows(program, timings.counters.borrow_work, false, &facts);
                } catch (const Stop&) {
                    write();
                    throw;
                }
                write();
            });
            // R9 step 4: the async state-machine layout needs the checked, borrow-checked bodies.
            async_transform(program);
            // Phase 8A: best-effort atomic publish/merge of checked `shipped_std` units into
            // `<std_cache>/snapshot/<ctx_key>.cxmod` whenever any `shipped_std` unit was checked
            // fresh (zero write cost when all imported stdlib units hit the snapshot!).
            if (std_snapshot_want && !std_root_canon.empty() && std_cache && std_cache->enabled() &&
                program.phases_complete && program.borrows_checked && !program.units.empty() &&
                !program.units[0]->shipped_std) {
                size_t total_std = 0;
                for (size_t i = 1; i < program.units.size(); ++i) {
                    if (program.units[i]->shipped_std) {
                        ++total_std;
                    }
                }
                if (total_std > std_hydrated_units) {
                    timings.measure("std_snapshot_write", [&] {
                        std_cache->publish_snapshot(std_snap_key, std_snap_ctx_digest, program,
                                                    std_root_canon);
                    });
                }
            }
            // P3.3c: CRUX_INTERNAL_DUMP=summaries:<path> (frontend_diff.py --mode summaries).
            dump_summaries(program, frontend == "crux");
            checks[active] = "passed";
            active.clear();
        }
        if (!layout_path.empty()) {
            write_file(layout_path, layout_report(program));
        }
        if (lint_check) {
            // D-C266: opt-in on the command line (the editor always lints the open file).
            for (auto& d : lint(program)) {
                source.warnings.push_back(std::move(d));
            }
        }
        if (!panic_gate.entries.empty() || !panic_gate.allowlist_path.empty()) {
            // R6a-5 (D1009): opt-in; plain checks and builds never lower for it.
            if (panic_gate.entries.empty()) {
                source.fail("E0005", "--panic-allowlist needs --deny-panic-from", {0, 0});
            }
            active = "panics";
            panic_gate.release = optimize;
            panic_gate.unsafe_checks = unsafe_checks;
            check_panic_reachability(program, source, panic_gate);
            checks[active] = "passed";
            active.clear();
        }
        if (doc_check) {
            // Opt-in (D309): plain checks and builds never build doc data.
            active = "docs";
            for (auto& d : doc::check_docs(program, std_root)) {
                (d.code.starts_with('W') ? source.warnings : source.diagnostics)
                    .push_back(std::move(d));
            }
            if (!source.diagnostics.empty()) {
                throw Stop{};
            }
            checks[active] = "passed";
            active.clear();
        }
        if (doc_command) {
            const auto text = doc::doc_json(program, source_plan.get());
            source.report(false, checks, "check", target); // warnings, stderr
            if (html_format) {
                // Site pages from the same JSON (one source of truth, crux-doc.md step 6).
                doc::SourceTexts sources;
                for (const auto& unit : program.units) {
                    if (unit->package_id == program.units[0]->package_id) {
                        sources[unit->runtime_path.empty() ? unit->source->path
                                                           : unit->runtime_path] =
                            unit->source->text;
                    }
                }
                auto site = doc::render_site(text, sources);
                if (site.error) {
                    source.fail("E0005", *site.error, {0, 0});
                }
                const auto root = fs::absolute(doc_out).lexically_normal();
                for (const auto& page : site.pages) { // check every page before writing any
                    const auto place = (root / fs::path(page.path)).lexically_normal();
                    const auto inside =
                        place.lexically_relative(root.has_filename() ? root : root.parent_path());
                    if (fs::path(page.path).is_absolute() || inside.empty() ||
                        *inside.begin() == "..") {
                        source.fail("E0005",
                                    "doc page path leaves the output directory: " + page.path,
                                    {0, 0});
                    }
                    if (protects_input(place)) {
                        source.fail("E0005", "doc output must not overwrite an input source",
                                    {0, 0});
                    }
                }
                for (const auto& page : site.pages) {
                    write_file((root / fs::path(page.path)).lexically_normal(), page.html);
                }
                return 0;
            }
            if (doc_out.empty()) {
                std::cout << text;
            } else {
                doc_out = fs::absolute(doc_out).lexically_normal();
                if (protects_input(doc_out)) {
                    source.fail("E0005", "doc output must not overwrite an input source", {0, 0});
                }
                write_file(doc_out, text);
            }
            return 0;
        }
        if (command == "check") {
            // Parametric check only: generic function bodies are instantiated on demand during
            // `build` for reachable instances (matching Rust monomorphization).
            const bool denied_warnings = deny_warnings && !source.warnings.empty();
            source.report(json, checks, "check", target, std::cout, std::cerr, deny_warnings);
            if (!timings_path.empty()) {
                write_file(timings_path, timings.json(llvm_loaded()));
            }
            // Phase 4A: cache the checked Program for warm daemon `check` root-rechecks too
            // (happens before `partition()`, so zero post-partition mutations!).
            auto program_has_async = [&]() {
                if (program.partition_mutated_async) {
                    return true;
                }
                for (const auto& u : program.units) {
                    for (const auto& f : u->module.functions) {
                        if (f.async_function) {
                            return true;
                        }
                    }
                }
                return false;
            };
            if (warm_program_eligible && !warm_program_key.empty() && program.units.size() > 1 &&
                program.phases_complete && program.borrows_checked && !program_has_async()) {
                bool can_store = true;
                auto warm_store =
                    warm_entry ? std::move(warm_entry) : std::make_unique<WarmProgramEntry>();
                warm_store->context_key = warm_program_key;
                if (!used_warm_program) {
                    can_store = daemon_capture_warm_non_root_stamps(program, source_size_limit(),
                                                                    warm_store->non_root_stamps);
                    if (can_store) {
                        warm_store->unique_probes.clear();
                        std::set<
                            std::tuple<char, std::string_view, std::string_view, std::string_view>>
                            seen_probes;
                        for (const auto& probe : program.inputs_log) {
                            if (seen_probes
                                    .emplace(static_cast<char>(probe.kind), probe.path, probe.other,
                                             probe.result)
                                    .second) {
                                warm_store->unique_probes.push_back(probe);
                            }
                        }
                        warm_store->unit_had_skipped_bodies.assign(program.units.size(), 0);
                        capture_unit_warnings(program, source, warm_store->unit_warnings,
                                              warm_store->extra_non_root_warnings);
                    }
                } else {
                    for (const size_t u : warm_dirty_units) {
                        if (u >= 1 && u - 1 < warm_store->non_root_stamps.size()) {
                            if (!daemon_capture_single_warm_stamp(
                                    *program.units[u], source_size_limit(),
                                    warm_store->non_root_stamps[u - 1])) {
                                can_store = false;
                                break;
                            }
                            if (u < warm_store->unit_had_skipped_bodies.size() &&
                                !unit_has_skipped_body(*program.units[u])) {
                                warm_store->unit_had_skipped_bodies[u] = 0;
                            }
                        }
                    }
                }
                if (can_store) {
                    program.body_summaries = nullptr;
                    warm_store->root_stubbed = false;
                    warm_store->root_source = std::make_unique<Source>(std::move(source));
                    warm_store->program = std::make_unique<Program>(std::move(program));
                    warm_store->program->units[0]->source = warm_store->root_source.get();
                    daemon_store_warm_program(std::move(warm_store));
                }
            }
            return denied_warnings ? 1 : 0;
        }
        checks["code_generation"] = "not_run";
        checks["link"] = "not_run";
        if (emit_obj && output.empty()) {
            // D919: a directory of objects, one per CGU, beside the default executables.
            output = fs::path(".crux") / "build" /
                     (program.units[0]->module.name + "-" + target + "-obj");
            require_no_links({}, output.parent_path(), "build output directory");
        }
        if (output.empty() && library) {
            // RF2.a1: `<name>.dll` / `<name>.lib` on Windows, `lib<name>.so` / `lib<name>.a`.
            const bool windows = std::string_view(selected->os) == "windows";
            const bool shared = library_kind == "shared" || library_kind == "reloadable";
            output = fs::path(".crux") / "build" /
                     ((windows ? "" : "lib") + program.units[0]->module.name +
                      (windows ? (shared ? ".dll" : ".lib") : (shared ? ".so" : ".a")));
            require_no_links({}, output.parent_path(), "build output directory");
        }
        if (output.empty()) {
            output = fs::path(".crux") / "build" /
                     (program.units[0]->module.name +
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
        if (linker_missing && !emit_obj) {
            source.fail("E9000", "configured linker is missing; reconfigure the compiler", {0, 0});
        }
        if (fuzzer && !fuzz_target_function(program, fuzz_target)) {
            // D83: the shim passes libFuzzer's bytes as one shared view and ignores no result.
            source.fail("E0005",
                        "--fuzz-target names no `fn " + fuzz_target +
                            "(data: Slice<u8>)` in the root module",
                        {0, 0});
        }
        if (emit_obj) {
            // H7.0b (D919): `build --emit-obj` lowers and emits every CGU for the selected
            // profile into the `output` directory as `cgu-<i>.o` (COFF / ELF / Mach-O per the
            // triple) and stops: no store, no runtime object, no link, no no-op manifest. The
            // objects reference the runtime (`crux_panic` ..) undefined; linking them is the
            // caller's (H8 owns cross links). Sequential, one LLVM context per CGU.
            active = "code_generation";
            const auto cgus = partition(program, opt_level);
            const LoweringOptions lowering_options{
                trace_resources, false, false, false, false,
                debug_level,     remap, false, false, std::string(),
                unsafe_checks,   false, false, false, {}};
            fs::create_directories(output);
            settle_lowering_memos(program);
            const bool allow_fast_obj = backend_key == "fast";
            std::optional<LlvmFatalScope> emit_obj_fatal;
            bool llvm_ready = false;
            auto ensure_llvm_ready = [&]() {
                if (llvm_ready) {
                    return;
                }
                emit_obj_fatal.emplace(llvm_api());
                if (!initialize_llvm_target(triple)) {
                    source.fail("E9001",
                                "LLVM object generation failed: no LLVM target for " +
                                    std::string(triple),
                                {0, 0});
                }
                llvm_ready = true;
            };
            const progress::Scope codegen_stage(progress::Stage::codegen, cgus.cgus.size());
            for (size_t cgu = 0; cgu < cgus.cgus.size(); ++cgu) {
                const progress::Step step(nullptr);
                if (allow_fast_obj && fast_x64_eligible(*selected, opt_level, lowering_options,
                                                        cgus.cgus[cgu], false, thin_lto, false)) {
                    auto fast = emit_cgu_fast_x64(program, cgus, cgu, lowering_options);
                    if (fast.supported) {
                        write_file(output / ("cgu-" + std::to_string(cgu) + ".o"), fast.object);
                        timings.counters.functions_lowered += fast.counts.functions;
                        timings.counters.ir_instructions += fast.counts.instructions;
                        ++timings.counters.cgus_built;
                        ++timings.counters.fast_cgus;
                        continue;
                    }
                }
                ensure_llvm_ready();
                LlvmModule built(llvm_api());
                built.module = lower_to_llvm(program, cgus, cgu, lowering_options, built.context,
                                             false, nullptr);
                char* message = nullptr;
                if (built.api.LLVMVerifyModule(built.module, LLVMReturnStatusAction, &message)) {
                    source.fail("E9000",
                                "internal compiler error: LLVM rejected the generated IR: " +
                                    take_llvm_message(built.api, message) + "; please report",
                                {0, 0});
                } else if (message) {
                    built.api.LLVMDisposeMessage(message);
                }
                const auto emitted =
                    emit_object(built.module, {triple, optimize, true, false, false, false, false,
                                               llvm_target_cpu(build), llvm_target_features(build),
                                               opt_level, thin_lto});
                if (!emitted.error.empty()) {
                    source.fail("E9001", "LLVM object generation failed: " + emitted.error, {0, 0});
                }
                write_file(output / ("cgu-" + std::to_string(cgu) + ".o"), emitted.object);
                ++timings.counters.cgus_built;
                ++timings.counters.llvm_cgus;
            }
            checks["code_generation"] = "passed";
            if (!timings_path.empty()) {
                write_file(timings_path, timings.json(llvm_loaded()));
            }
            source.report(json, checks, "build", target);
            if (!json) {
                std::cout << "Emitted " << cgus.cgus.size() << " object(s) to " << output.string()
                          << '\n';
            }
            return 0;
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
        check_cache_links(cache_root, slot);
        output_lock.emplace(fs::absolute(output).parent_path() /
                            ("." + output.filename().string() + ".crux-lock"));
        auto cache = fs::absolute(cache_root / slot);
        fs::create_directories(cache);
        const auto object_directory = fs::absolute(cache_root / "objects");
        fs::create_directories(object_directory);
        // P2 b4: each unit's CGU input after the borrow check (memos dropped: the summary
        // predictions filled them before the bodies' bits existed); a skipped unit's must equal
        // the one its summary recorded, else the build reruns without summaries.
        std::vector<std::string> unit_inputs;
        const auto summary_reach_file = fs::absolute(cache_root / request_slot / "summaries.reach");
        std::optional<SummaryReachMap> summary_reach;
        std::optional<SummaryReachMap> std_reach;
        const Digest build_secret = secret_value ? *secret_value : cache_secret();
        if (used_warm_program && warm_entry && warm_entry->secret == build_secret &&
            warm_entry->unit_inputs.size() == program.units.size()) {
            // Phase 4A + 7A: clean units and interface-unchanged dirty non-root units keep their
            // invariant interface surface hashes & unit_inputs; recompute ONLY dirty units fresh!
            if (warm_entry->interface_surface_hashes.size() == program.units.size()) {
                auto restored = std::make_unique<Program::InterfaceSurfaces>();
                restored->hashes = warm_entry->interface_surface_hashes;
                restored->interface_fingerprints = warm_entry->interface_fingerprints;
                if (warm_root_dirty) {
                    restored->hashes[0].clear();
                    if (!restored->interface_fingerprints.empty()) {
                        restored->interface_fingerprints[0] = {};
                    }
                }
                restored->units_by_module = warm_entry->units_by_module;
                program.interface_surfaces = std::move(restored);
            }
            unit_inputs = warm_entry->unit_inputs;
            for (const size_t u : warm_dirty_units) {
                if (u < unit_inputs.size()) {
                    unit_inputs[u] = unit_input_digest(program, u, &timings.counters.bytes_hashed);
                }
            }
            summary_reach = warm_entry->cached_summary_reach;
            program.body_summaries = warm_entry->cached_body_summaries.get();
        } else if (summaries) {
            timings.measure("summary_verify", [&] {
                program.interface_surfaces.reset();
                program.deep_interface_hashes.reset();
                // P2 b1: on the pool (-j), one task per unit.
                const size_t units = program.units.size();
                unit_inputs = unit_input_digests(
                    program, jobs ? std::min(jobs, units) : default_workers(units),
                    &timings.counters.bytes_hashed);
                for (size_t u = 0; u < units; ++u) {
                    if (summaries->skips(u) &&
                        std::string_view(unit_inputs[u]) !=
                            std::string_view(
                                reinterpret_cast<const char*>(summaries->used[u]->input.data()),
                                hash_size)) {
                        throw SummaryStale{};
                    }
                }
            });
        }
        if (summaries && summaries->skipped_units > 0) {
            check_cache_links(cache_root, request_slot);
            uint64_t total_source_bytes = 0;
            for (const auto& u : program.units) {
                total_source_bytes += u->source->text.size();
            }
            if (auto cached_reach =
                    daemon_lookup_summary_reach(summary_reach_file, summaries->secret)) {
                summary_reach = std::move(*cached_reach);
            } else {
                summary_reach = read_summary_reach(summaries->secret, summary_reach_file,
                                                   summary_size_bound(total_source_bytes));
                if (summary_reach) {
                    daemon_store_summary_reach(summary_reach_file, summaries->secret,
                                               *summary_reach);
                }
            }
            if (summaries->std_skipped_units > 0 && std_cache && std_cache->enabled()) {
                std_reach = std_cache->load_reach(std_ctx_key);
                if (std_reach) {
                    if (!summary_reach) {
                        summary_reach.emplace();
                    }
                    size_t hydrated_reach = 0;
                    for (size_t u = 0; u < program.units.size(); ++u) {
                        if (!summaries->used_std[u] || u >= summaries->predict.size() ||
                            u >= summaries->std_predict.size()) {
                            continue;
                        }
                        const std::string local_key(
                            reinterpret_cast<const char*>(summaries->predict[u].data()), hash_size);
                        const std::string std_key(
                            reinterpret_cast<const char*>(summaries->std_predict[u].data()),
                            hash_size);
                        if (!summary_reach->units.contains(local_key)) {
                            if (const auto found = std_reach->units.find(std_key);
                                found != std_reach->units.end()) {
                                summary_reach->units.emplace(local_key, found->second);
                                ++hydrated_reach;
                            }
                        }
                    }
                    if (explain_cache && hydrated_reach > 0) {
                        const progress::Hold quiet;
                        std::cerr << "[cache] stdlib cache hydrated " << hydrated_reach
                                  << " stdlib module summaries\n";
                    }
                }
            }
        }
        const auto make_reach_options = [&]() {
            ReachabilityOptions opts;
            opts.disabled = false;
            opts.is_exec = !library;
            opts.library = library;
            opts.test_build = test_build;
            opts.bench_build = bench_build;
            opts.whole_program = optimize && o2_cgus() == O2Cgus::whole;
            if (fuzzer) {
                opts.fuzz_target = fuzz_target_function(program, fuzz_target)->link_name;
            }
            return opts;
        };
        // D33: one object per CGU, and under --emit-llvm one `ir/<i>.ll` each (D35).
        const auto cgus = timings.measure("partition", [&] {
            return partition(program, opt_level, make_reach_options(),
                             summary_reach ? &*summary_reach : nullptr);
        });
        timings.counters.instances = cgus.instances.size();        // R4c c4 (D117)
        timings.counters.instances_placed = cgus.instances_placed; // P2 b7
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
        if (use_store) {
            ensure_std_cache(secret);
        }
        StatIndex stat_index(secret, fs::absolute(cache_root / "stat-index.v1"),
                             no_incremental || !use_store || stat_index_bypassed());
        const ObjectStore store(object_directory, secret);
        std::vector<Digest> keys, digests(cgu_count);
        std::vector<uint64_t> sizes(cgu_count, 0);
        // Where each CGU's object is for the link: the store (reused) or staging (built).
        std::vector<fs::path> objects(cgu_count);
        std::vector<bool> reused(cgu_count, false);
        std::vector<bool> std_reused(cgu_count, false);
        std::vector<size_t> misses;
        // The slot's previous manifest (verified), if any: its earlier entries are carried into
        // the new one (D60), so reverting an edit reuses the objects built before it.
        std::optional<Manifest> manifest;
        // The used modules' vendored C libraries (D-C35), linked on a miss; on a hit their
        // notices file must still be beside the output (D-C36).
        std::vector<std::string> vendor_needed;
        for (const auto& unit : program.units) {
            const auto links = module_vendor_links(unit->module.name, unit->shipped_std);
            vendor_needed.insert(vendor_needed.end(), links.begin(), links.end());
        }
        // 6c review: the vendored install files (DEPS / ARCHIVES / NOTICE.txt, every linked
        // archive) join the link identity, so a changed archive or notice with unchanged Crux
        // objects relinks and rewrites the notices instead of taking the CGU-hit path. The
        // output's own notices file is a product, not an input (its absence relinks, D-C36).
        if (!vendor_needed.empty() && !link_identity.empty()) {
            const auto vendor_dir = vendor_root();
            const auto link = vendor_link_inputs(vendor_needed, vendor_dir);
            link_identity += "\nvendor-inputs";
            const auto notices = third_party_notices_path(output);
            const auto is_vendor_archive = [&](const fs::path& file) {
                return std::find(link.archives.begin(), link.archives.end(), file) !=
                       link.archives.end();
            };
            for (const auto& file : vendor_noop_inputs(link, vendor_dir, output)) {
                if (file == notices) {
                    continue;
                }
                const auto limit = is_vendor_archive(file)
                                       ? object_size_limit
                                       : static_cast<uint64_t>(source_size_limit());
                const auto digest = stat_index.product_digest_of(file, limit);
                link_identity +=
                    "\n" + file.string() + "=" +
                    (digest ? std::to_string(digest->size) + ":" + to_hex(digest->digest)
                            : std::string("unreadable"));
                if (digest) {
                    timings.counters.bytes_hashed += digest->size;
                }
            }
        }
        UnitInputs unit_input(program, &timings.counters.bytes_hashed,
                              !unit_inputs.empty() ? &unit_inputs : nullptr);
        // P2 a4 (D-P2.31): O2 per-module CGUs copy bodies of the units they call, so each is
        // keyed by copy_key of its cgu_keys key (`base_keys`) and the callees its last build
        // referenced (`<slot>/copies`); a CGU without a record always rebuilds.
        const bool copying = cgus.cross_unit_inline;
        const auto copies_file = cache / "copies";
        std::vector<Digest> base_keys;
        std::vector<std::optional<std::vector<std::string>>> callees(copying ? cgu_count : 0);
        std::optional<std::vector<CopyRecord>> copy_records;
        std::string cgu_explain;
        fs::path placed_dev_deps_runtime;
        std::optional<FileDigest> placed_dev_deps_digest;
        const fs::path dev_deps_sidecar_file = cache / "dev-deps-sidecar";
        const bool hit = timings.measure("artifact_validation", [&] {
            keys = cgu_keys(
                secret,
                {compiler_identity, llvm_identity, target_description_json(*selected), triple,
                 option, trace_resources, emit_llvm, debug_name, remap_text, sanitize_key,
                 unsafe_checks_key,
                 header_abi_symbol.empty() ? library_kind : library_kind + " " + header_abi_symbol,
                 o2_cgus_name(o2_cgus()), test_build, bench_build, lto_key, backend_key},
                program, cgus, unit_input);
            // P2 b8: no manifest = no reuse and no early cutoff (its interface-keyed entries are
            // what a cutoff hits); the one this build writes starts fresh, as a clean build's.
            if (use_store && !no_incremental) {
                manifest = read_manifest(secret, manifest_file, manifest_read_entries(cgu_count));
            }
            if (copying) {
                base_keys = keys;
                if (use_store && !no_incremental) { // P2 b8: as the manifest
                    copy_records = read_copies(secret, copies_file, copies_size_bound(cgu_count));
                }
                std::map<Digest, const CopyRecord*> by_base;
                if (copy_records) {
                    for (const auto& record : *copy_records) {
                        by_base.emplace(record.base, &record);
                    }
                }
                for (size_t i = 0; i < cgu_count; ++i) {
                    if (const auto found = by_base.find(base_keys[i]); found != by_base.end()) {
                        callees[i] = found->second->callees;
                        keys[i] =
                            copy_key(secret, base_keys[i], program, cgus, *callees[i], unit_input);
                    } else if (use_store && !no_incremental && std_cache && std_cache->enabled() &&
                               is_std_cache_eligible(program, cgus, i)) {
                        if (auto std_callees = std_cache->get_callees(base_keys[i])) {
                            callees[i] = std::move(*std_callees);
                            keys[i] = copy_key(secret, base_keys[i], program, cgus, *callees[i],
                                               unit_input);
                        }
                    }
                }
            }
            std::map<Digest, const ManifestEntry*> recorded;
            if (manifest) {
                for (const auto& entry : manifest->cgus) {
                    recorded.emplace(entry.key, &entry);
                }
            }
            // Every reused object is verified against its MAC'd record (with stat-index fast path
            // under 2s racily-clean guard); P2 b1: verified on the pool (-j) in CGU order.
            std::vector<const ManifestEntry*> entries(cgu_count, nullptr);
            for (size_t i = 0; i < cgu_count; ++i) {
                const auto found = recorded.find(keys[i]);
                // P2 a4: a copying CGU reuses only under the key of its recorded callees.
                entries[i] =
                    found == recorded.end() || (copying && !callees[i]) ? nullptr : found->second;
            }
            std::vector<char> present(cgu_count, 0);
            const auto escaped =
                run_pool(jobs ? std::min(jobs, cgu_count) : default_workers(cgu_count), cgu_count,
                         [&](size_t i) {
                             present[i] = entries[i] && store.get(keys[i], entries[i]->digest,
                                                                  entries[i]->size, &stat_index)
                                              ? 1
                                              : 0;
                             return true;
                         });
            for (const auto& error : escaped) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
            // Phase 3A: on local miss for a `shipped_std` CGU, check the global stdlib cache.
            std::vector<std::optional<FileDigest>> std_hits(cgu_count);
            if (use_store && !no_incremental && std_cache && std_cache->enabled()) {
                std::vector<size_t> std_candidates;
                for (size_t i = 0; i < cgu_count; ++i) {
                    if (present[i] == 0 && (!copying || callees[i]) &&
                        is_std_cache_eligible(program, cgus, i)) {
                        std_candidates.push_back(i);
                    }
                }
                if (!std_candidates.empty()) {
                    const size_t std_workers = jobs ? std::min(jobs, std_candidates.size())
                                                    : default_workers(std_candidates.size());
                    const auto std_escaped =
                        run_pool(std_workers, std_candidates.size(), [&](size_t idx) {
                            const size_t i = std_candidates[idx];
                            std_hits[i] =
                                std_cache->materialize_object(keys[i], store.path(keys[i]));
                            return true;
                        });
                    for (const auto& error : std_escaped) {
                        if (error) {
                            std::rethrow_exception(error);
                        }
                    }
                }
            }
            // Test-only stale-cache mutant (P2 b8, --verify-incremental's RED proof):
            // CRUX_INTERNAL_CACHE_FAULT=stale-object reuses a missing CGU's object from the
            // previous build's entry at the same CGU index, as if its key had missed the edit.
            const bool stale_fault = environment_value("CRUX_INTERNAL_CACHE_FAULT") ==
                                     std::optional<std::string>("stale-object");
            for (size_t i = 0; i < cgu_count; ++i) {
                const auto found = recorded.find(keys[i]);
                if (present[i] != 0) {
                    timings.counters.object_bytes_rehashed += found->second->size;
                    reused[i] = true;
                    digests[i] = found->second->digest;
                    sizes[i] = found->second->size;
                    objects[i] = store.path(keys[i]);
                } else if (std_hits[i]) {
                    timings.counters.object_bytes_rehashed += std_hits[i]->size;
                    reused[i] = true;
                    std_reused[i] = true;
                    digests[i] = std_hits[i]->digest;
                    sizes[i] = std_hits[i]->size;
                    objects[i] = store.path(keys[i]);
                } else if (const ManifestEntry* old =
                               stale_fault && manifest && i < manifest->cgus.size()
                                   ? &manifest->cgus[i]
                                   : nullptr;
                           old && store.get(old->key, old->digest, old->size)) {
                    reused[i] = true;
                    digests[i] = old->digest;
                    sizes[i] = old->size;
                    objects[i] = store.path(old->key);
                } else {
                    misses.push_back(i);
                }
            }
            auto cgu_label = [&](size_t idx) {
                const auto& cgu = cgus.cgus[idx];
                std::string name = cgu.whole_program   ? std::string("<program>")
                                   : cgu.std_instances ? std::string("<std-instances>")
                                   : cgu.instances     ? std::string("<instances>")
                                                       : program.units[cgu.unit]->module.name;
                if (cgu.buckets > 1) {
                    name += '#' + std::to_string(cgu.bucket);
                }
                return name;
            };
            if (!misses.empty() || !manifest) {
                if (explain_cache) {
                    for (size_t i = 0; i < cgu_count; ++i) {
                        if (std_reused[i]) {
                            cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                                           cgu_label(i) + ") reused from global stdlib cache\n";
                        }
                    }
                    if (no_incremental) {
                        cgu_explain += "[cache] cgu cache bypassed (--no-incremental)\n";
                    } else if (!use_store) {
                        cgu_explain +=
                            "[cache] cgu cache disabled (emit-llvm or fault injection)\n";
                    } else if (!manifest) {
                        cgu_explain += "[cache] no cgu manifest (rebuilding " +
                                       std::to_string(misses.size()) + " of " +
                                       std::to_string(cgu_count) + " cgus)\n";
                    } else {
                        for (const size_t i : misses) {
                            if (copying && !callees[i]) {
                                cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                                               cgu_label(i) +
                                               ") copy callees changed (no copy record)\n";
                            } else if (recorded.find(keys[i]) == recorded.end()) {
                                cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                                               cgu_label(i) + ") key miss" +
                                               (copying ? " or copy callees changed\n" : "\n");
                            } else {
                                cgu_explain += "[cache] cgu " + std::to_string(i) + " (" +
                                               cgu_label(i) + ") store object missing/corrupt\n";
                            }
                        }
                    }
                }
                return false;
            }
            // Every object reused: the executable is current only if its record (link
            // identity, these keys in link order, its bytes) is the one the manifest vouches for.
            // A deleted PDB of a Windows debug build relinks (H1.3a), as does a deleted import
            // library of a Windows DLL (RF2.a2).
            const auto record = executable_record(secret, link_identity, keys, output);
            const bool exe_match = record && digest_equal(*record, manifest->executable);
            const bool lib_missing =
                library_products_missing(*selected, library_kind, "", debug_name, output);
            const bool san_missing = sanitizer_runtime_missing(*selected, sanitize, output);
            const bool notices_missing =
                !vendor_needed.empty() && !fs::is_regular_file(third_party_notices_path(output));
            bool dev_deps_missing = false;
            if (dev_shared_deps_active) {
                require_no_links(cache, fs::path("dev-deps-sidecar"), "dev-deps sidecar");
                dev_deps_missing = true; // Fail closed unless MAC-verified sidecar & runtime match.
                if (query_file_stat(dev_deps_sidecar_file)) {
                    const auto sc = read_bounded(dev_deps_sidecar_file, 512);
                    if (sc.status == BoundedRead::Ok) {
                        if (const auto parsed = parse_dev_deps_sidecar(secret, sc.text)) {
                            if (!parsed->has_runtime) {
                                dev_deps_missing = false;
                            } else {
                                const fs::path rt_file = output.parent_path() / parsed->filename;
                                std::error_code rt_ec;
                                const auto st = fs::symlink_status(rt_file, rt_ec);
                                if (!rt_ec && fs::is_regular_file(st) && !fs::is_symlink(st)) {
                                    if (const auto rt_dig = stat_index.product_digest_of(
                                            rt_file, dev_deps_max_bytes);
                                        rt_dig && rt_dig->size == parsed->digest.size &&
                                        digest_equal(rt_dig->digest, parsed->digest.digest)) {
                                        placed_dev_deps_runtime = rt_file;
                                        placed_dev_deps_digest = *rt_dig;
                                        dev_deps_missing = false;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            const bool full_hit =
                exe_match && !lib_missing && !san_missing && !notices_missing && !dev_deps_missing;
            if (explain_cache) {
                if (full_hit) {
                    cgu_explain += "[cache] all " + std::to_string(cgu_count) + " cgus reused\n";
                } else if (!exe_match) {
                    cgu_explain += "[cache] link identity or output binary changed (relinking)\n";
                } else if (lib_missing) {
                    cgu_explain += "[cache] library side product missing (relinking)\n";
                } else if (san_missing) {
                    cgu_explain += "[cache] sanitizer runtime missing (relinking)\n";
                } else if (notices_missing) {
                    cgu_explain += "[cache] third-party notices missing (relinking)\n";
                } else if (dev_deps_missing) {
                    cgu_explain += "[cache] dev-shared-deps runtime library missing (relinking)\n";
                }
            }
            return full_hit;
        });
        if (explain_cache && !cgu_explain.empty()) {
            const progress::Hold quiet;
            std::cerr << cgu_explain;
        }
        // P2 b4: a skipped unit has no checked plain bodies to lower; its CGUs must all hit.
        if (summaries) {
            for (const auto i : misses) {
                // P2 b7: an instance CGU lowers generic bodies, which are always checked.
                const auto& cgu = cgus.cgus[i];
                if (cgu.whole_program || (!cgu.instances && summaries->skips(cgu.unit))) {
                    throw SummaryStale{};
                }
            }
            timings.counters.units_summarized = summaries->skipped_units;
            for (const auto& unit : program.units) {
                for (const auto& f : unit->module.functions) {
                    timings.counters.bodies_unparsed += f.lazy_body.end != 0 ? 1 : 0;
                }
            }
        } else if (used_warm_program && warm_entry) {
            for (const auto i : misses) {
                const auto& cgu = cgus.cgus[i];
                if (cgu.whole_program ||
                    (!cgu.instances && cgu.unit < warm_entry->unit_had_skipped_bodies.size() &&
                     warm_entry->unit_had_skipped_bodies[cgu.unit])) {
                    throw SummaryStale{};
                }
            }
        }
        // The record of the executable this build linked (none on a hit).
        std::optional<Digest> linked;
        // P2 b1: the linked executable's file_product_digest, read with its record from the
        // staged file published unchanged (rename), so the input manifest need not re-read it.
        std::optional<FileDigest> linked_product;
        if (verbose && !json) {
            const progress::Hold quiet;
            std::cerr << "[cruxc] target=" << target << " opt=" << opt_level
                      << " debug=" << debug_name << " lto=" << (lto_key.empty() ? "off" : lto_key)
                      << " cgus=" << misses.size() << '/' << cgu_count << " rebuilt\n";
        }
        if (!hit) {
            active = "code_generation";
            // staged_ir: scratch for a rejected CGU's text (reject); the --emit-llvm texts go
            // to staging/ir/<i>.ll, the objects to staging/cgu-<i>.o.
            const auto staged_ir = staging.path / "module.ll", staged_irs = staging.path / "ir",
                       staged_runtime = staging.path / "panic.o",
                       staged_int128 = staging.path / "builtins.a";
            if (emit_llvm) {
                fs::create_directories(staged_irs);
            }
            // Linked beside the output so the final rename stays on one volume, at a fixed name
            // (reproducible debug PDB + exe, D507) unless a foreign entry holds it.
            const auto staged_link = staged_link_output(output);
            const RemoveOnExit staged_output(staged_link.executable);
            // H1.2a: a Windows debug link writes its PDB beside the staged executable and both
            // are published together, so a failed link leaves no partial PDB and the published
            // executable never names a stale one.
            const RemoveOnExit staged_pdb(staged_link.pdb);
            // RF2.a1: a Windows DLL's import library, published with it.
            auto implib_name = staged_link.pdb;
            implib_name.replace_extension(".implib.lib");
            const RemoveOnExit staged_implib(implib_name);
            const LoweringOptions lowering_options{
                trace_resources,
                fault == IrFault::Type,
                fault == IrFault::Width,
                fault == IrFault::Verify,
                llvm_fatal_fault(fault),
                debug_level,
                remap,
                address_sanitizer,
                thread_sanitizer,
                fuzzer ? fuzz_target_function(program, fuzz_target)->link_name : std::string(),
                unsafe_checks,
                test_build,
                bench_build,
                (library_kind == "shared" || library_kind == "reloadable") &&
                    std::string_view(selected->os) == "windows",
                header_abi_symbol};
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
            envelope.refault_for_test = fault == IrFault::LlvmFatalRefault;
            envelope.crash = report_text(
                "internal compiler error: compiler crashed during code generation; please report");
            const std::string reason_mark = "@crux-llvm-reason@";
            const auto fatal = report_text("internal compiler error: LLVM failed: " + reason_mark +
                                           "; please report");
            const auto reason_at = fatal.find(reason_mark);
            envelope.fatal_prefix = fatal.substr(0, reason_at);
            envelope.fatal_suffix = fatal.substr(reason_at + reason_mark.size());
            // Nothing to build (every object reused, the executable stale or missing), OR every
            // missed CGU handled by fast_x64: LLVM-C.dll is loaded lazily ONLY when at least one
            // CGU requires LLVM!
            std::optional<CrashGuard> crash_guard;
            std::optional<LlvmFatalScope> fatal_scope;
            if (!misses.empty()) {
                StageScope setup("lowering_setup");
                crash_guard.emplace(std::move(envelope));
                settle_lowering_memos(program);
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
                bool fast_used = false;
                std::string fast_fallback_reason;
                lowering::IrCounts counts;
                std::string parse_error, verify_error, faulted_text, sink_mismatch, emit_error;
                double llvm_ir_ms = 0, sink_check_ms = 0, object_generation_ms = 0,
                       llvm_passes_ms = 0, llvm_mc_emit_ms = 0, fast_x64_ms = 0;
                Digest digest{};
                uint64_t size = 0;
            };
            std::vector<CguOutcome> outcomes(cgu_count);
            const auto options_for = [&](size_t cgu) {
                auto options = lowering_options;
                options.fatal_fault = llvm_fatal_fault(fault) && cgu == fatal_cgu;
                return options;
            };
            const auto elapsed_ms = [](std::chrono::steady_clock::time_point since) {
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                 since)
                    .count();
            };
            // One CGU, on a worker: writes only outcomes[cgu] and its own staged files. Returns
            // false at the CGU's first failure (the driver reports it after the join).
            const auto build_cgu = [&](size_t cgu, bool run_slow_spin) {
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
                    if (run_slow_spin) {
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
                        if (address_sanitizer || thread_sanitizer) {
                            // H1.5 (D513): the kept IR is the module the asan pass gets, with
                            // its `sanitize_address` attributes (the TextSink prints them
                            // too, D689); sanitize off keeps the TextSink text (G5 snapshots).
                            char* printed = api.LLVMPrintModuleToString(built->module);
                            write_file(staged_irs / ir_name(cgu), printed);
                            api.LLVMDisposeMessage(printed);
                        } else {
                            write_file(staged_irs / ir_name(cgu),
                                       llvm_ir(program, cgus, cgu, options));
                        }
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
                const auto emitted = emit_object(
                    built->module, {triple, optimize, true, check_sinks_enabled, address_sanitizer,
                                    fuzzer, thread_sanitizer, llvm_target_cpu(build),
                                    llvm_target_features(build), opt_level, thin_lto});
                outcome.llvm_passes_ms = emitted.llvm_passes_ms;
                outcome.llvm_mc_emit_ms = emitted.llvm_mc_emit_ms;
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
            const progress::Scope codegen_stage(progress::Stage::codegen, misses.size());
            progress::add(progress::state.cached, cgu_count - misses.size());
            if (!misses.empty()) {
                // R10.3: schedule missed CGUs in Longest Processing Time first (LPT) order across
                // all opt levels so heavy instance shards or large modules never tail the pool.
                const auto cgu_weight = [&](size_t cgu_index) -> uint64_t {
                    uint64_t weight = 0;
                    for (const auto& entry : cgus.cgus[cgu_index].fns) {
                        const Function& f = *entry.function;
                        if ((f.test && !test_build) || (f.bench && !bench_build && !test_build) ||
                            f.c_abi == Function::CAbi::Extern || f.builtin) {
                            continue;
                        }
                        const uint64_t span = f.span.end > f.span.start
                                                  ? static_cast<uint64_t>(f.span.end - f.span.start)
                                                  : 0;
                        weight += span + 64;
                    }
                    return weight;
                };
                std::vector<uint64_t> miss_weights(cgus.cgus.size(), 0);
                for (const size_t cgu : misses) {
                    miss_weights[cgu] = cgu_weight(cgu);
                }
                std::stable_sort(misses.begin(), misses.end(), [&](size_t a, size_t b) {
                    return miss_weights[a] > miss_weights[b];
                });

                // Phase 5A: partition missed CGUs into fast_x64 candidates vs LLVM CGUs.
                // Run fast_x64 first without touching LLVM-C.dll; any CGU that hits an unsupported
                // construct seamlessly joins `llvm_misses`.
                const bool allow_fast = backend_key == "fast" && fault == IrFault::None;
                std::vector<size_t> fast_candidates;
                std::vector<size_t> llvm_misses;
                for (const size_t cgu : misses) {
                    if (allow_fast &&
                        fast_x64_eligible(*selected, opt_level, options_for(cgu), cgus.cgus[cgu],
                                          emit_llvm, thin_lto, check_sinks_enabled)) {
                        fast_candidates.push_back(cgu);
                    } else {
                        llvm_misses.push_back(cgu);
                    }
                }
                std::vector<std::exception_ptr> escaped_by_cgu(cgu_count);
                bool slow_spin_done = false;
                timings.measure("cgu_codegen", [&] {
                    if (!fast_candidates.empty()) {
                        const size_t fast_workers =
                            default_codegen_workers(fast_candidates.size(), opt_level, jobs);
                        const auto fast_escaped = run_frontend_pool(
                            fast_workers, fast_candidates.size(), [&](size_t idx) {
                                const size_t cgu = fast_candidates[idx];
                                auto& outcome = outcomes[cgu];
                                const auto started = std::chrono::steady_clock::now();
                                auto res = emit_cgu_fast_x64(program, cgus, cgu, options_for(cgu));
                                if (res.supported) {
                                    double spin_ms = 0.0;
                                    if (cgu == misses.front()) {
                                        const auto spin_started = std::chrono::steady_clock::now();
                                        spin_for(slow_llvm_ir_ms());
                                        spin_ms = elapsed_ms(spin_started);
                                    }
                                    const progress::Step step(nullptr);
                                    write_file(staging.path / object_name(cgu), res.object);
                                    outcome.digest = product_digest(secret, res.object);
                                    outcome.size = res.object.size();
                                    outcome.counts = std::move(res.counts);
                                    outcome.llvm_ir_ms = res.lowering_ms + spin_ms;
                                    outcome.object_generation_ms = res.emit_ms;
                                    outcome.fast_x64_ms = elapsed_ms(started);
                                    outcome.fast_used = true;
                                    outcome.ran = true;
                                } else {
                                    outcome.fast_fallback_reason = std::move(res.fallback_reason);
                                }
                                return true;
                            });
                        for (size_t idx = 0; idx < fast_candidates.size(); ++idx) {
                            const size_t cgu = fast_candidates[idx];
                            if (fast_escaped[idx]) {
                                escaped_by_cgu[cgu] = fast_escaped[idx];
                            } else if (!outcomes[cgu].fast_used) {
                                llvm_misses.push_back(cgu);
                            } else if (cgu == misses.front()) {
                                slow_spin_done = true;
                            }
                        }
                    }
                    if (!llvm_misses.empty()) {
                        // Lazy LLVM-C.dll load + target setup ONLY when needed!
                        {
                            StageScope llvm_setup("lowering_setup");
                            fatal_scope.emplace(llvm_api());
                            initialize_llvm_target(triple);
                            if (fuzzer) {
                                // D81: the `sancov-module` options are process-global cl::opts.
                                initialize_fuzzer_coverage();
                            }
                        }
                        std::stable_sort(
                            llvm_misses.begin(), llvm_misses.end(),
                            [&](size_t a, size_t b) { return miss_weights[a] > miss_weights[b]; });
                        const size_t workers =
                            default_codegen_workers(llvm_misses.size(), opt_level, jobs);
                        if (workers > 1) {
                            warm_llvm_parallel_emit(
                                {triple, optimize, true, false, address_sanitizer, fuzzer,
                                 thread_sanitizer, llvm_target_cpu(build),
                                 llvm_target_features(build), opt_level, thin_lto});
                        }
                        // Codegen lowers recursive AST/ConstEval/Borrow/Type graphs sized for the
                        // 256 MiB frontend stack (matching `-j 1`); use run_frontend_pool so
                        // parallel `-j N` builds never overflow an 8 MiB worker stack.
                        const auto llvm_escaped =
                            run_frontend_pool(workers, llvm_misses.size(), [&](size_t idx) {
                                const size_t cgu = llvm_misses[idx];
                                const progress::Step step(nullptr);
                                return build_cgu(cgu, !slow_spin_done && idx == 0);
                            });
                        for (size_t idx = 0; idx < llvm_misses.size(); ++idx) {
                            if (llvm_escaped[idx]) {
                                escaped_by_cgu[llvm_misses[idx]] = llvm_escaped[idx];
                            }
                        }
                    }
                });
                for (size_t miss = 0; miss < misses.size(); ++miss) {
                    const size_t cgu = misses[miss];
                    const auto& outcome = outcomes[cgu];
                    timings.stages["llvm_ir"] += outcome.llvm_ir_ms;
                    timings.stages["object_generation"] += outcome.object_generation_ms;
                    timings.stages["llvm_passes"] += outcome.llvm_passes_ms;
                    timings.stages["llvm_mc_emit"] += outcome.llvm_mc_emit_ms;
                    if (outcome.fast_x64_ms > 0) {
                        timings.stages["fast_x64"] += outcome.fast_x64_ms;
                    }
                    if (check_sinks_enabled) {
                        timings.stages["sink_check"] += outcome.sink_check_ms;
                    }
                    if (escaped_by_cgu[cgu]) {
                        std::rethrow_exception(escaped_by_cgu[cgu]);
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
                    if (outcome.fast_used) {
                        ++timings.counters.fast_cgus;
                    } else {
                        ++timings.counters.llvm_cgus;
                    }
                    if (copying) {
                        // What this lowering referenced, answered against this program state.
                        callees[cgu] = outcome.counts.cross_unit_callees;
                        keys[cgu] = copy_key(secret, base_keys[cgu], program, cgus, *callees[cgu],
                                             unit_input);
                    }
                }
                if (explain_cache) {
                    const progress::Hold quiet;
                    std::cerr << "[cache] codegen backend=" << backend_key
                              << " fast_cgus=" << timings.counters.fast_cgus
                              << " llvm_cgus=" << timings.counters.llvm_cgus
                              << " llvm_loaded=" << (llvm_loaded() ? "1" : "0") << '\n';
                    for (const size_t cgu : misses) {
                        if (!outcomes[cgu].fast_fallback_reason.empty()) {
                            std::cerr << "[cache] cgu " << cgu << " fast_x64 fallback -> llvm: "
                                      << outcomes[cgu].fast_fallback_reason << '\n';
                        }
                    }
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
                // Phase 3A: best-effort atomic publish of freshly built `shipped_std` CGUs into
                // the global shared stdlib cache (never user/project units).
                if (std_cache && std_cache->enabled()) {
                    std::unordered_set<const Function*> std_instance_fns;
                    if (copying) {
                        for (const auto& c : cgus.cgus) {
                            if (c.std_instances) {
                                for (const auto& cf : c.fns) {
                                    std_instance_fns.insert(cf.function);
                                }
                            }
                        }
                    }
                    auto callees_pure_std = [&](size_t cgu_idx) {
                        if (!copying || !callees[cgu_idx]) {
                            return true;
                        }
                        for (const auto& name : *callees[cgu_idx]) {
                            const auto fit = cgus.functions.find(name);
                            if (fit == cgus.functions.end()) {
                                return false;
                            }
                            if (fit->second->instance && !std_instance_fns.contains(fit->second)) {
                                return false;
                            }
                            const auto uit = cgus.function_units.find(fit->second);
                            if (uit == cgus.function_units.end() || uit->second == 0 ||
                                uit->second >= program.units.size() ||
                                !program.units[uit->second]->shipped_std) {
                                return false;
                            }
                        }
                        return true;
                    };
                    std::vector<size_t> std_built;
                    for (const size_t cgu : misses) {
                        if (is_std_cache_eligible(program, cgus, cgu) && callees_pure_std(cgu)) {
                            std_built.push_back(cgu);
                        }
                    }
                    if (!std_built.empty()) {
                        const size_t pub_workers = jobs ? std::min(jobs, std_built.size())
                                                        : default_workers(std_built.size());
                        (void)run_pool(pub_workers, std_built.size(), [&](size_t idx) {
                            const size_t cgu = std_built[idx];
                            std_cache->publish_object(keys[cgu], objects[cgu], sizes[cgu]);
                            if (copying && callees[cgu]) {
                                std_cache->publish_callees(base_keys[cgu], *callees[cgu]);
                            }
                            return true;
                        });
                    }
                }
            }
            timings.counters.cgus_reused += cgu_count - misses.size();
            checks[active] = "passed";
            active = "link";
            const bool use_persistent_link_cache = use_store && !no_incremental;
            const bool windows_os = std::string_view(selected->os) == "windows";
            const bool coff_indexed_bundle = windows_os;
            // The embedded runtime + builtins archive: reused content-addressed from
            // `<cache_root>/embedded-runtime/` when persistent incremental caching is active
            // (never `<cache_root>/runtime/`, verified via `require_no_links` + `stat_index` or
            // streaming BLAKE3, atomic temp+publish on miss), falling back to private staging.
            StageScope runtime_stage("runtime_stage");
            auto materialize_embedded_blob =
                [&](const fs::path& staged_fallback, const std::string& cached_name,
                    std::string_view bytes, const std::string& expected_fp) -> fs::path {
                if (use_persistent_link_cache) {
                    fs::path tmp;
                    std::error_code ec;
                    try {
                        require_no_links(cache_root, fs::path("embedded-runtime"),
                                         "embedded runtime cache directory");
                        const fs::path rt_dir = cache_root / "embedded-runtime";
                        const auto dir_st = fs::symlink_status(rt_dir, ec);
                        if (!ec && fs::exists(dir_st) && !fs::is_directory(dir_st)) {
                            throw std::runtime_error(
                                "embedded runtime cache dir is not a directory");
                        }
                        if (ec || !fs::exists(dir_st)) {
                            ec.clear();
                            fs::create_directories(rt_dir, ec);
                        }
                        if (!ec) {
                            require_no_links(cache_root, fs::path("embedded-runtime"),
                                             "embedded runtime cache directory");
                            require_no_links(rt_dir, fs::path(cached_name),
                                             "embedded runtime cache file");
                            const fs::path cached = rt_dir / cached_name;
                            auto verified = [&]() {
                                if (!query_file_stat(cached)) {
                                    return false;
                                }
                                const auto actual =
                                    stat_index.raw_fingerprint_of(cached, bytes.size() + 1);
                                return actual && *actual == expected_fp;
                            };
                            if (verified()) {
                                return cached;
                            }
                            tmp = rt_dir / ("." + cached_name + ".tmp-" + unique_suffix());
                            write_file(tmp, bytes);
                            try {
                                publish_file(tmp, cached);
                                return cached;
                            } catch (const std::exception&) {
                                fs::remove(tmp, ec);
                                tmp.clear();
                                if (verified()) {
                                    return cached;
                                }
                            }
                        }
                    } catch (const std::exception&) {
                        if (!tmp.empty()) {
                            fs::remove(tmp, ec);
                        }
                        // Fall back cleanly to private staging.
                    }
                }
                write_file(staged_fallback, bytes);
                return staged_fallback;
            };
            const fs::path linked_runtime = materialize_embedded_blob(
                staged_runtime, "rt-" + runtime_fp + ".o", runtime_bytes, runtime_fp);
            // Vendored C (vendored-c.md step 6 slice 2, D-C35): the used modules' `links`
            // closure, every library before its deps, each archive once, after the objects that
            // call them and before the 128-bit helpers. No vendored module -> nothing added and
            // no file access, so the line is byte-identical to a build without vendored C.
            const fs::path vendor_dir = vendor_needed.empty() ? fs::path{} : vendor_root();
            const auto vendored = vendor_link_inputs(vendor_needed, vendor_dir);
            if (!vendored.error.empty()) {
                source.fail("E9002", "cannot link vendored C: " + vendored.error, {0, 0});
            }
            // R1d step 2 (D531): the 128-bit helpers, after every object that may call them
            // (an archive resolves only earlier references) and before the toolchain's own
            // libraries, so ours win over libgcc / clang_rt.
            const fs::path linked_int128 = materialize_embedded_blob(
                staged_int128, "builtins-" + int128_fp + ".a", int128_bytes, int128_fp);
            runtime_stage.stop();

            // H9.6: shipped std modules' OS import libraries (ole32 for std::os::windows::ole),
            // once each, unless `--link-lib` named them already. A function of the program's module
            // set, which the CGU keys already cover.
            std::vector<std::string> system_links;
            std::vector<std::string> system_link_args;
            for (const auto& unit : program.units) {
                for (const auto system :
                     module_system_links(unit->module.name, unit->shipped_std, selected->os)) {
                    if (std::find(link_libraries.begin(), link_libraries.end(), system) ==
                            link_libraries.end() &&
                        std::find(system_links.begin(), system_links.end(), system) ==
                            system_links.end()) {
                        system_links.emplace_back(system);
                        system_link_args.push_back(link_library_argument(*selected, system));
                    }
                }
            }

            // Phase 8B: `--dev-shared-deps` (`CLYNX_DEV_SHARED_DEPS=1`) pre-linked dynamic dev
            // dependencies. On Windows, runs a sound COFF code-vs-data partitioning fixpoint so
            // any object/archive exporting a DATA symbol referenced by EXE objects stays statically
            // linked; eligible stdlib CGUs + vendored C archives + runtime are cached as a single
            // MAC-verified `dev-deps-<key32>.dll` + `.lib`. On Linux, caches vendored C archives
            // into `libdevdeps-<key32>.so` with `-rpath=$ORIGIN`.
            const size_t link_threads = default_codegen_workers(SIZE_MAX, opt_level, jobs);
            std::optional<DevDepsResult> dev_deps_result;
            std::vector<bool> in_dev_deps_cgu(cgu_count, false);
            std::vector<bool> in_dev_deps_vendor(vendored.archives.size(), false);
            if (dev_shared_deps_active && use_persistent_link_cache && !(windows_os && link_cpp)) {
                StageScope dev_deps_stage("dev_deps");
                if (windows_os) {
                    std::vector<CoffSymbolSummary> exe_summaries;
                    bool exe_ok = true;
                    for (size_t i = 0; i < cgu_count && exe_ok; ++i) {
                        if (is_std_cache_eligible(program, cgus, i)) {
                            continue;
                        }
                        CoffSymbolSummary sum;
                        const std::string key_str = "o:" + to_hex(digests[i]);
                        if (!inspect_coff_cached(key_str, objects[i], object_size_limit, false,
                                                 sum)) {
                            exe_ok = false;
                        } else {
                            exe_summaries.push_back(std::move(sum));
                        }
                    }
                    for (const auto& archive : link_archives) {
                        if (!exe_ok) {
                            break;
                        }
                        CoffSymbolSummary sum;
                        const auto raw_dig =
                            stat_index.raw_fingerprint_of(archive, object_size_limit);
                        const std::string key_str = raw_dig ? ("a:" + *raw_dig) : std::string();
                        if (!inspect_coff_cached(key_str, archive, object_size_limit, true, sum)) {
                            exe_ok = false;
                        } else {
                            exe_summaries.push_back(std::move(sum));
                        }
                    }
                    if (exe_ok) {
                        std::vector<size_t> cand_cgu_idx;
                        std::vector<size_t> cand_vendor_idx;
                        std::vector<std::string> vendor_digests(vendored.archives.size());
                        DevDepsKeyInput all_cand_key;
                        all_cand_key.triple = triple;
                        all_cand_key.arch = selected->arch;
                        all_cand_key.debug_name = debug_name;
                        all_cand_key.linker_identity =
                            request.toolchain.linker + "\n" + request.toolchain.environment;
                        all_cand_key.runtime_fp = runtime_fp;
                        all_cand_key.int128_fp = int128_fp;
                        all_cand_key.system_links = system_links;
                        all_cand_key.include_runtime = true;
                        for (size_t i = 0; i < cgu_count; ++i) {
                            if (!is_std_cache_eligible(program, cgus, i)) {
                                continue;
                            }
                            cand_cgu_idx.push_back(i);
                            all_cand_key.std_members.push_back(
                                StdBundleMember{keys[i], digests[i], objects[i]});
                        }
                        bool all_vendor_digests_ok = true;
                        for (size_t v = 0; v < vendored.archives.size(); ++v) {
                            cand_vendor_idx.push_back(v);
                            const auto raw_dig = stat_index.raw_fingerprint_of(vendored.archives[v],
                                                                               object_size_limit);
                            if (raw_dig) {
                                vendor_digests[v] = *raw_dig;
                                all_cand_key.vendor_members.push_back(
                                    DevDepsVendorMember{vendored.archives[v].filename().string(),
                                                        *raw_dig, vendored.archives[v]});
                            } else {
                                all_vendor_digests_ok = false;
                            }
                        }
                        if (all_vendor_digests_ok) {
                            dev_deps_result = try_dev_deps_fast_hit_windows(
                                secret, all_cand_key, exe_summaries, cache_root, &stat_index);
                        }
                        if (dev_deps_result) {
                            for (const size_t cgu_i : cand_cgu_idx) {
                                in_dev_deps_cgu[cgu_i] = true;
                            }
                            for (const size_t v : cand_vendor_idx) {
                                in_dev_deps_vendor[v] = true;
                            }
                        } else {
                            std::vector<DevDepsCandidate> candidates;
                            candidates.reserve(cand_cgu_idx.size() + cand_vendor_idx.size() + 1);
                            for (const size_t i : cand_cgu_idx) {
                                DevDepsCandidate cand;
                                cand.kind = DevDepsCandidate::Kind::StdCgu;
                                const std::string key_str = "o:" + to_hex(digests[i]);
                                cand.eligible = inspect_coff_cached(
                                    key_str, objects[i], object_size_limit, false, cand.symbols);
                                candidates.push_back(std::move(cand));
                            }
                            const size_t vendor_start = candidates.size();
                            for (const size_t v : cand_vendor_idx) {
                                DevDepsCandidate cand;
                                cand.kind = DevDepsCandidate::Kind::VendorArchive;
                                if (!vendor_digests[v].empty()) {
                                    cand.eligible = inspect_coff_cached(
                                        "a:" + vendor_digests[v], vendored.archives[v],
                                        object_size_limit, true, cand.symbols);
                                } else {
                                    cand.eligible = false;
                                }
                                candidates.push_back(std::move(cand));
                            }
                            {
                                DevDepsCandidate rt_cand;
                                rt_cand.kind = DevDepsCandidate::Kind::Runtime;
                                rt_cand.eligible =
                                    inspect_coff_cached("rt:" + runtime_fp, linked_runtime,
                                                        object_size_limit, false, rt_cand.symbols);
                                candidates.push_back(std::move(rt_cand));
                            }
                            const auto mask = partition_dev_deps_windows(exe_summaries, candidates);
                            if (mask.size() == candidates.size()) {
                                DevDepsKeyInput key_in;
                                key_in.triple = triple;
                                key_in.arch = selected->arch;
                                key_in.debug_name = debug_name;
                                key_in.linker_identity =
                                    request.toolchain.linker + "\n" + request.toolchain.environment;
                                key_in.runtime_fp = runtime_fp;
                                key_in.int128_fp = int128_fp;
                                key_in.system_links = system_links;
                                key_in.include_runtime = true;
                                std::vector<std::string> export_syms;
                                bool all_in_dll = all_vendor_digests_ok;
                                for (size_t k = 0; k < candidates.size(); ++k) {
                                    if (!mask[k]) {
                                        all_in_dll = false;
                                        continue;
                                    }
                                    if (k < vendor_start) {
                                        const size_t cgu_i = cand_cgu_idx[k];
                                        key_in.std_members.push_back(StdBundleMember{
                                            keys[cgu_i], digests[cgu_i], objects[cgu_i]});
                                    } else if (k < vendor_start + cand_vendor_idx.size()) {
                                        const size_t v = cand_vendor_idx[k - vendor_start];
                                        key_in.vendor_members.push_back(DevDepsVendorMember{
                                            vendored.archives[v].filename().string(),
                                            vendor_digests[v], vendored.archives[v]});
                                    }
                                    for (const auto& sym : candidates[k].symbols.defined_code) {
                                        if (is_exportable_dev_deps_symbol(sym)) {
                                            export_syms.push_back(sym);
                                        }
                                    }
                                }
                                std::sort(export_syms.begin(), export_syms.end());
                                export_syms.erase(
                                    std::unique(export_syms.begin(), export_syms.end()),
                                    export_syms.end());
                                bool spawned_dll_linker = false;
                                dev_deps_result = prepare_dev_deps(
                                    secret, key_in, export_syms, linked_runtime, linked_int128,
                                    system_link_args, cache_root, staging.path, &stat_index,
                                    /*windows_os=*/true, link_threads, &spawned_dll_linker);
                                if (spawned_dll_linker) {
                                    ++timings.counters.processes_spawned;
                                }
                                if (dev_deps_result) {
                                    for (size_t k = 0; k < vendor_start; ++k) {
                                        if (mask[k]) {
                                            in_dev_deps_cgu[cand_cgu_idx[k]] = true;
                                        }
                                    }
                                    for (size_t j = 0; j < cand_vendor_idx.size(); ++j) {
                                        if (mask[vendor_start + j]) {
                                            in_dev_deps_vendor[cand_vendor_idx[j]] = true;
                                        }
                                    }
                                    if (all_in_dll) {
                                        write_dev_deps_fast_index_windows(secret, all_cand_key,
                                                                          candidates, cache_root);
                                    }
                                }
                            }
                        }
                    }
                } else if (!vendored.archives.empty()) {
                    // Linux ELF64: vendored C archives use STV_DEFAULT visibility and link cleanly
                    // into `libdevdeps-<key32>.so` with `-rpath=$ORIGIN` (both code and data via
                    // PIC/GOT/copy-relocs).
                    DevDepsKeyInput key_in;
                    key_in.triple = triple;
                    key_in.arch = selected->arch;
                    key_in.debug_name = debug_name;
                    key_in.linker_identity =
                        request.toolchain.linker + "\n" + request.toolchain.environment;
                    key_in.runtime_fp = runtime_fp;
                    key_in.int128_fp = int128_fp;
                    key_in.system_links = system_links;
                    key_in.include_runtime = false;
                    bool all_digests_ok = true;
                    for (const auto& archive : vendored.archives) {
                        const auto raw_dig =
                            stat_index.raw_fingerprint_of(archive, object_size_limit);
                        if (!raw_dig) {
                            all_digests_ok = false;
                            break;
                        }
                        key_in.vendor_members.push_back(
                            DevDepsVendorMember{archive.filename().string(), *raw_dig, archive});
                    }
                    if (all_digests_ok) {
                        bool spawned_so_linker = false;
                        dev_deps_result = prepare_dev_deps(
                            secret, key_in, {}, {}, linked_int128, system_link_args, cache_root,
                            staging.path, &stat_index, /*windows_os=*/false, link_threads,
                            &spawned_so_linker);
                        if (spawned_so_linker) {
                            ++timings.counters.processes_spawned;
                        }
                        if (dev_deps_result) {
                            std::fill(in_dev_deps_vendor.begin(), in_dev_deps_vendor.end(), true);
                        }
                    }
                }
            }

            std::vector<std::string> link_inputs;
            link_inputs.reserve(cgu_count + 4);
            // Phase 4B: at O0 executable links with >= 4 `shipped_std` CGUs (not already in
            // `dev-deps`), collapse those stdlib objects into a single verified deterministic
            // static archive (cached under `<cache_root>/bundles/` in incremental mode, staged
            // under `--no-incremental` so `--verify-incremental` stays byte-identical).
            std::optional<fs::path> std_bundle_path;
            std::vector<bool> bundled_cgu(cgu_count, false);
            if (!optimize && library_kind.empty() && sanitize.empty()) {
                std::vector<StdBundleMember> std_members;
                for (size_t i = 0; i < cgu_count; ++i) {
                    if (is_std_cache_eligible(program, cgus, i) && !in_dev_deps_cgu[i]) {
                        std_members.push_back(StdBundleMember{keys[i], digests[i], objects[i]});
                    }
                }
                if (std_members.size() >= std_bundle_min_objects) {
                    StageScope bundle_stage("std_bundle");
                    std_bundle_path = prepare_std_bundle(
                        secret, triple, selected->arch, std::move(std_members),
                        use_persistent_link_cache ? cache_root : fs::path{},
                        staging.path / (coff_indexed_bundle ? "std-bundle.lib" : "std-bundle.a"),
                        use_persistent_link_cache ? &stat_index : nullptr, coff_indexed_bundle);
                    if (std_bundle_path) {
                        for (size_t i = 0; i < cgu_count; ++i) {
                            if (is_std_cache_eligible(program, cgus, i) && !in_dev_deps_cgu[i]) {
                                bundled_cgu[i] = true;
                            }
                        }
                    }
                }
            }
            bool bundle_inserted = false;
            for (size_t i = 0; i < cgu_count; ++i) {
                if (in_dev_deps_cgu[i]) {
                    continue;
                }
                if (bundled_cgu[i]) {
                    if (!bundle_inserted) {
                        if (coff_indexed_bundle) {
                            link_inputs.push_back(std_bundle_path->string());
                        } else {
                            link_inputs.emplace_back("--whole-archive");
                            link_inputs.push_back(std_bundle_path->string());
                            link_inputs.emplace_back("--no-whole-archive");
                        }
                        bundle_inserted = true;
                    }
                    continue;
                }
                link_inputs.push_back(objects[i].string());
            }
            if (!dev_deps_result || !dev_deps_result->includes_runtime) {
                link_inputs.push_back(linked_runtime.string());
            }
            for (size_t v = 0; v < vendored.archives.size(); ++v) {
                if (!in_dev_deps_vendor[v]) {
                    link_inputs.push_back(vendored.archives[v].string());
                }
            }
            // VG G3a (PK.2): compiled host C / C++ archives from [c-source.*].
            for (const auto& archive : link_archives) {
                link_inputs.push_back(archive);
            }
            if (dev_deps_result) {
                link_inputs.push_back(dev_deps_result->link_input.string());
            }
            link_inputs.push_back(linked_int128.string());
            for (const size_t size : sizes) {
                timings.counters.link_input_bytes += size;
            }
            timings.counters.link_input_bytes += runtime_bytes.size() + int128_bytes.size();
            // Over ~300 objects the line can pass Windows' 32767-character limit: link_command
            // then moves it to a response file in staging (link-checked, under the output lock).
            // H1.1: a debug build on Windows links its CodeView into `<output>.pdb` (ELF keeps
            // DWARF in the executable). H1.3 makes the PDB a recorded product (D76).
            const bool is_reloadable = library_kind == "reloadable";
            const std::string reload_nonce = is_reloadable ? unique_suffix() : std::string();
            std::vector<std::string> link_extra;
            if (debug_level != LoweringOptions::Debug::None &&
                std::string_view(selected->os) == "windows") {
                // The executable records the published PDB name, not the staged one.
                auto pdb_name = output.filename();
                if (is_reloadable) {
                    pdb_name = fs::path(output.stem().string() + "-" + reload_nonce + ".pdb");
                } else {
                    pdb_name.replace_extension(".pdb");
                }
                // H1.3b (D500): the Crux natvis views (fixed + this program's payload enums)
                // go into the PDB; they change the PDB only, never the objects or the exe code.
                const auto natvis = staging.path / "crux.natvis";
                write_file(natvis, natvis_for(program, embedded_natvis()));
                link_extra = {"/DEBUG:GHASH", "/PDB:" + staged_pdb.path.string(),
                              "/PDBALTPATH:" + pdb_name.string(), "/NATVIS:" + natvis.string(),
                              // H1.6b (D523): keep the remapped relative source paths (as
                              // the panic line prints them); lld would make them absolute
                              // against the link's cwd, naming a file that does not exist.
                              "/PDBSOURCEPATH:."};
            }
            // Test-only (link-size ctest, D-C39): CRUX_INTERNAL_LINK_MAP=<file> asks the linker
            // for its map (which input sections survived GC); the output bytes do not change.
            if (const auto map_file = environment_value("CRUX_INTERNAL_LINK_MAP");
                map_file && !map_file->empty()) {
                link_extra.push_back(std::string_view(selected->os) == "windows"
                                         ? "/MAP:" + *map_file
                                         : "-Map=" + *map_file);
            }
            if (!sanitize.empty()) {
                // H1.5 (D82): the runtime libs the driver's -fsanitize=<set> line would add.
                const auto extra = sanitizer_link_arguments(sanitize);
                link_extra.insert(link_extra.end(), extra.begin(), extra.end());
            }
            // R6a.8 (D988): validated bare names -> `name.lib` / `-lname`, resolved by the
            // linker's own SDK / toolchain search paths only.
            for (const auto& named : link_libraries) {
                link_extra.push_back(link_library_argument(*selected, named));
            }
            if (link_cpp) {
                if (std::string_view(selected->os) == "windows") {
                    link_extra.emplace_back("libcpmt.lib");
                } else if (std::string_view(selected->os) == "macos") {
                    link_extra.emplace_back("-lc++");
                } else {
                    link_extra.emplace_back("-lstdc++");
                }
            }
            link_extra.insert(link_extra.end(), system_link_args.begin(), system_link_args.end());
            if (dev_deps_result) {
                if (windows_os) {
                    const auto crt_args = windows_dev_deps_dynamic_crt_args();
                    link_extra.insert(link_extra.end(), crt_args.begin(), crt_args.end());
                    if (dev_deps_result->includes_runtime) {
                        // Moving runtime objects into dev-deps-*.dll removes their embedded
                        // `#pragma comment(lib, ...)` directives
                        // (`runtime/{panic,crash,os_random}.c`) from the EXE link; kicked-out
                        // stdlib CGUs (e.g. `std.sys.windows`) still rely on these SDK import libs
                        // (zero overhead when unreferenced).
                        auto ascii_lower = [](std::string_view s) {
                            std::string out(s);
                            for (char& ch : out) {
                                if (ch >= 'A' && ch <= 'Z') {
                                    ch = static_cast<char>(ch - 'A' + 'a');
                                }
                            }
                            return out;
                        };
                        for (const char* rt_sdk_lib :
                             {"synchronization.lib", "advapi32.lib", "bcrypt.lib"}) {
                            if (std::none_of(link_extra.begin(), link_extra.end(),
                                             [&](const std::string& a) {
                                                 return ascii_lower(a).find(rt_sdk_lib) !=
                                                        std::string::npos;
                                             })) {
                                link_extra.emplace_back(rt_sdk_lib);
                            }
                        }
                    }
                } else {
                    link_extra.emplace_back("-rpath=$ORIGIN");
                }
            }
            // RF2.a1 (library-output.md): a shared library links the captured -shared line (+ a
            // Windows import library, a Linux soname and an export list of exactly the
            // `export C fn`s); a static one archives the same inputs (objects, runtime, helpers).
            if (library_kind == "shared" && !shared_link_available()) {
                source.fail("E9002",
                            "shared libraries are unavailable: the compiler captured "
                            "no -shared link line; reconfigure the compiler",
                            {0, 0});
            }
            if (library_kind == "static" && !archive_available()) {
                source.fail("E9002",
                            "static libraries are unavailable: no archiver (llvm-ar) "
                            "was found when the compiler was configured",
                            {0, 0});
            }
            if (library_kind == "shared" || library_kind == "reloadable") {
                if (windows_os) {
                    // The DLL links under its staged name; a name-only module definition makes
                    // the export table and import library name the published file (exports
                    // still come from dllexport, D-C380).
                    const auto definition = staging.path / "library.def";
                    std::string def_text = "LIBRARY \"" + output.filename().string() + "\"\n";
                    if (is_reloadable) {
                        def_text += "EXPORTS\n  crux_rt_bind_host\n";
                    }
                    write_file(definition, def_text);
                    link_extra.push_back("/DEF:" + definition.string());
                    link_extra.push_back("/IMPLIB:" + staged_implib.path.string());
                } else {
                    std::string script = "{\n  global:\n";
                    for (const auto& unit : program.units) {
                        for (const auto& f : unit->module.functions) {
                            if (library_export(program, *unit, f)) {
                                script += "    " + f.link_name + ";\n";
                            }
                        }
                    }
                    if (!header_abi_symbol.empty()) {
                        script += "    " + header_abi_symbol + ";\n";
                    }
                    if (is_reloadable) {
                        script += "    crux_rt_bind_host;\n";
                        link_extra.push_back("--undefined=crux_rt_bind_host");
                    }
                    script += "  local: *;\n};\n";
                    const auto exports = staging.path / "exports.map";
                    write_file(exports, script);
                    link_extra.push_back("-soname=" + output.filename().string());
                    link_extra.push_back("--version-script=" + exports.string());
                }
            }
            if (library_kind != "static") {
                const auto tuned = release_link_arguments(opt_level);
                link_extra.insert(link_extra.end(), tuned.begin(), tuned.end());
                const auto thread_args = linker_thread_arguments(selected->os, link_threads);
                link_extra.insert(link_extra.end(), thread_args.begin(), thread_args.end());
                if (thin_lto) {
                    const auto thinlto_cache = cache / "thinlto-cache";
                    fs::create_directories(thinlto_cache);
                    const auto lto_args = thin_lto_link_arguments(selected->os, thinlto_cache,
                                                                  opt_level, link_threads);
                    link_extra.insert(link_extra.end(), lto_args.begin(), lto_args.end());
                }
            }
            const auto link_args =
                library_kind == "static"
                    ? archive_command(link_inputs, staged_output.path, staging.path / "link.rsp")
                : (library_kind == "shared" || library_kind == "reloadable")
                    ? shared_link_command(link_inputs, staged_output.path,
                                          staging.path / "link.rsp", link_extra)
                    : link_command(link_inputs, staged_output.path, staging.path / "link.rsp",
                                   link_extra);
            // Test-only (vendor-cruxc-link ctest): CRUX_INTERNAL_LINK_LINE=<file> records the
            // link arguments, one per line.
            if (const auto line_file = environment_value("CRUX_INTERNAL_LINK_LINE")) {
                std::string line;
                for (const auto& argument : link_args) {
                    line += argument + "\n";
                }
                write_file(*line_file, line);
            }
            if (verbose && !json) {
                const progress::Hold quiet;
                std::cerr << "[cruxc] link:";
                for (const auto& argument : link_args) {
                    std::cerr << ' ' << argument;
                }
                std::cerr << '\n';
            }
            ++timings.counters.processes_spawned;
            const progress::Scope link_stage(progress::Stage::link, 1);
            {
                // The linker writes to this stderr: no progress line over its messages.
                std::optional<progress::Hold> quiet;
                if (progress::draws_on_stderr()) {
                    quiet.emplace();
                }
                status = timings.measure("link", [&] {
                    if (daemon_is_server_process()) {
                        auto res = capture_process(link_args, SIZE_MAX, false, 0, nullptr, nullptr,
                                                   nullptr, nullptr, true);
                        if (!res.out.empty()) {
                            std::cout << res.out;
                        }
                        if (!res.err.empty()) {
                            std::cerr << res.err;
                        }
                        return res.exit_code;
                    }
                    return process(link_args, 0, true);
                });
            }
            progress::advance();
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
            linked = timings.measure("exe_record", [&] {
                FileDigest product;
                auto record =
                    executable_record(secret, link_identity, keys, staged_output.path, &product);
                if (record) {
                    linked_product = product;
                }
                return record;
            });
            if (!linked) {
                throw std::runtime_error("cannot read the linked executable " +
                                         staged_output.path.string());
            }
            StageScope publish("publish");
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
            // link-only experiments (`panic.o` contract).
            if (fs::exists(staged_runtime, ignored)) {
                publish_file(staged_runtime, runtime_object);
            } else {
                const auto existing_rt =
                    query_file_stat(runtime_object)
                        ? stat_index.raw_fingerprint_of(runtime_object, runtime_bytes.size() + 1)
                        : std::nullopt;
                if (!existing_rt || *existing_rt != runtime_fp) {
                    write_file(staged_runtime, runtime_bytes);
                    publish_file(staged_runtime, runtime_object);
                }
            }
            {
                auto pdb = is_reloadable ? output.parent_path() / (output.stem().string() + "-" +
                                                                   reload_nonce + ".pdb")
                                         : output;
                if (!is_reloadable) {
                    pdb.replace_extension(".pdb");
                }
                if (fs::exists(staged_pdb.path, ignored)) {
                    publish_file(staged_pdb.path, pdb);
                } else if (!is_reloadable && std::string_view(selected->os) == "windows") {
                    // A debug-off build retires the PDB an earlier debug build left.
                    fs::remove(pdb, ignored);
                }
            }
            if (sanitizer_runtime_missing(*selected, sanitize, output)) {
                // H1.5 (D510): the ASan DLL beside the executable (the loader's first search
                // dir), copied from the configured absolute path, never found on PATH; before
                // the executable, so a published sanitized exe always has its runtime.
                const auto dll = asan_runtime_dll();
                const RemoveOnExit staged_dll(
                    output.parent_path() /
                    ("." + dll.filename().string() + ".crux-staged-" + unique_suffix()));
                fs::copy_file(dll, staged_dll.path, fs::copy_options::overwrite_existing);
                const auto dst_dll = output.parent_path() / dll.filename();
                try {
                    publish_file(staged_dll.path, dst_dll);
                } catch (const std::runtime_error&) {
                    // A concurrent sibling build (e.g. parallel `tests/*.cx`) may have already
                    // published the identical DLL and started a test process holding it open.
                    // Verify exact BLAKE3 content match before accepting the existing DLL.
                    if (sanitizer_runtime_missing(*selected, sanitize, output)) {
                        throw;
                    }
                    std::error_code ec;
                    const auto src_size = fs::file_size(dll, ec);
                    if (ec) {
                        throw;
                    }
                    const auto dst_size = fs::file_size(dst_dll, ec);
                    if (ec || dst_size != src_size ||
                        file_fingerprint(dst_dll) != file_fingerprint(dll)) {
                        throw;
                    }
                }
            }
            if (fs::exists(staged_implib.path, ignored)) {
                auto implib = output;
                implib.replace_extension(".lib");
                publish_file(staged_implib.path, implib);
            }
            if (dev_deps_result) {
                const fs::path dst_rt =
                    output.parent_path() / dev_deps_result->runtime_lib.filename();
                bool need_place = true;
                if (query_file_stat(dst_rt)) {
                    const auto existing = stat_index.product_digest_of(dst_rt, dev_deps_max_bytes);
                    if (existing && existing->size == dev_deps_result->runtime_digest.size &&
                        digest_equal(existing->digest, dev_deps_result->runtime_digest.digest)) {
                        need_place = false;
                    }
                }
                if (need_place) {
                    const RemoveOnExit staged_rt_lib(
                        output.parent_path() /
                        ("." + dst_rt.filename().string() + ".crux-staged-" + unique_suffix()));
                    fs::copy_file(dev_deps_result->runtime_lib, staged_rt_lib.path,
                                  fs::copy_options::overwrite_existing);
                    try {
                        publish_file(staged_rt_lib.path, dst_rt);
                    } catch (const std::runtime_error&) {
                        const auto existing =
                            file_product_digest(secret, dst_rt, dev_deps_max_bytes);
                        if (!existing || existing->size != dev_deps_result->runtime_digest.size ||
                            !digest_equal(existing->digest,
                                          dev_deps_result->runtime_digest.digest)) {
                            throw;
                        }
                    }
                }
                placed_dev_deps_runtime = dst_rt;
                placed_dev_deps_digest = dev_deps_result->runtime_digest;
                if (use_store) {
                    require_no_links(cache, fs::path("dev-deps-sidecar"), "dev-deps sidecar");
                    replace_file(dev_deps_sidecar_file,
                                 format_dev_deps_sidecar(
                                     secret, dev_deps_result->runtime_lib.filename().string(),
                                     dev_deps_result->runtime_digest));
                }
            } else if (use_store) {
                if (dev_shared_deps_active) {
                    require_no_links(cache, fs::path("dev-deps-sidecar"), "dev-deps sidecar");
                    replace_file(dev_deps_sidecar_file, format_dev_deps_sidecar_none(secret));
                } else {
                    fs::remove(dev_deps_sidecar_file, ignored);
                }
            }
            publish_file(staged_output.path, output);
            if (is_reloadable) {
                const auto staged_stamp = staging.path / "reload.stamp";
                write_file(staged_stamp, reload_nonce + "\n" + output.filename().string() + "\n");
                publish_file(staged_stamp, fs::path(output.string() + ".reload"));
            }
            // D-C8 / D-C34: `<output>.THIRD_PARTY_NOTICES.txt` when vendored C linked; a build
            // without it retires the one an earlier build wrote.
            if (std::string notices_error;
                !write_third_party_notices(output, vendored.libs, vendor_dir, notices_error)) {
                source.fail("E9000", notices_error, {0, 0});
            }
            // A good build retires the slot's earlier failed module.
            fs::remove(failed_ir_path(cache), ignored);
            publish.stop();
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
        // metadata.json, the CGU manifest and the input manifest (stage `metadata`).
        StageScope records("metadata");
        // P2 b8: the build record --verify-incremental compares (verify_incremental.hpp).
        const auto build_record_file = environment_value("CRUX_INTERNAL_BUILD_RECORD");
        std::optional<std::string> build_record;
        if (build_record_file && !build_record_file->empty()) {
            build_record = build_record_header(fs::absolute(output), false);
        }
        // Content hashes (sources, interfaces) count toward the bytes_hashed counter.
        auto content_fingerprint = [&](const std::string& text) {
            timings.counters.bytes_hashed += text.size();
            return fingerprint(text);
        };
        std::string metadata;
        metadata.reserve(4096 + program.units.size() * 256 + cgu_count * 256);
        metadata += "{\"schema_version\":\"0.2\",\"source_fingerprint\":";
        metadata += json_string(content_fingerprint(source.text));
        metadata += ",\"public_interface_fingerprint\":";
        metadata += json_string(content_fingerprint(interface_text(program.units[0]->module)));
        metadata += ",\"target\":";
        metadata += json_string(triple);
        metadata += ",\"target_model\":";
        metadata += target_description_json(*selected);
        metadata += ",\"optimization\":";
        metadata += json_string(option);
        metadata += ",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"output\":";
        metadata += json_string(output.string());
        metadata += ",\"modules\":[";
        // P2 b1: the source fingerprints on the pool (-j); each interface fingerprint taken from
        // the interface-surface memo when the cache keys computed it (else computed on the pool).
        const size_t unit_count = program.units.size();
        std::vector<std::string> source_fingerprints(unit_count);
        if (used_warm_program && warm_entry &&
            warm_entry->source_fingerprints.size() == unit_count) {
            source_fingerprints = warm_entry->source_fingerprints;
            for (const size_t u : warm_dirty_units) {
                if (u < unit_count) {
                    source_fingerprints[u] = fingerprint(program.units[u]->source->text);
                }
            }
        } else {
            for (const auto& error :
                 run_pool(jobs ? std::min(jobs, unit_count) : default_workers(unit_count),
                          unit_count, [&](size_t i) {
                              source_fingerprints[i] = fingerprint(program.units[i]->source->text);
                              return true;
                          })) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
        }
        const auto* surfaces = program.interface_surfaces.get();
        // Phase 5B: compute any missing interface fingerprints in parallel (now stream-free).
        std::vector<std::pair<std::string, size_t>> missing_ifaces(unit_count);
        std::vector<size_t> need_iface;
        for (size_t i = 0; i < unit_count; ++i) {
            if (!surfaces || i >= surfaces->interface_fingerprints.size() ||
                surfaces->interface_fingerprints[i].first.empty()) {
                need_iface.push_back(i);
            }
        }
        if (need_iface.size() >= 4) {
            const size_t w =
                jobs ? std::min(jobs, need_iface.size()) : default_workers(need_iface.size());
            for (const auto& error : run_pool(w, need_iface.size(), [&](size_t idx) {
                     const size_t u = need_iface[idx];
                     const std::string text = interface_text(program.units[u]->module);
                     missing_ifaces[u] = {fingerprint(text), text.size()};
                     return true;
                 })) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
        } else {
            for (const size_t u : need_iface) {
                const std::string text = interface_text(program.units[u]->module);
                missing_ifaces[u] = {fingerprint(text), text.size()};
            }
        }
        for (size_t i = 0; i < unit_count; ++i) {
            const auto& unit = *program.units[i];
            timings.counters.bytes_hashed += unit.source->text.size();
            std::string_view surface_fingerprint;
            if (surfaces && i < surfaces->interface_fingerprints.size() &&
                !surfaces->interface_fingerprints[i].first.empty()) {
                surface_fingerprint = surfaces->interface_fingerprints[i].first;
                timings.counters.bytes_hashed += surfaces->interface_fingerprints[i].second;
            } else {
                surface_fingerprint = missing_ifaces[i].first;
                timings.counters.bytes_hashed += missing_ifaces[i].second;
            }
            if (i) {
                metadata.push_back(',');
            }
            metadata += "{\"name\":";
            metadata += json_string(unit.module.name);
            metadata += ",\"file\":";
            metadata += json_string(unit.source->path);
            metadata += ",\"source_fingerprint\":";
            metadata += json_string(source_fingerprints[i]);
            metadata += ",\"public_interface_fingerprint\":";
            metadata += json_string(std::string(surface_fingerprint));
            metadata += ",\"inactive_spans\":[";
            for (size_t j = 0; j < unit.inactive_spans.size(); ++j) {
                if (j) {
                    metadata.push_back(',');
                }
                metadata += "{\"start_byte\":";
                metadata += std::to_string(unit.inactive_spans[j].start);
                metadata += ",\"end_byte\":";
                metadata += std::to_string(unit.inactive_spans[j].end);
                metadata.push_back('}');
            }
            metadata += "]}";
        }
        // 0.2 (P1c 14b): per CGU, in CGU order: name (module, `#<bucket>` when split, D36;
        // `<program>` for the whole-program CGU), store key, object digest, whether reused.
        metadata += "],\"cgus\":[";
        for (size_t i = 0; i < cgu_count; ++i) {
            const auto& cgu = cgus.cgus[i];
            std::string name = cgu.whole_program   ? std::string("<program>")
                               : cgu.std_instances ? std::string("<std-instances>") // Phase 7B
                               : cgu.instances     ? std::string("<instances>")     // P2 b7 shard
                                                   : program.units[cgu.unit]->module.name;
            if (cgu.buckets > 1) {
                name += '#' + std::to_string(cgu.bucket);
            }
            const std::string key_hex = to_hex(keys[i]);
            const std::string digest_hex = to_hex(digests[i]);
            if (i) {
                metadata.push_back(',');
            }
            metadata += "{\"name\":";
            metadata += json_string(name);
            metadata += ",\"key\":\"";
            metadata += key_hex;
            metadata += "\",\"digest\":\"";
            metadata += digest_hex;
            metadata += "\",\"reused\":";
            metadata += reused[i] ? "true" : "false";
            metadata.push_back('}');
            if (build_record) {
                // Where the linked object is kept: the store (a built one that could not be
                // stored stays in staging, removed below; the verifier then copies nothing).
                *build_record += build_record_cgu(i, name, key_hex, digest_hex, reused[i],
                                                  reused[i] ? objects[i] : store.path(keys[i]));
            }
        }
        metadata += "]}\n";
        replace_file(cache / "metadata.json", metadata);
        if (build_record) {
            write_file(*build_record_file, *build_record);
        }
        if (linked && use_store) {
            // Written last (D40): it vouches only for objects already in the store and the
            // executable already published; an interrupted build leaves the old manifest, whose
            // records then fail verification and only cause rebuilds.
            // Test hook (P1c 14c): die here like a killed build, no cleanup (staging stays).
            if (!daemon_is_server_process() &&
                environment_value("CRUX_INTERNAL_CACHE_FAULT") == "before-manifest") {
                std::fflush(nullptr);
                std::_Exit(75);
            }
            if (copying) {
                // P2 a4: before the manifest whose copy_key entries it steers to (a build cut off
                // between the two only misses: a record never vouches for an object).
                std::vector<CopyRecord> current;
                current.reserve(cgu_count);
                for (size_t i = 0; i < cgu_count; ++i) {
                    if (callees[i]) {
                        current.push_back({base_keys[i], *callees[i]});
                    }
                }
                const auto next =
                    next_copies(current, copy_records ? &*copy_records : nullptr, cgu_count);
                if (next) {
                    replace_file(copies_file, format_copies(secret, *next));
                } else {
                    std::error_code ignored;
                    fs::remove(copies_file, ignored);
                    std::cerr << "cruxc: note: the build cache copy records of " << cgu_count
                              << " code generation units exceed " << copies_size_bound(cgu_count)
                              << " bytes; their objects are not reused\n";
                }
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
        // RF2.b1: the header after the library it describes (CGU-hit builds too); unchanged
        // bytes are left alone so a host build does not see a newer header.
        if (!header_path.empty()) {
            const auto current = read_bounded(header_path, header_text.size() + 1);
            if (current.status != BoundedRead::Ok || current.text != header_text) {
                fs::create_directories(header_path.parent_path());
                replace_file(header_path, header_text);
            }
        }
        // P2 b4: this build's summaries (every unit no plain body tainted), beside the input
        // manifest's slot; unchanged bytes are left alone.
        if (summaries && !used_warm_program) {
            timings.measure("summary_write", [&] {
                check_cache_links(cache_root, request_slot);
                // a4b: what this build's O2 CGUs copied (built or recorded) stays checked.
                const auto copied = summary_copies(program, cgus, callees);
                const auto collected_sum = collect_summaries(program, unit_inputs, &copied);
                const auto text = format_summaries(summaries->secret, collected_sum);
                const auto current = read_bounded(summary_file, text.size() + 1);
                if (current.status != BoundedRead::Ok || current.text != text) {
                    fs::create_directories(summary_file.parent_path());
                    replace_file(summary_file, text);
                }
                daemon_store_summary_file(summary_file, summaries->secret, collected_sum);
                // The size sidecar bounds the next build's pre-load read (summary.hpp).
                const auto size_text = format_summary_size(summaries->secret, text.size());
                const auto sized = read_bounded(summary_size_file, size_text.size() + 1);
                if (sized.status != BoundedRead::Ok || sized.text != size_text) {
                    replace_file(summary_size_file, size_text);
                }
                const auto reach_text =
                    format_summary_reach(summaries->secret, program, *summaries,
                                         summary_reach ? &*summary_reach : nullptr);
                const auto reached = read_bounded(summary_reach_file, reach_text.size() + 1);
                if (reached.status != BoundedRead::Ok || reached.text != reach_text) {
                    replace_file(summary_reach_file, reach_text);
                }
                if (auto parsed_reach =
                        parse_summary_reach(summaries->secret, reach_text, reach_text.size() + 1)) {
                    daemon_store_summary_reach(summary_reach_file, summaries->secret,
                                               *parsed_reach);
                }
                if (use_store && std_cache && std_cache->enabled()) {
                    const auto fresh_std_sum =
                        collect_std_summaries(program, cgus, unit_inputs, &copied);
                    if (!fresh_std_sum.units.empty()) {
                        const auto fresh_std_reach = collect_std_summary_reach(
                            program, *summaries, summary_reach ? &*summary_reach : nullptr,
                            std_reach ? &*std_reach : nullptr);
                        std_cache->publish_summaries(std_ctx_key, fresh_std_sum, fresh_std_reach);
                    }
                }
            });
        }
        std::vector<Digest> saved_source_digests;
        // P1c 15 (D42): the input manifest, written last: it vouches for the CGU manifest and
        // the executable now on disk. Builds that bypass the store leave none behind.
        {
            if (request_slot != slot) {
                check_cache_links(cache_root, request_slot);
            }
            std::optional<std::string> text;
            const auto cgu_manifest =
                read_bounded(manifest_file, manifest_size_bound(manifest_read_entries(cgu_count)));
            const auto executable =
                linked_product ? linked_product : file_product_digest(secret, output, UINT64_MAX);
            // H1.3a: debug / remap builds record one too (their level is a context field).
            // D-C38 (D-C36 follow-up): a vendored build records the vendored install files, the
            // archives it linked and its notices file as inputs, so an unchanged vendored build
            // takes the no-op too; any of them unreadable -> no manifest (CGU-hit path).
            std::vector<InputFile> vendor_files;
            bool vendor_recorded = true;
            if (use_store && !vendor_needed.empty()) {
                const auto vendor_dir = vendor_root();
                const auto link = vendor_link_inputs(vendor_needed, vendor_dir);
                vendor_recorded = link.error.empty();
                const auto is_vendor_archive = [&](const fs::path& file) {
                    return std::find(link.archives.begin(), link.archives.end(), file) !=
                           link.archives.end();
                };
                for (const auto& file : vendor_noop_inputs(link, vendor_dir, output)) {
                    const auto limit = is_vendor_archive(file)
                                           ? object_size_limit
                                           : static_cast<uint64_t>(source_size_limit());
                    const auto digest = stat_index.product_digest_of(file, limit);
                    if (!digest || !vendor_recorded) {
                        vendor_recorded = false;
                        break;
                    }
                    timings.counters.bytes_hashed += digest->size;
                    vendor_files.push_back({file.string(), digest->size, digest->digest});
                }
            }
            if (use_store && vendor_recorded && cgu_manifest.status == BoundedRead::Ok &&
                executable) {
                InputManifest record;
                record.context = input_context(secret, noop_context_fields(request));
                record.output = output.string();
                record.cgu_manifest = product_digest(secret, cgu_manifest.text);
                record.cgu_count = cgu_count;
                record.executable = executable->digest;
                record.files.reserve(program.units.size());
                // P2 b1: the source digests on the pool (-j), recorded in unit order.
                std::vector<Digest> source_digests(unit_count);
                if (used_warm_program && warm_entry && warm_entry->secret == secret &&
                    warm_entry->source_digests.size() == unit_count) {
                    source_digests = warm_entry->source_digests;
                    for (const size_t u : warm_dirty_units) {
                        if (u < unit_count) {
                            source_digests[u] =
                                product_digest(secret, program.units[u]->source->text);
                        }
                    }
                } else {
                    for (const auto& error :
                         run_pool(jobs ? std::min(jobs, unit_count) : default_workers(unit_count),
                                  unit_count, [&](size_t i) {
                                      source_digests[i] =
                                          product_digest(secret, program.units[i]->source->text);
                                      return true;
                                  })) {
                        if (error) {
                            std::rethrow_exception(error);
                        }
                    }
                }
                saved_source_digests = source_digests;
                for (size_t i = 0; i < unit_count; ++i) {
                    const auto& unit = program.units[i];
                    const auto& text_now = unit->source->text;
                    timings.counters.bytes_hashed += text_now.size();
                    record.files.push_back(
                        {unit->source->path, text_now.size(), source_digests[i]});
                    // L4 (D642): the bytes this build embedded (not a re-read), so an edit to an
                    // embedded file is never a no-op hit.
                    for (const auto& file : unit->embedded) {
                        timings.counters.bytes_hashed += file.bytes.size();
                        record.files.push_back(
                            {file.path, file.bytes.size(), product_digest(secret, file.bytes)});
                    }
                }
                record.files.insert(record.files.end(), vendor_files.begin(), vendor_files.end());
                if (!placed_dev_deps_runtime.empty() && placed_dev_deps_digest) {
                    timings.counters.bytes_hashed += placed_dev_deps_digest->size;
                    record.files.push_back({placed_dev_deps_runtime.string(),
                                            placed_dev_deps_digest->size,
                                            placed_dev_deps_digest->digest});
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
        stat_index.save();
        records.stop();
        // Scratch space belongs to the lock holder: remove it before releasing the lock.
        staging_scope.reset();
        output_lock.reset();
        if (!timings_path.empty()) {
            write_file(timings_path, timings.json(llvm_loaded()));
        }
        source.report(json, checks, "build", target);
        if (command == "run") {
            return process({output.string()});
        }
        if (!json) {
            std::cout << "Built " << output.string() << (hit ? " (cache hit)" : "") << '\n';
        }
        // Phase 4A: preserve the cleanly checked & borrow-checked Program in the daemon's
        // WarmProgramCache so subsequent edits to the root module (`units[0]`) skip loading,
        // checking, borrowing, and hashing all unchanged imported/stdlib units!
        // Refuse caching whenever `partition()` mutated async frame pointers into transient
        // `Partition::instances` or when any unit contains an `async fn`.
        auto program_has_async = [&]() {
            if (program.partition_mutated_async) {
                return true;
            }
            for (const auto& u : program.units) {
                for (const auto& f : u->module.functions) {
                    if (f.async_function) {
                        return true;
                    }
                }
            }
            return false;
        };
        if (warm_program_eligible && !warm_program_key.empty() && program.units.size() > 1 &&
            program.phases_complete && program.borrows_checked && !program_has_async()) {
            bool can_store = true;
            auto warm_store =
                warm_entry ? std::move(warm_entry) : std::make_unique<WarmProgramEntry>();
            warm_store->context_key = warm_program_key;
            if (!used_warm_program) {
                can_store = daemon_capture_warm_non_root_stamps(program, source_size_limit(),
                                                                warm_store->non_root_stamps);
                if (can_store) {
                    warm_store->unique_probes.clear();
                    std::set<std::tuple<char, std::string_view, std::string_view, std::string_view>>
                        seen_probes;
                    for (const auto& probe : program.inputs_log) {
                        if (seen_probes
                                .emplace(static_cast<char>(probe.kind), probe.path, probe.other,
                                         probe.result)
                                .second) {
                            warm_store->unique_probes.push_back(probe);
                        }
                    }
                    warm_store->unit_had_skipped_bodies.assign(program.units.size(), 0);
                    if (summaries) {
                        for (size_t i = 0; i < program.units.size(); ++i) {
                            warm_store->unit_had_skipped_bodies[i] = summaries->skips(i) ? 1 : 0;
                        }
                    }
                    warm_store->secret = secret;
                    if (!unit_inputs.empty() && unit_inputs.size() == program.units.size()) {
                        warm_store->unit_inputs = std::move(unit_inputs);
                    } else {
                        warm_store->unit_inputs.clear();
                    }
                    warm_store->source_fingerprints = std::move(source_fingerprints);
                    warm_store->source_digests = std::move(saved_source_digests);
                    if (program.interface_surfaces) {
                        warm_store->interface_surface_hashes = program.interface_surfaces->hashes;
                        warm_store->interface_fingerprints =
                            program.interface_surfaces->interface_fingerprints;
                        warm_store->units_by_module = program.interface_surfaces->units_by_module;
                    }
                    warm_store->cached_summary_reach = std::move(summary_reach);
                    if (summaries && summaries->skipped_units > 0 && !summaries->predict.empty()) {
                        auto bs = std::make_unique<BodySummaries>();
                        bs->predict = summaries->predict;
                        warm_store->cached_body_summaries = std::move(bs);
                    } else {
                        warm_store->cached_body_summaries.reset();
                    }
                    capture_unit_warnings(program, source, warm_store->unit_warnings,
                                          warm_store->extra_non_root_warnings);
                }
            } else {
                // Phase 7A: Refresh stamps and per-unit cached hashes for every dirty unit so the
                // next warm hit sees the updated state with zero stale entries.
                for (const size_t u : warm_dirty_units) {
                    if (u >= 1 && u - 1 < warm_store->non_root_stamps.size()) {
                        if (!daemon_capture_single_warm_stamp(*program.units[u],
                                                              source_size_limit(),
                                                              warm_store->non_root_stamps[u - 1])) {
                            can_store = false;
                            break;
                        }
                        if (u < warm_store->unit_had_skipped_bodies.size() &&
                            !unit_has_skipped_body(*program.units[u])) {
                            warm_store->unit_had_skipped_bodies[u] = 0;
                        }
                    }
                    if (!unit_inputs.empty() && u < unit_inputs.size() &&
                        u < warm_store->unit_inputs.size()) {
                        warm_store->unit_inputs[u] = unit_inputs[u];
                    }
                    if (u < source_fingerprints.size() &&
                        u < warm_store->source_fingerprints.size()) {
                        warm_store->source_fingerprints[u] = source_fingerprints[u];
                    }
                    if (warm_store->secret == secret && u < saved_source_digests.size() &&
                        u < warm_store->source_digests.size()) {
                        warm_store->source_digests[u] = saved_source_digests[u];
                    }
                }
                if (can_store && warm_root_dirty && !warm_store->interface_surface_hashes.empty()) {
                    if (program.interface_surfaces && !program.interface_surfaces->hashes.empty()) {
                        warm_store->interface_surface_hashes[0] =
                            program.interface_surfaces->hashes[0];
                    } else {
                        warm_store->interface_surface_hashes[0].clear();
                    }
                    if (!warm_store->interface_fingerprints.empty()) {
                        if (program.interface_surfaces &&
                            !program.interface_surfaces->interface_fingerprints.empty()) {
                            warm_store->interface_fingerprints[0] =
                                program.interface_surfaces->interface_fingerprints[0];
                        } else {
                            warm_store->interface_fingerprints[0] = {};
                        }
                    }
                }
            }
            if (can_store) {
                program.body_summaries = nullptr;
                warm_store->root_stubbed = false;
                warm_store->root_source = std::make_unique<Source>(std::move(source));
                warm_store->program = std::make_unique<Program>(std::move(program));
                warm_store->program->units[0]->source = warm_store->root_source.get();
                daemon_store_warm_program(std::move(warm_store));
            }
        }
        // In daemon mode, NEVER call std::_Exit(0): return cleanly to the server loop!
        if (daemon_is_server_process()) {
            return 0;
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
    } catch (const SummaryStale&) {
        throw; // P2 b4: main() reruns the build without reading summaries
    } catch (const std::exception& e) {
        source.diagnostics.push_back({"E9000", e.what(), {0, 0}, std::nullopt});
        if (!active.empty()) {
            checks[active] = "failed";
        }
    }
    source.report(json, checks, command == "check" ? "check" : "build", target);
    return 1;
}

namespace {

void set_process_env_var(const std::string& key, const std::string& val) {
#ifdef _WIN32
    auto to_wide = [](std::string_view s) {
        if (s.empty()) {
            return std::wstring{};
        }
        const int n =
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
        if (n > 0) {
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        }
        return w;
    };
    const std::wstring wk = to_wide(key);
    const std::wstring wv = to_wide(val);
    (void)_wputenv_s(wk.c_str(), wv.c_str());
#else
    (void)::setenv(key.c_str(), val.c_str(), 1);
#endif
}

void unset_process_env_var(const std::string& key) {
#ifdef _WIN32
    const int n =
        MultiByteToWideChar(CP_UTF8, 0, key.data(), static_cast<int>(key.size()), nullptr, 0);
    std::wstring wk(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, key.data(), static_cast<int>(key.size()), wk.data(), n);
    }
    (void)_wputenv_s(wk.c_str(), L"");
#else
    (void)::unsetenv(key.c_str());
#endif
}

void reset_compiler_globals() {
    set_frontend_jobs(0);
    set_error_limit(default_error_limit);
    set_borrow_work_scale(default_borrow_work_scale);
    summaries_retry() = false;
    clear_package_names();
    set_lex_hook(nullptr);
    set_parse_hook(nullptr, nullptr);
    set_resolve_hook(nullptr);
    set_check_hook(nullptr);
    set_borrow_hook(nullptr);
    set_summary_hooks(nullptr, nullptr);
    set_program_rehydrate_hooks(nullptr, nullptr);
    set_recheck_hook(nullptr);
    set_diagnostic_color(false);
    set_diagnostic_style(false);
    daemon_set_active_frontend("cxx");
}

std::string canonical_env_key(std::string_view key) {
    std::string out(key);
#ifdef _WIN32
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
#endif
    return out;
}

using BaselineEnvMap = std::unordered_map<std::string, std::pair<std::string, std::string>>;

// Strict per-request RAII isolation guard inside `cruxc --daemon-serve`.
// Captures stdout/stderr, applies & restores cwd and forwarded env vars, and resets all
// per-invocation globals even on exceptions.
class DaemonRequestGuard {
  public:
    DaemonRequestGuard(const DaemonCompileReq& req, const BaselineEnvMap& baseline_env,
                       const std::string& daemon_argv0, ProcessPriority daemon_priority,
                       std::ostringstream& out_buf, std::ostringstream& err_buf)
        : baseline_env_(baseline_env), daemon_argv0_(daemon_argv0),
          daemon_priority_(daemon_priority), saved_cout_(std::cout.rdbuf(out_buf.rdbuf())),
          saved_cerr_(std::cerr.rdbuf(err_buf.rdbuf())) {
        std::error_code ec;
        saved_cwd_ = fs::current_path(ec);
        if (!req.cwd.empty()) {
            std::error_code cwd_ec;
            fs::current_path(fs::path(req.cwd), cwd_ec);
            if (cwd_ec) {
                cwd_error_ = cwd_ec.message();
            }
        }
        // Build requested env map (only forwarded keys), case-normalized on Windows so e.g.
        // `Path` vs `PATH` never deletes the baseline `PATH` on mismatch.
        std::unordered_map<std::string, std::pair<std::string, std::string>> req_env;
        req_env.reserve(req.env.size());
        for (const auto& [k, v] : req.env) {
            if (is_daemon_forwarded_env_key(k)) {
                req_env[canonical_env_key(k)] = {k, v};
            }
        }
        // Unset any baseline forwarded variable not present in the client's env.
        for (const auto& [canon, orig_and_val] : baseline_env_) {
            if (!req_env.contains(canon)) {
                unset_process_env_var(orig_and_val.first);
                touched_keys_.insert(canon);
            }
        }
        // Apply all client forwarded variables.
        for (const auto& [canon, name_and_val] : req_env) {
            set_process_env_var(name_and_val.first, name_and_val.second);
            touched_keys_.insert(canon);
        }
        reset_compiler_globals();
        if (!req.argv.empty()) {
            set_invoked_program(req.argv[0].c_str());
        }
        set_stderr_is_terminal_override(req.stderr_tty);
        progress::set_capture_stderr(true);
        (void)daemon_consume_cache_hit();
    }

    ~DaemonRequestGuard() {
        try {
            progress::stop();
            progress::set_capture_stderr(false);
            std::cout.flush();
            std::cerr.flush();
            std::cout.rdbuf(saved_cout_);
            std::cerr.rdbuf(saved_cerr_);
            reset_compiler_globals();
            set_stderr_is_terminal_override(std::nullopt);
            set_invoked_program(daemon_argv0_.c_str());
            set_process_priority(daemon_priority_);
            for (const auto& canon : touched_keys_) {
                if (const auto it = baseline_env_.find(canon); it != baseline_env_.end()) {
                    set_process_env_var(it->second.first, it->second.second);
                } else {
                    unset_process_env_var(canon);
                }
            }
            if (!saved_cwd_.empty()) {
                std::error_code ec;
                fs::current_path(saved_cwd_, ec);
            }
        } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
        }
    }

    [[nodiscard]] const std::string& cwd_error() const noexcept {
        return cwd_error_;
    }

    DaemonRequestGuard(const DaemonRequestGuard&) = delete;
    DaemonRequestGuard& operator=(const DaemonRequestGuard&) = delete;

  private:
    const BaselineEnvMap& baseline_env_;
    std::string daemon_argv0_;
    ProcessPriority daemon_priority_;
    std::streambuf* saved_cout_ = nullptr;
    std::streambuf* saved_cerr_ = nullptr;
    fs::path saved_cwd_;
    std::string cwd_error_;
    std::unordered_set<std::string> touched_keys_;
};

int run_daemon_serve_cli(int argc, char** argv) {
    std::optional<uint64_t> idle_override;
    std::optional<uint64_t> max_rss_override;
    uint32_t pool_slot = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--idle-timeout=")) {
            if (const auto v = parse_count(std::string(arg.substr(15)))) {
                idle_override = *v;
            }
        } else if (arg.starts_with("--max-rss-mib=")) {
            if (const auto v = parse_count(std::string(arg.substr(14)))) {
                max_rss_override = *v;
            }
        } else if (arg.starts_with("--pool-slot=")) {
            if (const auto v = parse_count(std::string(arg.substr(12)));
                v && *v < daemon_max_pool_workers) {
                pool_slot = static_cast<uint32_t>(*v);
            }
        }
    }

    frontend_cx::install_ast_cache_codec();

    DaemonServeOptions opts;
    opts.idle_timeout_secs = idle_override
                                 ? resolve_daemon_idle_secs(idle_override)
                                 : (pool_slot > 0 ? std::min<uint64_t>(resolve_daemon_idle_secs(),
                                                                       daemon_pool_worker_idle_secs)
                                                  : resolve_daemon_idle_secs());
    opts.max_rss_mib = resolve_daemon_max_rss_mib(max_rss_override);
    opts.pool_slot = pool_slot;
    opts.build_id = CRUX_BUILD_ID;
    opts.compiler_exe = executable_path();

    // Snapshot baseline forwarded environment once before serving any requests.
    BaselineEnvMap baseline_env;
    for (auto& [k, v] : collect_daemon_client_env()) {
        std::string canon = canonical_env_key(k);
        baseline_env.emplace(std::move(canon), std::make_pair(std::move(k), std::move(v)));
    }
    const std::string daemon_argv0 = argc > 0 && argv[0] ? std::string(argv[0]) : std::string();
    const ProcessPriority daemon_priority = resolve_process_priority("");
    std::mutex req_mu;

    const auto handle_compile = [&](const DaemonCompileReq& req) -> DaemonCompileResp {
        const std::lock_guard<std::mutex> lock(req_mu);
        std::ostringstream out_buf;
        std::ostringstream err_buf;
        DaemonCompileResp resp;
        {
            DaemonRequestGuard guard(req, baseline_env, daemon_argv0, daemon_priority, out_buf,
                                     err_buf);
            if (!guard.cwd_error().empty()) {
                std::cerr << "cruxc: error: cannot change working directory to '" << req.cwd
                          << "': " << guard.cwd_error() << '\n';
                resp.exit_code = 1;
            } else {
                std::vector<std::string> args_copy = req.argv;
                if (args_copy.empty()) {
                    args_copy.push_back(daemon_argv0);
                }
                std::vector<char*> cargv;
                cargv.reserve(args_copy.size() + 1);
                for (auto& a : args_copy) {
                    cargv.push_back(a.data());
                }
                cargv.push_back(nullptr);
                try {
                    resp.exit_code = crux::run_on_frontend_stack([&] {
                        try {
                            return run_compiler(static_cast<int>(args_copy.size()), cargv.data());
                        } catch (const crux::SummaryStale&) {
                            // Clear attempt-1 output and reset per-run state before retrying.
                            std::cout.flush();
                            std::cerr.flush();
                            out_buf.str("");
                            out_buf.clear();
                            err_buf.str("");
                            err_buf.clear();
                            reset_compiler_globals();
                            if (!args_copy.empty()) {
                                set_invoked_program(args_copy[0].c_str());
                            }
                            set_stderr_is_terminal_override(req.stderr_tty);
                            summaries_retry() = true;
                            return run_compiler(static_cast<int>(args_copy.size()), cargv.data());
                        }
                    });
                } catch (const std::exception& error) {
                    std::cerr << "cruxc: fatal error: " << error.what() << '\n';
                    resp.exit_code = 1;
                } catch (...) {
                    std::cerr << "cruxc: unknown fatal error\n";
                    resp.exit_code = 1;
                }
            }
            resp.daemon_hit = daemon_consume_cache_hit();
        }
        resp.stdout_bytes = out_buf.str();
        resp.stderr_bytes = err_buf.str();
        return resp;
    };

    return daemon_serve(opts, handle_compile, &daemon_cache_evict_all, &daemon_cache_total_entries);
}

int run_daemon_status_cli(int argc, char** argv) {
    bool json = false;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if ((arg == "--format" && i + 1 < argc && std::string_view(argv[i + 1]) == "json") ||
            arg == "--json") {
            json = true;
        }
    }
    const auto workers = daemon_query_all_status(CRUX_BUILD_ID, executable_path());
    if (json) {
        std::cout << format_daemon_status_json(
            workers, CRUX_BUILD_ID, daemon_endpoint_address(CRUX_BUILD_ID, executable_path()));
    } else {
        std::cout << format_daemon_status_human(workers);
    }
    return workers.empty() ? 1 : 0;
}

int run_daemon_stop_cli() {
    const uint32_t stopped = daemon_request_stop_all(CRUX_BUILD_ID, executable_path());
    if (stopped == 0) {
        std::cout << "Daemon not running\n";
    } else if (stopped == 1) {
        std::cout << "Daemon stopped\n";
    } else {
        std::cout << "Daemon stopped (" << stopped << " workers)\n";
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    crux::set_invoked_program(argc > 0 ? argv[0] : "");
    crux::tune_process();
    try {
        if (argc >= 2) {
            const std::string_view cmd(argv[1]);
            if (cmd == "--daemon-serve") {
                return run_daemon_serve_cli(argc, argv);
            }
            if (cmd == "--daemon-status") {
                return run_daemon_status_cli(argc, argv);
            }
            if (cmd == "--daemon-stop") {
                return run_daemon_stop_cli();
            }
        }
        // Determine whether this invocation should transparently use the resident daemon.
        std::optional<bool> cli_daemon;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--daemon") {
                cli_daemon = true;
            } else if (arg == "--no-daemon") {
                cli_daemon = false;
            }
        }
        const bool use_daemon = cli_daemon.value_or(crux::daemon_env_enabled().value_or(false)) &&
                                !crux::daemon_should_bypass(argc, argv);
        if (use_daemon) {
            const auto req = crux::build_daemon_compile_req(argc, argv);
            crux::DaemonCompileResp resp;
            if (crux::daemon_try_compile(CRUX_BUILD_ID, crux::executable_path(), req, resp, true)) {
                if (!resp.stdout_bytes.empty()) {
                    std::cout.write(resp.stdout_bytes.data(),
                                    static_cast<std::streamsize>(resp.stdout_bytes.size()));
                    std::cout.flush();
                }
                if (!resp.stderr_bytes.empty()) {
                    std::cerr.write(resp.stderr_bytes.data(),
                                    static_cast<std::streamsize>(resp.stderr_bytes.size()));
                    std::cerr.flush();
                }
                return resp.exit_code;
            }
            // Seamless fallback to direct in-process execution on connect/IPC failure or timeout.
        }

        // P2 b8: `build --verify-incremental` (or CRUX_VERIFY_INCREMENTAL=1) runs this build and
        // a clean shadow of it as child processes and compares them (verify_incremental.hpp).
        if (auto verified = verify_incremental_arguments(argc, argv)) {
            return verify_incremental(*verified);
        }
        // The whole invocation, destructors included, runs on the frontend stack (stack.hpp).
        // P2 b4: a stale module summary throws before anything is published; the build then
        // reruns once with summaries recorded but not read.
        return crux::run_on_frontend_stack([&] {
            try {
                return run_compiler(argc, argv);
            } catch (const crux::SummaryStale&) {
                summaries_retry() = true;
                return run_compiler(argc, argv);
            }
        });
    } catch (const std::exception& error) {
        std::fprintf(stderr, "cruxc: fatal error: %s\n", error.what());
    } catch (...) {
        std::fputs("cruxc: unknown fatal error\n", stderr);
    }
    return 1;
}
