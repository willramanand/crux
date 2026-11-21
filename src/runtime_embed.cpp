#include "runtime_embed.hpp"

namespace crux {
namespace {
#include "natvis.inc"
#include "runtime_objects.inc"

#ifdef CRUX_RUNTIME_TRIPLE
template <size_t N> std::string_view bytes(const unsigned char (&object)[N]) {
    return {reinterpret_cast<const char*>(object), N};
}
#endif
} // namespace

std::string_view embedded_natvis() {
    return {reinterpret_cast<const char*>(natvis_text), sizeof(natvis_text)};
}

std::string_view embedded_runtime_triple() {
#ifdef CRUX_RUNTIME_TRIPLE
    return CRUX_RUNTIME_TRIPLE;
#else
    return {};
#endif
}

std::string_view embedded_int128(std::string_view llvm_triple) {
#ifdef CRUX_RUNTIME_TRIPLE
    if (llvm_triple != CRUX_RUNTIME_TRIPLE) {
        return {};
    }
    return bytes(runtime_int128);
#else
    (void)llvm_triple;
    return {};
#endif
}

std::string_view embedded_runtime(std::string_view llvm_triple, bool optimized,
                                  bool trace_resources, bool address_sanitizer) {
#ifdef CRUX_RUNTIME_TRIPLE
    if (llvm_triple != CRUX_RUNTIME_TRIPLE) {
        return {};
    }
    if (address_sanitizer) {
        if (optimized) {
            return trace_resources ? bytes(runtime_o2_trace_asan) : bytes(runtime_o2_asan);
        }
        return trace_resources ? bytes(runtime_o0_trace_asan) : bytes(runtime_o0_asan);
    }
    if (optimized) {
        return trace_resources ? bytes(runtime_o2_trace) : bytes(runtime_o2);
    }
    return trace_resources ? bytes(runtime_o0_trace) : bytes(runtime_o0);
#else
    (void)llvm_triple;
    (void)optimized;
    (void)trace_resources;
    (void)address_sanitizer;
    return {};
#endif
}
} // namespace crux
