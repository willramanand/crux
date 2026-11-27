// Worker pool for parallel lowering + codegen (fast-builds P1c step 13, D37): runs one task per
// CGU on threads that each reserve the frontend stack (lowering recurses like the frontend) and
// sit under the caller's CrashGuard (CrashGuard::ThreadScope).
#pragma once

#include <cstddef>
#include <exception>
#include <functional>
#include <vector>

namespace crux {
// Runs task(i) for i = 0 .. count - 1 on min(workers, count) threads (indexes handed out in
// increasing order); workers <= 1, count <= 1 or no thread started -> on the calling thread, in
// order. task returns false when index i failed (an exception escaping it counts as failure and
// is kept). Once an index has failed, no higher index is started, so every index below the
// lowest failure has run. Returns the escaped exception per index (null when none). The caller
// must hold a CrashGuard when the tasks may fault; the workers join it for their lifetime.
std::vector<std::exception_ptr> run_pool(size_t workers, size_t count,
                                         const std::function<bool(size_t)>& task);
// Logical CPUs this process may run on: its CPU affinity (taskset, cpusets, start /affinity) where
// the OS reports one, else std::thread::hardware_concurrency(); at least 1.
size_t available_cpus();
// Worker count when the user gives none: one per available CPU (at least 1), at most `count`.
size_t default_workers(size_t count);
// P2 b3: worker count for the parallel frontend (the loader's prefetch waves) for count items.
// cruxc `-j N` sets the cap (set_frontend_jobs; 0 = one per available CPU);
// CRUX_FRONTEND_THREADS=N overrides it, so CRUX_FRONTEND_THREADS=1 runs the serial frontend.
void set_frontend_jobs(size_t jobs);
size_t frontend_workers(size_t count);
} // namespace crux
