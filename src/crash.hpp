// In-process containment of LLVM failures during code generation (fast-builds P1b D24). An LLVM
// fatal error (report_fatal_error) or a hardware fault while lowering or emitting the object
// would otherwise kill cruxc with no diagnostic (or a host crash dialog / signal exit). Inside a
// CrashGuard both end the process with an E9001 report written from a buffer formatted before the
// guarded region started, so the handlers do no formatting, allocation or locking of their own.
#pragma once

#include <cstddef>
#include <memory>
#include <string>

namespace crux {
// What a fault writes instead of the normal diagnostics output.
struct CrashEnvelope {
    // 1 (stdout, --format json) or 2 (stderr, human diagnostics).
    int fd = 2;
    // The whole report for a crash (hardware fault, abort).
    std::string crash;
    // The report around an LLVM fatal-error reason: fatal_prefix + reason + fatal_suffix.
    std::string fatal_prefix, fatal_suffix;
    // The reason is written as the body of a JSON string (escaped), else with bytes outside
    // printable ASCII replaced by '?'.
    bool json = false;
    // Test-only (CRUX_INTERNAL_IR_FAULT=llvm-fatal-refault): crash_fatal_error faults after its
    // prefix, as if writing the report crashed.
    bool refault_for_test = false;
};
// Exit status after a crash report (EX_SOFTWARE): an ordinary exit, never an exception or signal
// status, so callers and test harnesses see a failed compile, not a crashed host.
constexpr int crash_exit_code = 70;
// Exit status after an LLVM fatal-error report (LLVM's own fatal exit status).
constexpr int fatal_exit_code = 1;

// RAII: from construction to destruction a hardware fault or abort() (Windows: an unhandled SEH
// exception or SIGABRT from cruxc's CRT, with the abort message / fault report switched off; POSIX:
// SIGSEGV / SIGBUS / SIGILL / SIGFPE / SIGABRT, handled on an alternate signal stack) writes
// `envelope.crash` and exits with crash_exit_code. crash_fatal_error writes the fatal envelope.
// Flushes stdout / stderr on entry; restores the previous handlers (and alternate stack) on exit.
// One guard at a time per process. Only threads inside the guard are covered: the thread that
// constructed it and threads inside a ThreadScope. A fault on any other thread takes the
// default action (POSIX: the signal's default; Windows: the next exception filter). The first
// fault of the process reports and exits; a fault racing it on another thread parks that
// thread until the process ends, so exactly one report is written. A fault on the reporting
// thread itself (the report crashed) ends the process at once with crash_exit_code.
class CrashGuard {
  public:
    explicit CrashGuard(CrashEnvelope envelope);
    ~CrashGuard();
    CrashGuard(const CrashGuard&) = delete;
    CrashGuard& operator=(const CrashGuard&) = delete;
    CrashGuard(CrashGuard&&) = delete;
    CrashGuard& operator=(CrashGuard&&) = delete;

    // RAII, on a worker thread while a CrashGuard is active on another thread (P1c 13): puts
    // the calling thread under the guard. POSIX: installs a per-thread alternate signal stack
    // (signal stacks are per thread, handlers per process), restored on exit.
    class ThreadScope {
      public:
        ThreadScope();
        ~ThreadScope();
        ThreadScope(const ThreadScope&) = delete;
        ThreadScope& operator=(const ThreadScope&) = delete;
        ThreadScope(ThreadScope&&) = delete;
        ThreadScope& operator=(ThreadScope&&) = delete;

      private:
#ifdef _WIN32
        bool previous = false;
#else
        struct Stack;
        std::unique_ptr<Stack> stack;
#endif
    };

  private:
    CrashEnvelope envelope;
    struct Saved;
    std::unique_ptr<Saved> saved;
};
// LLVMFatalErrorHandler (installed by LlvmFatalScope, codegen/emit.hpp): writes the active
// guard's fatal envelope around `reason` and exits with fatal_exit_code. Without a guard it
// writes "cruxc: LLVM fatal error: <reason>" to stderr. Never returns: LLVM would abort() after
// a returning handler. Allocation-free: the reason is escaped through a fixed buffer.
[[noreturn]] void crash_fatal_error(const char* reason) noexcept;
// Writes `reason` (null = empty) as the body of a JSON string (`json`: quote, backslash and
// control bytes escaped) or plain (control bytes -> '?'); bytes above 0x7e become '?' in both.
// Calls `write` with chunks of at most 256 bytes; allocates nothing.
using FatalReasonWriter = void (*)(void* context, const char* data, std::size_t size);
void escape_fatal_reason(const char* reason, bool json, FatalReasonWriter write, void* context);
// Test-only fault (CRUX_INTERNAL_IR_FAULT=llvm-crash): Windows RaiseException(ACCESS_VIOLATION),
// POSIX raise(SIGSEGV). Returns only if no handler ends the process.
void raise_crash_for_test();
// Test-only abort (CRUX_INTERNAL_IR_FAULT=llvm-abort): std::abort() inside the guard.
[[noreturn]] void abort_for_test();
// Registers a lock-free, async-signal-safe cleanup callback invoked right before CrashGuard ends
// the process (used by the cross-process jobserver so faulted processes release semaphore slots).
void set_crash_cleanup_hook(void (*hook)() noexcept) noexcept;
} // namespace crux
