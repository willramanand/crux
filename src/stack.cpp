#include "stack.hpp"

#include "crux.hpp"

#include <algorithm>
#include <exception>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif

namespace crux {
namespace {
// About 8x the worst measured stack cost of one level of each recursion kind across parse,
// check, borrow and lower (clang 23 Debug builds: Windows with the MSVC STL for every kind,
// Linux with libstdc++ for nesting / expression / type; guards disabled, binary search on the crash
// depth; see docs/architecture/fast-builds.md "Step 1c"). Each kind at its limit uses at most 1/8
// of the stack, so all five kinds at their limits at once (nested inside each other) still use
// under 5/8 of it.
constexpr size_t nesting_level_bytes = size_t{192} * 1024;    // if/while: 20.6 KB
constexpr size_t expression_level_bytes = size_t{256} * 1024; // binary/unary/call: 28.7 KB
constexpr size_t type_level_bytes = size_t{64} * 1024;        // T[1], T?, Result<T, E>: 7.6 KB
constexpr size_t alias_level_bytes = size_t{64} * 1024;       // type A1 = A0: 8.5 KB
constexpr size_t aggregate_level_bytes = size_t{16} * 1024;   // struct S1 { v: S0; }: 1.9 KB
// Never below the budget every host executable's main thread has.
constexpr size_t smallest_frontend_stack = main_thread_stack_size;

// Budget of a thread run_on_frontend_stack did not start: main_thread_stack_size, lowered on POSIX
// to the RLIMIT_STACK soft limit the main thread was started with (`ulimit -s 1024` gives a 1 MiB
// main stack; assuming 8 MiB there let a deep source overflow it instead of getting E0002).
// Windows main threads reserve main_thread_stack_size through /STACK (stack-reserve test).
size_t calling_thread_stack() noexcept {
#ifdef _WIN32
    return main_thread_stack_size;
#else
    static const size_t size = [] {
        rlimit limit{};
        if (getrlimit(RLIMIT_STACK, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY) {
            return main_thread_stack_size;
        }
        return std::min(main_thread_stack_size, static_cast<size_t>(limit.rlim_cur));
    }();
    return size;
#endif
}
thread_local size_t stack_budget = calling_thread_stack();

struct Task {
    const std::function<int()>* body;
    size_t budget;
    int result = 1;
    std::exception_ptr error;
};
void run_task(Task& task) {
    stack_budget = task.budget;
    try {
        task.result = (*task.body)();
    } catch (...) {
        task.error = std::current_exception();
    }
}
#ifdef _WIN32
DWORD WINAPI thread_entry(LPVOID argument) {
    run_task(*static_cast<Task*>(argument));
    return 0;
}
#else
void* thread_entry(void* argument) {
    run_task(*static_cast<Task*>(argument));
    return nullptr;
}
#endif
size_t frontend_stack() {
    static const size_t size =
        std::max(smallest_frontend_stack,
                 internal_lowered_limit("CRUX_INTERNAL_STACK_SIZE", frontend_stack_size));
    return size;
}
// Test-only fault injection: CRUX_INTERNAL_STACK_THREAD=fail (exact value) makes starting the
// frontend thread fail, to exercise the fallback below.
bool thread_start_fault() {
    const auto value = environment_value("CRUX_INTERNAL_STACK_THREAD");
    return value && *value == "fail";
}
bool start_and_join(Task& task) {
    if (thread_start_fault()) {
        return false;
    }
#ifdef _WIN32
    HANDLE thread = CreateThread(nullptr, task.budget, thread_entry, &task,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) {
        return false;
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) {
        return false;
    }
    pthread_t thread;
    const bool started = pthread_attr_setstacksize(&attributes, task.budget) == 0 &&
                         pthread_create(&thread, &attributes, thread_entry, &task) == 0;
    pthread_attr_destroy(&attributes);
    if (!started) {
        return false;
    }
    pthread_join(thread, nullptr);
#endif
    return true;
}
} // namespace
int run_on_frontend_stack(const std::function<int()>& body) {
    Task task{&body, frontend_stack(), 1, {}};
    if (!start_and_join(task)) {
        // No address space or thread for the big stack (a constrained host): compile on the
        // calling thread instead. Its budget (calling_thread_stack) stays in force, so the
        // depth guards shrink to fit it and deep sources get E0002 rather than a crash.
        return body();
    }
    if (task.error) {
        std::rethrow_exception(task.error);
    }
    return task.result;
}
size_t current_stack_budget() {
    return stack_budget;
}
DepthLimits depth_limits() {
    const size_t budget = stack_budget;
    return {budget / nesting_level_bytes, budget / expression_level_bytes,
            budget / type_level_bytes, budget / alias_level_bytes, budget / aggregate_level_bytes};
}
} // namespace crux
