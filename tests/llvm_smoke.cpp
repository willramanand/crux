// LLVM loader (fast-builds P1b 8b): the library stays unloaded until first use, loads from the
// configured absolute path, exposes version 23, and reports a missing file / wrong version.
// emit_object (8c): `i32 main() { ret 42 }` built through the API at O0 + O2 -> native object ->
// configured link -> runs, exit 42. Tool mode `--emit IN.ll OUT.o O0|O2` emits a textual module
// for the parity check against `clang -c` (plan "8c").
#include "codegen/emit.hpp"
#include "codegen/link.hpp"
#include "codegen/llvm_api.hpp"
#include "config.hpp"
#include "crux.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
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
// Builds `define i32 @main() { ret i32 42 }`, emits it, links it with the configured link line
// and runs it.
void emit_link_run(const crux::LlvmApi& api, bool optimize) {
    const std::string level = optimize ? "O2" : "O0";
    LLVMContextRef context = api.LLVMContextCreate();
    LLVMModuleRef module = api.LLVMModuleCreateWithNameInContext("smoke", context);
    LLVMTypeRef i32 = api.LLVMInt32TypeInContext(context);
    LLVMValueRef function =
        api.LLVMAddFunction(module, "main", api.LLVMFunctionType(i32, nullptr, 0, 0));
    LLVMBuilderRef builder = api.LLVMCreateBuilderInContext(context);
    api.LLVMPositionBuilderAtEnd(builder,
                                 api.LLVMAppendBasicBlockInContext(context, function, "entry"));
    api.LLVMBuildRet(builder, api.LLVMConstInt(i32, 42, 0));
    api.LLVMDisposeBuilder(builder);
    const crux::EmitResult emitted =
        crux::emit_object(module, {crux::host_target().llvm_triple, optimize, true});
    api.LLVMDisposeModule(module);
    api.LLVMContextDispose(context);
    require(emitted.error.empty(), level + " emit_object: " + emitted.error);
#ifdef _WIN32
    const std::string_view magic("\x64\x86", 2); // COFF IMAGE_FILE_MACHINE_AMD64
    const char* const executable_suffix = ".exe";
#else
    const std::string_view magic("\x7f"
                                 "ELF",
                                 4);
    const char* const executable_suffix = "";
#endif
    require(std::string_view(emitted.object).starts_with(magic), level + " object magic");
    const std::filesystem::path directory =
        crux::executable_path().parent_path() / "llvm-smoke-out";
    std::filesystem::create_directories(directory);
    const std::filesystem::path object = directory / ("main-" + level + ".o");
    const std::filesystem::path program = directory / ("main-" + level + executable_suffix);
    std::filesystem::remove(program);
    crux::write_file(object, emitted.object);
    const int linked = crux::process(
        crux::link_command({object.string()}, program, directory / ("link-" + level + ".rsp")));
    require(linked == 0, level + " link exit " + std::to_string(linked));
    const int status = crux::process({program.string()});
    require(status == 42, level + " program exit " + std::to_string(status) + ", want 42");
}
// 6c D-C40: the per-function section scheme follows the triple's object format. Emits a module
// with one defined function for each format, x86_64 and (H7.0b) aarch64: a Mach-O triple must not
// take the ELF `.text.<fn>` branch (fatal "segment,section" error).
void emit_each_object_format(const crux::LlvmApi& api) {
    require(crux::object_format("x86_64-pc-windows-msvc") == crux::ObjectFormat::coff, "msvc");
    require(crux::object_format("x86_64-w64-windows-gnu") == crux::ObjectFormat::coff, "mingw");
    require(crux::object_format("x86_64-unknown-linux-gnu") == crux::ObjectFormat::elf, "linux");
    require(crux::object_format("x86_64-apple-darwin") == crux::ObjectFormat::mach_o, "darwin");
    require(crux::object_format("arm64-apple-darwin") == crux::ObjectFormat::mach_o, "arm64");
    require(crux::object_format("x86_64-apple-macosx14.0") == crux::ObjectFormat::mach_o, "macosx");
    require(crux::object_format("x86_64-pc-windows-elf") == crux::ObjectFormat::elf, "win elf");
    require(crux::object_format("x86_64-windowsx-linux-gnu") == crux::ObjectFormat::elf,
            "component match");
    struct Case {
        const char* triple;
        std::string_view magic, section;
    };
    const Case cases[] = {
        {"x86_64-pc-windows-msvc", std::string_view("\x64\x86", 2), ""},
        {"x86_64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"x86_64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        // H7.0b: COFF machine 0xAA64, ELF (e_machine checked by the cruxc ctest), Mach-O arm64.
        {"aarch64-pc-windows-msvc", std::string_view("\x64\xaa", 2), ""},
        {"aarch64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"arm64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        {"riscv64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
    };
    for (const Case& item : cases) {
        LLVMContextRef context = api.LLVMContextCreate();
        LLVMModuleRef module = api.LLVMModuleCreateWithNameInContext("format", context);
        LLVMTypeRef i32 = api.LLVMInt32TypeInContext(context);
        LLVMValueRef function =
            api.LLVMAddFunction(module, "smoke_fn", api.LLVMFunctionType(i32, nullptr, 0, 0));
        LLVMBuilderRef builder = api.LLVMCreateBuilderInContext(context);
        api.LLVMPositionBuilderAtEnd(builder,
                                     api.LLVMAppendBasicBlockInContext(context, function, "entry"));
        api.LLVMBuildRet(builder, api.LLVMConstInt(i32, 7, 0));
        api.LLVMDisposeBuilder(builder);
        crux::EmitOptions options{item.triple, false, true};
        options.cpu = std::string_view(item.triple).starts_with("x86_64") ? "x86-64" : "generic";
        const crux::EmitResult emitted = crux::emit_object(module, options);
        api.LLVMDisposeModule(module);
        api.LLVMContextDispose(context);
        const std::string label = item.triple;
        require(emitted.error.empty(), label + " emit_object: " + emitted.error);
        require(std::string_view(emitted.object).starts_with(item.magic), label + " object magic");
        require(item.section.empty() || emitted.object.find(item.section) != std::string::npos,
                label + " lacks section " + std::string(item.section));
    }
}
// `--emit IN.ll OUT.o O0|O2`: parses a textual module and writes emit_object's host object.
int emit_tool(const char* input, const char* output, std::string_view level) {
    require(level == "O0" || level == "O2", "level must be O0 or O2");
    const crux::LlvmApi& api = crux::llvm_api();
    LLVMMemoryBufferRef buffer = nullptr;
    char* message = nullptr;
    if (api.LLVMCreateMemoryBufferWithContentsOfFile(input, &buffer, &message)) {
        const std::string text = message ? message : "unknown error";
        api.LLVMDisposeMessage(message);
        throw std::runtime_error("cannot read " + std::string(input) + ": " + text);
    }
    LLVMContextRef context = api.LLVMContextCreate();
    LLVMModuleRef module = nullptr;
    // Takes ownership of the buffer, success or not.
    if (api.LLVMParseIRInContext(context, buffer, &module, &message)) {
        const std::string text = message ? message : "unknown error";
        api.LLVMDisposeMessage(message);
        api.LLVMContextDispose(context);
        throw std::runtime_error("cannot parse " + std::string(input) + ": " + text);
    }
    const crux::EmitResult emitted =
        crux::emit_object(module, {crux::host_target().llvm_triple, level == "O2", true});
    api.LLVMDisposeModule(module);
    api.LLVMContextDispose(context);
    require(emitted.error.empty(), "emit_object: " + emitted.error);
    crux::write_file(output, emitted.object);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::strcmp(argv[1], "--emit") == 0) {
            return emit_tool(argv[2], argv[3], argv[4]);
        }
        require(argc == 1, "usage: crux-llvm-smoke [--emit IN.ll OUT.o O0|O2]");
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
        // Never a loader search or a working-directory lookup: a bare name and a relative path
        // are refused before any load, even when the bare name would resolve.
        const std::filesystem::path configured = CRUX_LLVM_LIBRARY;
        for (const auto& relative :
             {configured.filename(), std::filesystem::path("lib") / configured.filename()}) {
            const std::string refused = crux::load_llvm_api(relative, other);
            require(refused.find("not absolute") != std::string::npos,
                    "relative path " + relative.string() + ": '" + refused + "'");
            require(other.LLVMGetVersion == nullptr, "relative path bound a table");
        }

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

        emit_link_run(api, false);
        emit_link_run(api, true);
        emit_each_object_format(api);
        // A triple with no initialized target is refused before any target-machine call.
        LLVMContextRef other_context = api.LLVMContextCreate();
        LLVMModuleRef other_module = api.LLVMModuleCreateWithNameInContext("other", other_context);
        const crux::EmitResult refused =
            crux::emit_object(other_module, {"mips64-unknown-linux-gnu", false, true});
        api.LLVMDisposeModule(other_module);
        api.LLVMContextDispose(other_context);
        require(refused.object.empty() &&
                    refused.error == "no LLVM target for mips64-unknown-linux-gnu",
                "unbound arch triple: '" + refused.error + "'");
        // H4.6 (h4-4 review): `--icf=none` follows linked sanitizer runtimes only; a set with no
        // captured runtime adds nothing (the base `--icf=safe` stays). Present exactly when a
        // runtime is linked and the base links with `--icf=safe`.
        static const char* const base[] = {CRUX_LINK_ARGUMENTS nullptr};
        const bool safe_icf = std::any_of(std::begin(base), std::end(base) - 1, [](const char* a) {
            return std::string_view(a) == "--icf=safe";
        });
        for (const std::string_view set : {"", "bogus", "address", "fuzzer", "thread"}) {
            const auto extra = crux::sanitizer_link_arguments(set);
            const bool icf_none = std::ranges::find(extra, "--icf=none") != extra.end();
            const bool runtime =
                std::ranges::any_of(extra, [](const std::string& a) { return a != "--icf=none"; });
            require(icf_none == (runtime && safe_icf),
                    "sanitizer set '" + std::string(set) + "': --icf=none " +
                        (icf_none ? "present" : "absent") + ", runtime " +
                        (runtime ? "linked" : "none"));
        }
        std::puts("llvm-smoke ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-smoke: %s\n", error.what());
        return 1;
    }
}
