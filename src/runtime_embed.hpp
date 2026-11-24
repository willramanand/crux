#pragma once
#include <string_view>

namespace crux {
// The panic runtime (runtime/panic.c) precompiled at compiler build time for the host target,
// one object per optimization level x resource tracing x ASan (CMakeLists.txt, crux_runtime);
// Linux hosts also embed TSan objects (D883; elsewhere `thread_sanitizer` gets the plain one).
// Returns the object's bytes, or an empty view when this compiler embeds no runtime for
// `llvm_triple` (cross targets, or a host without a native backend).
std::string_view embedded_runtime(std::string_view llvm_triple, bool optimized,
                                  bool trace_resources, bool address_sanitizer = false,
                                  bool thread_sanitizer = false);
// True when this compiler embeds TSan-instrumented runtime objects (Linux hosts).
bool embedded_runtime_has_tsan();
// R1d step 2 (int128.md D45, D531): the 128-bit libcall helpers (vendored compiler-rt builtins,
// third_party/compiler-rt) as one archive for `llvm_triple`, linked into every program; members
// load only when referenced. Empty view when nothing is embedded for that triple.
std::string_view embedded_int128(std::string_view llvm_triple);
// The triple the embedded objects were built for; empty when there are none.
std::string_view embedded_runtime_triple();
// H1.3b: runtime/debug/crux.natvis as shipped (the fixed views; D500).
std::string_view embedded_natvis();
} // namespace crux
