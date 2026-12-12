# Checking results from local tasks

## Problem

A fallible local task stores its result in a private optional output. The compiler
normally treats a value returned by a function as potentially full. It also treats a
mutable reference passed to a function as a possible overwrite of every result in
its referent. Those rules reject the first spawn of a fresh slot, and they cannot
tell that taking its output empties the slot.

A task may still receive an output after an early take returned null. In particular,
running an executor until it stalls does not prove that the task finished. The check
must retain the obligation until the caller drains a task that cannot be polled again.

## Contract

The compiler binds the shipped task and local executor declarations by their sealed
language roles. It recognizes only direct calls to the four corresponding methods.
The contract relies on the implementation in `stdlib/std/task/local.cx` and on the
existing unsafe requirement that a registered task and its executor stay in place.

* `Task.new` leaves the output empty and the slot unregistered.
* `LocalExecutor.spawn_in` may publish the slot to this executor. The caller owes a
  check of the output even if it ignores the boolean indicating success. The executor
  can fail to register a fresh slot, in which case no other executor owns it.
* `LocalExecutor.run` returns only after all registrations on that executor have
  ended. It does not handle any outputs. Polling until stalled gives no such guarantee.
* `Task.take` replaces the output with null. After registration has ended it
  transfers the obligation to the returned optional. The caller must handle the
  result in its present arm or discard it explicitly.

The extra precision applies to whole local slots whose only result obligations are
in the output. A direct constructor starts the tracking. A direct spawn records the
local executor's symbol only on a known unregistered slot. The ordinary mutable
argument rule still rejects overwriting a pending output, including a second spawn.
Only a direct run of that executor ends the registration. Unknown calls, ambiguous
references and moves do not establish completion. A control flow join keeps a fact
only when both paths agree. Disagreement keeps the ordinary result obligations and
loses the extra precision.

## Implementation and verification

The registry in `src/lang_items.hpp` names the two declarations. The checker binds
their methods to declarations from the same shipped unit on every load. The borrow
analysis in `src/borrowing.cpp` tracks the registrations alongside pending results,
including dense, sparse and replay checks.

The regression suite covers a completed pair of fallible tasks, early takes, a
different executor, partial progress, failed registration, overwrites, joins, aliases,
and ignored results. It also checks user declarations with matching names and repeats
checks with and without a standard library snapshot. The infallible executor frame
loop must keep polling and taking while tasks are still pending.
