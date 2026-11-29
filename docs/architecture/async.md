# R9 async: operations, leaf futures, cancellation, reactor hook (design only)

Owner: R9 "Async I/O design" gate (ROADMAP `## R9`). Inputs: spec section 12 (async calls = noncopyable operation
values, loans kept to completion, explicit awaits, task scopes), rule 11 (state machines + library executors,
nothing linked by sync programs), Rhift needs R9-1..R9-4 (`C:/repos/rhift/docs/architecture/rhift-design.md`
section 7), Ptah P-004 (timers, fence waits, async file dialogs on one main-thread executor). Calls D1057-D1064 are
defaults -> user review. No code in this step.

## 1. Problem

- Rhift wants `try await core.done(serial)` and `await swap.ready()` inside one long-lived frame-loop task, with no
  executor linked into Rhift and no allocation per await (R9-1, R9-4).
- A library must be able to write a *leaf* operation (fence wait, present wait, timer, file dialog) that any
  executor can drive: poll + waker registration on a native wake source (R9-2).
- Dropping a pending leaf (window closed mid-wait) must deregister synchronously; GPU work is unaffected (R9-3).
- Ptah drives timers, `FenceWait` / `PresentWait` and async dialogs from its main thread today with `WaitHandle` +
  callbacks (`// TEMP WORKAROUND P-004`).
- Generators (`gen fn`, D652) need the same suspend/resume transform.

## 2. Approach

### 2.1 Operation = compiler-generated state machine (spec 12)
- `async fn f(a: A): R fails E` -> a call `f(a)` returns an anonymous operation type `f::Op` (noncopyable, sized,
  stack-placed like any struct; size known at the call). Nothing runs until polled (rule 11 (e): what you see runs
  only when awaited, the name `async` says so).
- Lowering: frontend transform over the checked body (not LLVM coroutines; D1057): each `await` = a state; locals
  live across an await move into the frame struct; borrows across an await keep their loans on the *operation
  value* (spec 12: loans held to completion or drop), checked by the existing region engine with the operation as
  the loan holder. A generic `async fn<B: Backend>` instantiates per type like any generic.
- `fails E` + `try await op`: completion carries `R fails E`; `try` propagates as in sync code.
- `gen fn` reuses the transform: `yield` = a state that returns `Some(v)` from `next()`; no waker (D1063).

### 2.2 The leaf interface (std::task, no executor)
```c
pub enum Poll<T> { ready { value: T }, pending }
pub interface Operation {
    type Output;
    fn poll(self: &mut Self, cx: &mut Context): Poll<Self.Output>;
}
pub struct Waker { .. }     // data pointer + vtable (wake, clone, drop), 2 words, no allocation itself
pub struct Context { .. }   // borrows the Waker for one poll
```
- `await x` on any `x: impl Operation` compiles to the poll loop of the enclosing state machine. A hand-written leaf
  (`FenceWait`) implements `Operation` directly: first poll registers `cx.waker()` with its wake source, returns
  `.pending`; the executor calls `wake` when the source fires; the next poll returns `.ready`.
- Rhift / Ptah link only `std::task` (interfaces + Poll + Waker) - no executor, no reactor (R9-2, rule 11 (b)).
- Pinning: an operation is not moved after its first poll. v1 rule (D1058): `await` borrows the operation `&mut`
  for its whole life (the frame owns it), and an executor's `spawn` takes it by value into storage it never moves;
  the checker refuses a move of a polled operation (moved-after-poll = E02xx, by the move checker, no `Pin` type).

### 2.3 Reactor hook (native wake sources)
- `std::task::Reactor` interface (D1059): `register(self, source: &os::WaitHandle | fd, waker: Waker): Token`,
  `deregister(self, token: Token)`. A leaf asks `cx.reactor()` (optional: `null` -> the leaf falls back to a
  blocking wait thread-free path or reports `.unsupported`).
- Backends in std (opt-in modules, nothing linked unless imported): Windows IOCP + `WaitForMultipleObjectsEx` for
  event handles (fences, timers via waitable timers), Linux epoll + eventfd / timerfd (io_uring later as a second
  backend behind the same interface, D1060), macOS kqueue later.
- Wrapped C engines (curl multi, c-ares, nghttp2) register their fds / sockets through the same hook (R9 row).

### 2.4 Executors are libraries
- `std::task::block_on(op)` (one thread, one reactor) and `std::task::LocalExecutor` (single-thread, main-thread
  safe: Ptah P-004, Rhift frame loop). Multi-thread executor = later (on R8 jobs), not needed by Rhift/Ptah.
- Task storage: `LocalExecutor.spawn(op)` places the operation into caller-provided storage
  (`spawn_in(&mut slot, op)`) or an allocator the call names (rule 11 (a): allocation visible). The frame-loop task
  is allocated once; each `await swap.ready()` reuses the frame (R9-4: steady state allocation-free).
- Async entry points (`async fn main`) stay a later extension (spec 2); a program writes `block_on(run())`.

### 2.5 Cancellation = drop (R9-3)
- Dropping an operation in any state runs its synchronous destructor: drops live frame locals of the current
  state, then the awaited child (recursively). A leaf's destructor deregisters its token from the reactor before
  returning (no async drop, no wake after drop). GPU work / staging retire by epoch in Rhift, untouched (D1061).
- Task scopes (spec 12) join or cancel children before the scope's loans end; cancelling = dropping.
- Wake-after-drop safety: `Waker` holds the executor's task slot index + generation; a stale wake is a no-op.

### 2.6 Ptah P-004 shapes
- Timers: `task::sleep(d): Sleep` leaf over the reactor's timer source.
- Fence / present waits: Rhift `FenceWait` / `PresentWait` leaves over `os::WaitHandle` (Win32 event,
  Vulkan timeline semaphore exported as event / fd).
- Async file dialogs: a leaf over a completion posted by the dialog thread (the OS owns that thread) -> `Waker.wake`
  from another thread: `Waker` is `Share + Transfer` (D1062).

## 3. File map (planned; none exists yet)
- std: `stdlib/std/task.cx` facade + leaves (poll / waker / context, reactor interface, block_on, local executor),
  backends per OS under the std sys tree, `stdlib/std/time` sleep leaf.
- compiler: async transform pass after checking (frame layout, state enum, poll fn), borrow engine: operation as
  loan holder across awaits; checker: `async fn`, `await`, `try await`, moved-after-poll; lowering: poll fn codegen.
- docs: spec section 12 async + cancellation text, manual chapter, this doc's implementation notes.

## 4. Steps (each < 1 h slice; R9 phase, after the gate reviews this doc)
1. std::task core: `Poll`, `Waker` (vtable), `Context`, `Operation` interface, `block_on` busy-poll; hand-written
   leaf test (counter leaf ready on 3rd poll).
2. Reactor hook + Windows IOCP / event backend + Linux epoll/eventfd backend; `Sleep` leaf; drop-deregisters test.
3. Checker: `async fn` signatures, operation types, `await` on `Operation`, `try await`; refuse await outside async.
4. Async transform: frame struct, state enum, poll codegen, locals across awaits; no borrows across await yet.
5. Borrows across await: operation as loan holder; region tests (`&mut Swapchain` held across an await, E02xx on
   conflicting use while suspended), generic `async fn<B>`.
6. Cancellation: drop at every state (destructor per state), stale-wake no-op; ASan / TSan pass (R9-3 test).
7. `LocalExecutor` + `spawn_in` storage + frame-loop sample (R9-4: allocation counter 0 per frame).
8. `gen fn` + `yield` on the same transform (D652).
9. Ptah / Rhift integration rows (FenceWait / PresentWait leaves in Rhift, Ptah timers / dialogs) as friction steps.

## 5. Verify
- Unit: leaf poll sequences, waker clone / drop counts, reactor register / deregister, stale wake.
- Language: accept / reject tests for async fn, await placement, try await, moved-after-poll, loans across await.
- Runtime: frame-loop sample with an allocation counter (0 per frame after warm-up); drop-at-every-state under
  ASan (Linux G4) and TSan (G10) for cross-thread wake.
- Size: a sync hello world links no std::task symbol (rule 11, `pay-for-what-you-use` size gate).
- Perf: state-machine poll vs hand-written C callback loop on the frame-loop sample (paired A/B).

## Calls (defaults; user review)
- D1057: frontend state-machine transform, not LLVM coroutine intrinsics (portable across backends, frame size known
  to the checker, debuggable states).
- D1058: no `Pin` type; "not moved after first poll" is a move-checker rule on operation values.
- D1059: reactor is an interface reached through `Context` (optional), not a global; leaves never name a backend.
- D1060: Linux v1 backend = epoll + eventfd / timerfd; io_uring second, same interface.
- D1061: cancellation = synchronous drop only; no async drop, no cancellation tokens in v1.
- D1062: `Waker` is `Share + Transfer` (wake from any thread); `Context` is neither.
- D1063: `gen fn` shares the transform but not `Operation` (iterators have no waker).
- D1064: executors (`block_on`, `LocalExecutor`) live in std but are opt-in modules; multi-thread executor later.
- D1080 (R9 s1): `Waker` holds its vtable by value (data word + 3 fn pointers, 4 words), not a pointer: a
  `static` cannot hold fn addresses yet (E0862). Revisit when statics take fn addresses.
- D1081 (R9 s2): Linux epoll_event is the x86_64 packed layout (3 u32 words); aarch64 (unpacked, 4 words) waits
  for the Linux arm64 target.
- D1082 (R9 s2): Windows v1 reactor = `WaitForMultipleObjectsEx` over the registered handles + one wake event
  (at most 63 registrations, then `register` fails); IOCP joins when std has sockets. A registration fires once
  (a pending leaf registers again on each pending poll; dropping it deregisters). The reactor's own waker
  signals the wake source, so a fired source also costs one spurious poll.
- D1083 (R9 s3): an `async fn` call's type is a checker-made noncopyable struct `<module>.<fn>$op`
  (Structure::async_fn; fields come with the transform); `await` yields the fn's declared result (`R fails E` stays a
  result, so `try await` is plain `try`). `await` of a named operation polls it in place (no move, D1058); of a
  temporary consumes it. `check` accepts async code; `build` refuses it (E0901) until step 4. New codes: E0920 (await
  outside async fn), E0921 (await on a non-operation).
- D1084 (R9 s4): a poll after `ready` (state = done, 0xFFFFFFFF) or of an unknown state panics P0012, not UB and not
  a silent `pending` (Rust leaves it unspecified; a loud failure is the safe default).
- D1085 (R9 s4): frame = one field per body local (not overlapped per state) + a `$live<sym>` drop flag for each
  local that needs cleanup; layout overlap (locals not live across the same await share bytes) is a later size
  optimization, measured first.
- D1086 (R9 s4): the transform normalizes each `await` into `let $awaitN = await op;` before lowering; shapes it
  cannot lift without changing evaluation order (`&&` / `||`, match arm expressions, loop conditions, `defer`,
  an await after a call in the same expression) stay E0901 with "bind it with `let` first".
- D1118 (if-expr carry): an `if` expression (Expr::Match "if") with an awaiting arm lifts like a statement `if`:
  its condition (and each `else if` one, in its else arm) lifts before it, each awaiting arm's value lifts into
  statements appended to that arm's body (so the await runs only on that path), and an `if` nested inside a
  larger expression is bound to a `$if` local first, in place. `if let PATTERN` / `match` expression arms and
  `&&` / `||` / `??` operands stay E0901. Checker statement forms (D1121: `let x = if ..;` -> `let x;` + an `if`
  statement assigning x) reach the transform as ordinary statements, so awaits there need nothing new.
- D1087 (R9 s4): `void` payloads (`Poll<void>`, void locals) lay out as an empty `{}` record (size 0, align 1),
  so `async fn f()` and `block_on(f())` need no special case.

- D1088 (R9 s5): the operation of an `async fn` with borrowed parameters is a ref struct holding every
  borrowed argument's loans (like `from a, b` over all of them); executors take it as `<ref O: Operation>`.
  No moved-after-poll check yet (D1058 stays open), so a frame slot live across an `await` must not hold a
  loan on the frame itself: E0209 at `build` (positional liveness over the lifted body, loops whole);
  loans reached through a borrowed parameter are fine. An `async fn` returning a borrow stays E0901.

- D1089 (R9 s7): `std::task::local::LocalExecutor` = fixed entry table allocated once (`new(capacity)` /
  `using(capacity, AllocRef)`; full -> `spawn_in` false, no growth); tasks live in caller `Task<O>` slots (op +
  output + link), executor keeps address + type-erased poll thunk `poll_task<O>`. `spawn_in` is `unsafe` (no
  move of executor / slot while spawned); drop of either unlinks the other. Waker data word = entry address (low
  48 bits) | generation low 16 bits (64-bit targets; 16-bit generation wraps after 65536 reuses of one entry);
  wake = atomic flag store, any thread; stale generation -> no-op. Polls only woken tasks (`run_until_stalled`
  once each; `run` spins until empty): leaves must wake before `pending`.

- D1090 (R9 s8): `gen fn f(..): T` = a call returning the checker-made noncopyable `<mod>.<f>$gen`, which
  conforms to `std::iter::Iterator` (Item = T) with `next(self: &mut Self): T?` (no `Context`, no waker:
  D1063). `yield e;` is a statement only inside a `gen fn` body (elsewhere `yield` stays an identifier); the
  transform lifts it like an await (state k, `next` returns Some(v)); the body's end / `return;` answers null and
  every later `next` answers null again (fused, not P0012: a `for` may ask once more). A `gen fn` names its item
  type (void -> E0102), returns only `return;` (E0102), and cannot `await` (E0920; async generators later).
  Borrowed parameters work as for async fn (ref struct `$gen`, D1088).

- D1091 (R9 s9): `FenceWait` / `PresentWait` stay in Rhift (they wrap its fence / swapchain objects); std ships
  only the leaf pattern (`## Worked examples (step 9)`) and the runnable sample `examples/async/frame_loop.cx`
  (built + run debug / release by `test_async_frame_loop_example`). Leaf rule: readiness = the GPU counter, never
  the event state (reset -> re-check -> register), so auto-reset events and a reactor that consumes the signal
  both stay correct. No std `GpuWait` type until a second engine needs the same shape.

## Implementation notes (R9 slice 2, `r9-2`: steps 4 + 6)
- Pipeline: checker -> borrows -> `async_transform` (src/async_transform.cpp, main.cpp) -> partition -> lowering.
  The checker makes `<mod>.<f>$op` conform to `std::task::Operation` (Output = R) with method `poll`
  (`crux_fn_<mod>$<f>$op.poll`, in `Program::async_polls`); `hint()` gives an async call the op type, so
  `block_on(f())` type-checks.
- Transform: lifts awaits (D1086), collects frame slots (params, `let` / `if let` / arm bindings, owned child ops;
  temporaries stay on the poll's stack since none lives across an await after lifting), refuses recursion, then
  measures the frame (`measure_async_frame`).
- Lowering (src/lowering/async.cpp): `f` = constructor (zeroed frame, params moved in, flags set); `f$op.poll` =
  entry block precomputes frame GEPs, switch on `$state` -> start / resume_k / P0012. `await_binding` stores the
  child in its slot, polls it, on pending stores k and returns `pending`; on ready moves the payload into the
  binding, drops the child. `return` = cleanup + `ready` + state done. Drop glue = `drop_async_frame` (slots in
  reverse, guarded by flags) -> cancellation at any state drops exactly what is live (test_async_state_machine
  `cancel`: debug + release; ASan run by hand on the same samples).
- Debug: frame locals are re-declared at every resume block (lldb-async test, H1 rule).
- Left: step 5 (borrowed / generic async fn), stale-wake + TSan (needs step 7 executor), steps 7-9; debt rows `R9 s4`.

## Implementation notes (R9 slice 3, `r9-3`: steps 5, 7, 6 rest, 8)
- Step 5 (D1088): borrowed parameters make `$op` a ref struct; `frame_loans` in src/async_transform.cpp refuses a
  frame-local loan live across an await (E0209). Generic `async fn<B>` not done (still E0901).
- Step 7 (D1089): stdlib/std/task/local.cx (`Task<O>`, `LocalExecutor`, `spawn_in`, generation-tagged wakers);
  `OsReactor.block_on` takes `<ref O>`. test_async_local_executor: 100 frames, allocation count flat.
- Step 6 rest: test_async_local_executor_cross_thread_wake (thread wakes; Linux adds `--sanitize=thread`).
- Step 8 (D1090): parser `gen fn` + `generator_body` flag -> `yield e;` = Expr::Await with `yield_value`; checker
  makes `$gen` (Iterator, `next`), E0102 / E0920 refusals; transform lifts yields like awaits; lowering
  (`Backend::yield_binding`) writes Some(v) into the poll slot, sets state k, returns; the body end / done state
  write null (fused). for-in over a noncopyable call result now moves the hidden `$aN` (was E0205 for any
  noncopyable iterator). lldb-async checks a generator's locals after a resume; test_gen_fn.
- Tooling: fmt-cx parses `async fn` / `await` / `gen fn` / `yield` (tests/debugger/async.cx out of GAP_FILES);
  tree-sitter + TextMate know `gen` / `yield`.
- Left: step 9 (adoption notes), generic async fn, Linux TSan; debt rows `R9 s5` / `R9 s6` / `R9 s7` / `R9 s8`.

## Implementation notes (R9 s5 generic async fn)
- Checker: a generic `async fn` (not `gen fn`: still E0901) makes `$op` a template (generics = the fn's); a call
  returns its instance (`run$op<Tag>`, parametric in a generic body; make_instance maps its borrowed-param fields
  like a closure env, never copyable, cleanup). The poll is a template method (owner generics) over
  `run$op<B>`. `await` on such an instance, or on a generic leaf `GenOp<B>` in a generic body (Rhift F-046 rest),
  records an InstanceCall to the poll; concrete args link at once, parametric ones when the clone substitutes.
- async_transform skips generic bodies. codegen/instances.cpp `async_instance`: the fn's instance gets the
  concrete op instance + its own poll instance (`<poll>$g..`, placed with it), then `async_transform_instance`
  (same Transform + recursion refusal). A poll request (await / `op.poll` / `block_on`'s bound call via
  template_method) creates the fn instance. After instantiation `remeasure_async_frames` re-measures every
  concrete frame and each concrete struct holding one by value (`Task<run$op<Tag>>`).
- Tests: test_async_generic_fn (2 instances, nested generic awaits, `try await`, parametric result, cancel
  mid-await drop order, defer / recursion refusals per instance; debug + release). Debt rows `R9 s5 generic`.

## Worked examples (step 9)
Runnable: `examples/async/frame_loop.cx` (test_async_frame_loop_example, debug + release, exit 0). Adoption
list per repo: `docs/adoption/rhift-veyl-2026-11.md`.

### Rhift `FenceWait` / `PresentWait` (D1091)
- Shape: `ref struct FenceWait impl task::Operation` borrowing the fence (completed counter) + its event
  `&wait::WaitHandle`, plus `target: u64` and `registration: task::Registration?`. `Output = io::Error?` (Rhift:
  `GpuError?` with device-lost).
- `poll`: counter >= target -> drop registration, `ready`. Else reset the event, re-check the counter (a signal
  after the reset is never lost), drop the spent registration, `cx.register(event)`; null (no reactor) -> wake
  self (spin) or block; `pending`. Cancel = drop -> registration drop deregisters (D1061).
- D3D12: counter = `ID3D12Fence.GetCompletedValue()`, arm with `SetEventOnCompletion(target, event)` instead of the
  sample's thread; `UINT64_MAX` = device removed -> `ready { error }`. Vulkan: timeline semaphore exported as a
  Win32 event / sync fd (or a waiter thread over `vkWaitSemaphores` that signals an eventfd).
- `PresentWait`, D3D12: `GetFrameLatencyWaitableObject` = a semaphore (auto-reset per frame: DXGI releases one
  count per frame, each satisfied wait consumes one). No counter, no reset: `poll` = `wait(0)` ok -> `ready`, else
  `cx.register(handle)` -> `pending`. The reactor's `WaitForMultipleObjectsEx` that fires already consumed the
  count -> a fired registration = `ready`; never `wait(0)` again after it (that would eat the next frame).
  Vulkan = `VK_KHR_present_wait` waiter over the present counter (the `FenceWait` body). Sample: an event + counter
  stands in for both.
- Frame loop = one `async fn` (sample `frame_loop`): `await fence_wait(..)` -> reuse frame-in-flight resources ->
  `await present_wait(..)`; loop state lives in the frame, no callback state machine.
- Driver: `OsReactor.block_on(frame_loop(..))` (sleeps in the OS wait between polls). `LocalExecutor` has no
  reactor (D1089): its leaves take the null-registration path (spin) -> use it only for CPU tasks polled once per
  frame (`run_until_stalled`), OS waits under `OsReactor`.
- Generic `async fn<B: Backend>` works (R9 s5, `## Implementation notes (R9 s5 generic async fn)`): it may await
  `FenceWait<B>` / other generic async fns; each instance gets its own frame. Linux TSan run owed (debt `R9 s6`).

### Ptah timers / dialogs
- Timer: `await timer::sleep(Duration.from_millis(n))` (`Output = io::Error?`), same reactor; drop = cancel.
  Sample: three caret-blink sleeps after the frames.
- Dialog / asset decode on an OS thread: leaf saves `cx.waker().clone()` in shared state, the thread stores the
  result then `wake()`s (Waker is Share + Transfer, D1062; test_async_local_executor_cross_thread_wake).
- Keep Ptah's deterministic `App` clock timers (tests inject time); async fits host-driven waits (present, fence,
  dialogs, file watch), not the UI timer wheel.

### Implementation notes (`r9-9`)
- Sample OS glue: manual-reset event (Windows `CreateEventW` / `SetEvent` / `ResetEvent`), eventfd (Linux,
  write / read 8 bytes); a GPU thread bumps `Atomic<u64>` counters in `AtomicShared<Timeline>` and signals.
- Language notes hit while writing it: `&mut T?` parses as `(&mut T)?` (sample groups the leaf state in a
  `CounterWait` ref struct instead); a `thread::start` closure needs `move` on copyable captures too (E0204).
