// Worker pools for parallel codegen, hashing, and frontend work (fast-builds P1c step 13, D37;
// perf P1a persistent pools & cross-process jobserver): `run_pool` runs tasks on the persistent
// 8 MiB standard worker pool; `run_frontend_pool` runs deep-recursing frontend tasks on the
// persistent 256 MiB frontend-stack pool. Both guard re-entrant calls, respect the cross-process
// jobserver, and join the caller's CrashGuard (CrashGuard::ThreadScope).
#pragma once

#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace crux {
// Kernel-reclaimable per-slot file-lock jobserver (`LockFileEx` on Windows, `flock` on POSIX).
// Holding threads/processes acquire up to `wanted` exclusive non-blocking locks on `slot-<k>.lock`
// files; abnormal termination (`SIGKILL`, `TerminateProcess`, crash) lets the OS kernel reclaim
// every lock immediately without leaking slots.
class Jobserver {
  public:
    Jobserver(std::filesystem::path dir, size_t capacity, bool custom_cap = false);
    ~Jobserver();
    Jobserver(const Jobserver&) = delete;
    Jobserver& operator=(const Jobserver&) = delete;

    size_t capacity() const noexcept;
    bool enabled() const noexcept;
    bool custom_capacity() const noexcept;
    std::optional<size_t> try_acquire_one();
    void release_one(size_t slot);

  private:
    friend class JobserverSlot;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class JobserverSlot {
  public:
    explicit JobserverSlot(size_t wanted);
    JobserverSlot(Jobserver& server, size_t wanted);
    ~JobserverSlot();
    JobserverSlot(const JobserverSlot&) = delete;
    JobserverSlot& operator=(const JobserverSlot&) = delete;

    size_t count() const noexcept;

  private:
    Jobserver* server = nullptr;
    std::vector<size_t> held;
    size_t fallback_count = 0;
};

// Runs task(i) for i = 0 .. count - 1 on up to min(workers, count) persistent standard worker
// threads (8 MiB stack reservation, throttled cooperatively by the cross-process jobserver);
// workers <= 1, count <= 1, re-entrant calls inside a pool task, or no thread started -> on the
// calling thread, in order. task returns false when index i failed (an exception escaping it counts
// as failure and is kept). Once an index has failed, no higher index is started, so every index
// below the lowest failure has run. Returns the escaped exception per index (null when none).
std::vector<std::exception_ptr> run_pool(size_t workers, size_t count,
                                         const std::function<bool(size_t)>& task);
// Same contract, executed on the persistent frontend deep-stack pool (256 MiB stack reservation
// and budget, preserving depth_limits() for parsing/borrowing/AST walks).
std::vector<std::exception_ptr> run_frontend_pool(size_t workers, size_t count,
                                                  const std::function<bool(size_t)>& task);
// Unthrottled pool execution (bypasses the cross-process jobserver), reserved for internal
// concurrency selftests that must run all threads in parallel even on a busy host.
std::vector<std::exception_ptr> run_pool_unthrottled(size_t workers, size_t count,
                                                     const std::function<bool(size_t)>& task);
// Logical CPUs this process may run on: its CPU affinity (taskset, cpusets, start /affinity) where
// the OS reports one, else std::thread::hardware_concurrency(); at least 1.
size_t available_cpus();
// Physical CPU cores on this host (fallback to available_cpus() if unknown); at least 1.
size_t physical_cpus();
// Headroom-aware default worker count for general pools (hashing, verification, frontend),
// respecting CLYNX_JOBS / CRUX_JOBS and OS CPU affinity; at least 1, at most `count` (or 1 if 0).
size_t default_workers(size_t count);
// Headroom-aware default worker count for codegen and linking at `opt_level` (`explicit_jobs` > 0
// overrides the default); caps O0 at 10 and O1..O3 at min(physical_cpus(), headroom_budget())
// to use physical cores without oversubscribing SMT threads or starving foreground apps.
size_t default_codegen_workers(size_t count, int opt_level, size_t explicit_jobs = 0);
// P2 b3: worker count for the parallel frontend (the loader's prefetch waves) for count items.
// cruxc `-j N` sets the cap (set_frontend_jobs; 0 = headroom-aware default_workers);
// CLYNX_FRONTEND_THREADS / CRUX_FRONTEND_THREADS=N overrides it, so 1 runs the serial frontend.
void set_frontend_jobs(size_t jobs);
size_t frontend_workers(size_t count);
} // namespace crux
