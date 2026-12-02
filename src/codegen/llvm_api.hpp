// Run-time binding of the LLVM C API (fast-builds P1b D19). cruxc never links LLVM: it loads the
// configured absolute CRUX_LLVM_LIBRARY on first use, resolves every entry point listed in
// llvm_api.def, and checks the version. A build that never reaches LLVM (cache hit) never loads it.
#pragma once

#include <filesystem>
#include <llvm-c/Analysis.h>
#include <llvm-c/Comdat.h>
#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Error.h>
#include <llvm-c/ErrorHandling.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Support.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <string>

// R10.3: vendored third_party/llvm/MANIFEST omits llvm-c/BitWriter.h, while LLVM-C.lib /
// libLLVM-23.so already export LLVMWriteBitcodeToMemoryBuffer.
extern "C" LLVMMemoryBufferRef LLVMWriteBitcodeToMemoryBuffer(LLVMModuleRef M);

namespace crux {
struct LlvmApi {
// The argument names a member and a global function: it cannot be parenthesized.
// NOLINTNEXTLINE(bugprone-macro-parentheses)
#define CRUX_LLVM_FN(name) decltype(&::name) name = nullptr;
// NOLINTNEXTLINE(bugprone-macro-parentheses)
#define CRUX_LLVM_INIT(name) void (*name)() = nullptr;
#include "codegen/llvm_api.def"
};

// Loads `library` (an absolute path; no PATH / cwd search) and resolves every symbol of the
// table. Returns "" on success, else "cannot load LLVM library <p>: <os error>" or
// "LLVM library <p> lacks <sym>". On success the library stays loaded for the life of the process;
// on a missing symbol it is unloaded again and `api` is left empty.
std::string load_llvm_api(const std::filesystem::path& library, LlvmApi& api);
// "" when `major` is 23, else "LLVM library is <v>, cruxc needs 23.x".
std::string check_llvm_version(unsigned major, unsigned minor, unsigned patch);
// The table for the configured CRUX_LLVM_LIBRARY, loaded and version-checked once.
// Throws std::runtime_error with the load / version message on failure.
const LlvmApi& llvm_api();
// True once the configured library is mapped into this process (never loads it).
bool llvm_loaded();
} // namespace crux
