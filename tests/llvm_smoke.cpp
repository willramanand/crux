// LLVM loader (fast-builds P1b 8b): the library stays unloaded until first use, loads from the
// configured absolute path, exposes version 23, and reports a missing file / wrong version.
#include "codegen/llvm_api.hpp"
#include "crux.hpp"

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace {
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

        require(!crux::check_llvm_version(22, 1, 0).empty(), "22.1.0 accepted");
        require(crux::check_llvm_version(23, 1, 6).empty(), "23.1.6 refused");
        std::puts("llvm-smoke ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-smoke: %s\n", error.what());
        return 1;
    }
}
