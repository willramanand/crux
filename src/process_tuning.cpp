#include "process_tuning.hpp"

#include "crux.hpp"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib> // defines __GLIBC__ on glibc (features.h)
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

namespace crux {
namespace {
std::atomic<ProcessPriority> active_priority{ProcessPriority::Normal};
std::atomic<uint64_t> priority_generation{0};

#if defined(_WIN32)
void clear_ecoqos(void* process) {
    // D-P2.34: Windows 11 infers EcoQoS for background-launched or below-normal processes on
    // hybrid CPUs (keeping threads on E-cores even when P-cores are idle). Explicitly opt out of
    // execution-speed throttling so idle P-cores remain usable; thread priority controls yielding.
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
}

void apply_windows_process_priority(void* process, ProcessPriority priority, bool is_child_tool) {
    if (priority == ProcessPriority::Normal) {
        // Leave OS default priority class and QoS untouched.
        return;
    }
    const DWORD current = GetPriorityClass(process);
    if (priority == ProcessPriority::BelowNormal) {
        // Preserve any inherited class lower than Normal; only drop child tools (linker) to
        // BELOW_NORMAL (unless already IDLE), and opt out of EcoQoS so idle P-cores stay usable.
        if (is_child_tool && current != IDLE_PRIORITY_CLASS) {
            SetPriorityClass(process, BELOW_NORMAL_PRIORITY_CLASS);
        }
        clear_ecoqos(process);
        return;
    }
    // ProcessPriority::High: never raise an inherited IDLE/BELOW_NORMAL class up to NORMAL and
    // never lower NORMAL+; explicitly opt out of EcoQoS for dedicated CI/benchmark runs.
    (void)current;
    clear_ecoqos(process);
}
#endif

#if defined(__linux__)
// The helper thread of run_at_process_priority. Never destroyed: it stays parked in wait() while
// static destructors run at exit.
struct Spawner {
    std::mutex submit; // one job at a time
    std::mutex mu;
    std::condition_variable cv;
    const std::function<void()>* job = nullptr;
    bool done = false;
    std::exception_ptr error;
    int nice = 0; // the helper's own nice: that of the thread that started it
};
std::atomic<Spawner*> spawner{nullptr};

// Called on the thread that applies the priority (main), whose nice tune_worker_thread never
// raises, so the helper keeps the process's own priority.
void start_spawner() {
    static std::once_flag once;
    std::call_once(once, [] {
        errno = 0;
        const int nice = getpriority(PRIO_PROCESS, 0);
        if (errno != 0) {
            return;
        }
        auto* s = new Spawner;
        s->nice = nice;
        try {
            std::thread([s] {
                std::unique_lock lock(s->mu);
                for (;;) {
                    s->cv.wait(lock, [s] { return s->job != nullptr; });
                    try {
                        (*s->job)();
                    } catch (...) {
                        s->error = std::current_exception();
                    }
                    s->job = nullptr;
                    s->done = true;
                    s->cv.notify_all();
                }
            }).detach();
        } catch (const std::system_error&) {
            delete s; // no thread: spawns stay on the calling thread
            return;
        }
        spawner.store(s, std::memory_order_release);
    });
}
#endif
} // namespace

bool valid_process_priority(std::string_view value) {
    return parse_process_priority(value).has_value();
}

std::optional<ProcessPriority> parse_process_priority(std::string_view value) {
    if (value == "below-normal") {
        return ProcessPriority::BelowNormal;
    }
    if (value == "normal") {
        return ProcessPriority::Normal;
    }
    if (value == "high") {
        return ProcessPriority::High;
    }
    return std::nullopt;
}

std::string_view process_priority_name(ProcessPriority priority) {
    switch (priority) {
    case ProcessPriority::BelowNormal:
        return "below-normal";
    case ProcessPriority::Normal:
        return "normal";
    case ProcessPriority::High:
        return "high";
    }
    return "normal";
}

ProcessPriority resolve_process_priority(std::string_view flag_value) {
    if (!flag_value.empty()) {
        if (const auto parsed = parse_process_priority(flag_value)) {
            return *parsed;
        }
    }
    if (const auto env = clynx_env("PRIORITY"); env && !env->empty()) {
        if (const auto parsed = parse_process_priority(*env)) {
            return *parsed;
        }
    }
    return std::thread::hardware_concurrency() > 2 ? ProcessPriority::BelowNormal
                                                   : ProcessPriority::Normal;
}

void tune_process() {
#if defined(__GLIBC__)
    // D-P2.33: glibc grows each thread arena a few pages at a time (mprotect) and trims it again
    // (MADV_DONTNEED); both take the process-wide mmap_lock that every page fault needs, so with
    // many codegen threads the pool serializes on it (1M O2 cold: 1.2 M minor faults, 24 k
    // voluntary switches). A 64 MiB pad (one glibc heap) makes a new arena heap writable at once
    // and keeps it untrimmed: faults 1.2 M -> 30 k, wall 0.87x, RSS +2 %.
    mallopt(M_TOP_PAD, 64 << 20);
#endif
}

void set_process_priority(ProcessPriority priority) {
    active_priority.store(priority, std::memory_order_release);
    priority_generation.fetch_add(1, std::memory_order_release);
#if defined(_WIN32)
    apply_windows_process_priority(GetCurrentProcess(), priority, false);
#elif defined(__linux__)
    if (priority == ProcessPriority::BelowNormal) {
        start_spawner();
    }
#else
    (void)priority;
#endif
}

ProcessPriority current_process_priority() {
    return active_priority.load(std::memory_order_acquire);
}

uint64_t process_priority_generation() {
    return priority_generation.load(std::memory_order_acquire);
}

void tune_worker_thread() {
    const ProcessPriority priority = active_priority.load(std::memory_order_acquire);
    if (priority == ProcessPriority::Normal) {
        return;
    }
#if defined(_WIN32)
    const int level = priority == ProcessPriority::BelowNormal ? THREAD_PRIORITY_BELOW_NORMAL
                                                               : THREAD_PRIORITY_NORMAL;
    SetThreadPriority(GetCurrentThread(), level);
#else
    if (priority == ProcessPriority::BelowNormal) {
        errno = 0;
        const int cur = getpriority(PRIO_PROCESS, 0);
        if (errno != 0 || cur < 10) {
            (void)setpriority(PRIO_PROCESS, 0, 10);
        }
    }
#endif
}

void tune_child(void* process) {
#if defined(_WIN32)
    if (!process) {
        return;
    }
    apply_windows_process_priority(process, active_priority.load(std::memory_order_acquire), true);
#else
    (void)process;
    if (active_priority.load(std::memory_order_acquire) == ProcessPriority::BelowNormal) {
        errno = 0;
        const int cur = getpriority(PRIO_PROCESS, 0);
        if (errno == 0 && cur < 10) {
            (void)setpriority(PRIO_PROCESS, 0, 10);
        }
    }
#endif
}

void run_at_process_priority(const std::function<void()>& spawn) {
#if defined(__linux__)
    if (Spawner* s = spawner.load(std::memory_order_acquire)) {
        errno = 0;
        const int nice = getpriority(PRIO_PROCESS, 0); // this thread's
        if (errno == 0 && nice > s->nice) {
            const std::lock_guard<std::mutex> submit(s->submit);
            std::unique_lock lock(s->mu);
            s->done = false;
            s->error = nullptr;
            s->job = &spawn;
            s->cv.notify_all();
            s->cv.wait(lock, [s] { return s->done; });
            if (s->error) {
                std::rethrow_exception(s->error);
            }
            return;
        }
    }
#endif
    spawn();
}

} // namespace crux
