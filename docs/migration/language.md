# Language migration guide

## L0.4 — Remove frontend selection

The compiler now uses the C++ frontend for every command. This removes a bootstrap build and
keeps parsing and checking consistent across the compiler and editor. The last version with
the experimental frontend is tagged `frontend-cx-final` (`16a3fbaf5`). To find the removal
commit in a full checkout, run `git log -1 --format=%h --diff-filter=A -- docs/migration/language.md`.

### Find affected invocations

Run this search in each project, including scripts, CI jobs and editor settings.

~~~sh
rg -n --hidden -g '!.git' -- '--frontend|CLYNX_FRONTEND\b|CRUX_FRONTEND(_CX)?\b|cruxc0|cxfront'
~~~

Check externally managed build commands and environment settings too. If a wrapper constructs
a compiler option dynamically, inspect the command it actually runs.

### Rewrite

Remove the entire `--frontend=cxx`, `--frontend=crux` or `--frontend=clynx` argument.
For example, replace `cruxc check examples/arithmetic.cx --frontend=clynx` with
`cruxc check examples/arithmetic.cx`. The old invocation reports
`E0005: unknown option '--frontend=clynx'`. The same rule applies to the `clynxc` alias.

Remove the ignored `CLYNX_FRONTEND` and `CRUX_FRONTEND` variables and the obsolete
`CRUX_FRONTEND_CX` CMake option. Leave the separate frontend thread-count settings alone.
Build `cruxc` directly in place of `cruxc0` or `cxfront-lib`. Remove any custom steps that
copy the private `cxfront` library or generated bridge header. No source syntax edits are required.

### Verify

From the compiler checkout, put the new compiler on your path and run
`cruxc check examples/arithmetic.cx`. Expect exit code zero. Then rerun your project's normal
build and tests using the updated command or wrapper.

## LC2 — Rename local modules under std

The compiler reserves `std` for the shipped library. This keeps ordinary user
types from acquiring special ownership or layout rules by naming a module
after a library module. The first release containing the change reports
`E0116` even on the entry file. Find the change with
`git log -S declared_std_root -- src/parser.cpp`.

Search your source tree with `rg -n 'module\s+std\s*(::|;)' -g '*.cx'`.
Rename the first component of a local declaration, for example from
`module std::widgets;` to `module app::widgets;`. Move imported sources to
match the new path and change their local imports. Leave imports of the
shipped library alone. A hand-written source plan that uses `std` as a
package ID or dependency alias reports `E0005`. Update the ID and its
references or choose a different alias.

Look for `std` keys under `[dependencies]` in `clynx.toml` or `crux.toml`.
The package manager reports `PKG0004` for that alias. Rename it to a project
name such as `widgets`, change the matching imports and run `clynx fetch` to
refresh the lockfile. A package named `std` can still run tests. Rename the
package if its `tests/*.cx` programs need to import it by name. Check the
entry file with `cruxc check` and rerun the package tests.

## L10.0 — Check async operation handoffs

Find the introducing revision with
`git log -1 --format=%h --diff-filter=A -- docs/architecture/async-handoff.md`.
Earlier versions could send an operation holding a non-atomic reference count to
another thread. Search for `async fn`, `await`, `thread::start` and `thread::scope`
in application and library code.

An operation that accepts a `Shared<T>` argument now fails a `Transfer` bound at
handoff (E0863). For example, replace a worker closure that calls
`task::block_on(move op)` with `task::block_on(move op)` on the caller when the
operation needs to stay local. For a worker, pass transferable inputs instead.

An operation can also retain a local value that violates the markers promised
by its parameters (E0865). If the value is needed after suspension, change
`async fn total(): i32` to `@task::local async fn total(): i32` and run the operation
locally. An enclosing operation awaiting it must also permit a local child. When
the local only serves the current poll, end its scope before the next `await`.
For exclusive resources that can still transfer, use `@task::no_share` instead.
The asynchronous SQL drivers use this policy while holding a cursor, transport
or pooled connection. It never grants permission to move a thread-local value.
See [the working example](../manual/26-async.md#moving-an-operation-between-threads).

If a user annotation was spelled `@task::local` or `@task::no_share`, alias its
module before rebuilding. For example, use `import app::task as tags;` and
write `@tags::local` or `@tags::no_share`. The original spellings now select
compiler directives, even if the module is imported. Other annotations such
as `@task::Trace` keep their meaning.

Run `cruxc check` on the entry point and rebuild the application to check concrete
generic frames. Exercise local execution and every remaining worker handoff.

## L10.0b — Roll back linear values on cancellation

Find the introducing revision with
`git log -1 --format=%h --diff-filter=A -- docs/architecture/linear-cancellation.md`.
Search for `linear struct`, `linear enum`, `async fn`, `gen fn`, `await` and
`yield`. Previously, dropping a suspended operation could silently abandon
a pending linear value. The compiler now reports E0208 if cancellation can
reach a linear value with no rollback destructor.

If the value can be finished early, change
`let t = open(); discard await next(); (move t).finish();` to
`let t = open(); (move t).finish(); discard await next();`.
Otherwise implement a synchronous `drop fn` that releases resources and
rolls back unfinished work. Keep the explicit success path. A by-value
argument needs rollback even if the first statement consumes it, because
the body might never run.

Search for `memory::forget` and `Uninit` too. A generated operation or generator
can own a linear local after the first poll or `next`, even with no arguments.
All generated frames keep their cleanup, including trivial frames, nested
owners and frames passed through generic helpers. Replace `memory::forget(move op)`
(E0102) with a scope that drops `op`. Replace a safe `Uninit.write` (E0830)
with an optional or another owner that drops its contents.

Check stored callbacks as well. Converting a closure to `own Fn`, `own FnMut`
or `own FnOnce` hides its captures. The same restrictions apply even if the
callback only captures an integer. For example, replace
`memory::forget(move callback)` with ordinary scope exit. To hand off work,
move the callback to its next owner. Borrowed callbacks and function pointers
keep their existing rules.

Check containers with a destructor, including lists of operations or stored
callbacks. Their type arguments keep the same cleanup restrictions even if
the allocation is behind a pointer. For a list of linear elements without
rollback, drain the list, consume each element and call `destroy_empty` before
awaiting. The compiler treats the list as potentially populated until then.

Check the entry point, rebuild each concrete generic call and exercise
dropping the operation before polling and after each pending poll. Check
that each live transaction rolls back exactly once and completed work
stays committed.

## L10.11a — Add timers and wake support to custom reactors

Search for `impl task::Reactor` and other implementations of
`std::task::Reactor`. Programs using `OsReactor` directly need no source changes.
Custom implementations must provide two more methods.

- `register_timer(self: &mut Self, at: Instant, waker: Waker): Registration fails io::Error`
  schedules a single wake at or after a monotonic deadline. Dropping the registration
  cancels a pending wake, including from another thread. A stale registration must
  leave a later timer intact.
- `waker(self: &Self): Waker` returns a thread-safe handle that interrupts the current
  or next wait. Waking it after reactor shutdown must be safe. Cancellation uses it
  after marking the task ready.

Check the implementation with `cruxc check`. Run a pending `ctx.done()` through
the executor and cancel it from another thread. Then run it with just a deadline.
Both waits should finish without a polling loop. With `OsReactor`, `len()` now
counts pending timers, and cancellation alone takes no socket registration.
See [the design](../architecture/reactor-deadlines.md).

## L-DX.2 — Optional moves at return

No source changes are required. The [return rules](../architecture/return-moves.md) through
`343007053` implement revised LD-031 (2026-12-12). The return itself marks the
transfer of an owned noncopyable binding or field. Explicit `move` remains valid, including when
supporting earlier compilers that report `E0205` for an omitted return move.

To find candidates, run `rg -n -g '*.cx' 'return\s+(?:(?:ok|err)\(\s*)?move\s+'`. Review each
match in context. For example, a by-value receiver can return an owned field directly.

| Existing spelling | Optional spelling |
|---|---|
| `return move item;` | `return item;` |
| `return move self.field;` | `return self.field;` |
| `return ok(move item);` | `return ok(item);` |
| `return err(move failure);` | `return err(failure);` |

The same choice applies to a function or closure expression body and to the selected value of a
returned `if` or `match`. It stops at ordinary calls. Keep `return consume(move item);` when the
callee takes ownership. Only built-in `ok` and `err` pass return position to their payloads.
Leave moves in assignments, aggregate construction and ownership captures alone. The rules for
`discard`, conditions, scrutinees and block endings are unchanged.

Run `cruxc check` on the entry point and test each exit path. A conflicting loan or deferred read
still prevents a move. When returning one field, check that the remaining fields are dropped once
in the original order. See [Moves at calls and returns](../manual/05-ownership.md#moves-at-calls-and-returns).

## L3.7 — Expression closure results

A closure such as `fn(x: i32) => x * 2` now returns the expression's value.
Previously the missing result type made it a void closure. Code with a
written result type or a block body keeps its meaning.

Check callbacks that require a void result. If you intended to ignore an
ordinary value, write `fn(x: i32): void => x * 2` or use a block. If the
expression returns a `Result`, handle it in the callback or let the caller
handle it. A void annotation alone cannot discard a `Result`.

If the expression needs context, supply the result at the literal, for
example `fn(): i32 fails E => ok(42)`. Adding a type to a later call does
not affect the closure. See [closure results](../architecture/closure-expression-results.md).
