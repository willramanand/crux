#include "codegen/llvm_api.hpp"

#include "config.hpp"

#include <stdexcept>
#include <system_error>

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
#endif

namespace crux {
namespace {
// Win: LoadLibraryExW with an explicit directory + System32 search (no PATH, no cwd); POSIX:
// dlopen of the absolute path, never RTLD_GLOBAL. Returns null and fills `error` on failure.
void* open_library(const std::filesystem::path& library, std::string& error) {
#ifdef _WIN32
    HMODULE module = ::LoadLibraryExW(
        library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        error = std::system_category().message(static_cast<int>(::GetLastError()));
    }
    return reinterpret_cast<void*>(module);
#else
    void* handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* message = ::dlerror();
        error = message ? message : "unknown error";
    }
    return handle;
#endif
}
void* find_symbol(void* library, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(::GetProcAddress(reinterpret_cast<HMODULE>(library), name));
#else
    return ::dlsym(library, name);
#endif
}
void close_library(void* library) {
#ifdef _WIN32
    ::FreeLibrary(reinterpret_cast<HMODULE>(library));
#else
    ::dlclose(library);
#endif
}
template <class Function> void bind(Function& slot, void* address) {
    slot = reinterpret_cast<Function>(address);
}
struct Loaded {
    LlvmApi api;
    std::string error;
};
const Loaded& configured() {
    static const Loaded loaded = [] {
        Loaded result;
        result.error = load_llvm_api(CRUX_LLVM_LIBRARY, result.api);
        if (result.error.empty()) {
            unsigned major = 0, minor = 0, patch = 0;
            result.api.LLVMGetVersion(&major, &minor, &patch);
            result.error = check_llvm_version(major, minor, patch);
        }
        return result;
    }();
    return loaded;
}
} // namespace

std::string load_llvm_api(const std::filesystem::path& library, LlvmApi& api) {
    const std::string shown = library.string();
    std::string os_error;
    // Only an absolute path: a bare name would go through the loader search (POSIX
    // LD_LIBRARY_PATH / RUNPATH, Windows the application directory), a relative one through the
    // working directory, which may be an untrusted checkout.
    if (!library.empty() && !library.is_absolute()) {
        return "cannot load LLVM library " + shown +
               ": the path is not absolute (reconfigure CRUX_LLVM_LIBRARY)";
    }
    void* handle = library.empty() ? nullptr : open_library(library, os_error);
    if (!handle) {
        return "cannot load LLVM library " + shown + ": " +
               (library.empty() ? "no LLVM library was configured (CRUX_LLVM_LIBRARY)" : os_error);
    }
    LlvmApi loaded;
#define CRUX_LLVM_FN(name)                                                                         \
    if (void* symbol = find_symbol(handle, #name)) {                                               \
        bind(loaded.name, symbol);                                                                 \
    } else {                                                                                       \
        close_library(handle);                                                                     \
        api = LlvmApi{};                                                                           \
        return "LLVM library " + shown + " lacks " #name;                                          \
    }
#define CRUX_LLVM_INIT(name) CRUX_LLVM_FN(name)
#include "codegen/llvm_api.def"
    api = loaded;
    return "";
}

std::string check_llvm_version(unsigned major, unsigned minor, unsigned patch) {
    if (major == 23) {
        return "";
    }
    return "LLVM library is " + std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(patch) + ", cruxc needs 23.x";
}

const LlvmApi& llvm_api() {
    const Loaded& loaded = configured();
    if (!loaded.error.empty()) {
        throw std::runtime_error(loaded.error);
    }
    return loaded.api;
}

bool llvm_loaded() {
    const std::filesystem::path library = CRUX_LLVM_LIBRARY;
    if (library.empty()) {
        return false;
    }
#ifdef _WIN32
    HMODULE module = nullptr;
    return ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, library.c_str(),
                                &module) != 0;
#else
    void* handle = ::dlopen(library.c_str(), RTLD_NOLOAD | RTLD_LAZY);
    if (handle) {
        ::dlclose(handle);
    }
    return handle != nullptr;
#endif
}
} // namespace crux
