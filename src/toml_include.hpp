#pragma once
// toml++ through one include. A reached toml++ internal assert (Debug only: toml++ drops them
// under NDEBUG) prints one line and exits at once with status 70. The default CRT assert opens a
// modal dialog on Windows and the process hangs, which an untrusted crux.toml / crux.lock must
// never be able to cause; a fail-fast exit keeps such a parser bug visible in tests instead.

#include <cstdio>
#include <cstdlib>

[[noreturn]] inline void crux_toml_assert_failed(const char* expr, const char* file,
                                                 int line) noexcept {
    std::fprintf(stderr, "internal error: toml++ assertion failed: %s (%s:%d)\n", expr, file, line);
    std::fflush(stderr);
#ifdef CRUX_TOML_ASSERT_ABORT
    std::abort(); // CRUX_FUZZ builds: libFuzzer saves the input only on a signal
#else
    std::_Exit(70);
#endif
}

#ifndef TOML_ASSERT
#define TOML_ASSERT(expr)                                                                          \
    ((expr) ? static_cast<void>(0) : crux_toml_assert_failed(#expr, __FILE__, __LINE__))
#endif

#include <toml.hpp>
