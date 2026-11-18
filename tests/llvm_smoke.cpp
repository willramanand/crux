// LLVM loader (fast-builds P1b 8b): the library stays unloaded until first use, loads from the
// configured absolute path, exposes version 23, and reports a missing file / wrong version.
#include "codegen/llvm_api.hpp"
#include "crux.hpp"

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {
// A real library that is not LLVM: loads fine, lacks every LLVM symbol.
std::filesystem::path non_llvm_library() {
#ifdef _WIN32
    std::wstring directory(MAX_PATH, L'\0');
    const UINT size = ::GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    directory.resize(size);
    return std::filesystem::path(directory) / "kernel32.dll";
#else
    // libc's own absolute path, from a symbol it defines (the loader takes absolute paths only).
    // `getpid` is not a sanitizer interceptor, so it resolves to libc itself.
    Dl_info info{};
    if (::dladdr(reinterpret_cast<void*>(&::getpid), &info) == 0 || !info.dli_fname) {
        throw std::runtime_error("dladdr cannot locate libc");
    }
    return info.dli_fname;
#endif
}
void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
} // namespace

int main() {
    try {
        require(!crux::llvm_loaded(), "LLVM mapped before the first use");
        const crux::LlvmApi& api = crux::llvm_api();
        require(crux::llvm_loaded(), "LLVM not mapped after llvm_api()");
        unsigned major = 0, minor = 0, patch = 0;
        api.LLVMGetVersion(&major, &minor, &patch);
        require(major == 23, "LLVMGetVersion major " + std::to_string(major) + ", want 23");
        require(&crux::llvm_api() == &api, "llvm_api() not a single table");
        // The context / module entry points work (and dispose) through the table.
        LLVMContextRef context = api.LLVMContextCreate();
        LLVMModuleRef module = api.LLVMModuleCreateWithNameInContext("smoke", context);
        require(context && module, "context / module creation failed");
        api.LLVMDisposeModule(module);
        api.LLVMContextDispose(context);

        crux::LlvmApi other;
        const std::filesystem::path missing =
            crux::executable_path().parent_path() / "missing" / "LLVM-C.dll";
        const std::string error = crux::load_llvm_api(missing, other);
        require(error.find("cannot load") != std::string::npos,
                "missing library error: '" + error + "'");
        require(crux::load_llvm_api({}, other).find("cannot load") != std::string::npos,
                "empty path must report cannot load");

        // A loadable library without the table: reports the first missing symbol, unloads, and
        // leaves the table empty.
        crux::LlvmApi foreign;
        const std::filesystem::path foreign_path = non_llvm_library();
        require(foreign_path.is_absolute(), "non-LLVM library path not absolute");
        const std::string lacks = crux::load_llvm_api(foreign_path, foreign);
        require(lacks.find("lacks LLVMGetVersion") != std::string::npos,
                "non-LLVM library error: '" + lacks + "'");
        require(foreign.LLVMGetVersion == nullptr, "table not reset after a missing symbol");

        require(!crux::check_llvm_version(22, 1, 0).empty(), "22.1.0 accepted");
        require(crux::check_llvm_version(23, 1, 6).empty(), "23.1.6 refused");
        std::puts("llvm-smoke ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-smoke: %s\n", error.what());
        return 1;
    }
}
