#include "crash.hpp"

#include "progress.hpp"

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
// Set once by the first fault (crash or LLVM fatal error) of the process: that thread writes the
// report and ends the process; any later one parks (P1c 13: CGUs fault on worker threads).
std::atomic<bool> claimed{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "the crash handlers claim the report from a signal handler");
using CrashCleanupHook = void (*)() noexcept;
std::atomic<CrashCleanupHook> crash_cleanup_hook{nullptr};
static_assert(std::atomic<CrashCleanupHook>::is_always_lock_free,
              "the crash handlers read the cleanup hook from a signal handler");
// Whether the calling thread is under the active guard (its constructor's thread, or inside a
// ThreadScope). Read by the handlers: static TLS on POSIX (initial-exec, no lazy allocation in a
// signal handler).
#ifdef _WIN32
thread_local bool guarded = false;
#else
[[gnu::tls_model("initial-exec")]] thread_local bool guarded = false;
#endif
// Whether the calling thread claimed the report (claim_report): a fault while it writes the
// report re-enters a handler on this thread, which must end the process, not park.
#ifdef _WIN32
thread_local bool reporting = false;
#else
[[gnu::tls_model("initial-exec")]] thread_local bool reporting = false;
#endif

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
    if (const auto hook = crash_cleanup_hook.load(std::memory_order_acquire)) {
        hook();
    }
#ifdef _WIN32
    // No DLL detach or CRT teardown: the process state is not trusted after a fault.
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
#endif
    _exit(status);
}
// The first caller returns and writes the report; every later one on another thread waits here
// for the first to end the process. A later one on the reporting thread (the report itself
// faulted) would wait for itself forever: it ends the process instead, the report as far as it
// got. Async-signal safe: one lock-free exchange, then pause / Sleep.
void claim_report() {
    if (reporting) {
        static const char note[] = "\ncruxc: internal compiler error: crashed while reporting\n";
        write_all(2, note, sizeof note - 1);
        end_process(crash_exit_code);
    }
    if (!claimed.exchange(true)) {
        reporting = true;
        return;
    }
    for (;;) {
#ifdef _WIN32
        Sleep(INFINITE);
#else
        pause();
#endif
    }
}
void write_crash() {
    claim_report();
    // The report starts on a clean line, not after a half-drawn progress line.
    progress::clear_after_fault();
    if (const auto* envelope = active.load()) {
        write_all(envelope->fd, envelope->crash.data(), envelope->crash.size());
    } else {
        static const char fallback[] = "cruxc: internal compiler error: compiler crashed\n";
        write_all(2, fallback, sizeof fallback - 1);
    }
}

#ifdef _WIN32
LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS* /*exception*/) {
    if (!guarded) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    write_crash();
    end_process(crash_exit_code);
}
// abort() in cruxc's own CRT (std::terminate, a CRT check, a failed assert) raises SIGABRT before
// it fast-fails; the fast fail itself bypasses every exception filter. Outside the guard the
// handler returns and abort() goes on to end the process (status 3).
void on_abort(int /*signal*/) {
    if (!guarded) {
        return;
    }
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
// Outside the guard: the default action, re-raised (pending while the handler runs, delivered on
// return; a hardware fault re-executes and takes it at once).
void on_signal(int signal) {
    if (!guarded) {
        struct sigaction fallback{};
        fallback.sa_handler = SIG_DFL;
        sigemptyset(&fallback.sa_mask);
        sigaction(signal, &fallback, nullptr);
        raise(signal);
        return;
    }
    write_crash();
    end_process(crash_exit_code);
}
// The calling thread's alternate signal stack (room for the handlers after a stack overflow):
// `memory` holds it, `old_stack` gets the previous one. False if sigaltstack refused it.
bool install_alternate_stack(std::vector<char>& memory, stack_t& old_stack) {
    memory.resize(alternate_stack_size);
    stack_t stack{};
    stack.ss_sp = memory.data();
    stack.ss_size = memory.size();
    return sigaltstack(&stack, &old_stack) == 0;
}
#endif
} // namespace

struct CrashGuard::Saved {
    const CrashEnvelope* previous = nullptr;
    bool guarded = false;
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
    saved->stack_set = install_alternate_stack(saved->stack, saved->old_stack);
    struct sigaction action{};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    for (size_t i = 0; i < crash_signal_count; ++i) {
        sigaction(crash_signals[i], &action, &saved->old_actions[i]);
    }
#endif
    saved->guarded = guarded;
    guarded = true;
}
CrashGuard::~CrashGuard() {
    guarded = saved->guarded;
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

#ifndef _WIN32
struct CrashGuard::ThreadScope::Stack {
    std::vector<char> memory;
    stack_t old_stack{};
    bool set = false;
    bool guarded = false;
};
CrashGuard::ThreadScope::ThreadScope() : stack(std::make_unique<Stack>()) {
    stack->set = install_alternate_stack(stack->memory, stack->old_stack);
    stack->guarded = guarded;
    guarded = true;
}
CrashGuard::ThreadScope::~ThreadScope() {
    guarded = stack->guarded;
    if (stack->set) {
        sigaltstack(&stack->old_stack, nullptr);
    }
}
#else
// Windows: the unhandled-exception filter and the SIGABRT handler already run on the faulting
// thread's own stack; only the thread's membership changes.
CrashGuard::ThreadScope::ThreadScope() : previous(guarded) {
    guarded = true;
}
CrashGuard::ThreadScope::~ThreadScope() {
    guarded = previous;
}
#endif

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
    // A fault already reporting on another thread wins (this thread parks).
    claim_report();
    progress::clear_after_fault();
    const auto* envelope = active.load();
    int fd = envelope ? envelope->fd : 2;
    if (envelope) {
        write_all(fd, envelope->fatal_prefix.data(), envelope->fatal_prefix.size());
        if (envelope->refault_for_test) {
            raise_crash_for_test();
        }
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
void set_crash_cleanup_hook(void (*hook)() noexcept) noexcept {
    crash_cleanup_hook.store(hook, std::memory_order_release);
}
} // namespace crux
