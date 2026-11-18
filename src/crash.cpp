#include "crash.hpp"

#include "crux.hpp"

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
// The active guard's envelope; read by the handlers only.
const CrashEnvelope* active = nullptr;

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
[[noreturn]] void end_process(int status) {
#ifdef _WIN32
    // No DLL detach or CRT teardown: the process state is not trusted after a fault.
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
#endif
    _exit(status);
}
void write_crash() {
    if (active) {
        write_all(active->fd, active->crash.data(), active->crash.size());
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
    saved->previous = active;
    active = &this->envelope;
#ifdef _WIN32
    saved->filter = SetUnhandledExceptionFilter(on_unhandled_exception);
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
    SetUnhandledExceptionFilter(saved->filter);
#else
    for (size_t i = 0; i < crash_signal_count; ++i) {
        sigaction(crash_signals[i], &saved->old_actions[i], nullptr);
    }
    if (saved->stack_set) {
        sigaltstack(&saved->old_stack, nullptr);
    }
#endif
    active = saved->previous;
}

void crash_fatal_error(const char* reason) {
    // An ordinary call from report_fatal_error, not a signal: formatting the reason is safe.
    std::string text = reason ? reason : "";
    if (active && active->json) {
        text = json_string(text);
        text = text.substr(1, text.size() - 2);
    } else {
        for (auto& c : text) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte > 0x7e) {
                c = '?';
            }
        }
    }
    if (active) {
        text = active->fatal_prefix + text + active->fatal_suffix;
        write_all(active->fd, text.data(), text.size());
    } else {
        text = "cruxc: LLVM fatal error: " + text + "\n";
        write_all(2, text.data(), text.size());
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
} // namespace crux
