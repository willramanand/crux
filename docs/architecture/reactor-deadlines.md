# Reactor deadlines (L10.11a)

## Problem

Each pending deadline consumes an OS timer and a raw handle registration. On Windows
the reactor wake event takes the first slot of a 64-handle wait. The 64th deadline
cannot register. A pending `Done` can then sleep forever in `run_local`.

## Approach

Follow D1143 in [async.md](async.md). Each reactor owns a four-way min-heap of
slot indices. A slot holds the absolute monotonic deadline, heap position,
generation and one waker. Swaps repair both positions. Cancelling or firing a timer
removes the slot in logarithmic time. Registration IDs combine slot and generation
so an old registration cannot cancel a replacement. Retire a slot before generation
wraparound.

The timer heap lives behind a lock in the reactor pin. A foreign drop can remove
the timer synchronously without touching the owner thread's IO state. A single
running ID and condition variable let a foreign drop wait for an in-flight wake,
as in `DoneHook`. The owner may release its own registration from a callback.
Wake and drop wakers outside the lock. On shutdown detach the whole heap before
releasing wakers, even if registrations still hold the pin.

Clamp every backend wait to the earlier of the caller timeout and heap minimum.
Round up to milliseconds and bound long waits below the OS infinite sentinel.
Poll IO even for an expired timer. After the backend returns, check the clock
again and fire every timer due at that instant. This keeps ready IO and timers
making progress together. Precision work remains in A3.2.

The cancellation hook wakes the task before interrupting the reactor. A
`LocalExecutor` waker only marks a task ready, so both actions are necessary.
Using the reactor's own waker removes the borrowed socket from `Done`. Otherwise
the last context could close its socket during a wait on another thread.

## File map

- `stdlib/std/task.cx` defines reactor and polling-context timer registration.
- `stdlib/std/task/reactor.cx` owns the heap, cancellation and wait integration.
- `stdlib/std/task/timer.cx` stores an absolute deadline across polls. A leaf
  without a reactor keeps the native blocking fallback.
- `stdlib/std/context.cx` registers the context's existing absolute deadline.
- `docs/manual/26-async.md` describes timer and cancellation behavior.

## Verification

Run the Windows and Linux std OS fixtures through `tests/test_compiler.py`.
Check 1,000 simultaneous equal deadlines under `run_local`, cancellation on both
threads, stale registrations, rearming, mixed IO and timer readiness, balanced
waker releases and reactor shutdown. Exercise the existing reactor, context,
async TCP and no-reactor sleep cases.

## Implementation notes

On Windows at `454cfaa7c`, `tests/std_os/context/deadlines.cx` reported 63
registered timers for 1,000 pending deadlines. With the heap all 1,000 finished
on Windows and Linux. The timer fixture also ran 10,000 concurrent sleeps on
both platforms. Both fixtures and `async_done.cx` passed debug and release
runs on both platforms and Linux AddressSanitizer and ThreadSanitizer runs.

The cancellation hook shares a wake target when the task waker already
interrupts the reactor. A separate reactor waker is necessary for local tasks.
See [migration](../migration/language.md#l1011a--add-timers-and-wake-support-to-custom-reactors)
for the two methods a custom reactor must implement. The OS handle ceiling
still applies to raw Windows wait handles.

On Windows, a wake signals the reactor event and posts a completion packet.
When both sockets and raw handles are present, the initial socket poll can
consume a packet posted after the initial handle poll. The reactor checks
the event again before blocking. The Windows `mixed_wake` fixture places
cancellation and foreign timer removal in this interval using a test-only
wrapper around the nonblocking handle wait.
