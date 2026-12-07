#include "stack.hpp"

#include "crux.hpp"
#include "process_tuning.hpp"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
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
constexpr size_t max_idle_pool_workers = 64;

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

size_t frontend_stack() {
    static const size_t size =
        std::max(smallest_frontend_stack,
                 internal_lowered_limit("CRUX_INTERNAL_STACK_SIZE", frontend_stack_size));
    return size;
}

// Test-only fault injection: CRUX_INTERNAL_STACK_THREAD=fail (exact value) makes starting the
// worker/frontend thread fail, to exercise the calling-thread fallback.
bool thread_start_fault() {
    const auto value = environment_value("CRUX_INTERNAL_STACK_THREAD");
    return value && *value == "fail";
}

#ifdef _WIN32
using Thread = HANDLE;
using ThreadId = DWORD;
ThreadId current_thread_id() noexcept {
    return GetCurrentThreadId();
}
#else
using Thread = pthread_t;
using ThreadId = pthread_t;
ThreadId current_thread_id() noexcept {
    return pthread_self();
}
#endif

struct Batch {
    const std::function<void(size_t)>* body = nullptr;
    std::vector<std::exception_ptr> errors;
    std::mutex mutex;
    std::condition_variable done_cv;
    size_t remaining = 0;
};

class PersistentPool;

struct WorkerSlot {
    PersistentPool* pool = nullptr;
    Thread thread{};
    ThreadId thread_id{};
    size_t budget = main_thread_stack_size;
    std::mutex mutex;
    std::condition_variable cv;
    Batch* batch = nullptr;
    size_t index = 0;
    bool stopping = false;
    bool retired = false;
};

void join_worker_slot(const WorkerSlot& slot, ThreadId self) noexcept {
#ifdef _WIN32
    if (slot.thread != nullptr) {
        if (slot.thread_id != self) {
            WaitForSingleObject(slot.thread, INFINITE);
        }
        CloseHandle(slot.thread);
    }
#else
    if (pthread_equal(slot.thread_id, self) == 0) {
        pthread_join(slot.thread, nullptr);
    }
#endif
}

class PersistentPool {
  public:
    PersistentPool(size_t stack_bytes_in, size_t budget_bytes_in)
        : stack_bytes(stack_bytes_in), budget_bytes(budget_bytes_in) {
        idle_workers.reserve(max_idle_pool_workers);
    }

    ~PersistentPool() {
        std::vector<std::unique_ptr<WorkerSlot>> owned;
        {
            std::lock_guard lock(mutex);
            shutting_down = true;
            idle_workers.clear();
            owned = std::move(all_workers);
        }
        for (auto& slot : owned) {
            {
                std::lock_guard lock(slot->mutex);
                slot->stopping = true;
            }
            slot->cv.notify_one();
        }
        const ThreadId self = current_thread_id();
        for (auto& slot : owned) {
            join_worker_slot(*slot, self);
        }
    }

    PersistentPool(const PersistentPool&) = delete;
    PersistentPool& operator=(const PersistentPool&) = delete;

    // Returns true if the worker should keep looping on idle_workers, false if it should exit.
    bool recycle(WorkerSlot* slot) {
        std::lock_guard lock(mutex);
        if (shutting_down || idle_workers.size() >= max_idle_pool_workers) {
            slot->retired = true;
            return false;
        }
        idle_workers.push_back(slot);
        return true;
    }

    size_t run(size_t count, const std::function<void(size_t)>& body);

  private:
    size_t stack_bytes;
    size_t budget_bytes;
    std::mutex mutex;
    bool shutting_down = false;
    std::vector<std::unique_ptr<WorkerSlot>> all_workers;
    std::vector<WorkerSlot*> idle_workers;
};

void worker_loop(WorkerSlot* slot) {
    uint64_t seen_priority_gen = 0;
    for (;;) {
        Batch* batch = nullptr;
        size_t index = 0;
        {
            std::unique_lock lock(slot->mutex);
            slot->cv.wait(lock, [&] { return slot->stopping || slot->batch != nullptr; });
            if (slot->stopping) {
                return;
            }
            batch = slot->batch;
            index = slot->index;
            slot->batch = nullptr;
        }
        stack_budget = slot->budget;
        const uint64_t gen = process_priority_generation();
        if (gen != seen_priority_gen) {
            tune_worker_thread();
            seen_priority_gen = gen;
        }
        try {
            (*batch->body)(index);
        } catch (...) {
            batch->errors[index] = std::current_exception();
        }
        const bool keep_alive = slot->pool->recycle(slot);
        {
            std::lock_guard lock(batch->mutex);
            if (--batch->remaining == 0) {
                batch->done_cv.notify_one();
            }
        }
        if (!keep_alive) {
            return;
        }
    }
}

#ifdef _WIN32
DWORD WINAPI thread_entry(LPVOID argument) {
    worker_loop(static_cast<WorkerSlot*>(argument));
    return 0;
}
#else
void* thread_entry(void* argument) {
    worker_loop(static_cast<WorkerSlot*>(argument));
    return nullptr;
}
#endif

bool start_worker(WorkerSlot* slot, size_t stack_bytes) {
#ifdef _WIN32
    DWORD tid = 0;
    slot->thread = CreateThread(nullptr, stack_bytes, thread_entry, slot,
                                STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
    slot->thread_id = tid;
    return slot->thread != nullptr;
#else
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) {
        return false;
    }
    const bool started = pthread_attr_setstacksize(&attributes, stack_bytes) == 0 &&
                         pthread_create(&slot->thread, &attributes, thread_entry, slot) == 0;
    if (started) {
        slot->thread_id = slot->thread;
    }
    pthread_attr_destroy(&attributes);
    return started;
#endif
}

size_t PersistentPool::run(size_t count, const std::function<void(size_t)>& body) {
    if (count == 0 || thread_start_fault()) {
        return 0;
    }
    std::vector<WorkerSlot*> picked;
    std::vector<std::unique_ptr<WorkerSlot>> retired_slots;
    picked.reserve(count);
    {
        std::lock_guard lock(mutex);
        if (shutting_down) {
            return 0;
        }
        for (auto it = all_workers.begin(); it != all_workers.end();) {
            if ((*it)->retired) {
                retired_slots.push_back(std::move(*it));
                it = all_workers.erase(it);
            } else {
                ++it;
            }
        }
        while (picked.size() < count && !idle_workers.empty()) {
            picked.push_back(idle_workers.back());
            idle_workers.pop_back();
        }
        while (picked.size() < count) {
            all_workers.reserve(all_workers.size() + 1);
            auto slot = std::make_unique<WorkerSlot>();
            slot->pool = this;
            slot->budget = budget_bytes;
            if (!start_worker(slot.get(), stack_bytes)) {
                break;
            }
            picked.push_back(slot.get());
            all_workers.push_back(std::move(slot));
        }
    }
    if (!retired_slots.empty()) {
        const ThreadId self = current_thread_id();
        for (const auto& slot : retired_slots) {
            join_worker_slot(*slot, self);
        }
    }
    const size_t started = picked.size();
    if (started == 0) {
        return 0;
    }
    Batch batch;
    batch.body = &body;
    batch.errors.resize(started);
    batch.remaining = started;
    for (size_t i = 0; i < started; ++i) {
        WorkerSlot* slot = picked[i];
        {
            std::lock_guard lock(slot->mutex);
            slot->batch = &batch;
            slot->index = i;
        }
        slot->cv.notify_one();
    }
    {
        std::unique_lock lock(batch.mutex);
        batch.done_cv.wait(lock, [&] { return batch.remaining == 0; });
    }
    for (size_t i = 0; i < started; ++i) {
        if (batch.errors[i]) {
            std::rethrow_exception(batch.errors[i]);
        }
    }
    return started;
}

PersistentPool& frontend_pool() {
    static PersistentPool pool(frontend_stack(), frontend_stack());
    return pool;
}

PersistentPool& standard_pool() {
    static PersistentPool pool(main_thread_stack_size, calling_thread_stack());
    return pool;
}
} // namespace

size_t run_on_frontend_threads(size_t count, const std::function<void(size_t)>& body) {
    return frontend_pool().run(count, body);
}

size_t run_on_worker_threads(size_t count, const std::function<void(size_t)>& body) {
    return standard_pool().run(count, body);
}

int run_on_frontend_stack(const std::function<int()>& body) {
    int result = 1;
    const std::function<void(size_t)> task = [&](size_t) { result = body(); };
    if (run_on_frontend_threads(1, task) == 0) {
        // No address space or thread for the big stack (a constrained host): compile on the
        // calling thread instead. Its budget (calling_thread_stack) stays in force, so the
        // depth guards shrink to fit it and deep sources get E0002 rather than a crash.
        return body();
    }
    return result;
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
