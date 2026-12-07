#pragma once

#include <cstddef>
#include <functional>

namespace crux {
// Stack reserved for the thread that runs a whole compiler or project-tool invocation (parse,
// check, borrow analysis, lowering, formatting and every destructor of their trees). The frontend
// recurses once per nesting level of source; its depth guards are derived from this reservation
// (depth_limits), so they scale with it instead of being fixed counts. 256 MiB is address space
// only: Windows reserves it (STACK_SIZE_PARAM_IS_A_RESERVATION) and commits pages as they are
// touched, Linux maps it lazily, so ordinary programs use what they always used.
constexpr size_t frontend_stack_size = size_t{256} * 1024 * 1024;
// Stack the main thread of every executable linking the frontend reserves (/STACK through
// crux_frontend's link interface on Windows, checked by the stack-reserve test; the Linux/macOS
// default): the budget of a thread not started by run_on_frontend_stack, such as test drivers
// and the fuzz harnesses.
constexpr size_t main_thread_stack_size = size_t{8} * 1024 * 1024;
// Runs `body` on a new thread with a frontend_stack_size stack (lowered by the test-only
// CRUX_INTERNAL_STACK_SIZE, decimal bytes, which can never raise it) and returns its result.
// An exception escaping `body` is rethrown on the calling thread. If the thread cannot be
// started, `body` runs on the calling thread under its own budget (below), so the depth guards
// shrink instead of the invocation failing.
int run_on_frontend_stack(const std::function<int()>& body);
// Starts up to `count` threads from the persistent frontend deep-stack pool (frontend_stack_size
// reservation and budget), runs body(i) on the i-th (i = 0 .. started - 1), waits for all to
// complete and returns how many started. Starting stops at the first thread that cannot be started
// (0: none, the caller runs the work itself); CRUX_INTERNAL_STACK_THREAD=fail makes every start
// fail. After completion, the lowest started index's escaped exception (if any) is rethrown on
// the calling thread.
size_t run_on_frontend_threads(size_t count, const std::function<void(size_t)>& body);
// Same contract on the persistent standard worker pool (main_thread_stack_size = 8 MiB stack
// reservation and calling-thread budget), for non-frontend work such as codegen and hashing.
size_t run_on_worker_threads(size_t count, const std::function<void(size_t)>& body);
// Stack budget of the calling thread: its run_on_frontend_stack reservation, else
// main_thread_stack_size (on POSIX lowered to the RLIMIT_STACK soft limit, `ulimit -s`).
size_t current_stack_budget();
// Recursion guards, each "levels the deepest pass can take within the calling thread's stack".
// A level's worst measured cost (all passes, clang Debug builds; Windows for every kind, Linux for
// nesting / expression / type) times an 8x margin
// gives the per-level budgets in stack.cpp (five kinds, so all at their limits at once still
// fit); docs/architecture/fast-builds.md "Step 1c" has the measurements.
struct DepthLimits {
    size_t nesting;    // parser recursion: blocks, parentheses, prefix operators, type syntax
    size_t expression; // expression tree depth, including flat left-associative chains
    size_t type;       // resolved type nesting, including expanded aliases
    size_t alias;      // type alias chain (an alias whose target names an alias ...)
    size_t aggregate;  // by-value struct / enum layout nesting
};
DepthLimits depth_limits();
} // namespace crux
