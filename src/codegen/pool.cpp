#include "codegen/pool.hpp"

#include "crash.hpp"
#include "stack.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>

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
size_t default_workers(size_t count) {
    const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
    return std::max<size_t>(1, std::min(hardware, count));
}
} // namespace crux
