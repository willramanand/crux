// In-process object emission (fast-builds P1b 8c): runs the O0 / O2 pipeline on an LLVM module and
// emits a native object to memory with the target machine `clang -c` would use (cc1 capture:
// x86-64 CPU, no extra features, PIC). Replaces the `clang -x ir -c` spawn once the driver
// switches (step 11).
#pragma once

#include "target.hpp"

#include <llvm-c/TargetMachine.h>
#include <llvm-c/Types.h>
#include <string>
#include <string_view>

namespace crux {
struct EmitOptions {
    std::string triple;    // set on the module, with the target machine's data layout
    bool optimize = false; // false: default<O0> + CodeGenLevelNone; true: default<O2> + Default
    bool pic = true;
    // CRUX_INTERNAL_SINK_CHECK: run the LLVM verifier after the pass pipeline too (H1.2a: inlined
    // call sites in functions with debug info must keep `!dbg`); failure -> `error`.
    bool verify_after_passes = false;
    // H1.5 (D81): append the `asan` module pass after default<Ox> (clang's OptimizerLast slot).
    bool address_sanitizer = false;
    // H1.5 slice 5d (D81): append `sancov-module` (before `asan`, clang's order); its options
    // come from initialize_fuzzer_coverage().
    bool fuzzer_coverage = false;
    // R8.2 (D-R8.11): append `tsan-module,function(tsan)` (clang's ThreadSanitizer passes).
    bool thread_sanitizer = false;
    // H5.2: the target machine's CPU and features (llvm_target_cpu / llvm_target_features).
    std::string cpu = "x86-64";
    std::string features = {};
    // P2 a6 (D-P2.35): the level `optimize` runs, 1 (fast-dev recipe, o1_recipe), 2 (O2), or 3
    // (O3).
    int opt_level = 2;
    // R10.3: pre-link with thinlto-pre-link<Ox> and emit LLVM bitcode via
    // LLVMWriteBitcodeToMemoryBuffer instead of a native object (only when `optimize` is true).
    bool thin_lto = false;
};
// P2 a6: one optimization level's LLVM settings (pass pipeline + PipelineTuningOptions + the
// target machine's codegen level).
struct OptRecipe {
    std::string pipeline;
    LLVMCodeGenOptLevel codegen = LLVMCodeGenLevelNone;
    bool loop_vectorize = false, slp_vectorize = false, interleave = false, unroll = false;
};
// The recipe `emit_object` runs for `options` (the CRUX_INTERNAL_O1_PIPELINE A/B hook at level 1:
// `<pipeline>[;cg=none|less|default|aggressive][;vec][;slp][;interleave][;unroll]`). Empty
// pipeline -> the hook text is malformed (emit_object reports it).
OptRecipe opt_recipe(const EmitOptions& options);
struct EmitResult {
    std::string object, error; // error non-empty -> object empty
    double llvm_passes_ms = 0.0;
    double llvm_mc_emit_ms = 0.0;
};
// Initializes the target for `options.triple` once (x86_64 / aarch64 / arm64 / riscv triples), sets
// the module's triple and data layout, runs the pass pipeline and emits an object file. Mutates
// `module`.
// Throws std::runtime_error only when the LLVM library cannot be loaded (llvm_api()).
EmitResult emit_object(LLVMModuleRef module, const EmitOptions& options);
// Warms LLVM's process-global DWARF / target / pass-builder static tables once on the main
// thread before the CGU worker pool starts (prevents lazy static init races under TSan in an
// uninstrumented libLLVM). Throws std::runtime_error only when the LLVM library cannot be loaded.
void warm_llvm_parallel_emit(const EmitOptions& options);
// Disposes all pooled `LLVMTargetMachineRef` handles (called on daemon shutdown or RSS eviction).
void evict_target_machine_pool();
// Registers the LLVM target for `triple` (X86, AArch64, RISCV; once per process) and returns
// whether it is available. emit_object calls it too; the driver calls it on the main thread before
// the CGU pool starts (P1c 13), so workers only read LLVM's target registry. Throws
// std::runtime_error only when the LLVM library cannot be loaded (llvm_api()).
bool initialize_llvm_target(std::string_view triple);
// H1.5 slice 5d (D81): sets clang's `-fsanitize=fuzzer` SanitizerCoverage cl::opts (edge level,
// inline 8-bit counters, PC table, trace-cmp) once per process; main thread, before the pool.
void initialize_fuzzer_coverage();
struct LlvmApi;
// RAII (D24): routes LLVM fatal errors (report_fatal_error) to crash_fatal_error (crash.hpp) for
// its lifetime, then restores LLVM's default handler.
class LlvmFatalScope {
  public:
    explicit LlvmFatalScope(const LlvmApi& api);
    ~LlvmFatalScope();
    LlvmFatalScope(const LlvmFatalScope&) = delete;
    LlvmFatalScope& operator=(const LlvmFatalScope&) = delete;
    LlvmFatalScope(LlvmFatalScope&&) = delete;
    LlvmFatalScope& operator=(LlvmFatalScope&&) = delete;

  private:
    const LlvmApi& api;
};
} // namespace crux
