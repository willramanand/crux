#include "codegen/pool.hpp"

#include "crash.hpp"
#include "crux.hpp"
#include "stack.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#endif

namespace crux {
std::vector<std::exception_ptr> run_pool(size_t workers, size_t count,
                                         const std::function<bool(size_t)>& task) {
    std::vector<std::exception_ptr> errors(count);
    std::atomic<size_t> next{0};
    // Lowest failed index so far (SIZE_MAX: none); only ever lowered.
    std::atomic<size_t> lowest_failed{SIZE_MAX};
    const auto fail = [&](size_t index) {
        size_t seen = lowest_failed.load();
        while (index < seen && !lowest_failed.compare_exchange_weak(seen, index)) {}
    };
    const auto drain = [&] {
        for (;;) {
            const size_t index = next.fetch_add(1);
            // Indexes come in increasing order and lowest_failed only falls, so once past it
            // every later index is too.
            if (index >= count || index > lowest_failed.load()) {
                return;
            }
            bool ok = false;
            try {
                ok = task(index);
            } catch (...) {
                errors[index] = std::current_exception();
            }
            if (!ok) {
                fail(index);
            }
        }
    };
    const size_t threads = std::min(workers, count);
    if (threads <= 1) {
        drain();
        return errors;
    }
    const std::function<void(size_t)> worker = [&](size_t) {
        const CrashGuard::ThreadScope scope;
        drain();
    };
    if (run_on_frontend_threads(threads, worker) == 0) {
        // No thread could start (constrained host, or the stack-thread fault): the calling
        // thread does all the work, still in index order.
        drain();
    }
    return errors;
}
size_t available_cpus() {
    const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
#ifdef _WIN32
    // One processor group: the process mask is the whole answer. Several groups (> 64 logical
    // CPUs): the mask covers one group only, so the hardware count stands.
    DWORD_PTR process = 0;
    DWORD_PTR system = 0;
    if (GetActiveProcessorGroupCount() == 1 &&
        GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process != 0) {
        return std::min(hardware,
                        static_cast<size_t>(std::popcount(static_cast<uint64_t>(process))));
    }
#elif defined(__linux__)
    // taskset / cgroup cpusets; hardware_concurrency (get_nprocs) ignores them. More CPUs than
    // a cpu_set_t holds -> EINVAL -> the hardware count.
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        const int allowed = CPU_COUNT(&set);
        if (allowed > 0) {
            return std::min(hardware, static_cast<size_t>(allowed));
        }
    }
#endif
    return hardware;
}
size_t default_workers(size_t count) {
    return std::max<size_t>(1, std::min(available_cpus(), count));
}
namespace {
std::atomic<size_t> frontend_jobs{0};
}
void set_frontend_jobs(size_t jobs) {
    frontend_jobs.store(jobs);
}
size_t frontend_workers(size_t count) {
    size_t jobs = frontend_jobs.load();
    if (const auto forced = environment_value("CRUX_FRONTEND_THREADS")) {
        if (const auto parsed = parse_count(*forced); parsed && *parsed > 0) {
            jobs = *parsed;
        }
    }
    return jobs ? std::max<size_t>(1, std::min(jobs, count)) : default_workers(count);
}
} // namespace crux
