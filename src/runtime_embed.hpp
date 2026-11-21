#pragma once
#include <string_view>

namespace crux {
// The panic runtime (runtime/panic.c) precompiled at compiler build time for the host target,
// one object per optimization level x resource tracing x ASan (CMakeLists.txt, crux_runtime).
// Returns the object's bytes, or an empty view when this compiler embeds no runtime for
// `llvm_triple` (cross targets, or a host without a native backend).
std::string_view embedded_runtime(std::string_view llvm_triple, bool optimized,
                                  bool trace_resources, bool address_sanitizer = false);
// The triple the embedded objects were built for; empty when there are none.
std::string_view embedded_runtime_triple();
// H1.3b: runtime/debug/crux.natvis as shipped (the fixed views; D500).
std::string_view embedded_natvis();
} // namespace crux
