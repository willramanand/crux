#include "codegen/emit.hpp"

#include "codegen/llvm_api.hpp"
#include "codegen/lto.hpp"
#include "crash.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "noop.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {
namespace {
// Owns one LLVM handle; the deleter is the table's matching dispose entry point.
template <class Handle, class Dispose> struct Owned {
    Handle handle = nullptr;
    Dispose dispose = nullptr;
    Owned(Handle owned, Dispose disposer) : handle(owned), dispose(disposer) {}
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;
    ~Owned() {
        if (handle) {
            dispose(handle);
        }
    }
};
// Takes ownership of an LLVM-allocated string (`nullptr` -> empty).
std::string take_llvm_string(const LlvmApi& api, char* text) {
    std::string value = text ? text : "";
    if (text) {
        api.LLVMDisposeMessage(text);
    }
    return value;
}
struct HostCpuInfo {
    std::string name;
    std::string features;
};
const HostCpuInfo& host_cpu_info(const LlvmApi& api) {
    static const HostCpuInfo info = [&api] {
        return HostCpuInfo{take_llvm_string(api, api.LLVMGetHostCPUName()),
                           take_llvm_string(api, api.LLVMGetHostCPUFeatures())};
    }();
    return info;
}
void initialize_llvm_time_passes(const LlvmApi& api) {
    if (environment_value("CRUX_INTERNAL_LLVM_TIME_PASSES").value_or("") != "1") {
        return;
    }
    static std::once_flag once;
    std::call_once(once, [&api] {
        static const char* const arguments[] = {"cruxc", "-time-passes"};
        api.LLVMParseCommandLineOptions(static_cast<int>(std::size(arguments)), arguments, nullptr);
    });
}
// Takes ownership of an LLVM-allocated message (LLVMDisposeMessage).
std::string take_message(const LlvmApi& api, char* message) {
    return message ? take_llvm_string(api, message) : "unknown LLVM error";
}
// One LLVM target per architecture, each registered once per process (H7.0b: X86, AArch64,
// RISCV; the arch component of `arch-vendor-os` picks it). Any other triple has no target.
bool initialize_target(const LlvmApi& api, std::string_view triple) {
    const std::string_view arch = triple.substr(0, triple.find('-'));
    if (arch == "x86_64") {
        static const bool x86 = [&api] {
            api.LLVMInitializeX86TargetInfo();
            api.LLVMInitializeX86Target();
            api.LLVMInitializeX86TargetMC();
            api.LLVMInitializeX86AsmPrinter();
            return true;
        }();
        return x86;
    }
    if (arch == "aarch64" || arch == "arm64") {
        static const bool aarch64 = [&api] {
            api.LLVMInitializeAArch64TargetInfo();
            api.LLVMInitializeAArch64Target();
            api.LLVMInitializeAArch64TargetMC();
            api.LLVMInitializeAArch64AsmPrinter();
            return true;
        }();
        return aarch64;
    }
    if (arch == "riscv64" || arch == "riscv32") {
        static const bool riscv = [&api] {
            api.LLVMInitializeRISCVTargetInfo();
            api.LLVMInitializeRISCVTarget();
            api.LLVMInitializeRISCVTargetMC();
            api.LLVMInitializeRISCVAsmPrinter();
            return true;
        }();
        return riscv;
    }
    return false;
}
// Vendored C 6c slice 2 (D-C40): the C API target machine has no FunctionSections setter, so
// a CGU's functions shared one `.text` and the linker kept every function of a CGU any of them
// reached (unused std / Crux functions survived in O0 builds). Each defined function gets a
// section of its own, as clang -ffunction-sections emits it: COFF = a `nodeduplicate` COMDAT
// keyed by the function (IMAGE_COMDAT_SELECT_NODUPLICATES, what /Gy emits), so /OPT:REF can drop
// it; ELF = `.text.<name>` + the same COMDAT (below), so --gc-sections can. Functions with a comdat
// (drop helpers, sanitizer ctors) or a section keep theirs; private functions have no COFF symbol
// to key a COMDAT and stay in `.text` (internal ones are COMDAT leaders like clang's statics).
// Mach-O: nothing to do; `.subsections_via_symbols` (LLVM's default there) already lets ld64
// -dead_strip drop each function, and a `.text.<name>` section is a fatal "segment,section"
// specifier error.
void function_sections(const LlvmApi& api, LLVMModuleRef module, ObjectFormat format) {
    if (format == ObjectFormat::mach_o) {
        return;
    }
    const bool coff = format == ObjectFormat::coff;
    for (LLVMValueRef fn = api.LLVMGetFirstFunction(module); fn; fn = api.LLVMGetNextFunction(fn)) {
        if (api.LLVMIsDeclaration(fn) || api.LLVMGetComdat(fn)) {
            continue;
        }
        const char* section = api.LLVMGetSection(fn);
        if (section && *section) {
            continue;
        }
        size_t length = 0;
        const char* name = api.LLVMGetValueName2(fn, &length);
        if (!name || length == 0) {
            continue;
        }
        const std::string spelled(name, length);
        if (!coff) {
            api.LLVMSetSection(fn, (".text." + spelled).c_str());
        }
        if (api.LLVMGetLinkage(fn) == LLVMPrivateLinkage) {
            continue;
        }
        // P2 a7: on ELF too, the nodeduplicate COMDAT (a zero-flag section group) is what moves a
        // function's switch jump table out of the CGU's shared `.rodata` into a `.rodata.<name>`
        // of the function's group (LLVM keys a unique jump-table section on FunctionSections or
        // a comdat, never on an explicit section). Without it the one `.rodata` pointed into every
        // switch function of the CGU, so a live jump table kept them all: with a3's per-module O2
        // CGUs the unused std.fs write / remove / atomic code survived --gc-sections.
        LLVMComdatRef comdat = api.LLVMGetOrInsertComdat(module, spelled.c_str());
        api.LLVMSetComdatSelectionKind(comdat, LLVMNoDeduplicateComdatSelectionKind);
        api.LLVMSetComdat(fn, comdat);
    }
}
// H1.5 slice 5d (D517): the C API target machine leaves UseInitArray off (clang turns it on), so
// on ELF `llvm.global_ctors` would lower to `.ctors.N`, which glibc never runs: the sanitizer
// module ctors (sancov counter / PC table registration, asan globals) were dead. Each entry
// becomes a pointer in `.init_array[.prio]` (what UseInitArray emits) and the list is dropped.
// The slot joins the comdat of the entry's key (operand 2), as UseInitArray does: the sancov /
// asan ctors sit in a same-named `comdat any` in every object, so the linker keeps one group, and
// a slot outside it would point into a discarded section from the second object on.
void ctors_to_init_array(const LlvmApi& api, LLVMModuleRef module) {
    LLVMValueRef ctors = api.LLVMGetNamedGlobal(module, "llvm.global_ctors");
    if (!ctors) {
        return;
    }
    LLVMValueRef list = api.LLVMGetInitializer(ctors);
    const int count = list ? api.LLVMGetNumOperands(list) : 0;
    auto* context = api.LLVMGetModuleContext(module);
    auto* pointer = api.LLVMPointerTypeInContext(context, 0);
    std::vector<LLVMValueRef> slots;
    for (int i = 0; i < count; ++i) {
        LLVMValueRef entry = api.LLVMGetOperand(list, static_cast<unsigned>(i));
        const auto priority = api.LLVMConstIntGetZExtValue(api.LLVMGetOperand(entry, 0));
        const std::string section =
            priority == 65535 ? ".init_array" : ".init_array." + std::to_string(priority);
        auto* slot =
            api.LLVMAddGlobal(module, pointer, ("crux.init_array." + std::to_string(i)).c_str());
        api.LLVMSetInitializer(slot, api.LLVMGetOperand(entry, 1));
        api.LLVMSetLinkage(slot, LLVMInternalLinkage);
        api.LLVMSetSection(slot, section.c_str());
        api.LLVMSetAlignment(slot, 8);
        // Only a function / global carries a comdat (null, alias or constant-expr keys assert).
        LLVMValueRef key = api.LLVMGetOperand(entry, 2);
        if (api.LLVMIsAGlobalObject(key)) {
            if (LLVMComdatRef comdat = api.LLVMGetComdat(key)) {
                api.LLVMSetComdat(slot, comdat);
            }
        }
        slots.push_back(slot);
    }
    api.LLVMDeleteGlobal(ctors);
    // Unreferenced internal slots: pin them in `llvm.compiler.used` (merged with the passes' own
    // entries) so no later pass or the backend may drop them.
    std::vector<LLVMValueRef> used;
    if (LLVMValueRef old = api.LLVMGetNamedGlobal(module, "llvm.compiler.used")) {
        if (LLVMValueRef init = api.LLVMGetInitializer(old)) {
            const int n = api.LLVMGetNumOperands(init);
            for (int i = 0; i < n; ++i) {
                used.push_back(api.LLVMGetOperand(init, static_cast<unsigned>(i)));
            }
        }
        api.LLVMDeleteGlobal(old);
    }
    used.insert(used.end(), slots.begin(), slots.end());
    if (used.empty()) {
        return;
    }
    auto* array_type = api.LLVMArrayType2(pointer, used.size());
    auto* list_global = api.LLVMAddGlobal(module, array_type, "llvm.compiler.used");
    api.LLVMSetInitializer(list_global, api.LLVMConstArray2(pointer, used.data(), used.size()));
    api.LLVMSetLinkage(list_global, LLVMAppendingLinkage);
    api.LLVMSetSection(list_global, "llvm.metadata");
}

struct PooledMachine {
    LLVMTargetMachineRef tm = nullptr;
    LLVMTargetDataRef data_layout = nullptr;
};

struct TargetMachinePool {
    std::mutex mu;
    std::unordered_map<std::string, std::vector<PooledMachine>> buckets;
    std::array<std::vector<LLVMPassBuilderOptionsRef>, 16> pass_options;
    size_t total = 0;
    size_t total_pass_opts = 0;
    static constexpr size_t max_per_key = 32;
    static constexpr size_t max_total = 128;
    // Phase 8B: bound non-daemon CLI exit teardown to at most 16 pooled machines/options while
    // keeping the full 32/128 multi-target capacity in the resident daemon.
    static constexpr size_t cli_max_total = 16;

    static size_t effective_per_key() noexcept {
        return daemon_is_server_process() ? max_per_key : cli_max_total;
    }
    static size_t effective_total() noexcept {
        return daemon_is_server_process() ? max_total : cli_max_total;
    }

    static size_t pass_opts_key(const OptRecipe& recipe) noexcept {
        return (static_cast<size_t>(recipe.loop_vectorize) << 3U) |
               (static_cast<size_t>(recipe.slp_vectorize) << 2U) |
               (static_cast<size_t>(recipe.interleave) << 1U) | static_cast<size_t>(recipe.unroll);
    }

    PooledMachine acquire(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mu);
        auto it = buckets.find(key);
        if (it == buckets.end() || it->second.empty()) {
            return {};
        }
        PooledMachine pm = it->second.back();
        it->second.pop_back();
        --total;
        return pm;
    }
    void release(const LlvmApi& llvm, const std::string& key, PooledMachine pm) {
        if (!pm.tm) {
            return;
        }
        {
            const std::lock_guard<std::mutex> lock(mu);
            auto& vec = buckets[key];
            if (vec.size() < effective_per_key() && total < effective_total()) {
                vec.push_back(pm);
                ++total;
                return;
            }
        }
        if (pm.data_layout) {
            llvm.LLVMDisposeTargetData(pm.data_layout);
        }
        llvm.LLVMDisposeTargetMachine(pm.tm);
    }
    LLVMPassBuilderOptionsRef acquire_pass_options(const OptRecipe& recipe) {
        const size_t k = pass_opts_key(recipe);
        const std::lock_guard<std::mutex> lock(mu);
        auto& vec = pass_options[k];
        if (vec.empty()) {
            return nullptr;
        }
        LLVMPassBuilderOptionsRef opts = vec.back();
        vec.pop_back();
        --total_pass_opts;
        return opts;
    }
    void release_pass_options(const LlvmApi& llvm, const OptRecipe& recipe,
                              LLVMPassBuilderOptionsRef opts) {
        if (!opts) {
            return;
        }
        const size_t k = pass_opts_key(recipe);
        {
            const std::lock_guard<std::mutex> lock(mu);
            auto& vec = pass_options[k];
            if (vec.size() < effective_per_key() && total_pass_opts < effective_total()) {
                vec.push_back(opts);
                ++total_pass_opts;
                return;
            }
        }
        llvm.LLVMDisposePassBuilderOptions(opts);
    }
    void evict() {
        std::vector<PooledMachine> doomed;
        std::vector<LLVMPassBuilderOptionsRef> doomed_opts;
        {
            const std::lock_guard<std::mutex> lock(mu);
            for (auto& [k, vec] : buckets) {
                doomed.insert(doomed.end(), vec.begin(), vec.end());
            }
            buckets.clear();
            total = 0;
            for (auto& vec : pass_options) {
                doomed_opts.insert(doomed_opts.end(), vec.begin(), vec.end());
                vec.clear();
            }
            total_pass_opts = 0;
        }
        if ((!doomed.empty() || !doomed_opts.empty()) && llvm_loaded()) {
            const LlvmApi& llvm = llvm_api();
            for (const PooledMachine& pm : doomed) {
                if (pm.data_layout) {
                    llvm.LLVMDisposeTargetData(pm.data_layout);
                }
                if (pm.tm) {
                    llvm.LLVMDisposeTargetMachine(pm.tm);
                }
            }
            for (LLVMPassBuilderOptionsRef opts : doomed_opts) {
                llvm.LLVMDisposePassBuilderOptions(opts);
            }
        }
    }
    ~TargetMachinePool() {
        try {
            evict();
        } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
        }
    }
};

TargetMachinePool& target_machine_pool() {
    static TargetMachinePool pool;
    return pool;
}
} // namespace

void evict_target_machine_pool() {
    target_machine_pool().evict();
}

bool initialize_llvm_target(std::string_view triple) {
    return initialize_target(llvm_api(), triple);
}
void initialize_fuzzer_coverage() {
    static std::once_flag once;
    std::call_once(once, [] {
        // clang -fsanitize=fuzzer: edge coverage, inline 8-bit counters, PC table, trace-cmp
        // (SanitizerCoverage.cpp cl::opts; debug-sanitizers.md audit "Sanitizer runtimes").
        static const char* const arguments[] = {
            "cruxc", "-sanitizer-coverage-level=3", "-sanitizer-coverage-inline-8bit-counters",
            "-sanitizer-coverage-pc-table", "-sanitizer-coverage-trace-compares"};
        llvm_api().LLVMParseCommandLineOptions(static_cast<int>(std::size(arguments)), arguments,
                                               nullptr);
    });
}
void initialize_coff_asan_options(const LlvmApi& api) {
    static std::once_flag once;
    std::call_once(once, [&api] {
        // COFF has no weak non-COMDAT symbols for ASan's `__odr_asan_gen_*` indicators, so
        // multi-CGU `linkonce_odr` COMDAT vtables (`crux_vt$*`) would fail linking with duplicate
        // ODR indicator symbols unless ODR indicators are disabled for COFF ASan builds.
        static const char* const arguments[] = {"cruxc", "-asan-use-odr-indicator=0"};
        api.LLVMParseCommandLineOptions(static_cast<int>(std::size(arguments)), arguments, nullptr);
    });
}
OptRecipe opt_recipe(const EmitOptions& options) {
    if (!options.optimize) {
        return {"default<O0>"};
    }
    if (options.opt_level != 1) {
        const auto codegen =
            options.opt_level >= 3 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault;
        if (options.thin_lto) {
            return {thin_lto_pipeline(options.opt_level), codegen, true, true, true, true};
        }
        return {options.opt_level >= 3 ? "default<O3>" : "default<O2>",
                codegen,
                true,
                true,
                true,
                true};
    }
    const std::string text = o1_pipeline_override();
    if (!o1_pipeline_valid(text)) {
        return {};
    }
    if (text.empty()) {
        // D-P2.36: O1 IR + CodeGenOpt::Less + loop unrolling. Unrolling off made the 100k
        // codegen 22x slower (SelectionDAG on the O1 IR) and SIMD loops 1.5x slower; the
        // vectorizers bought nothing on the kernels (fast-builds-p2.md Notes `### a6`).
        return {options.thin_lto ? thin_lto_pipeline(1) : std::string("default<O1>"),
                LLVMCodeGenLevelLess,
                false,
                false,
                false,
                true};
    }
    // A/B hook: `<pipeline>;cg=..;vec;slp;interleave;unroll` (unknown tokens -> malformed).
    OptRecipe recipe{text.substr(0, text.find(';')), LLVMCodeGenLevelLess};
    for (size_t at = text.find(';'); at != std::string::npos;) {
        const size_t end = text.find(';', at + 1);
        const std::string token = text.substr(at + 1, end - at - 1);
        if (token == "cg=none") {
            recipe.codegen = LLVMCodeGenLevelNone;
        } else if (token == "cg=less") {
            recipe.codegen = LLVMCodeGenLevelLess;
        } else if (token == "cg=default") {
            recipe.codegen = LLVMCodeGenLevelDefault;
        } else if (token == "cg=aggressive") {
            recipe.codegen = LLVMCodeGenLevelAggressive;
        } else if (token == "vec") {
            recipe.loop_vectorize = true;
        } else if (token == "slp") {
            recipe.slp_vectorize = true;
        } else if (token == "interleave") {
            recipe.interleave = true;
        } else if (token == "unroll") {
            recipe.unroll = true;
        } else {
            return {};
        }
        at = end;
    }
    return recipe;
}
EmitResult emit_object(LLVMModuleRef module, const EmitOptions& options) {
    const LlvmApi& api = llvm_api();
    EmitResult result;
    if (!initialize_target(api, options.triple)) {
        result.error = "no LLVM target for " + options.triple;
        return result;
    }
    LLVMTargetRef target = nullptr;
    char* message = nullptr;
    if (api.LLVMGetTargetFromTriple(options.triple.c_str(), &target, &message)) {
        result.error = take_message(api, message);
        return result;
    }
    // The cc1 codegen flags of `clang -target <triple> -O0|-O2 -x ir -c`: -target-cpu x86-64, no
    // feature list (H5.2: the configured CPU / features), -mrelocation-model pic (Windows and
    // Linux; Linux links PIE). cc1's -faddrsig has no C API setter: no .llvm_addrsig section (p1b
    // plan Calls D25).
    std::string resolved_cpu;
    std::string resolved_features;
    if (options.cpu == "native") {
        const auto& host = host_cpu_info(api);
        resolved_cpu = host.name;
        resolved_features = host.features;
        if (!options.features.empty()) {
            if (!resolved_features.empty()) {
                resolved_features += ',';
            }
            resolved_features += options.features;
        }
    }
    const OptRecipe recipe = opt_recipe(options);
    if (recipe.pipeline.empty()) {
        result.error = "CRUX_INTERNAL_O1_PIPELINE: malformed recipe";
        return result;
    }
    const std::string_view cpu_eff =
        options.cpu == "native" ? std::string_view(resolved_cpu) : std::string_view(options.cpu);
    const std::string_view feat_eff = options.cpu == "native" ? std::string_view(resolved_features)
                                                              : std::string_view(options.features);
    std::string tm_key;
    tm_key.reserve(options.triple.size() + cpu_eff.size() + feat_eff.size() + 32);
    tm_key += options.triple;
    tm_key.push_back('\0');
    tm_key += cpu_eff;
    tm_key.push_back('\0');
    tm_key += feat_eff;
    tm_key.push_back('\0');
    tm_key += std::to_string(static_cast<int>(recipe.codegen));
    tm_key.push_back(options.pic ? 'P' : 'S');
    // Code model is currently LLVMCodeModelDefault everywhere.
    tm_key.push_back('D');

    static std::once_flag evict_hook_once;
    std::call_once(evict_hook_once,
                   [] { daemon_register_extra_evict_hook(&evict_target_machine_pool); });

    auto& tm_pool = target_machine_pool();
    PooledMachine raw_pm = tm_pool.acquire(tm_key);
    if (raw_pm.tm && daemon_is_server_process()) {
        daemon_note_cache_hit();
    }
    if (!raw_pm.tm) {
        const Owned machine_options(api.LLVMCreateTargetMachineOptions(),
                                    api.LLVMDisposeTargetMachineOptions);
        api.LLVMTargetMachineOptionsSetCPU(machine_options.handle, options.cpu == "native"
                                                                       ? resolved_cpu.c_str()
                                                                       : options.cpu.c_str());
        api.LLVMTargetMachineOptionsSetFeatures(machine_options.handle,
                                                options.cpu == "native" ? resolved_features.c_str()
                                                                        : options.features.c_str());
        api.LLVMTargetMachineOptionsSetCodeGenOptLevel(machine_options.handle, recipe.codegen);
        api.LLVMTargetMachineOptionsSetRelocMode(machine_options.handle,
                                                 options.pic ? LLVMRelocPIC : LLVMRelocStatic);
        raw_pm.tm = api.LLVMCreateTargetMachineWithOptions(target, options.triple.c_str(),
                                                           machine_options.handle);
        if (!raw_pm.tm) {
            result.error = "cannot create an LLVM target machine for " + options.triple;
            return result;
        }
        raw_pm.data_layout = api.LLVMCreateTargetDataLayout(raw_pm.tm);
    }
    struct MachineLease {
        const LlvmApi& api;
        TargetMachinePool& pool;
        const std::string& key;
        PooledMachine pm{};
        bool reusable = false;
        ~MachineLease() {
            if (!pm.tm) {
                return;
            }
            try {
                if (reusable) {
                    pool.release(api, key, pm);
                } else {
                    if (pm.data_layout) {
                        api.LLVMDisposeTargetData(pm.data_layout);
                    }
                    api.LLVMDisposeTargetMachine(pm.tm);
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
            }
        }
    } machine{api, tm_pool, tm_key, raw_pm, false};
    api.LLVMSetTarget(module, options.triple.c_str());
    api.LLVMSetModuleDataLayout(module, machine.pm.data_layout);
    // PipelineTuningOptions per recipe (clang's O2: loop + SLP vectorization, interleaving,
    // unrolling), pooled per worker across CGUs.
    LLVMPassBuilderOptionsRef raw_pass_opts = tm_pool.acquire_pass_options(recipe);
    if (!raw_pass_opts) {
        raw_pass_opts = api.LLVMCreatePassBuilderOptions();
        api.LLVMPassBuilderOptionsSetLoopVectorization(raw_pass_opts, recipe.loop_vectorize);
        api.LLVMPassBuilderOptionsSetSLPVectorization(raw_pass_opts, recipe.slp_vectorize);
        api.LLVMPassBuilderOptionsSetLoopInterleaving(raw_pass_opts, recipe.interleave);
        api.LLVMPassBuilderOptionsSetLoopUnrolling(raw_pass_opts, recipe.unroll);
    }
    struct PassOptsLease {
        const LlvmApi& api;
        TargetMachinePool& pool;
        const OptRecipe& recipe;
        LLVMPassBuilderOptionsRef handle = nullptr;
        ~PassOptsLease() {
            if (!handle) {
                return;
            }
            try {
                pool.release_pass_options(api, recipe, handle);
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
            }
        }
    } pass_options{api, tm_pool, recipe, raw_pass_opts};
    // H1.5 (D81): sanitizer passes after default<Ox> (clang's OptimizerLast slot), sancov first.
    std::string pipeline = recipe.pipeline;
    if (options.fuzzer_coverage) {
        pipeline += ",sancov-module";
    }
    if (options.address_sanitizer) {
        if (object_format(options.triple) == ObjectFormat::coff) {
            initialize_coff_asan_options(api);
        }
        pipeline += ",asan";
    }
    if (options.thread_sanitizer) {
        // R8.2: the module pass adds the `tsan.module_ctor`; the function pass instruments
        // accesses + atomics of functions carrying `sanitize_thread`.
        pipeline += ",tsan-module,function(tsan)";
    }
    initialize_llvm_time_passes(api);
    const auto passes_start = std::chrono::steady_clock::now();
    if (LLVMErrorRef error =
            api.LLVMRunPasses(module, pipeline.c_str(), machine.pm.tm, pass_options.handle)) {
        char* text = api.LLVMGetErrorMessage(error);
        result.error = text ? text : "LLVM pass pipeline failed";
        if (text) {
            api.LLVMDisposeErrorMessage(text);
        }
        return result;
    }
    result.llvm_passes_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - passes_start)
            .count();
    const bool emit_bitcode = options.thin_lto && options.optimize;
    if (!emit_bitcode) {
        if ((options.fuzzer_coverage || options.address_sanitizer || options.thread_sanitizer) &&
            options.triple.find("linux") != std::string::npos) {
            ctors_to_init_array(api, module);
        }
        function_sections(api, module, object_format(options.triple));
    }
    if (options.verify_after_passes) {
        char* verify_message = nullptr;
        const bool broken = api.LLVMVerifyModule(module, LLVMReturnStatusAction, &verify_message);
        auto text = take_message(api, verify_message);
        if (broken) {
            result.error = "LLVM verifier after passes: " + text;
            return result;
        }
    }
    const auto mc_start = std::chrono::steady_clock::now();
    LLVMMemoryBufferRef buffer = nullptr;
    if (emit_bitcode) {
        buffer = api.LLVMWriteBitcodeToMemoryBuffer(module);
        if (!buffer) {
            result.error = "LLVMWriteBitcodeToMemoryBuffer failed";
            return result;
        }
    } else if (api.LLVMTargetMachineEmitToMemoryBuffer(machine.pm.tm, module, LLVMObjectFile,
                                                       &message, &buffer)) {
        result.error = take_message(api, message);
        return result;
    }
    result.llvm_mc_emit_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mc_start)
            .count();
    const Owned object(buffer, api.LLVMDisposeMemoryBuffer);
    result.object.assign(api.LLVMGetBufferStart(object.handle),
                         api.LLVMGetBufferSize(object.handle));
    machine.reusable = true;
    return result;
}
void warm_llvm_parallel_emit(const EmitOptions& options) {
    if (options.triple.find("windows") != std::string::npos) {
        return;
    }
    static std::once_flag once;
    std::call_once(once, [&] {
        const LlvmApi& api = llvm_api();
        if (!initialize_target(api, options.triple)) {
            return;
        }
        const Owned context(api.LLVMContextCreate(), api.LLVMContextDispose);
        const Owned module(api.LLVMModuleCreateWithNameInContext("__crux_warm", context.handle),
                           api.LLVMDisposeModule);
        auto* i32 = api.LLVMInt32TypeInContext(context.handle);
        const auto add_flag = [&](const char* key, unsigned long long value) {
            api.LLVMAddModuleFlag(module.handle, LLVMModuleFlagBehaviorWarning, key,
                                  std::strlen(key),
                                  api.LLVMValueAsMetadata(api.LLVMConstInt(i32, value, 0)));
        };
        add_flag("Dwarf Version", 5);
        add_flag("Debug Info Version", api.LLVMDebugMetadataVersion());

        const Owned di(api.LLVMCreateDIBuilder(module.handle), api.LLVMDisposeDIBuilder);
        static constexpr std::string_view file_name = "warm.cx";
        static constexpr std::string_view dir_name = ".";
        static constexpr std::string_view producer = "cruxc";
        auto* di_file = api.LLVMDIBuilderCreateFile(di.handle, file_name.data(), file_name.size(),
                                                    dir_name.data(), dir_name.size());
        api.LLVMDIBuilderCreateCompileUnit(di.handle, LLVMDWARFSourceLanguageC11, di_file,
                                           producer.data(), producer.size(), 0, "", 0, 0, "", 0,
                                           LLVMDWARFEmissionFull, 0, 0, 0, "", 0, "", 0);
        static constexpr std::string_view i32_name = "i32";
        auto* di_i32 = api.LLVMDIBuilderCreateBasicType(di.handle, i32_name.data(), i32_name.size(),
                                                        32, 0x05, LLVMDIFlagZero);
        LLVMMetadataRef sig_types[] = {di_i32, di_i32};
        auto* di_sub =
            api.LLVMDIBuilderCreateSubroutineType(di.handle, di_file, sig_types, 2, LLVMDIFlagZero);

        LLVMTypeRef params[] = {i32};
        auto* fn_type = api.LLVMFunctionType(i32, params, 1, 0);
        auto* fn = api.LLVMAddFunction(module.handle, "__crux_warm", fn_type);
        auto* bb = api.LLVMAppendBasicBlockInContext(context.handle, fn, "entry");
        const Owned builder(api.LLVMCreateBuilderInContext(context.handle), api.LLVMDisposeBuilder);
        api.LLVMPositionBuilderAtEnd(builder.handle, bb);

        static constexpr std::string_view fn_name = "__crux_warm";
        auto* sp = api.LLVMDIBuilderCreateFunction(
            di.handle, di_file, fn_name.data(), fn_name.size(), fn_name.data(), fn_name.size(),
            di_file, 1, di_sub, 1, 1, 1, LLVMDIFlagPrototyped, 0);
        api.LLVMSetSubprogram(fn, sp);
        auto* loc1 = api.LLVMDIBuilderCreateDebugLocation(context.handle, 1, 1, sp, nullptr);
        auto* loc2 = api.LLVMDIBuilderCreateDebugLocation(context.handle, 2, 1, sp, nullptr);
        api.LLVMSetCurrentDebugLocation2(builder.handle, loc1);

        auto* arg = api.LLVMGetParam(fn, 0);
        auto* slot = api.LLVMBuildAlloca(builder.handle, i32, "x");
        api.LLVMBuildStore(builder.handle, arg, slot);
        static constexpr std::string_view var_name = "x";
        auto* var =
            api.LLVMDIBuilderCreateAutoVariable(di.handle, sp, var_name.data(), var_name.size(),
                                                di_file, 1, di_i32, 1, LLVMDIFlagZero, 0);
        auto* expr = api.LLVMDIBuilderCreateExpression(di.handle, nullptr, 0);
        api.LLVMDIBuilderInsertDeclareRecordAtEnd(di.handle, slot, var, expr, loc1, bb);

        api.LLVMSetCurrentDebugLocation2(builder.handle, loc2);
        auto* next =
            api.LLVMBuildBinOp(builder.handle, LLVMAdd, arg, api.LLVMConstInt(i32, 1, 0), "b");
        api.LLVMBuildStore(builder.handle, next, slot);
        api.LLVMBuildRet(builder.handle, next);
        api.LLVMDIBuilderFinalize(di.handle);

        (void)emit_object(module.handle, {options.triple, true, true, false, false, false, false,
                                          options.cpu, options.features, options.opt_level});
    });
}
LlvmFatalScope::LlvmFatalScope(const LlvmApi& api) : api(api) {
    api.LLVMInstallFatalErrorHandler(crash_fatal_error);
}
LlvmFatalScope::~LlvmFatalScope() {
    api.LLVMResetFatalErrorHandler();
}
} // namespace crux
