#include "bind_c/libclang.hpp"

#include "config.hpp"
#include "crux.hpp"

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

namespace crux::bind_c {
namespace {
// Same loading rules as the LLVM table (llvm_api.cpp): an absolute path only; Win
// LoadLibraryExW with the DLL's own directory + System32 (no PATH, no cwd), POSIX dlopen
// RTLD_LOCAL. Windows: a file that is not a valid image (a corrupt or replaced libclang) must
// fail the load, not open the "Bad Image" dialog and block a headless run forever, so this
// thread's error mode suppresses the dialog for the call.
void* open_library(const std::filesystem::path& library, std::string& error) {
#ifdef _WIN32
    DWORD previous = 0;
    const bool mode_set =
        ::SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous) != 0;
    HMODULE module = ::LoadLibraryExW(
        library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    const DWORD load_error = ::GetLastError();
    if (mode_set) {
        ::SetThreadErrorMode(previous, nullptr);
    }
    ::SetLastError(load_error);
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
template <class Function> void bind(Function& slot, void* address) {
    slot = reinterpret_cast<Function>(address);
}
struct Loaded {
    LibClang api;
    std::string error;
};
Loaded& state() {
    static Loaded loaded;
    return loaded;
}
std::filesystem::path configured_path() {
    if (const auto chosen = environment_value("CRUX_LIBCLANG"); chosen && !chosen->empty()) {
        return std::filesystem::path(*chosen);
    }
    return std::filesystem::path(CRUX_LIBCLANG_LIBRARY);
}
} // namespace

const LibClang* libclang(std::string& error) {
    static const bool attempted = [] {
        Loaded& s = state();
        const std::filesystem::path library = configured_path();
        if (library.empty()) {
            s.error = "libclang is not configured (no libclang found at build time; set "
                      "CRUX_LIBCLANG to its absolute path)";
            return true;
        }
        if (!library.is_absolute()) {
            s.error = "CRUX_LIBCLANG must be an absolute path";
            return true;
        }
        std::string os_error;
        void* handle = open_library(library, os_error);
        if (!handle) {
            s.error = "cannot load libclang " + library.string() + ": " + os_error;
            return true;
        }
        // NOLINTBEGIN(bugprone-macro-parentheses)
#define CRUX_CLANG_FN(result, name, params)                                                        \
    if (void* address = find_symbol(handle, #name)) {                                              \
        bind(s.api.name, address);                                                                 \
    } else if (s.error.empty()) {                                                                  \
        s.error = "libclang " + library.string() + " lacks " #name;                                \
    }
#include "bind_c/libclang.def"
#undef CRUX_CLANG_FN
        // NOLINTEND(bugprone-macro-parentheses)
        return true;
    }();
    (void)attempted;
    const Loaded& s = state();
    if (!s.error.empty()) {
        error = s.error;
        return nullptr;
    }
    return &s.api;
}

std::filesystem::path libclang_path() {
    return configured_path();
}
} // namespace crux::bind_c
