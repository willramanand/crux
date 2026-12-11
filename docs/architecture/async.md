# Async v2 (G5.A): structured tasks, ambient cancel, async cleanup, pinned frames, reactor timers

Owner: G5.A (clynx-packages `ROADMAP.md` "G5 — std: async serving"). Successor to R9 v1 (design removed in
`76cfb9886` docs consolidation; its calls D1057-D1091 stay valid unless a call below replaces them).
Main consumer: G5.1 std http server (one async-native server, per-core shards, one `LocalExecutor` per shard; own
doc). Inputs: spec §12 (`docs/Crux_Language_Spec.md:757-809`), rule 11 feature filter (spec line 25), manual
`docs/manual/26-async.md`, `docs/architecture/http-perf.md` §4.3 / §7 (gaps G4, G5). Calls D1126-D1147 are
decided by the lead architect (2026-12-11). Step cap: 8 per phase → 4 phases (A1-A4).

## 1. Problem

| # | Gap today | Evidence |
| --- | --- | --- |
| 1 | No structured concurrency: one task = one op; `LocalExecutor.spawn_in` unsafe, caller slots, no scope joins, no borrow-safe children. `join` / `select` missing. Spec promises `tasks { spawn }` + 7 scope rules. | `stdlib/std/task/local.cx:125-152`; manual 26:202-206; spec:773-805 |
| 2 | Cancel exists only as explicit `&Context` threading; async ops clone it per op; poll context named `task::Context` clashes with `std::context::Context` (one name, two concepts). `context` imports `task` → `task` cannot name `Context` (no import cycles, manual 10:367). | `task.cx:114-117`; `async_tcp.cx:820-826`; `context.cx:31-32` |
| 3 | No async cleanup: TLS close_notify, h2 GOAWAY, SQL rollback only sync or manual. Even sync `defer` is refused in any `async fn` that awaits. | `async_transform.cpp:803-805`; spec:552 |
| 4 | E0209: no frame-local borrow may live across `await`, so `await read(&mut s, buf[..])` over a local buffer fails. Std works around it with refcounts + mutexes on single-thread code. | `async_transform.cpp:720-789`; manual 26:142-144; spec:794; §4 |
| 5 | Not yet (E0901): async fn in interfaces, async closures, async generators, recursive async, `async fn main`. No owned interface values. Server handlers need all except generators. | manual 26:208-217; manual 04:636; `async_transform.cpp:899-911`; http-perf §7 G4 |
| 6 | Each pending deadline = one OS timer handle; Windows `OsReactor` caps at ~63 → 64th sleep / deadline gets no wake. Drop-thread rule on `Done` (close while reactor waits). | `reactor.cx:511-519`; `timer.cx:98-117`; `context.cx:728-737`; manual 26:280-283 |

## 2. Approach

### 2.1 Pinned frames: lift E0209 (item 4, first: everything else builds on it)

**Problem.** An op may move between polls (D1088), so frame self-borrows are banned. The `Operation` doc already
promises "not moved after first poll (D1058: move checker, no Pin)" (`task.cx:204-205`), but nothing enforces it.

**Design (D1127).** Pinning = a flow fact checked by the borrow checker. No `Pin` type. Users of `async fn` never
see it.
- **Fixed types**: every `async fn` op (`<f>$op`, made at `checker.cpp:17543-17596`) carries `TypeTraits::fixed`.
  So does any struct / enum holding a Fixed type by value (structural). In a generic body, a param bounded by
  `task::Operation` counts as maybe-Fixed. `own T` cuts it: moving the box does not move `*b`. Hand leaves
  (`Sleep`, `TcpConnectOp`, ...) are not Fixed → they keep moving freely. Opt-in `@task::fixed` for hand types
  that need a stable address.
- **Pinning use** of place `p`: `await p` (named op, polled in place, D1083); `p.poll(cx)`; passing `&mut p` to a
  `pin` parameter. The fact `pinned(p)` stays until `p` is overwritten (old value dropped in place, then new
  value) or its storage ends. Join of branches = union (maybe-pinned counts as pinned).
- **Pin refs**: `&mut p` of a pinned place, or a `pin` parameter, is a pin-ref (flow fact on the reference local).
  Structural: field projections of Fixed type stay pin-refs; non-Fixed fields become plain `&mut`.
  `if let x = &mut p.opt` / `match` bindings inherit it.
- **E0210**: move of a pinned Fixed place, or of a prefix / extension of one; `*r` moved out of a pin-ref; a
  pin-ref or pinned Fixed place handed to a non-`pin` `&mut T` (would allow `memory::replace` / `swap`); a pinning
  use of a place reached through a non-`pin` reference param (the pin would escape to the caller).
- **`pin` parameter modifier** (like `var`): `fn spawn_in(self: &mut Self, pin slot: &mut Task<O>)`. Callers'
  argument place becomes pinned. `task::Operation.poll` is declared `fn poll(pin self: &mut Self, cx: &mut Cx)`.
  Implementations inherit `pin` whether they spell it or not, so the ~45 std leaves need no edits but are checked
  under pin rules.
- **E0209 survives only for `gen fn`** (D1128): `Iterator.next` is not pinning, iterators move freely.

```crux
async fn pump(src: &mut AsyncTcpStream, dst: &mut AsyncTcpStream): u64 fails io::Error {
    var buf: u8[16384];            // frame local
    var total: u64 = 0;
    while (true) {
        let n = try await async_tcp::read(src, buf[0..]);   // view of frame local across await: was E0209
        if (n == 0) { return ok(total); }
        try await async_tcp::write_all(dst, buf[0..n]);
        total += n as u64;
    }
}
```

Why sound: the constructor builds the frame at state 0. No self-borrow exists until the body runs, which only
happens inside `poll`, and the first `poll` pins the place. Executors already poll in place (`task.cx:216-227`,
`reactor.cx:460-472`, `local.cx:247-261` via raw address).

**Rejected.** Rust `Pin<P>` + `Unpin`: wrapper types, projection crates, user noise. Swift / Kotlin / .NET: frame
on the heap (hidden allocation, rule 11a). Go: movable stacks with a runtime + precise GC. Zig (pre-0.11
`@Frame`): manual no-move contract, unsafe; Zig dropped async. Self-relative offsets in frames: pointers escape
into sync callees that store them in ref structs → unsound. Keeping E0209: measured cost (§4).

**Compiler.** Parser `pin` modifier: `src/parser.cpp`, `compiler/src/syntax/grammar.cx` (both frontends,
`main.cpp:617-622`). `Parameter::pinning` + `TypeTraits::fixed` in `src/crux.hpp`. Requirement inheritance in the
checker (spec:681 "receiver capability" match). Pin facts beside `Local::moved_fields` (`borrowing.cpp:930-940`)
with prefix lookup as in `moved_at`; checks at the move site (`borrowing.cpp:6074-6085`) and the `&mut` borrow /
call-argument sites. `frame_loans` runs only for `f.generator` (`async_transform.cpp:815-817`). Snapshot
serializes `fixed` + `pinning`.

**Std.** `task.cx:206-212` gets `pin self`. `local.cx`: `spawn_in` becomes safe (`pin slot`). `Link.owner` points
at the heap entry table, not the executor (`local.cx:145`), so the executor may move. Raw-address thunks stay
internal `unsafe` with the invariant restated.

**Diagnostics.** E0210 (new; note "polled here"). E0209 text → generators only (`diagnostic_index.inc:215`).

**Tests.** `test_async_pin` with ≥ 14 accept / reject cases, adversarial ones included: move after poll; move of
the containing struct; `memory::replace` / `swap` through `&mut`; pin escaping through a non-`pin` param;
maybe-pinned after `if`; reassign pinned slot (ok); box moved while `*b` pinned (ok); generic `O: Operation` field
`&mut` (E0210); leaf with non-Fixed child replaced (ok). The 6 E0209 rejects in `test_async_borrows`
(`tests/test_compiler.py:22352-22373`) flip to debug + release run tests; the `gen fn` one stays E0209. ASan on
Linux.

**Migration.** Manual / tests / fixtures drop `unsafe { spawn_in }`: `tests/fixtures/sql_async/*` (3),
`tests/fixtures/sql_wire/async_tds_*` (2), `tests/std_os/context/async_done.cx`,
`tests/std_os/net/async_connect_cancel.cx`, `examples/async/frame_loop.cx`, manual 26:154-206. The `async_sql`
E0209 workarounds stay (D1147, §4).

### 2.2 Ambient cancel + rename (item 2)

**Rename (D1126).** `task::Context` → `task::Cx`. Matches the `cx` parameter name every site already uses;
"Context" then means one thing in std (vocabulary rule). Sites: std 18 files / 152 hits; tests 11 files / 72 hits;
`examples/async/frame_loop.cx`; `checker.cpp:17604,17615` (`"std.task.Context"` → `"std.task.Cx"`); manual 26;
`http-perf.md:130`; rhift 14 files (migration row).

**Cycle break (D1131).** `Waker` / `WakerVtable` move to new submodule `std::task::waker`, re-exported by
`std::task` (`pub import`, as `archive.cx:16`). `std::context` imports only `task::waker` (for `Hook.waker`,
`context.cx:70,493`). `Done` + `Context.done()` (`context.cx:577,718-857`) move to `std::task` as
`task::done(&ctx)`. `std::task` then imports `std::context`. A1.2 confirms `pub import` works (manual 10:367 says
not yet; std already uses it).

**Design (D1129).**
- `Cx` carries `scope: &context::Context`, always set (root default `Context.none()`). API: `cx.context():
  &Context`, `cx.reason(): Reason?`.
- **Executors own the wiring.** Each task has a context: `task::block_on(&ctx, op)` and
  `OsReactor.block_on(&ctx, op)` take `&ctx` first (R-ctx rule, D1130). `Task.with_context(op, ctx)`, otherwise
  the executor's root. When a task's ctx is cancellable, the executor registers one `hook_waker` per task
  (`context.cx:493`); when it has a deadline, one reactor timer (§2.6). Cost per task, not per leaf.
- **Observed where?** The compiler inserts nothing at `await` (rule 11e; infallible awaits keep their types).
  Contract for std leaves (each leaf doc says so): every poll that could return `pending` first checks
  `cx.reason()`. If done → `ready` with `err(reason.to_io_error())` (`cancelled` / `timed_out`), or the leaf's own
  error wrapping it. So `try await` unwinds through ordinary error paths and cleanup runs (graceful). Cost: one
  acquire load, plus a clock read when a deadline is set.
- **User hooks** (plain library leaves): `try await task::checkpoint()` (CPU loops; fails when done, never
  yields); `await task::yield_now()`; `let ctx = await task::context()` (owned clone).
- **Narrow / shield** (wrapper ops that poll the inner op with a swapped `Cx.scope`): `task::timeout(d, op)`
  (outer `with_timeout`, shares cancel state, no alloc); `task::cancel_scope(op) → (op, Canceller)` (child
  `CancelSource`, one visible alloc); `task::shield(op)` (ignores outer cancel: Trio shield, Kotlin
  `NonCancellable`); `task::shield_for(d, op)` (shield plus own deadline; the form for cleanup). Each wrapper
  registers its own hook / timer while pending and deregisters on drop.
- **Graceful vs abort**: ctx cancel = graceful (leaves fail → exits run → async drops awaited, §2.3). Drop of the
  op = abort (sync drop only). Spec §12 rule 4 holds: cooperative; CPU loops need `checkpoint`.
- **Async std drops explicit `ctx` params** (`AsyncTcpStream.connect*`, `TcpConnectOp.new`,
  `AsyncTlsStream.connect`); `task::timeout` / `cancel_scope` replace them. Sync std keeps R-ctx unchanged.

```crux
async fn fetch_pair(c: &mut Client, a: StringView, b: StringView): Pair fails HttpError {
    let x = try await task::timeout(Duration.from_secs(2), c.get(a));   // narrowed ambient ctx
    let y = try await c.get(b);                                          // whole-task deadline
    return ok(Pair { x: move x, y: move y });
}
```

**Rejected.** Explicit `ctx` param on every async fn (Go, .NET token): noise on every signature; spawned children
pass it by hand. Compiler-checked cancel at every await (Kotlin / Trio raise at suspension): no exceptions in
Clynx; every await would turn fallible. Swift cooperative `isCancelled` + std ops throwing `CancellationError` is
the model adopted, with a `Result`, not a throw.

**Diagnostics.** None new (library). **Tests.** Cross-thread cancel wakes a task pending on an infallible `await
yield`-loop + a leaf; deadline under `run_local` beyond 63 concurrent (after A3.1); shield ignores outer cancel but
keeps its own deadline; dropped wrapper deregisters (no wake after drop); table-driven: each std leaf finishes
`cancelled` within 1 poll after cancel.

### 2.3 Async cleanup: `async drop fn` (item 3)

**Design (D1132).**

```crux
linear struct Txn { conn: &mut Conn; }
async fn Txn.commit(self: Txn) fails SqlError { ... }          // success path consumer (linear rule)
async drop fn Txn(self: &mut Txn) {                            // error / cancel exit inside an async fn
    match await self.conn.rollback() { ok() => {}, err(_) => { self.conn.mark_broken(); } }
}
drop fn Txn(self: &mut Txn) { self.conn.mark_broken(); }      // abort (frame dropped) / sync context
```

- Declared in the type's module, `self: &mut T`, no `fails` (like `drop fn`). The body may await.
- **Runs** when a live value of such a type leaves scope inside an `async fn` on any exit that runs cleanup:
  fallthrough, `return`, `try` error, `break` / `continue` out of the block. Linear values on error exits count
  (manual 07:122 "cleaned up normally" now includes the async step).
- Order: reverse declaration (manual 07:112). Each one is awaited under `task::shield_for(cx.grace())`, then the
  sync `drop fn`. Grace = executor setting, default 5 s.
- Structural: a struct holding such fields by value gets generated async glue (fields in reverse). Collections /
  sync code / `gen fn` / an aborted frame get the sync drop only.
- Moved-out values skip it (drop flags exist, `lowering/async.cpp:282-292`).
- **Abort**: dropping a frame mid-cleanup drops the pending cleanup op, then the sync drop. No async work ever runs
  from a destructor (D1061 kept).
- **Sync `defer` across awaits (D1134)**: lift the refusal. Deferred-call args become frame slots with a live
  flag. Exits run them in scope order. `drop_async_frame` also runs pending defers (sync), so abort may run them,
  like locals.
- **No `async defer` in G5.A (D1133)**: one way; a one-off async exit action = a tiny guard type with
  `async drop fn`. Revisit with G5.1 evidence.

**Rejected.** .NET `await using`: explicit marker per binding; Clynx sync drop is implicit and linear covers the
must-not-forget case. Rust `AsyncDrop` (unstable) is closest; adopted shape. Kotlin `finally {
withContext(NonCancellable) }` = our shielded run, implicit. Swift has no async deinit. Trio `aclose` + shield is
manual. Go `defer` + sync `Close`. Zig lazy `defer` would clash with Clynx eager `defer` args (spec:552).

**Compiler.** Parser ×2: `async drop fn`. Checker: registration + signature rules; structural glue. Transform:
before each exit edge with async-droppable live locals, insert `let $cleanupN = await task::shield_for(...,
T.async_drop(&mut v))` guarded by the drop flag; `try` exits in async fns expand to a statement `match` + `return`
when needed; resume states count in `async_states`. Lowering: no new primitive.

**Diagnostics.** E0922: `async drop fn` misuse (wrong module / fails / signature). Opt-in lint: sync drop of an
async-drop type in sync code (default off).

**Tests.** Runs on return / try / fallthrough / cancel (graceful), not on frame drop (abort, sync only); order vs
locals and `defer`; grace expiry; linear `Txn` commit / rollback paths; generic instance; debug + release; ASan.

**Adoption.** `AsyncTlsStream` (close_notify then shutdown); `Group` (§2.4).

### 2.4 Structured concurrency (item 1)

**Design (D1135, D1136).** Two tiers, both borrow-safe through ref-struct loans (D1088 + E0202). No `Transfer`
bound: children always run on the parent's executor thread.

- **Inline combinators** (leaf ops, zero alloc, children polled inside the parent's poll): `task::join(a, b)`,
  `task::join3(a, b, c)` → tuple of outputs; `task::select(a, b)` → `task::Either<A.Output, B.Output>`. First
  ready wins, losers dropped (abort). Std leaves document cancel-safety; readiness reads lose nothing. Children may
  borrow parent locals (needs §2.1).

  ```crux
  var a = Buffer.new(); var b = Buffer.new();
  let (ra, rb) = await task::join(fetch(x, &mut a), fetch(y, &mut b));   // &mut a twice → E0202
  ```

- **`task::Group<ref O: Operation>`** (Swift TaskGroup / Trio nursery):
  - **Storage.** Fixed-capacity slot table from `Group.using(cap, alloc)` / `Group.new(cap)`: one visible
    allocation; addresses stable, so `Group` itself may move.
  - **Spawning.** Children link into the current executor through `Cx.spawner` (`task::Spawner` interface: link /
    unlink / wake, implemented by `LocalExecutor`, `OsReactor` executors, `block_on`), so they progress while the
    parent awaits anything. With no spawner they are polled inline on group awaits (documented degraded mode).
    `await g.spawn(op)` waits for a free slot (backpressure); `g.try_spawn(op): O?` returns the op when full.
  - **Child context.** Each child gets ctx = group scope (`CancelSource.child_of(cx.context())`, one alloc per
    group).
  - **Results.** `await g.next(): O.Output?` in completion order. A `void`-output child frees its slot when done
    (fire-and-forget servers don't fill up). Other outputs wait in their slot until `next()` (spec rule 2: nothing
    dropped silently).
  - **Failure policy.** No implicit first-error policy (spec rule 5): `g.cancel()` is explicit.
  - **Consuming (linear: forgetting is E0208).** `await (move g).close(): task::Unobserved<O.Output>` cancels the
    rest, joins, reports outputs not taken.
  - **Error / cancel exits.** `async drop fn Group` = cancel + join (graceful).
  - **Abort.** Frame drop → sync drop unlinks + drops children before the parent's storage dies (spec rule 3).
  - **Leak safety.** A borrowing group is a ref struct (E0207 blocks heap / leak), and linear blocks
    `memory::forget` (E0102). So children cannot outlive their borrows.

  ```crux
  async fn accept_loop(l: &mut AsyncTcpListener, app: &App) fails io::Error {
      var conns = task::Group<handle_conn.Op>.new(4096);
      while (true) {
          let s = try await l.accept();                 // shutdown → cancelled → error exit → group joins
          await conns.spawn(handle_conn(move s, app));  // child borrows parent param `app`
      }
  }
  ```

- **`.Op` type path (D1137).** `f.Op` names the op type of `async fn f` (`run<Tag>.Op` for generic instances,
  `H.handle.Op` for interface methods, §2.5). Needed to spell `Group<O>`, slots and erasure.
- **Executor rework (needed by Group + G5.1).** `LocalExecutor` gets an intrusive ready queue (atomic MPSC of entry
  indices); today `poll_woken` scans all entries per tick (`local.cx:167-201`), O(capacity) per wake. New entry
  state `running` (checked out): unlink of a running entry waits for the poll to return. This is the G5.1 handoff
  invariant (§3).
- **Spec `tasks { spawn }` block** (spec:779) not built (D1146): `Group` + async drop meets rules 1-7 with no new
  grammar. Revisit if usage shows boilerplate.

**Rejected.** tokio `spawn` (`'static + Send`, alloc per task, unstructured). Go goroutines + WaitGroup and .NET
hot `Task` + `WhenAll` (unstructured, leaks easy). Kotlin `coroutineScope` first-failure-cancels: kept explicit
(`Group.fail_fast()` later if wanted). Rust `FuturesUnordered`: no independent progress → degraded mode only. Zig:
no scopes.

**Compiler.** `.Op` type path (parser ×2, checker resolution to `async_op` / instance). Rest = library.
**Tests.** join / select borrow matrix (E0202); Group: children borrow parent local and param, void auto-free,
`next` order, spawn backpressure, cancel → children see `cancelled`, error exit joins, frame drop aborts; E0208 on
forgotten `close`; TSan cross-thread wake of a child; bench vs `spawn_in` (§4).

### 2.5 Not-yets (item 5)

- **Async fn in interfaces (D1138).** `async fn handle(self: &Self, ex: &mut Exchange): Response;` is a
  requirement. Each impl's op type is an associated type `H.handle.Op`; calls dispatch statically through
  generics (zero cost, monomorphized; `codegen/instances.cpp:853` poll instances). Through `&I` the method is E0421
  (not object-safe, manual 04:624-627); other methods keep working. Dynamic dispatch is a library:
  `task::ErasedOp<T>` + `task::OpVtable { size, align, start_into, poll, drop }`, built per instance by a generic
  registration fn; places the op into **caller storage** (slab / arena / heap): rule 11a visible, zero alloc with
  a slab. Lifts `async_sql`'s `AsyncOp` / `AsyncUnitBox` / `erase_op` (`async_sql.cx:131-180`,
  `driver.cx:495-530`). `new`-boxed sugar for `&I` async calls waits for owned interface values (manual 04:636).
  Rejected: Rust `async-trait` (hidden `Box` per call); Swift / Kotlin / .NET (heap frames always).
- **Async closures (D1139).** `async fn [captures](params): R { body }` literals, and interfaces `AsyncFn` /
  `AsyncFnMut` / `AsyncFnOnce` with an associated `Op` (borrows env + args → ref struct op). A named `async fn`
  used as a value is an env-less implementor (own type; erases only through `ErasedOp`). Same capture rules as
  closures (manual 18). Owned form `new async fn [move ..]` → `own AsyncFn*`.
- **Streams (D1140).** `task::Stream { type Item; fn poll_next(pin self: &mut Self, cx: &mut Cx):
  Poll<Self.Item?>; }`. `async gen fn f(): T` (the transform already shares await / yield states, D1090).
  `for await (x in s)`, plus `await s.next()`. Body streams use `AsyncRead` (caller buffer, zero copy); `Stream`
  is for message-shaped data (ws messages, SSE).
- **Recursive async (D1141).** `await task::boxed(walk(child))`. `BoxedOp<T>` = `ErasedOp` over the heap,
  allocation visible by name. The E0901 message (`async_transform.cpp:904-908`) names it.
- **`async fn main` (D1142).** Lowering emits `fn main()` running `task::rt::main_entry(main.Op)`: an `OsReactor`
  + `LocalExecutor`. Root ctx cancelled by Ctrl-C / SIGTERM through `os::signal::cancel_on`; a second signal
  restores default actions. Integer result rule as spec:119. Only programs with `async fn main` link it (rule 11b).

### 2.6 Reactor (item 6)

- **Timer heap (D1143).** Per-reactor 4-ary min-heap `(deadline, waker, id, gen)` (Go per-P heap; libuv binary
  heap). New `Reactor.register_timer(at: Instant, waker): Registration`; drop = O(log n) remove by index. Poller
  wait timeout = heap min. `Sleep` (`timer.cx:17-79`) and deadline wakes (`task::done`, per-task deadlines,
  `task::timeout`) use it; OS timer objects gone. Removes the 63-handle failure mode for timers and the `Done`
  drop-thread rule. Precision: Windows `GetQueuedCompletionStatusEx` ms timeout + `poll::request_fine_timer`
  (`poll.cx:399-411`) on demand; Linux `epoll_pwait2` (ns, ≥ 5.11) else ms rounding up; macOS `kevent` timespec.
  Wheel only if the A3.4 churn bench says so.
- **Completion IO (D1144): later.** G5 stays readiness-based: epoll / AFD+IOCP / kqueue. Owned-buffer completion
  API (`read_owned(buf: IoBuf): (IoBuf, usize)`) added only with an io_uring backend, gated by http-perf S16 A/B.
  The server's sans-IO shard can adopt it internally without a user API change.
- **kqueue**: designed + coded behind `@target::os("macos")` in `poll.cx` (same `Poller` interface), untested
  until a Mac exists.
- Generic `WaitHandle` registrations keep the Windows 63 cap (`reactor.cx:511-519`); lift later via
  `NtAssociateWaitCompletionPacket` (not on the G5.1 path: server uses sockets + timers only).

## 3. How G5.1 sits on this (validation sketch; full design = server doc)

```crux
pub interface Handler {
    async fn handle(self: &Self, ex: &mut Exchange): Response;   // static dispatch: H.handle.Op
}
// plain `fn(&mut Exchange): Response` → impl Handler with Op = task::Ready<Response> (no frame, no state)
// `async fn get_user(ex: &mut Exchange): Response` / async closures → impl Handler through AsyncFn
app.get("/users/{id}", get_user);          // generic route<H: Handler + Share>: erased once into OpVtable
```

- **Shard.** One OS thread = `OsReactor` (poller + timer heap) + `LocalExecutor` (ready queue) + request frame
  slab. Slab size classes from max `OpVtable.size` over routes registered at `serve` (zero alloc per request;
  oversize → heap, counted metric). h1 / h2 / h3 / TLS conn state machines stay sans-IO, driven by the shard loop
  (http-perf §4.3), not as tasks. Each request = one task whose frame borrows its `Exchange` (same slab slot,
  pinned).
- **Ctx flow.** Request scope = child of conn scope (client gone / h2 RST_STREAM) = child of server scope
  (shutdown). It is the task's ambient `Cx.scope`; `ex.context()` returns the same one. Shutdown = graceful cancel
  → handlers' leaves fail → async drops (GOAWAY / close_notify) under grace → then abort.
- **Bodies.** `ex.body()` → `BodyReader impl AsyncRead`; `try await ex.read_body(limit)`. Streaming response =
  `BodyWriter impl AsyncWrite` (write readiness = backpressure). WS: `try await ex.upgrade()` → `WsConn`
  (`await ws.recv()` / `send`; `Stream` of messages after A4.4). Per-conn fan-out = `task::join` or `Group`.
- **Blocking.** `await pool.run(new fn [move q](): Rows { db.query(q) })` on `task::blocking::Pool` (D1145:
  explicit pool value, elastic ≤ max threads, `F: FnOnce + Transfer`, result `Transfer`, abandon on drop).
  Slow-runner handoff stays the safety net for sync code that blocks inside `poll`; needs the A2.4 `running`
  entry state.
- **Needs from G5.A**: A1, A2.1-A2.4, A2.6, A2.8, A3.1, A4.1-A4.3. A4.4-A4.5 nice to have.

## 4. Measure first (evidence + benches)

Measured 2026-12-11 (cairn `main` @ `87e8a2307`):

| What | Count |
| --- | --- |
| E0209 reject cases in tests | 6 async + 1 ref-struct holder (`test_compiler.py:22352-22373`) |
| `async_sql.cx` E0209 dodge: `AtomicShared<AsyncConnBox>` handle / `conn.clone()` sites | 193 (comment `:508` "zero E0209") |
| `.lock()` on a single-thread async conn (mutex only for the dodge) | 90 in `async_sql.cx` |
| `AsyncIoPair` move-in / move-out sites (`driver.cx:533-562`) | 51 across `async_sql/*` |
| `async fn` / `Operation` impls in std | 13 files; ~45 hand leaves |
| `task::Context` sites | std 152 / tests 72 / rhift 14 files |
| Blocking call inside a poll | `async_tcp.cx:795` (`resolve_host`) → A2.8 pool |

Benches (paired A/B in the quiet window):

1. Leaf cancel-check overhead: `tests/fixtures/sql_async/tcp_1000_echo.cx` req/s before / after A2.3. Budget ≤ 1 %.
2. `run_until_stalled`, 10k entries / 1 woken: before / after A2.4. Expect O(1) vs O(n).
3. Group spawn + complete ×1M vs `spawn_in` slots: alloc count flat; ≤ 1.2× time.
4. Timer churn 100k insert / cancel heap vs a wheel prototype (A3.4) → D1143 stays or the wheel comes in.
5. Frame sizes of std async ops (`memory::size_of<f.Op>()`) before / after async drop + defer slots; feed G5.1
   slab classes; layout overlap (D1085) only if handler frames > 4 KiB.
6. Frame-loop allocation counter stays flat (`test_async_local_executor`).
7. Size gate: a sync hello world links no `std::task` symbol.

## 5. File map

| File | Change |
| --- | --- |
| `src/parser.cpp`, `compiler/src/syntax/grammar.cx` | `pin` param; `async drop fn`; `.Op` type path; async closure literal; `async gen fn`; `for await`; `async fn main` |
| `src/crux.hpp` | `Parameter::pinning`, `TypeTraits::fixed`, async-drop links on `Structure` / `Function` |
| `src/frontend_cx/ast_schema.hpp`, `compiler/src/abi.cx:10` | schema tags; `CxfAbiVersion` bumps (§8) |
| `src/checker.cpp:17543-17665` | op `fixed` trait; `Cx` lookup; `pin` inheritance; `.Op`; interface async requirements; `AsyncFn*`; async drop registration + glue; `Stream` conformance |
| `src/borrowing.cpp:930-940, 6074-6085` + borrow / call sites | pin facts, pin refs, E0210 |
| `src/async_transform.cpp:720-817, 899-930` | E0209 → gen only; `defer` slots; exit-edge cleanup awaits; recursion hint `task::boxed` |
| `src/lowering/async.cpp:172-292`, `src/lowering/module.cpp` | defer run + drop; `async fn main` entry |
| `src/codegen/instances.cpp:853` | poll instances for interface methods / closures |
| `src/std_snapshot.{hpp:37,cpp}` | serialize `fixed` / `pinning`; version bump |
| `src/diagnostic_index.inc:215` (+ new) | E0209 text; E0210, E0922 |
| `src/formatter.cpp` | new syntax |
| `stdlib/std/task.cx` | `Cx`; `pin` poll; `block_on(&ctx, op)`; `checkpoint` / `yield_now` / `context`; `Ready`; `done` (moved) |
| `stdlib/std/task/waker.cx` (new) | `Waker` / `WakerVtable` (cycle break) |
| `stdlib/std/task/scope.cx` (new) | `timeout`, `cancel_scope`, `shield`, `shield_for`, `join*`, `select`, `Either` |
| `stdlib/std/task/group.cx` (new) | `Group`, `Unobserved`, `Spawner` |
| `stdlib/std/task/erased.cx` (new) | `ErasedOp`, `OpVtable`, `boxed` |
| `stdlib/std/task/stream.cx` (new) | `Stream`, `next` leaf |
| `stdlib/std/task/blocking.cx` (new) | `Pool`, `run` op |
| `stdlib/std/task/rt.cx` (new) | `main_entry` |
| `stdlib/std/task/local.cx` | safe `spawn_in`; table-header link; ready queue; per-task ctx; `running` state; `Spawner` |
| `stdlib/std/task/reactor.cx` | timer heap; `register_timer`; ctx-aware `block_on` / `run_local`; `Spawner` |
| `stdlib/std/task/timer.cx` | `Sleep` on reactor timers (OS timer only with no reactor) |
| `stdlib/std/task/poll.cx` | kqueue backend (macOS cfg) |
| `stdlib/std/context.cx` | imports `task::waker` only; `Done` moved out |
| `stdlib/std/net/async_tcp.cx`, `async_tls.cx` | `Cx`; leaf rule; ambient ctx; DNS via pool; TLS `async drop fn` |
| other leaves: `fs/watch`, `net/{tcp,udp,quic/endpoint}`, `os/signal`, `process/child`, `sql/async_sql*`, `sql/pool` | `Cx` rename + leaf rule |
| `tests/test_compiler.py`, `tests/std_os/**`, `tests/fixtures/sql_*`, `examples/async/frame_loop.cx` | new / converted tests |
| `docs/manual/26-async.md`, `13-diagnostics.md`, `07-cleanup.md`; spec §12 (`:790-808`); `docs/std-index.md` (regen) | docs |
| clynx-packages `docs/std-migration.md`; rhift (14 files) | migration rows |

## 6. Steps

`[S]` = fully specified (cheap builder), `[O]` = judgement. Gate per step = cairn build + the named tests (debug +
release); phase end = full async suite + `test_manual.py` + Linux ASan / TSan + size gate.

**Phase A1: foundations (pin, E0209, defer)**

1. `[S]` Rename `task::Context` → `task::Cx` (all §2.2 sites; checker lookup `:17615`). Check: `grep -r
   "task::Context" stdlib tests examples src docs` = 0; `-k "async or gen_fn"`; std_os context / net tests;
   migration row.
2. `[O]` Split `std::task::waker`; move `Done` → `task::done(&ctx)`; `std::context` drops its `task` /
   `task::timer` imports. Check: std builds; `tests/std_os/context/async_done.cx`, `cancel_wait.cx`; migration row.
3. `[O]` `pin` param modifier (both parsers, AST, formatter, signature-match + requirement inheritance;
   `Operation.poll` = `pin self`). Bump `CxfAbiVersion` 13→14. Check: parse / format round-trip; impl-without-`pin`
   accepted; `pin` on a non-reference param = E0102.
4. `[O]` `fixed` trait + pin facts + pin refs + E0210 in `borrowing.cpp`. Check: new `test_async_pin` matrix
   (≥ 14 cases); full std build clean (list leaves it flags in impl notes).
5. `[O]` Lift E0209 for `async fn` (gen-only), update E0209 text, bump `std_snapshot_version` 3→4. Check:
   `test_async_borrows` rejects become run tests; `test_async_state_machine`; `test_std_snapshot_generic_async_ops`;
   Linux ASan on converted samples; `pump` example runs.
6. `[S]` Safe `spawn_in(pin slot)`; `Link.owner` → table header; remove `unsafe` at the 8 call sites + manual.
   Check: `test_async_local_executor` (+ reject: move slot after spawn = E0210; executor moved while spawned = ok);
   migration row.
7. `[O]` Sync `defer` across awaits (lift `async_transform.cpp:803-805`). Check: defer runs on return / try /
   fallthrough and on frame drop at each state; order with locals.
8. `[S]` Docs: manual 26 (pin rule, E0210, borrowed locals, defer), 13 (E0209 / E0210), spec:794 rewritten. Check:
   `test_manual.py`.

**Phase A2: cancel, structure, cleanup**

1. `[O]` `Cx.scope`; `block_on(&ctx, op)` / `OsReactor.block_on(&ctx, op)`; per-task hook + deadline wake;
   `checkpoint` / `yield_now` / `context`. Check: cross-thread cancel wakes an infallible-await task; deadline;
   migration row.
2. `[O]` `timeout` / `cancel_scope` / `shield` / `shield_for` wrappers. Check: nesting, drop deregisters, shield
   keeps own deadline.
3. `[O]` Leaf rule across all std leaves; drop explicit ctx in async std; `async_connect_cancel.cx` → ambient.
   Check: table-driven cancel test per leaf; bench 1 (≤ 1 %); migration rows.
4. `[O]` `LocalExecutor` ready queue + `running` state + `Spawner`; reactor / `block_on` executors implement
   `Spawner`. Check: bench 2; TSan cross-thread wake; frame-loop alloc flat.
5. `[S]` `join` / `join3` / `select` / `Either` + `.Op` type path (parser ×2, checker). Check: borrow matrix;
   `f.Op` / `run<T>.Op` resolve; E0202 on double `&mut`; CxfAbi bump.
6. `[O]` `async drop fn` (parser ×2, checker, glue, exit-edge awaits, grace); `AsyncTlsStream` adopts it. Check:
   §2.3 tests; ASan; E0922 cases; TLS close_notify seen by peer on graceful cancel, not on abort.
7. `[O]` `Group` (linear, async drop, void auto-free, `next` / `spawn` / `try_spawn` / `cancel` / `close`). Check:
   §2.4 tests; bench 3; TSan.
8. `[O]` `task::blocking::Pool` + `run`; `async_tcp` DNS through it. Check: result + wake across threads; abandon
   on drop; TSan; `connect_host` no longer blocks the executor.

**Phase A3: reactor** (may run as lane 2 beside A2; disjoint files except `reactor.cx` A2.1 / A2.4 → rebase)

1. `[O]` Timer heap + `register_timer`; `Sleep` + deadline wakes on it; drop-thread rule removed. Check: 10 000
   concurrent sleeps under `run_local` on Windows all fire (was 63); cross-thread drop no UB (TSan); manual
   26:280-283 deleted.
2. `[O]` Precision: `epoll_pwait2` probe + fallback; Windows fine-timer on sub-15 ms deadlines. Check: 1 ms sleep
   p99 < 3 ms on both OSes.
3. `[O]` kqueue backend + timer path behind macOS cfg. Check: `cruxc check --target` macOS; marked untested.
4. `[S]` Bench 4 heap vs wheel. Check: numbers in impl notes; D1143 kept or amended.

**Phase A4: interfaces, closures, erasure, streams, main**

1. `[O]` `async fn` in interfaces (static) + `H.m.Op`; `&I` call = E0421. Check: generic dispatch test (2 impls,
   borrowed args, `try await`); E0421 reject.
2. `[O]` Async closures + `AsyncFn*` + fn items as values. Check: borrow / move capture matrix; `own AsyncFn`;
   handler-shaped sample.
3. `[O]` `ErasedOp` / `OpVtable` (caller storage) + `task::boxed`; recursive async sample. Check: slab placement
   zero-alloc; recursion depth 1000 runs; ASan.
4. `[O]` `Stream`, `async gen fn`, `for await`. Check: generator awaits + yields; drop mid-stream drops live locals;
   CxfAbi bump.
5. `[O]` `async fn main` + `task::rt`. Check: exit code; Ctrl-C cancels the root (`GenerateConsoleCtrlEvent` /
   `kill -INT`); sync program links no `task::rt`.
6. `[S]` Docs close-out: manual 26 rewrite, spec §12 task-scope gate (`:806-807`) recorded, `std-index` regen,
   implementation notes. Check: `test_manual.py`; doc links.

## 7. Verification

- Language: `test_async_pin`, converted `test_async_borrows`, defer / async-drop / `.Op` / interface / closure /
  stream / main tests, debug + release, each with accept + reject (new guards shown failing on the old compiler).
- Runtime: cancel at every state of a sample frame (graceful vs abort observable through counters); Group stress
  (spawn / cancel / drop races) ASan + TSan on Linux; Windows 10k timers.
- Std: every leaf's cancel row; `tcp_1000_echo`, `tls_async`, sql async fixtures green.
- Perf: benches 1-7 (§4) in the quiet window, numbers in impl notes.
- Downstream: rhift builds after the rename / `block_on` rows (M step owner); weft unaffected until G5.1.
- Sign-off: automated = the gates above. Manual = user runs `examples/async/frame_loop.cx` + Ctrl-C on an
  `async fn main` sample on Windows + Linux.

## 8. Format-bump plan

- `CxfAbiVersion` (`compiler/src/abi.cx:10`, currently 13): +1 per merged step that adds AST tags (A1.3, A2.5 /
  A2.6, A4.1 / A4.2 / A4.4 / A4.5). Host check `frontend_cx/host.cpp:305` refuses mismatch.
- `std_snapshot_version` (`src/std_snapshot.hpp:37`, currently 3): +1 at A1.5 (`fixed` / `pinning` bits) and A2.6
  (async-drop links). Coordinate with G5.0 (snapshot accepts async units, `std_snapshot.cpp:1447,1677,5759-5777`):
  whichever lands second rebases and takes the next number; reader rejects mismatch (`std_snapshot.cpp:5028-5030`).
- No lockfile, daemon protocol or user file format change.

## 9. Security-review points

Memory safety is the product here:
- **A1.4 / A1.5 / A1.6**: pin soundness. Reviewer at high effort + adversarial test list (spec:792). Proof sketch
  (§2.1 "Why sound") goes into impl notes.
- **A2.4 / A2.7 / A2.8**: unsafe executor linking, cross-thread wakes, blocking pool. Reviewer high, TSan, stress.
- **A3.1**: reactor FFI + handle lifetime (unsafe).
- **Snapshot bumps**: G5.0's reviewer checks bounded reads for the new fields.

Server untrusted-input review lives in the G5.1 doc.

## 10. Calls (lead architect, 2026-12-11)

- **D1126** `task::Context` → `task::Cx`.
- **D1127** Pin = flow facts + `pin` param modifier + `fixed` trait (frames, structural, `Operation`-bounded
  generics); E0210; no `Pin` type. Replaces the open half of D1058 / D1088.
- **D1128** E0209 kept for `gen fn` only.
- **D1129** Ambient ctx in `Cx`. Std leaves observe it on each poll; compiler adds nothing at `await`; async std
  drops explicit `ctx` params, sync std keeps R-ctx.
- **D1130** `block_on` / `OsReactor.block_on` take `&ctx` first.
- **D1131** `Waker` → `std::task::waker`; `Done` → `task::done(&ctx)` (cycle break).
- **D1132** `async drop fn`: implicit await at scope exit in `async fn`, shielded, grace 5 s / executor, then sync
  drop; abort = sync only; lint off by default.
- **D1133** No `async defer` in G5.A.
- **D1134** Sync `defer` allowed across awaits; runs on abort too.
- **D1135** `join` / `select` = inline leaves; `select` drops losers (abort); leaves document cancel-safety.
- **D1136** `Group`: executor-linked, fixed capacity, linear, void auto-free, explicit cancel (`Group.fail_fast()`
  later if wanted).
- **D1137** `<async fn path>.Op` names op types.
- **D1138** Async interface methods: static only; `&I` = E0421; dynamic via `ErasedOp` into caller storage.
- **D1139** Async closures + `AsyncFn*`; async fn items as values.
- **D1140** `Stream` + `async gen fn` + `for await`; bodies use `AsyncRead`.
- **D1141** Recursion via `task::boxed`.
- **D1142** `async fn main` = `OsReactor` + `LocalExecutor`, signal-cancelled root.
- **D1143** Timers = per-reactor 4-ary heap; wheel only on bench evidence; `WaitHandle` 63 cap lifted later.
- **D1144** Readiness IO for G5; owned-buffer completion API only with io_uring (S16 gate).
- **D1145** `task::blocking::Pool` explicit value; elastic threads ≤ max.
- **D1146** No `tasks { spawn }` grammar now.
- **D1147** `async_sql` E0209 workarounds not migrated in std; the warp split removes them, A/B then.

## 11. Implementation notes

(Filled per step: what landed, leaves fixed under E0210, bench numbers, deviations.)
