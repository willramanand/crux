// The panic runtime objects embedded in cruxc (src/runtime_embed.cpp): present for every
// native target profile, absent for the analysis-only ones, well-formed host objects that
// define the runtime entry points, and built per optimization level x resource tracing.
#include "runtime_embed.hpp"

#include "crux.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
unsigned byte(std::string_view bytes, size_t at) {
    return static_cast<unsigned char>(bytes[at]);
}
void require_host_object(std::string_view object, const std::string& name) {
    const auto& host = crux::host_target();
    if (std::string_view(host.os) == "windows") {
        // COFF header: Machine = IMAGE_FILE_MACHINE_AMD64 (0x8664), little-endian.
        require(object.size() > 20 && byte(object, 0) == 0x64 && byte(object, 1) == 0x86,
                name + ": expected an x86-64 COFF object");
    } else {
        // ELF64, little-endian, relocatable (ET_REL = 1), e_machine = EM_X86_64 (62).
        require(object.size() > 64 &&
                    object.substr(0, 4) == "\x7f"
                                           "ELF" &&
                    byte(object, 4) == 2 && byte(object, 5) == 1 && byte(object, 16) == 1 &&
                    byte(object, 18) == 62,
                name + ": expected an x86-64 ELF relocatable object");
    }
    for (const char* symbol :
         {"crux_panic", "crux_allocate", "crux_deallocate", "crux_note_drop"}) {
        require(object.find(symbol) != std::string_view::npos,
                name + ": missing runtime symbol " + symbol);
    }
}
// The names in an ar archive's first linker member ("/": big-endian count, count member
// offsets, then NUL-terminated names). GNU and COFF archives share this layout; a symbol
// listed there is defined by some member, so the linker resolves it from the archive.
std::vector<std::string> archive_symbols(std::string_view archive, const std::string& name) {
    require(archive.substr(0, 8) == "!<arch>\n", name + ": int128 helpers are no archive");
    require(archive.size() >= 68 && archive.substr(8, 2) == "/ ",
            name + ": int128 archive has no symbol table");
    const size_t size = std::stoul(std::string(archive.substr(8 + 48, 10)));
    const auto table = archive.substr(68, size);
    require(table.size() == size && size >= 4, name + ": int128 symbol table truncated");
    const size_t count =
        (byte(table, 0) << 24) | (byte(table, 1) << 16) | (byte(table, 2) << 8) | byte(table, 3);
    require(4 + count * 4 <= size, name + ": int128 symbol table count out of range");
    std::vector<std::string> names;
    size_t at = 4 + count * 4;
    for (size_t i = 0; i < count; ++i) {
        const size_t end = table.find('\0', at);
        require(end != std::string_view::npos, name + ": int128 symbol name unterminated");
        names.emplace_back(table.substr(at, end - at));
        at = end + 1;
    }
    return names;
}
void run() {
    using namespace crux;
    size_t native = 0;
    for (const auto& target : target_descriptions()) {
        const std::string name = target.name;
        std::vector<std::string_view> variants;
        for (bool optimized : {false, true}) {
            for (bool trace : {false, true}) {
                variants.push_back(embedded_runtime(target.llvm_triple, optimized, trace));
            }
        }
        if (!native_target_available(target)) {
            // Analysis-only profiles (check) never reach a link: nothing is embedded for them,
            // and cruxc refuses to build them before looking (E0901).
            for (auto variant : variants) {
                require(variant.empty(), name + ": analysis-only profile has an embedded runtime");
            }
            continue;
        }
        ++native;
        require(embedded_runtime_triple() == target.llvm_triple,
                name + ": embedded runtime built for another triple");
        // R1d step 2 (D531): the int128 helper archive, with every measured helper symbol.
        const auto int128 = embedded_int128(target.llvm_triple);
        const auto defined = archive_symbols(int128, name);
        for (const char* symbol :
             {"__divti3", "__modti3", "__udivti3", "__umodti3", "__udivmodti4", "__clzti2",
              "__fixdfti", "__fixsfti", "__fixunsdfti", "__fixunssfti", "__floattidf",
              "__floattisf", "__floatuntidf", "__floatuntisf"}) {
            require(std::find(defined.begin(), defined.end(), symbol) != defined.end(),
                    name + ": int128 archive symbol table lacks " + symbol);
        }
        const char* labels[] = {"O0", "O0 trace", "O2", "O2 trace"};
        for (size_t i = 0; i < variants.size(); ++i) {
            const auto label = name + " " + labels[i];
            require_host_object(variants[i], label);
            // The tracing variants print allocation events; the plain ones carry no such code.
            const bool traced = variants[i].find("crux.alloc %llu") != std::string_view::npos;
            require(traced == (i % 2 == 1), label + ": resource tracing variant mismatch");
            // runtime/panic.c records the optimization level clang actually used and the
            // tracing switch: catches O0/O2 (or trace) objects embedded under the wrong slot.
            std::string marker = "crux-runtime-variant opt=";
            marker += (i >= 2 ? "O2" : "O0");
            marker += " trace=";
            marker += (i % 2 ? "1" : "0");
            std::string missing = label + ": missing variant marker '";
            missing += marker;
            missing += '\'';
            require(variants[i].find(marker) != std::string_view::npos, missing);
            for (size_t j = 0; j < i; ++j) {
                require(variants[i] != variants[j],
                        label + " and " + labels[j] + ": variants must differ");
            }
        }
        // D883: Linux hosts embed TSan-instrumented twins; elsewhere a TSan request gets the
        // plain object.
        for (size_t i = 0; i < variants.size(); ++i) {
            const auto tsan = embedded_runtime(target.llvm_triple, i >= 2, i % 2 == 1, false, true);
            const auto label = name + " " + labels[i] + " tsan";
            if (!embedded_runtime_has_tsan()) {
                require(tsan == variants[i], label + ": no TSan objects, want the plain one");
                continue;
            }
            require_host_object(tsan, label);
            require(tsan.find("__tsan_func_entry") != std::string_view::npos,
                    label + ": not TSan-instrumented");
            require(variants[i].find("__tsan_func_entry") == std::string_view::npos,
                    label + ": plain variant is TSan-instrumented");
        }
    }
    // Exactly the host profile builds natively (target.cpp); a host without a native backend
    // embeds nothing at all.
    require(native == (embedded_runtime_triple().empty() ? 0u : 1u),
            "one native profile per embedded runtime");
    require(embedded_runtime("", false, false).empty(), "empty triple has no runtime");
    require(embedded_int128("x86_64-unknown-freebsd").empty(), "unknown triple has no helpers");
    require(embedded_runtime("x86_64-unknown-freebsd", true, false).empty(),
            "unknown triple has no runtime");
}
} // namespace

int main() {
    try {
        run();
        std::puts("runtime embed tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "runtime embed test failed: %s\n", error.what());
        return 1;
    }
}
