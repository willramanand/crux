#include "codegen/pool.hpp"

#include "crash.hpp"
#include "crux.hpp"
#include "stack.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
#include <fcntl.h>
#include <sched.h>
#include <semaphore.h>
#endif

namespace crux {
namespace {
thread_local bool in_pool_task = false;

struct PoolTaskGuard {
    bool previous;
    PoolTaskGuard() : previous(in_pool_task) {
        in_pool_task = true;
    }
    ~PoolTaskGuard() {
        in_pool_task = previous;
    }
};

std::optional<size_t> env_jobs_override() {
    if (const auto forced = clynx_env("JOBS")) {
        if (const auto parsed = parse_count(*forced); parsed && *parsed > 0) {
            return *parsed;
        }
    }
    return std::nullopt;
}

size_t headroom_budget() {
    const size_t avail = available_cpus();
    if (avail >= 16) {
        return avail - 4;
    }
    if (avail >= 8) {
        return avail - 2;
    }
    if (avail >= 4) {
        return avail - 1;
    }
    return avail;
}

size_t compute_physical_cpus() {
#ifdef _WIN32
    DWORD len = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
        std::vector<uint8_t> buffer(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &len)) {
            size_t cores = 0;
            size_t offset = 0;
            while (offset < len) {
                const auto* info =
                    reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() +
                                                                                     offset);
                if (info->Relationship == RelationProcessorCore) {
                    ++cores;
                }
                if (info->Size == 0) {
                    break;
                }
                offset += info->Size;
            }
            if (cores > 0) {
                return cores;
            }
        }
    }
#elif defined(__linux__)
    std::ifstream in("/proc/cpuinfo");
    if (in) {
        std::set<std::pair<int, int>> cores;
        int phys_id = -1;
        int core_id = -1;
        std::string line;
        auto flush = [&] {
            if (phys_id >= 0 && core_id >= 0) {
                cores.emplace(phys_id, core_id);
            }
            phys_id = -1;
            core_id = -1;
        };
        while (std::getline(in, line)) {
            if (line.empty()) {
                flush();
                continue;
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            std::string_view key(line.data(), colon);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
                key.remove_suffix(1);
            }
            std::string_view val(line.data() + colon + 1, line.size() - colon - 1);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
                val.remove_prefix(1);
            }
            if (key == "physical id") {
                if (const auto n = parse_count(val)) {
                    phys_id = static_cast<int>(*n);
                }
            } else if (key == "core id") {
                if (const auto n = parse_count(val)) {
                    core_id = static_cast<int>(*n);
                }
            }
        }
        flush();
        if (!cores.empty()) {
            return cores.size();
        }
    }
#endif
    return available_cpus();
}

bool jobserver_disabled() {
    const auto val = environment_value("CRUX_INTERNAL_JOBSERVER");
    return val && (*val == "0" || *val == "off");
}

size_t max_global_jobs(bool& custom) {
    if (const auto env = clynx_env("MAX_GLOBAL_JOBS"); env && !env->empty()) {
        if (const auto parsed = parse_count(*env); parsed && *parsed > 0) {
            custom = true;
            return std::clamp<size_t>(*parsed, 1, 1024);
        }
    }
    custom = false;
    const size_t avail = available_cpus();
    const size_t headroom = avail > 2 ? avail - 2 : avail;
    return std::max<size_t>(1, std::min(headroom, physical_cpus()));
}

#ifdef _WIN32
std::atomic<HANDLE> jobserver_handle{nullptr};
std::atomic<LONG> active_jobserver_tokens{0};

void emergency_release_jobserver() noexcept {
    const LONG held = active_jobserver_tokens.exchange(0, std::memory_order_acq_rel);
    HANDLE sem = jobserver_handle.load(std::memory_order_acquire);
    if (held > 0 && sem != nullptr) {
        ReleaseSemaphore(sem, held, nullptr);
    }
}

HANDLE open_jobserver_semaphore() {
    static const HANDLE sem = []() -> HANDLE {
        if (jobserver_disabled()) {
            return nullptr;
        }
        bool custom = false;
        const LONG cap = static_cast<LONG>(max_global_jobs(custom));
        const std::wstring name =
            custom ? (L"Local\\ClynxJobserverV1_" + std::to_wstring(cap)) : L"Local\\ClynxJobserverV1";
        HANDLE created = CreateSemaphoreW(nullptr, cap, cap, name.c_str());
        if (created != nullptr) {
            jobserver_handle.store(created, std::memory_order_release);
            set_crash_cleanup_hook(&emergency_release_jobserver);
        }
        return created;
    }();
    return sem;
}
#elif defined(__linux__)
std::atomic<sem_t*> jobserver_handle{nullptr};
std::atomic<size_t> active_jobserver_tokens{0};

void emergency_release_jobserver() noexcept {
    const size_t held = active_jobserver_tokens.exchange(0, std::memory_order_acq_rel);
    sem_t* sem = jobserver_handle.load(std::memory_order_acquire);
    if (held > 0 && sem != nullptr) {
        for (size_t i = 0; i < held; ++i) {
            sem_post(sem);
        }
    }
}

sem_t* open_jobserver_semaphore() {
    static sem_t* const sem = []() -> sem_t* {
        if (jobserver_disabled()) {
            return nullptr;
        }
        bool custom = false;
        const size_t cap = max_global_jobs(custom);
        const std::string name =
            custom ? ("/clynx-jobserver-v1-" + std::to_string(cap)) : "/clynx-jobserver-v1";
        sem_t* opened = sem_open(name.c_str(), O_CREAT, 0600, static_cast<unsigned int>(cap));
        if (opened == SEM_FAILED) {
            return nullptr;
        }
        jobserver_handle.store(opened, std::memory_order_release);
        set_crash_cleanup_hook(&emergency_release_jobserver);
        return opened;
    }();
    return sem;
}
#endif

// Lightweight non-blocking cross-process jobserver slot guard: reserves up to `wanted` extra
// worker slots across concurrent compiler/LSP processes without ever blocking forward progress
// (the caller always retains 1 implicit slot).
class JobserverSlot {
  public:
    explicit JobserverSlot(size_t wanted) {
        if (wanted == 0) {
            return;
        }
#ifdef _WIN32
        HANDLE sem = open_jobserver_semaphore();
        if (sem == nullptr) {
            acquired = wanted;
            return;
        }
        for (size_t i = 0; i < wanted; ++i) {
            if (WaitForSingleObject(sem, 0) != WAIT_OBJECT_0) {
                break;
            }
            ++acquired;
        }
        if (acquired > 0) {
            active_jobserver_tokens.fetch_add(static_cast<LONG>(acquired),
                                              std::memory_order_relaxed);
            released_via_sem = true;
        }
#elif defined(__linux__)
        sem_t* sem = open_jobserver_semaphore();
        if (sem == nullptr) {
            acquired = wanted;
            return;
        }
        for (size_t i = 0; i < wanted; ++i) {
            if (sem_trywait(sem) != 0) {
                break;
            }
            ++acquired;
        }
        if (acquired > 0) {
            active_jobserver_tokens.fetch_add(acquired, std::memory_order_relaxed);
            released_via_sem = true;
        }
#else
        acquired = wanted;
#endif
    }

    ~JobserverSlot() {
        if (!released_via_sem || acquired == 0) {
            return;
        }
#ifdef _WIN32
        active_jobserver_tokens.fetch_sub(static_cast<LONG>(acquired), std::memory_order_relaxed);
        if (HANDLE sem = jobserver_handle.load(std::memory_order_acquire)) {
            ReleaseSemaphore(sem, static_cast<LONG>(acquired), nullptr);
        }
#elif defined(__linux__)
        active_jobserver_tokens.fetch_sub(acquired, std::memory_order_relaxed);
        if (sem_t* sem = jobserver_handle.load(std::memory_order_acquire)) {
            for (size_t i = 0; i < acquired; ++i) {
                sem_post(sem);
            }
        }
#endif
    }

    JobserverSlot(const JobserverSlot&) = delete;
    JobserverSlot& operator=(const JobserverSlot&) = delete;

    size_t extra_slots() const noexcept {
        return acquired;
    }

  private:
    size_t acquired = 0;
    bool released_via_sem = false;
};

std::vector<std::exception_ptr> run_pool_impl(bool frontend_stack, size_t workers, size_t count,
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
    const size_t requested = std::min(workers, count);
    if (requested <= 1 || in_pool_task) {
        drain();
        return errors;
    }
    const JobserverSlot slots(requested - 1);
    const size_t threads = 1 + slots.extra_slots();
    if (threads <= 1) {
        drain();
        return errors;
    }
    const std::function<void(size_t)> worker = [&](size_t) {
        const CrashGuard::ThreadScope scope;
        const PoolTaskGuard task_guard;
        drain();
    };
    const size_t started = frontend_stack ? run_on_frontend_threads(threads, worker)
                                          : run_on_worker_threads(threads, worker);
    if (started == 0) {
        // No thread could start (constrained host, or the stack-thread fault): the calling
        // thread does all the work, still in index order.
        drain();
    }
    return errors;
}

std::atomic<size_t> frontend_jobs{0};
} // namespace

std::vector<std::exception_ptr> run_pool(size_t workers, size_t count,
                                         const std::function<bool(size_t)>& task) {
    return run_pool_impl(false, workers, count, task);
}

std::vector<std::exception_ptr> run_frontend_pool(size_t workers, size_t count,
                                                  const std::function<bool(size_t)>& task) {
    return run_pool_impl(true, workers, count, task);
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

size_t physical_cpus() {
    static const size_t count = std::max<size_t>(1, compute_physical_cpus());
    return count;
}

size_t default_workers(size_t count) {
    if (const auto env_jobs = env_jobs_override()) {
        return std::max<size_t>(1, std::min(*env_jobs, count));
    }
    const size_t budget = std::clamp<size_t>(std::min(physical_cpus(), headroom_budget()), 1, 10);
    return std::max<size_t>(1, std::min(budget, count));
}

size_t default_codegen_workers(size_t count, int opt_level, size_t explicit_jobs) {
    if (explicit_jobs > 0) {
        return std::max<size_t>(1, std::min(explicit_jobs, count));
    }
    if (const auto env_jobs = env_jobs_override()) {
        return std::max<size_t>(1, std::min(*env_jobs, count));
    }
    const size_t cap = opt_level <= 0 ? 10 : 16;
    const size_t budget = std::clamp<size_t>(std::min(physical_cpus(), headroom_budget()), 1, cap);
    return std::max<size_t>(1, std::min(budget, count));
}

void set_frontend_jobs(size_t jobs) {
    frontend_jobs.store(jobs);
}

size_t frontend_workers(size_t count) {
    size_t jobs = frontend_jobs.load();
    if (const auto forced = clynx_env("FRONTEND_THREADS")) {
        if (const auto parsed = parse_count(*forced); parsed && *parsed > 0) {
            jobs = *parsed;
        }
    }
    return jobs ? std::max<size_t>(1, std::min(jobs, count)) : default_workers(count);
}
} // namespace crux
