#include "codegen/emit.hpp"

#include "codegen/llvm_api.hpp"
#include "crash.hpp"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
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
// Takes ownership of an LLVM-allocated message (LLVMDisposeMessage).
std::string take_message(const LlvmApi& api, char* message) {
    std::string text = message ? message : "unknown LLVM error";
    if (message) {
        api.LLVMDisposeMessage(message);
    }
    return text;
}
// The vendored Targets.def lists X86 only, so only x86_64-* triples are initialized.
bool initialize_target(const LlvmApi& api, std::string_view triple) {
    if (!triple.starts_with("x86_64-")) {
        return false;
    }
    static const bool initialized = [&api] {
        api.LLVMInitializeX86TargetInfo();
        api.LLVMInitializeX86Target();
        api.LLVMInitializeX86TargetMC();
        api.LLVMInitializeX86AsmPrinter();
        return true;
    }();
    return initialized;
}
// Vendored C 6c slice 2 (D-C40): the C API target machine has no FunctionSections setter, so
// a CGU's functions shared one `.text` and the linker kept every function of a CGU any of them
// reached (unused std / Crux functions survived in O0 builds). Each defined function gets a
// section of its own, as clang -ffunction-sections emits it: COFF = a `nodeduplicate` COMDAT
// keyed by the function (IMAGE_COMDAT_SELECT_NODUPLICATES, what /Gy emits), so /OPT:REF can drop
// it; ELF = `.text.<name>`, so --gc-sections can. Functions that already have a comdat (drop
// helpers, sanitizer ctors) or a section keep theirs; private functions have no COFF symbol to
// key a COMDAT and stay in `.text` (internal ones are COMDAT leaders like clang's statics).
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
        if (coff) {
            if (api.LLVMGetLinkage(fn) == LLVMPrivateLinkage) {
                continue;
            }
            LLVMComdatRef comdat = api.LLVMGetOrInsertComdat(module, spelled.c_str());
            api.LLVMSetComdatSelectionKind(comdat, LLVMNoDeduplicateComdatSelectionKind);
            api.LLVMSetComdat(fn, comdat);
        } else {
            api.LLVMSetSection(fn, (".text." + spelled).c_str());
        }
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
} // namespace

ObjectFormat object_format(std::string_view triple) {
    // arch-vendor-os[-env]: match whole components, so a vendor or env named e.g. "windowsfoo"
    // never counts.
    bool coff = false;
    bool mach_o = false;
    size_t start = 0;
    for (int index = 0; start <= triple.size(); ++index) {
        const size_t end = std::min(triple.find('-', start), triple.size());
        const std::string_view part = triple.substr(start, end - start);
        if (index == 1 && part == "apple") {
            mach_o = true;
        }
        if (index >= 2) {
            if (part.starts_with("darwin") || part.starts_with("macos") ||
                part.starts_with("ios") || part.starts_with("tvos") ||
                part.starts_with("watchos")) {
                mach_o = true;
            } else if (part == "windows" || part == "win32" || part == "cygwin") {
                coff = true;
            } else if (part == "elf") {
                return ObjectFormat::elf; // llvm::Triple: an `-elf` env overrides the OS default
            }
        }
        start = end + 1;
    }
    return mach_o ? ObjectFormat::mach_o : coff ? ObjectFormat::coff : ObjectFormat::elf;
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
    const Owned machine_options(api.LLVMCreateTargetMachineOptions(),
                                api.LLVMDisposeTargetMachineOptions);
    api.LLVMTargetMachineOptionsSetCPU(machine_options.handle, options.cpu.c_str());
    api.LLVMTargetMachineOptionsSetFeatures(machine_options.handle, options.features.c_str());
    api.LLVMTargetMachineOptionsSetCodeGenOptLevel(
        machine_options.handle, options.optimize ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelNone);
    api.LLVMTargetMachineOptionsSetRelocMode(machine_options.handle,
                                             options.pic ? LLVMRelocPIC : LLVMRelocStatic);
    const Owned machine(api.LLVMCreateTargetMachineWithOptions(target, options.triple.c_str(),
                                                               machine_options.handle),
                        api.LLVMDisposeTargetMachine);
    if (!machine.handle) {
        result.error = "cannot create an LLVM target machine for " + options.triple;
        return result;
    }
    api.LLVMSetTarget(module, options.triple.c_str());
    {
        const Owned layout(api.LLVMCreateTargetDataLayout(machine.handle),
                           api.LLVMDisposeTargetData);
        api.LLVMSetModuleDataLayout(module, layout.handle);
    }
    // clang's O2 PipelineTuningOptions: loop + SLP vectorization, interleaving, unrolling.
    const Owned pass_options(api.LLVMCreatePassBuilderOptions(), api.LLVMDisposePassBuilderOptions);
    if (options.optimize) {
        api.LLVMPassBuilderOptionsSetLoopVectorization(pass_options.handle, 1);
        api.LLVMPassBuilderOptionsSetSLPVectorization(pass_options.handle, 1);
        api.LLVMPassBuilderOptionsSetLoopInterleaving(pass_options.handle, 1);
        api.LLVMPassBuilderOptionsSetLoopUnrolling(pass_options.handle, 1);
    }
    // H1.5 (D81): sanitizer passes after default<Ox> (clang's OptimizerLast slot), sancov first.
    std::string pipeline = options.optimize ? "default<O2>" : "default<O0>";
    if (options.fuzzer_coverage) {
        pipeline += ",sancov-module";
    }
    if (options.address_sanitizer) {
        pipeline += ",asan";
    }
    if (options.thread_sanitizer) {
        // R8.2: the module pass adds the `tsan.module_ctor`; the function pass instruments
        // accesses + atomics of functions carrying `sanitize_thread`.
        pipeline += ",tsan-module,function(tsan)";
    }
    if (LLVMErrorRef error =
            api.LLVMRunPasses(module, pipeline.c_str(), machine.handle, pass_options.handle)) {
        char* text = api.LLVMGetErrorMessage(error);
        result.error = text ? text : "LLVM pass pipeline failed";
        if (text) {
            api.LLVMDisposeErrorMessage(text);
        }
        return result;
    }
    if ((options.fuzzer_coverage || options.address_sanitizer || options.thread_sanitizer) &&
        options.triple.find("linux") != std::string::npos) {
        ctors_to_init_array(api, module);
    }
    function_sections(api, module, object_format(options.triple));
    if (options.verify_after_passes) {
        char* verify_message = nullptr;
        const bool broken = api.LLVMVerifyModule(module, LLVMReturnStatusAction, &verify_message);
        auto text = take_message(api, verify_message);
        if (broken) {
            result.error = "LLVM verifier after passes: " + text;
            return result;
        }
    }
    LLVMMemoryBufferRef buffer = nullptr;
    if (api.LLVMTargetMachineEmitToMemoryBuffer(machine.handle, module, LLVMObjectFile, &message,
                                                &buffer)) {
        result.error = take_message(api, message);
        return result;
    }
    const Owned object(buffer, api.LLVMDisposeMemoryBuffer);
    result.object.assign(api.LLVMGetBufferStart(object.handle),
                         api.LLVMGetBufferSize(object.handle));
    return result;
}
LlvmFatalScope::LlvmFatalScope(const LlvmApi& api) : api(api) {
    api.LLVMInstallFatalErrorHandler(crash_fatal_error);
}
LlvmFatalScope::~LlvmFatalScope() {
    api.LLVMResetFatalErrorHandler();
}
} // namespace crux
