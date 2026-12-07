#pragma once

// Phase 5A: Fast non-LLVM O0 x86_64 codegen backend + deterministic COFF/ELF64 object emitter.
// Consumes the typed SSA stream from `crux::lowering::lower(...)` directly through a Sink without
// ever loading LLVM-C.dll. Any unsupported IR construct aborts cleanly with `supported = false`
// so the driver seamlessly falls back that CGU to LLVM.

#include "codegen/cgu.hpp"
#include "crux.hpp"
#include "lowering/builder.hpp"
#include "target.hpp"

#include <string>

namespace crux {

enum class CodegenBackend { Auto, Fast, Llvm };

struct FastX64Result {
    bool supported = false;
    std::string fallback_reason;
    std::string object; // COFF (.obj) on Windows x86_64, ELF64 (.o) on Linux x86_64
    lowering::IrCounts counts;
    double lowering_ms = 0.0;
    double emit_ms = 0.0;
};

// Cheap pre-check before lowering a CGU with fast_x64.
bool fast_x64_eligible(const TargetDescription& target, int opt_level,
                       const LoweringOptions& options, const Cgu& cgu, bool emit_llvm,
                       bool thin_lto, bool check_sinks);

// Lower and emit CGU `cgu` directly to a deterministic x86_64 COFF or ELF64 object file.
// Never loads LLVM-C.dll.
FastX64Result emit_cgu_fast_x64(const Program& program, const Partition& partition, size_t cgu,
                                const LoweringOptions& options);

// Self-test helper for unit tests (tests/hash.cpp): builds minimal deterministic COFF & ELF64
// objects with code, rodata, relocated rodata (.data.rel.ro), data, bss, COMDAT, GOT relocs,
// and a parallel PHI swap-cycle function.
struct FastObjTestResult {
    std::string coff_bytes;
    std::string elf_bytes;
    bool phi_swap_staged = false;
    std::string phi_swap_coff;
    std::string phi_swap_elf;
    std::string pic_vis_elf;
    std::string debug_lines_coff;
    std::string debug_lines_elf;
};
FastObjTestResult fast_x64_selftest_objects();

} // namespace crux
