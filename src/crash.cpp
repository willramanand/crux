#include "crash.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace crux {
namespace {
// The active guard's envelope; read by the handlers only. Atomic (lock-free, so a signal handler
// may load it) so a handler never sees a torn or reordered pointer while a guard is entered or
// left.
std::atomic<const CrashEnvelope*> active{nullptr};
static_assert(std::atomic<const CrashEnvelope*>::is_always_lock_free,
              "the crash handlers read the active envelope from a signal handler");

// Writes all of `size` bytes to `fd`, ignoring failure (nothing better can be done). Async-signal
// safe: WriteFile / write only.
void write_all(int fd, const char* data, size_t size) {
#ifdef _WIN32
    auto handle = GetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    while (size > 0) {
        DWORD written = 0;
        const auto chunk = static_cast<DWORD>(size > 0x10000000 ? 0x10000000 : size);
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE ||
            !WriteFile(handle, data, chunk, &written, nullptr) || written == 0) {
            return;
        }
        data += written;
        size -= written;
    }
#else
    while (size > 0) {
        const auto written = ::write(fd, data, size);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return;
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
#endif
}
void write_to_fd(void* fd, const char* data, size_t size) {
    write_all(*static_cast<const int*>(fd), data, size);
}
[[noreturn]] void end_process(int status) {
#ifdef _WIN32
    // No DLL detach or CRT teardown: the process state is not trusted after a fault.
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
#endif
    _exit(status);
}
void write_crash() {
    if (const auto* envelope = active.load()) {
        write_all(envelope->fd, envelope->crash.data(), envelope->crash.size());
    } else {
        static const char fallback[] = "cruxc: internal compiler error: compiler crashed\n";
        write_all(2, fallback, sizeof fallback - 1);
    }
}

#ifdef _WIN32
LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS* /*exception*/) {
    write_crash();
    end_process(crash_exit_code);
}
// abort() in cruxc's own CRT (std::terminate, a CRT check, a failed assert) raises SIGABRT before
// it fast-fails; the fast fail itself bypasses every exception filter.
void on_abort(int /*signal*/) {
    write_crash();
    end_process(crash_exit_code);
}
constexpr unsigned abort_behavior_mask = _WRITE_ABORT_MSG | _CALL_REPORTFAULT;
#else
constexpr int crash_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr size_t crash_signal_count = sizeof crash_signals / sizeof crash_signals[0];
// Room for the handler (write + _exit) even after a stack overflow; MINSIGSTKSZ is not a
// constant on every libc.
constexpr size_t alternate_stack_size = size_t{64} * 1024;
void on_signal(int /*signal*/) {
    write_crash();
    end_process(crash_exit_code);
}
#endif
} // namespace

struct CrashGuard::Saved {
    const CrashEnvelope* previous = nullptr;
#ifdef _WIN32
    LPTOP_LEVEL_EXCEPTION_FILTER filter = nullptr;
    _crt_signal_t abort_handler = SIG_DFL;
    unsigned abort_behavior = 0;
#else
    std::vector<char> stack;
    stack_t old_stack{};
    bool stack_set = false;
    struct sigaction old_actions[crash_signal_count]{};
#endif
};

CrashGuard::CrashGuard(CrashEnvelope envelope)
    : envelope(std::move(envelope)), saved(std::make_unique<Saved>()) {
    // Anything already buffered goes out before the handlers may write past the buffers.
    std::cout.flush();
    std::cerr.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    saved->previous = active.exchange(&this->envelope);
#ifdef _WIN32
    saved->filter = SetUnhandledExceptionFilter(on_unhandled_exception);
    saved->abort_handler = std::signal(SIGABRT, on_abort);
    // No "abort() has been called" report (a dialog in Debug builds) before the handler runs.
    saved->abort_behavior = _set_abort_behavior(0, abort_behavior_mask);
#else
    saved->stack.resize(alternate_stack_size);
    stack_t stack{};
    stack.ss_sp = saved->stack.data();
    stack.ss_size = saved->stack.size();
    saved->stack_set = sigaltstack(&stack, &saved->old_stack) == 0;
    struct sigaction action{};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    for (size_t i = 0; i < crash_signal_count; ++i) {
        sigaction(crash_signals[i], &action, &saved->old_actions[i]);
    }
#endif
}
CrashGuard::~CrashGuard() {
#ifdef _WIN32
    _set_abort_behavior(saved->abort_behavior, abort_behavior_mask);
    std::signal(SIGABRT, saved->abort_handler == SIG_ERR ? SIG_DFL : saved->abort_handler);
    SetUnhandledExceptionFilter(saved->filter);
#else
    for (size_t i = 0; i < crash_signal_count; ++i) {
        sigaction(crash_signals[i], &saved->old_actions[i], nullptr);
    }
    if (saved->stack_set) {
        sigaltstack(&saved->old_stack, nullptr);
    }
#endif
    active.store(saved->previous);
}

void escape_fatal_reason(const char* reason, bool json, FatalReasonWriter write, void* context) {
    // Fixed buffer, flushed when full: no allocation, so an LLVM fatal error raised while the
    // heap is unusable still gets its report.
    char buffer[256];
    size_t used = 0;
    const auto put = [&](const char* data, size_t size) {
        if (used + size > sizeof buffer) {
            write(context, buffer, used);
            used = 0;
        }
        for (size_t i = 0; i < size; ++i) {
            buffer[used++] = data[i];
        }
    };
    static const char hex[] = "0123456789abcdef";
    for (const char* at = reason ? reason : ""; *at; ++at) {
        const auto byte = static_cast<unsigned char>(*at);
        if (byte > 0x7e) {
            // Not printable ASCII: JSON output stays valid UTF-8 whatever LLVM wrote.
            put("?", 1);
        } else if (!json) {
            put(byte < 0x20 ? "?" : at, 1);
        } else if (byte == '"') {
            put("\\\"", 2);
        } else if (byte == '\\') {
            put("\\\\", 2);
        } else if (byte == '\n') {
            put("\\n", 2);
        } else if (byte == '\r') {
            put("\\r", 2);
        } else if (byte == '\t') {
            put("\\t", 2);
        } else if (byte < 0x20) {
            const char escaped[] = {'\\', 'u', '0', '0', hex[byte >> 4], hex[byte & 15]};
            put(escaped, sizeof escaped);
        } else {
            put(at, 1);
        }
    }
    if (used > 0) {
        write(context, buffer, used);
    }
}

void crash_fatal_error(const char* reason) noexcept {
    // Called from report_fatal_error in ordinary context, but LLVM may hold its own locks or have
    // run out of memory: nothing here allocates; the envelope was formatted before the guard.
    const auto* envelope = active.load();
    int fd = envelope ? envelope->fd : 2;
    if (envelope) {
        write_all(fd, envelope->fatal_prefix.data(), envelope->fatal_prefix.size());
    } else {
        static const char prefix[] = "cruxc: LLVM fatal error: ";
        write_all(fd, prefix, sizeof prefix - 1);
    }
    escape_fatal_reason(reason, envelope && envelope->json, write_to_fd, &fd);
    if (envelope) {
        write_all(fd, envelope->fatal_suffix.data(), envelope->fatal_suffix.size());
    } else {
        write_all(fd, "\n", 1);
    }
    end_process(fatal_exit_code);
}

void raise_crash_for_test() {
#ifdef _WIN32
    RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
#else
    std::raise(SIGSEGV);
#endif
}
void abort_for_test() {
    std::abort();
}
} // namespace crux
