# R8 concurrency I: threads, scoped jobs, sync, stdout lock (R8.0)

Spec: `docs/Crux_Language_Spec.md` section 12 (Shared safety model, Staging). Roadmap: `ROADMAP.md` `## R8`.
Builds on H4 (docs/architecture/memory-model.md: `Atomic<T>`, `static`, Share / Transfer). Async = R9, out of scope.

## Problem
- Spec wants OS threads, scoped worker jobs with borrows, mutexes, bounded channels, Share / Transfer; joining
  must be a primitive, not a forgettable destructor. Rhift (G2+) needs a job system + linear join (R8-5).
- Single-thread runtime state today: stdout buffer + hook + busy flag (`runtime/stdout.c:13-35`), unlocked
  `out_write` / `out_flush` (`stdlib/std/io.cx:621-704`), panic path (`runtime/panic.c:159`), resource counter
  (`runtime/panic.c:224`). `--sanitize=thread` = E0816 (`src/main.cpp:675-676`). MainThread open items
  (`docs/architecture/game-ergonomics.md:150-162`).
- Panics abort, no unwinding (spec section 8) -> no poisoning, no panic payload through join.

## Approach

### 1. Threads (`std::thread`)
```crux
let h = thread::spawn(fn [move data](): u64 { return sum(&data); });
let total = h.join();
```
- `thread::spawn<F: FnOnce(): R + Transfer, R: Transfer>(f: F): JoinHandle<R>`; captures must be owned (a borrowing
  closure is a ref struct -> existing E0204). OS failure -> panic (Rust); `Builder.new().name(t).stack_size(n)
  .spawn(f): JoinHandle<R> fails io::Error`. Default stack 2 MiB, OS guard page.
- `JoinHandle.join(self: Self): R`; drop = detach (D-R8.2); R linear -> handle linear (must join).
- Child panic -> process abort, "thread '<name>' panicked at ..."; runtime serializes panics (atomic flag: first
  prints, rest park); stdout flush on panic = try-lock.
- `thread::current_id()`, `yield_now()`, `sleep(d: Duration)`, `available_parallelism()`; minimal new
  `std::time::Duration` (D-R8.12).
- Happens-before: spawn -> child start; child end -> join return (OS create / join give the edge).

### 2. Scoped threads (soundness)
```crux
var total: u64 = 0;
thread::scope(fn(s: &thread::Scope) {
    let a = s.spawn(fn(): u64 { return sum(left); });   // left / right: views declared before scope
    let b = s.spawn(fn(): u64 { return sum(right); });
    total = a.join() + b.join();
});
```
`Scope.spawn` (and `jobs::Scope.spawn`, section 7) sit in a compiler-known table (like `src/memory_ops.hpp`).
Checker rules (`src/borrowing.cpp`, `src/checker.cpp`):
- S1: a scoped-spawn closure may borrow only places declared outside the scope-body closure (or move owned values).
  Body locals die before the join -> E0204.
- S2: loans passed into a scoped spawn stay live until the body closure ends -> a second `&mut` spawn or a direct use
  of the place conflicts (normal borrow error).
- S3: the closure must be Transfer (`&T` capture needs T Share, `&mut T` needs T Transfer, moves need Transfer);
  R Transfer.
- S4: `&Scope` is a parameter -> storing it beyond the body is E0204; Scope = `impl unsafe Share` (atomic count).
Argument: `scope` joins every child after the body returns, in its own code, not a destructor; no unwinding can skip
it (panics abort). A child spawning more children is still counted, so the join covers them. S1 + S2 -> every loan
outlives its child and is exclusive while it runs; S3 -> no type that is unsafe to cross threads crosses. The parent
is blocked from body return to join, so it runs no code meanwhile. `ScopedJoinHandle<R>` = ref struct; `join(): R`;
an unjoined handle is joined at scope end and R dropped; R linear -> handle linear (Rhift R8-5).
Not proven by this argument: the `std` type erasure (unsafe, `///` invariant = S1-S2); R8.8 reviews it.

### 3. Sync (`std::sync`)
- `Mutex<T>` = `Atomic<u32>` state (0 free / 1 locked / 2 contended) + `InteriorMut<T>`; lock = CAS 0->1 acquire,
  short spin, futex wait; unlock = swap(0) release, wake if 2. Const-init (static OK), movable, 4-byte overhead.
  API (`fn T.m`, rule 9(g)): `Mutex.new`, `lock(self: &Self): MutexGuard<T>` (ref struct; `get(): &T from self`,
  `get_mut(): &mut T from self`; unlock on drop), `with(f: FnOnce(&mut T): R): R`, `try_lock(): MutexGuard<T>?`,
  `get_mut`, `into_inner`. `Mutex<T: Transfer> impl unsafe Share;` + `impl unsafe Transfer` (same bound); `MutexGuard<T: Share> impl unsafe Share;` (a shared guard gives every thread `&T`).
- `Condvar`: futex sequence word; `wait(&mut guard)` (D874; was: guard moves), `wait_while`, `notify_one` /
  `notify_all`; timed waits with Duration (`wait_timeout`, D877). `Barrier` (frame sync). RwLock deferred (D-R8.13).
- `Once<T>`: `get_or_init(f): &T from self`; futex state; Share iff T Share + Transfer.
- Channels: `sync::channel<T>(capacity): Channel<T>` (fields `sender`, `receiver`), bounded MPSC; `Sender` cloneable;
  `send(v) fails SendError<T>` (value back), blocks when full; `try_send`; `recv(): T?` (none = all senders gone);
  `try_recv`. v1 = Mutex + 2 Condvar ring; lock-free later behind perf A/B.
- `AtomicShared<T>` / `AtomicWeak<T>`: `Shared` API, atomic counts (inc relaxed, dec release + acquire load);
  `AtomicShared<T: Share + Transfer> impl unsafe Share;` (+ Transfer, same bound).

### 4. Globals: thread_local, MainThread
- `thread_local static NAME: T = const;` -> LLVM thread_local (exe local-exec). T need not be Share; T without cleanup
  (E0862; no TLS destructor registration); a borrow of it cannot leave the function (E0204); crosses threads only via
  S3 (needs T Share).
- MainThread (D-C128 / D-C129 as decided). Open items resolved: (a) `with` asks nothing of T; S3 already blocks `&mut T`
  into jobs unless T Transfer; OS-affine handles are raw-pointer types -> not Transfer. (b) Main id: the Crux entry
  records it before user `main` (runtime, no user code); library builds: first `with` claims it by CAS. (c) Never
  Transfer: holds InteriorMut (D-H4.1), declares only `impl unsafe Share`; E0863 test pins it.

### 5. stdout / stderr
- D852 storage moves into a `static` in `stdlib/std/io.cx` behind a re-entrant lock (built: owner = thread id + `StdoutLock` depth, D880);
  runtime keeps only hook + atexit (`runtime/stdout.c:43-48`). Re-entrant: `stdout().lock()` then `println` on one
  thread must not deadlock (Rust model).
- `println`: format into the 1 KiB Printer array unlocked, lock only around `out_write`. `io::stdout().lock(): StdoutLock`
  (impl Write). `eprint*`: stdout lock -> flush -> stderr write -> unlock (ordering kept).
- Panic / atexit flush: try-lock; own thread -> busy guard; other owner -> skip (aborting anyway).
- Gate: 1M println within 1.2x of R6a.4f 26 ms (`docs/hardening-debt.md:329`). If over: "threads started" flag set by
  spawn skips atomics while single-threaded; foreign threads: Linux `__libc_single_threaded`, Windows documented (D-R8.7).

### 6. OS layer (`stdlib/std/sys/windows.cx`, `stdlib/std/sys/posix.cx`, `stdlib/std/sys/rt.cx`)
| need | Windows | Linux |
| --- | --- | --- |
| create / join | CreateThread, WaitForSingleObject, CloseHandle | pthread_create / pthread_join |
| futex | WaitOnAddress, WakeByAddressSingle / All (synchronization lib) | futex WAIT / WAKE _PRIVATE via syscall |
| yield / sleep | SwitchToThread / Sleep | sched_yield / nanosleep |
| name | SetThreadDescription | pthread_setname_np (15 bytes, truncated) |
| cpus | GetActiveProcessorCount(ALL) | sched_getaffinity |
- Futex-word primitives on both OSes: one algorithm, const-init, movable (D-R8.4). macOS: `__ulock_wait` (D875), os_sync_wait_on_address later.
- Per-thread stack-overflow handler (sigaltstack) once the P0007 runtime handler exists.

### 7. Job pool (`std::jobs`)
- Work-stealing: per-worker Chase-Lev deque, global injector, futex parking; lazily built by `Once` on first use
  (nothing before main); size = `available_parallelism`; `jobs::Pool.new(n)` explicit. `jobs::scope` = S1-S4; a
  waiting scope runs jobs itself (nested scopes cannot deadlock). Blocking foreign calls belong on OS threads (spec 12).

### 8. TSan
- `--sanitize=thread` linux-x64 only (LLVM TSan has no Windows runtime; E0816 stays there, D-R8.11). Same route as H1
  ASan (`docs/architecture/debug-sanitizers.md` D508-D512): `sanitize_thread` attrs + pass, static runtime link, runtime
  C variants, set name appended to CGU key only when set (D509), `src/noop.cpp:271` list.
- Futex locks use acquire / release atomics -> TSan sees the edges unannotated; a deliberate-race test must report.

### Pay for what you use
- All in std modules, linked only when referenced. Hello world: `tests/vendor/test_link_size.py` pin unchanged
  (stdout lock = a few atomics; the futex wake import is checked and the pin re-recorded only with lead OK); hello world
  imports no CreateThread / pthread_create.

## Format bumps, security
- No stored-format bump: TSan key appended only when set, capabilities sanitizer list additive, `thread_local static`
  enters `interface_text` (hash self-invalidates).
- No spec security point (no untrusted parsing; thread names bounded: truncate, interior NUL -> error).
  R8.8 safety review (high): S1-S4, MainThread, every `impl unsafe` in std::sync / jobs, stdout lock under panic.

## File map
- Std: new stdlib/std/thread.cx, stdlib/std/sync.cx, stdlib/std/jobs.cx, stdlib/std/time.cx; `stdlib/std/io.cx`,
  `stdlib/std/sys/windows.cx`, `stdlib/std/sys/posix.cx`, `stdlib/std/sys/rt.cx`.
- Runtime: `runtime/panic.c` (panic serialization, atomic counter), `runtime/stdout.c` (hook only).
- Compiler: `src/checker.cpp` + `src/borrowing.cpp` (S1-S4, thread_local), `src/parser.cpp`, `src/main.cpp`,
  `src/noop.cpp`, `src/codegen/link.cpp` (TSan link).
- Docs: spec section 12 amendment (scope rules, thread_local), new docs/manual/22-threads.md.
- Tests: new tests/std_os/test_threads.py; `tests/test_compiler.py` (rejects); `tests/interop_twins/` litmus rerun.

## Steps
- R8.1 [O] OS layer + spawn / JoinHandle / Builder / current_id / yield / sleep / Duration / available_parallelism;
  panic serialization. Check: Win + Linux spawn / join values, 1000 spawn-join loop, names, child panic message + exit
  code, link-size pin, no thread imports in hello world.
- R8.2 [O] TSan (linux-x64). Check: deliberate race reported; atomics clean; H4.4 litmus rerun on Crux threads.
- R8.3 [x] `thread::scope` + S1-S4 + closure markers + linear handles. Check: rejects (body-local borrow, two `&mut`
  spawns, `&Cell` capture, non-Transfer R, Scope escape); runs under TSan; R8-5 linear join test.
- R8.4 [x] Mutex / Condvar / Once / Barrier. Check: 8 threads x 10^6 increments exact; condvar ping-pong; Once with
  64 racers inits once; static Mutex (-> R8.5: statics land there); TSan clean; uncontended lock + unlock within
  1.2x of a Rust twin.
- R8.5 [x] stdout / stderr lock + `stdout().lock()` + static storage + `thread_local static` + MainThread. Check:
  8 x 10^5 println, every line parses (no tearing); TSan clean; 1M println <= 1.2x 26 ms; MainThread off-main +
  re-entry traps; E0863 non-Transfer test; per-thread TLS values.
- R8.6 [x] Channels + AtomicShared / AtomicWeak. Check: 4 producers x 10^6, per-producer order kept; disconnect +
  backpressure; AtomicShared differential vs `Shared`; clone / drop races under TSan.
- R8.7 [x] `std::jobs` pool + `jobs::scope`. Check: nested scopes no deadlock; parallel sum = serial; TSan;
  speedup >= 0.7 x cores on the 8-core bench.
- R8.8 [O] Phase end: safety review high [x] (`## R8.8 safety review`) + manual chapter [x] + gates +
  phase_bench record (lead, phase end).

## Verification
Per step checks; Linux std thread tests also under TSan each step from R8.2; each commit builds + fast tier; full
Debug at step end; R8.8 = all gates + reviewer high.

## Decisions (default taken; user may overrule)
- D-R8.1 Scoped API = library `thread::scope` + compiler-known spawn table. Alt: `jobs { spawn .. }` block primitive.
- D-R8.2 JoinHandle drop detaches (Rust / Go). Alt: drop joins (jthread).
- D-R8.3 `spawn` OS failure panics; `Builder.spawn` fails io::Error.
- D-R8.4 Futex-word Mutex / Condvar / Once on both OSes. Alt: SRWLOCK + pthread_mutex.
- D-R8.5 Mutex: guard + `with`; no poisoning.
- D-R8.6 Channels bounded MPSC only; `recv(): T?`. Alt: + unbounded / MPMC.
- D-R8.7 stdout lock always on, re-entrant; single-thread elision only if the 1.2x gate fails.
- D-R8.8 stdout storage moves to a Crux static (runtime keeps hook).
- D-R8.9 `thread_local static`: T without cleanup, function-local borrow.
- D-R8.10 Main thread id from Crux entry; library mode: first `with` claims.
- D-R8.11 TSan Linux only.
- D-R8.12 Minimal `std::time::Duration` lands in R8.1 (Rust names).
- D-R8.13 RwLock deferred until a corpus need.
- D-R8.14 Default thread stack 2 MiB.
- D861 (R8.1) `F: FnOnce(): R + Transfer`: markers may join a closure bound; a Transfer closure bound drops the
  implied `ref` (owned captures only, E0204 for a borrowing closure); closure-bound signatures infer their type
  parameters from the argument closure. Alt: a separate `'static`-like "owns" bound.
- D862 (R8.1) `thread::start(f)`, not `thread::spawn`: `spawn` is a reserved async keyword (spec grammar
  `spawn_expr`). Alt: let keywords name functions / follow `::` (then `thread::spawn`, `Scope.spawn`).
- D863 (R8.1 slice 2) `ThreadId` wraps the OS thread id (unique among live threads, reusable after one
  ends) and names live in the OS (`current_name` reads them back, cut to the OS limit). Alt: Rust's
  never-reused counter id + a std-held name, once `thread_local static` lands (R8.5).
- D864 (R8.2) `--sanitize=thread` links the plain (uninstrumented) panic / stdout runtime objects: no
  `_TSAN` runtime variants yet, so races inside runtime C (the stdout buffer, the panic path) go unseen;
  Crux code, std included, is fully instrumented. Variants land with the runtime changes that need them
  (panic serialization R8.1 slice 3, stdout lock R8.5). Alt: four `_TSAN` objects now (Linux-only embed).
- D868 (R8.1 slice 3) Panic serialization rides on hooks std::thread registers before its first
  start (`crux_rt_threads_started`): no hooks = the plain `file:line:col: msg` line, unchanged and
  free for single-threaded programs; with hooks the line is `thread '<name>' panicked at
  file:line:col: msg`, one panic prints (CAS owner = OS thread id) and the rest spin-park until the
  abort. "main" = the thread that made the first start (no entry-time id until R8.5), else the OS
  name, else `<unnamed>`. Alt: a runtime-entry main id + always-on label (costs every program).
  (R8.1 slice 4: the entry shim of a program importing std::thread records the main id, D-R8.10;
  the first starter stays the fallback for library builds.)
- D869 (R8.1 slice 4) A generic struct / enum declared `<linear T>` is linear when T's argument is,
  whether or not a field holds a T by value: the `linear` prefix is the ownership claim (Rust's
  `PhantomData<T>`), so `JoinHandle<R>` (a `Packet<R>*` field) over a linear R is linear and only
  `join` ends it. Accept: `Owner<u8>` / `JoinHandle<u8>` forgotten (argument not linear), `Owner<T>`
  under a plain `<T>`, `(move h).join()` on a `JoinHandle<T>` with `<linear T>`. Reject (in a
  `<linear T>` body): `memory::forget` of `JoinHandle<T>`, `Owner<T>` (`p: T*`), `Maybe<T>` (enum
  payload `T*`), `Owner<Owner<T>>?` (E0102); `JoinHandle<T>` into a plain `<U>` (E0102); `Owner<T>[1]`
  (E0901). Gap: a plain `<T>` struct given a linear argument is not rejected yet, so one holding the
  T behind a pointer drops the obligation (DF.4b). Alt: an explicit marker field
  (`memory::Owns<T>`) per type.
- D870 (R8.3) `Scope.start` returns the plain `JoinHandle<R>`, not a `ScopedJoinHandle` ref
  struct: the handle owns only the result packet, never the closure's loans, so it may leave the
  body; drop detaches and the scope's counter still waits. Linear R -> linear handle (D869).
  Alt: a ref-struct handle tied to the body.
- D871 (R8.3) S1 is strict: a scoped closure borrows only loans rooted in the parameters of the
  closure literal passed to `thread::scope` (its captures; Root::parameter) or globals; a helper
  taking `&Scope`, or a scoped thread starting another, may move values in but not borrow
  (E0204), sound or not (Rust's `'scope` allows both). Alt: a scope region on `&Scope` (needs
  lifetime parameters).
- D872 (R8.3) The compiler knows `Scope.start` / `scope` by module path (sealed-by-path flags,
  like `memory::replace` D775), not by a table file. S2 holds the closure argument as a deferred
  action at the body's outermost scope (one per call site; a loop re-start unites), so a `&mut`
  capture restarted in a loop is rejected (E0902, as Rust rejects it).
- D873 (R8.3) `scope` waits on an atomic running count (yield x64, then 50 us sleeps) until R8.4
  brings futex waits (done R8.4: futex wait on the 32-bit count, the last child wakes it).
  `R = void` for `thread::start` / `Scope.start` is E0102 (`Packet<void>`): closures return a
  value. Alt: a unit type.
- D874 (R8.4) `Condvar.wait` / `wait_while` / `wait_timeout` take `&mut MutexGuard<T>` and
  relock in place (the guard stays valid), instead of moving the guard in and returning it
  (a by-value ref struct cannot hand its loan to a result yet, hash_map.cx Entry note). Alt:
  `wait(guard): MutexGuard<T>` once that lands.
- D875 (R8.4) macOS futex = `__ulock_wait` / `__ulock_wake` (private Darwin calls; libc++'s
  atomic wait and Rust's fallback use them) until the minimum macOS reaches 14.4 for
  `os_sync_wait_on_address`. Alt: os_sync now (raises the minimum) or a pthread fallback.
- D876 (R8.4) Synchronization.lib (WaitOnAddress) is named by `#pragma comment(lib)` in the
  Windows panic runtime: a default library adds no import unless a program calls it, so hello
  world is unchanged (link-size pin passes). Alt: std-declared link libraries (no mechanism yet).
- D877 (R8.4) `Condvar.wait_timeout(guard, span): bool` is one futex wait with a relative
  timeout (false = time ran out; a spurious wake returns true early); no deadline loop or
  `wait_timeout_while` until std::time has a monotonic `Instant`. `Barrier` = Mutex + Condvar
  (Rust's design), leader = last arrival. Alt: a futex-only barrier.
- D878 (R8.5) Static constant initializers grow without `const fn`: struct / array literals
  (`[c; N]` too; every field once, E0102; another module's private field E0111) and a fixed
  table of std constructors (`Cell` / `Mutex` / `MainThread` `.new(c)`, `Once` / `Condvar`
  `.new()`), each laid out as its payload at the struct's field offset plus zeroed words.
  Supersedes D-C298. Alt: wait for `const fn` (H-later).
- D879 (R8.5) `thread_local static` TLS model: local-exec in ELF / Mach-O executables,
  general-dynamic in library builds and on every Windows build: COFF local-exec omits the
  `_tls_index` reference, so the CRT's `_tls_used` (TLS directory) is never linked and each
  thread reads garbage. Alt: initial-exec for libraries (breaks dlopen).
- D880 (R8.5) stdout lock = the `sync::Mutex` futex word in a std::io static plus an owner id
  written only by `stdout().lock()` (thread id, not a TLS address + count as section 5
  planned): internal `print` locking stays CAS + swap; a failed CAS whose owner is this thread
  re-enters (println under the thread's own `StdoutLock`); nested `StdoutLock`s count in `depth`
  (owner thread only) and the last drop releases, so a nested lock may outlive the outer one.
  Lines up to the 1 KiB Printer chunk are whole; longer ones may interleave per chunk. `eprint`
  = stdout try-lock -> flush -> stderr write -> unlock; while another thread holds stdout it
  skips the flush instead of blocking (a lock holder waiting on the eprinting thread must not deadlock). Exit / panic hook = try-lock that never blocks (skips
  another thread's or its own in-progress buffer). Alt: a separate stderr lock (loses order),
  whole-line locking with a growable buffer (allocates).
- D881 (R8.5) Builds without a Crux entry: the `--test` runner records its thread as main;
  elsewhere the first starter / `MainThread` claimer counts only when it may be the initial
  thread (Linux `gettid() == getpid()`, macOS `pthread_main_np`; Windows no query -> first
  one). Alt: Toolhelp snapshot for the oldest thread on Windows (heavy, racy).
- D882 (R8.6) Channel surface: `sync::channel<T>(capacity)` returns a `Channel<T>` struct
  (public `sender` / `receiver`, moved out) instead of a tuple; capacity 0 stops the program
  (`assert`, no rendezvous channel); `send` fails `SendError<T> { value }`, `try_send` fails
  `TrySendError<T> { value, disconnected }` (false = full), `try_recv(): T fails TryRecvError`
  (`empty` / `disconnected`), `recv(): T?`. The receiver dropping wakes every blocked sender
  (they fail with their value); the last sender dropping wakes the receiver. `AtomicShared`
  / `AtomicWeak` live in `std::sync` (not `std::shared`) beside the other thread-safe types;
  counts stop the program at `isize::MAX` (Rust's bound). Alt: rendezvous for 0, a
  `TrySendError` enum with payloads, `std::shared::AtomicShared`.
- D883 (R8.2 slice 2) `_TSAN` runtime variants (D864 alt taken, now that panic serialization and the
  stdout lock live in runtime C): Linux-host compilers embed four more panic-runtime objects
  (`-fsanitize=thread`; O0 / O2 x trace) and `--sanitize=thread` links them, so races inside the
  runtime C are reported too. Other hosts embed none (`--sanitize=thread` is E0816 there; a request
  gets the plain object). Cost: Linux cruxc binary only; programs without the flag unchanged.
- D884 (R8.2 slice 2) Sanitized links on lld append `--icf=none` after the captured `--icf=safe`:
  the sanitizer runtime archives' SHT_LLVM_ADDRSIG sections have sh_link 0, so safe ICF warned once
  per member (121 lines per TSan link); folding buys nothing in a sanitized build. Alt: filter the
  warning text, or drop `--icf=safe` from the captured line for every link.
- D885 (R8.6 debt) A receive wakes a sender asleep on a full channel only once the ring is down to
  half (`Ring.wake_sender`: `full_waits != 0 && count <= room / 2`), not on every pop: a full ring
  was one futex wake + wait per value. Paired A/B, 4 x 10^6 ordered, release, capacity 64: WSL2
  14.3 -> 3.4 s (sys 17.5 -> 4.0 s), Windows 1.9 -> 0.8 s. Sends still wake a sleeping receiver at
  once (latency). Alt: lock-free ring (debt row), or a spin-then-sleep sender.
- D-B15 (R8.7) The job pool's first cut is one shared LIFO queue (`ArrayList` of task
  blocks) under a `sync::Mutex` + `Condvar` per pool, not per-worker Chase-Lev deques + an
  injector: jobs of a scope are coarse in practice (Rhift frame graph, parallel sums), the
  waiting thread already runs jobs, and the 32-thread host scales 19.5x on a 40M-step sum
  (5.86 s serial -> 0.30 s). Deques + stealing = debt row with a contention bench.
  `jobs::Handle` drop lets the job run on (the scope waits), as `thread::Scope.start`.
  Alt: Chase-Lev now; or drop-joins handles.

## R8.1 implementation notes
- Code: `stdlib/std/thread.cx` (`start`, `JoinHandle` join / drop-detach, `current_id`, `yield_now`, `sleep`,
  `available_parallelism`), `stdlib/std/time.cx` (`Duration`), OS layer `thread_*` / `current_thread_id` /
  `processor_count` at the end of `stdlib/std/sys/windows.cx` and `stdlib/std/sys/posix.cx`. Start = one
  `Packet<R>` block (atomic refs 2 + `R?` slot; last release frees, drops an unclaimed result) + one `Job`
  block (`own FnOnce(): void`, taken and freed by the child) passed to `crux_rt_thread_start` (per-target
  `export C`). Generic fns cannot become pointers yet, hence the boxed closure. Checker: `resolve_bounds`
  marker + Fn bound, `fn_argument_signature` inference pass, E0204 for borrowing Transfer closures.
- Tests: `test_std_thread_start` (debug + release run, 1000 start-join, ids, owned result, detach,
  RECHECK_INSTANCES, linux-x64 check, rejects E0204 / E0863 x3, D861 accept + E0901), manual 23 doctests.
- Slice 2: `JoinHandle<R: Transfer> impl unsafe Transfer;` (join on another thread); `Builder`
  (`new` / `name(StringView)` / `stack_size` / `start(f): JoinHandle<R> fails io::Error`; a NUL in the
  name = `invalid_input`, OS refusal = `io::Error.from_os`); start and Builder share one `launch` that
  frees packet + job + name + closure when the OS refuses (closes the R8.3 leak row). Names: the child
  names itself before `f` runs (Windows `SetThreadDescription`, Linux `pthread_setname_np` cut to 15
  bytes on a UTF-8 boundary, macOS 63); `current_name(): String?` reads the OS back. `ThreadId`
  (`impl Eq`, `as_u64`, D863). posix `pthread_attr_setstacksize` (2 MiB default, >= 64 KiB, 16 KiB
  grain). `sleep` keeps sub-ms spans: Windows high-resolution waitable timer (ms Sleep fallback), posix
  full `nanosleep`. Compiler fix: an inferred `R fails E` (call or instance) makes its result shape on
  demand (was E9000 "invalid map<K, T> key"). Tests: `test_std_thread_builder` (debug + release, 8 x 50
  named start-join stress, RECHECK_INSTANCES, linux-x64 + macos-arm64 check, E0204 / E0863 rejects),
  `test_inferred_result_shape`, relay join in `test_std_thread_start`.
- Slice 3 (D868): `runtime/panic.c` keeps two hooks + the main id + a panic owner word;
  `crux_rt_threads_started` (first call wins) is called by `launch` with std::thread's
  `export C` `crux_rt_thread_label` / `crux_rt_thread_current`. Hooks set -> `crux_panic` CASes
  the owner (0 -> caller id): the winner flushes stdout, prints the labelled line + trace, aborts;
  another thread parks (pause / yield spin); a repeat panic on the owner aborts at once. Exit status
  = abort as before (Windows 3, POSIX SIGABRT), so a child panic matches a main one; `join` never
  returns from a panicked child. `current_name()` gives `main` on the first starter. Tests:
  `test_std_thread_panic_serialized` (plain line kept without threads, named / `<unnamed>` /
  `main` lines, exit status, 8-way panic stress <= 10 s or `stop-panic-stress` file in the work
  dir, RECHECK_INSTANCES, linux-x64 + macos-arm64 check), link-size `hello: no thread runtime
  linked` (no CreateThread / pthread_create bytes, no hook symbols in the map), manual 23 panic
  doctest. Linux run (WSL, by hand): the three `test_std_thread_*` pass after one fix: Linux
  threads inherit the creator's name, so an unnamed child now clears its OS name (was: slice 2's
  `current_name() == null` check failed on Linux). Linux link-size not run (WSL lacks `llvm-ar`).
- Slice 4 (D869): `checker.cpp` `holds_linear` / `holds_linear_parameter` also walk an instance's
  `<linear T>` arguments (`linear_argument`), so `JoinHandle<linear R>` / `Packet<linear R>` over a
  linear R are linear; `join` ends the spent handle in a never-dropped `Uninit` slot (`forget`
  refuses linear values). Starting a thread whose closure captures a linear value still fails
  (E0102 on `F`): linear closures are DF.4c. Entry-time main id (D-R8.10): `StartupHooks.main_thread`
  (any OS, programs importing std::thread) -> the shim calls runtime `crux_rt_record_main_thread`
  (GetCurrentThreadId / pthread_self, = `sys::current_thread_id`); `crux_rt_threads_started`
  installs the hooks once and sets the main id only when the shim did not (library builds; `crux
  test` too, whose entry is the runtime's). Nits: the panic label is allocation-free
  (`sys::thread_name_into` writes WTF-8 into the runtime's 64-byte buffer, never a cut character;
  panic.c clamps the count); unnamed-thread name clear is Linux-only
  (`sys::thread_clear_inherited_name`); Windows names cut to 4096 bytes on set (the read never
  splits a pair); `Builder.stack_size`: >= 64 KiB, 16 KiB grain, in std on every OS. Tests:
  `test_linear_through_parameter` (accept / reject table above, native relay, RECHECK_INSTANCES,
  linux-x64 check), `test_std_thread_panic_serialized` (63 + 2 byte name cut, `main` before any
  start, plain line kept), `test_std_thread_builder` (`stack_size(0)` / 70001), link-size pins,
  manual 23 linear doctests. Linux (WSL, by hand): the four tests pass.
- Left -> other steps: the panic path's stdout flush races other writers (R8.5 stdout lock);
  `main` before any start in library builds needs a load-time hook or R8.5 `thread_local`.

## R8.3 implementation notes
- Code: `stdlib/std/thread.cx` `Scope` (`running: Atomic<usize>`), `scope` (runs the body, then
  `wait_all`), `Scope.start<linear R: Transfer, ref F: FnOnce(): R + Transfer>` -> erases the
  borrowing `F` into a heap cell (`copy_nonoverlapping` + `forget`), boxes an owned run closure
  (cell + packet + `&raw` scope counter) and shares `launch_job` with `launch` (label, hooks, job
  block, OS create). Unsafe erasure invariant = S1-S2 (R8.8 reviews it).
- Checker: `Function::scoped_spawn` / `scope_entry` (shipped std.thread), `Expr::scoped_spawn`;
  the closure literal given to `thread::scope` gets `Function::scope_body`. Borrow checker
  (`scoped_spawn_scan` + the argument hold): S1 E0204 rows (body local / temporary / non-body
  parameter), S2 a deferred hold at level 0 keyed by a per-call synthetic site.
- Fixes found on the way: generic `let r = f(); return move r;` with R = void (lowering binds no
  storage, i8 slot); the D115 recheck borrowed `&mut f` of an immutable FnOnce `f: F` whose
  closure is FnMut (E9000) -> the instance marks the moved place mutable.
- Tests: `test_std_thread_scope` (native debug + release incl. an unjoined child, nested start,
  200 x 4 stress; RECHECK_INSTANCES; linux-x64 check; rejects S1 x3, S2 x2, S3 x2, S4 x2, R8-5
  linear E0102 x2 + join accept), `test_generic_void_result_and_once_recheck`; `tests/test_tsan.py`
  clean program gains a scope (Linux; not run here: no WSL build toolchain).

## R8.2 implementation notes
- Code: `--sanitize=thread` follows the H1 ASan route. Link capture (`scripts/link_command.cmake`)
  records the `-fsanitize=thread` driver additions on Linux hosts only (static
  `libclang_rt.tsan-x86_64.a`, whole archive + `--dynamic-list`; no archive = set off) into
  `CRUX_LINK_TSAN_ARGUMENTS`; `buildable_sanitizers` lists `thread` for linux targets when captured
  (capabilities + E0816 elsewhere follow); the old blanket E0816 in `src/main.cpp` is gone.
  `CodegenOptions.thread_sanitizer` -> `sanitize_thread` on every defined Crux function
  (`Attribute::SanitizeThread`, `src/lowering/module.cpp`) -> emit pipeline appends
  `tsan-module,function(tsan)` after `default<Ox>`; Linux turns the tsan ctor into `.init_array`
  like ASan. Cache slot: the set name joins the key only when set (D509, unchanged code path).
  Runtime C stays uninstrumented (D864).
- Build fix: the CMake target `fmt-cx` became `fmt-cx-tool` (on Linux the output file `fmt-cx` and
  the phony target clashed: ninja "multiple rules generate fmt-cx", every Linux configure failed).
- Tests: `tests/test_tsan.py` (ctest `sanitize-thread`, fast): Linux = deliberate raw-pointer race
  reported (exit 66, names the closure), start / join loop + `Atomic<i64>` counter from two
  threads + a detached thread clean (exit 42), `--emit-llvm` IR has `sanitize_thread`, 10 s stress
  rerun of the clean program (WORK/STOP ends it early); Windows / macOS = E0816. Run once by hand on
  WSL Ubuntu (G4 / G10 not run). This is also the first Linux run of `std::thread` (start / join /
  detach / atomics) -> R8.1 slice 3 "Linux run" is partly covered.
- Slice 2 done (branch `h4-4`): H4.4 litmus rerun on Crux threads (`tests/interop_twins/test_litmus.py`
  part 2: `thread::scope` workers, sense-reversing barrier over statics, watchdog thread for the time
  limit / stop file; O2 10^6 rounds, control observed) and under `--sanitize=thread` on Linux (part 3:
  10^6 / 20 rounds, no report, forbidden 0; control not required: TSan serializes); `_TSAN` runtime
  variants (D883; `runtime-embed` checks `__tsan_func_entry` in the TSan twins only, `sanitize-thread`
  checks the cached `panic.o`); ICF warning flood gone (D884; `sanitize-thread` fails on any
  `SHT_LLVM_ADDRSIG` line: old compiler printed 121). Linux (WSL2) by hand: `litmus`,
  `sanitize-thread`, `sanitize-address`, `runtime-embed`, `c-atomic-twins`, test_compiler
  `test_std_channel` / `test_std_sync` / `test_std_thread_start` / `test_std_thread_scope` /
  `test_thread_local_static`.
- Left: none for R8.2.

## R8.4 implementation notes
- Code: new `stdlib/std/sync.cx`. `Mutex<T>` = `Atomic<u32>` (0 / 1 / 2) + `InteriorMut<T>`:
  lock = weak CAS 0 -> 1 acquire, else spin 100 relaxed loads, then swap 2 + futex wait (Rust's
  futex mutex); unlock = swap 0 release, wake one if it was 2. `MutexGuard<T>` = ref struct
  holding `&Mutex<T>`, `drop fn` unlocks; `lock` / `try_lock` return it `from self`. `Condvar` =
  sequence word: read seq (relaxed), unlock, futex wait on seq, relock (no lost wake: a notify
  bumps seq before waking). `Once<T>` = state 0 / 1 / 2 (waiters queued) / 3 + `Uninit<T>`;
  `drop fn` drops the value when complete. `Barrier` = Mutex<count, generation> + Condvar (D877).
- OS layer: `futex_wait(word, expected, nanos): bool` (false = timed out) / `futex_wake` /
  `futex_wake_all` at the end of `stdlib/std/sys/windows.cx` (WaitOnAddress, ms rounded up) and
  `stdlib/std/sys/posix.cx` (Linux `syscall(SYS_futex)` 202 / 98 PRIVATE ops, ETIMEDOUT;
  macOS `__ulock_*` D875; Windows stubs keep the module checkable). Wakes may name a freed word
  (unlock / scope end): both OSes use the address only as a key.
- Runtime: `runtime/panic.c` names `synchronization.lib` (D876); `link-size` pin unchanged.
- `thread::scope`: `Scope.running` is `Atomic<u32>`; `wait_all` futex-waits on it; the child
  whose decrement reaches 0 wakes all (D873 spin gone).
- Tests: `test_std_sync` (debug + release native: 8 x 10^6 locked increments, 1000-turn condvar
  ping-pong, 3 rounds x 64 racers on Once + Barrier (one init, one leader per round),
  try_lock / timed wait / get_mut / into_inner; RECHECK_INSTANCES; linux-x64 + macos-arm64
  check; 10 s release stress or `stop-sync-stress`; E0863 rejects for `Mutex<Shared>`, `&MutexGuard<Transfer-only>` /
  `Once<Cell>`, E0204 guard outliving its mutex), `tests/test_tsan.py` clean program gains the
  four types guarding plain data, manual 23 doctests (mutex, condvar, once + barrier).
- Linux (WSL, by hand, `build-linux.sh --skip-tests`): `test_tsan.py` (race 66, clean incl.
  sync, 114 stress runs clean), `test_std_sync`, `test_std_thread_scope`, `test_std_thread_start`
  pass.
- Perf: uncontended lock + unlock (10^8, release) 0.819 s vs Rust `std::sync::Mutex` 0.809 s
  median of 7 interleaved runs (1.01x, Windows; budget 1.2x).
- Left -> R8.5: static Mutex / Once (statics land there; const-init unproven). Debt rows:
  macOS run, model check, monotonic-clock timed waits, spin hint.

## R8.5 implementation notes
- Statics (D878): `src/checker.cpp` `static_aggregate` lays struct / array literals and the
  const-constructor table into the byte image (field offsets from `lowering::field_offset`).
  `static_value`: `thread_local` skips the Share check, E0862 when the type needs cleanup.
- `thread_local static` (D879): parser sets `GlobalDeclaration::per_thread`; lowering passes a
  `ThreadLocal` model to `static_storage` (text sink prints it, LLVM sink
  `LLVMSetThreadLocalMode`); executable vs library from options (test / fuzz / root `main`).
- `std::thread::MainThread<T>`: busy flag + `InteriorMut<T>`; `with` asserts on-main (runtime
  `crux_rt_claim_main_thread`, CAS claim for builds without an entry shim, D881) then not busy.
  `impl unsafe Share` only: never Transfer (E0863).
- stdout (D880): `stdlib/std/io.cx` owns `static OUT: OutLock` (futex word, owner id,
  `InteriorMut<OutBuffer>` with the 8 KiB array); `out_enter` / `out_enter_try` / `out_leave`;
  `Stdout.lock(): StdoutLock` (impl Write, `flush`, raw-pointer field -> not Transfer).
  `runtime/stdout.c` keeps only the atomic hook pointer + atexit.
- Tests: `test_static_aggregates_and_locks` (static Mutex 8 x 10^5 = 800005, Once, Condvar,
  struct / array literals), `test_static_rejections` (+ missing field, wrong repeat count,
  private field), `test_thread_local_static` (per-thread Cell sums, debug + release, IR TLS
  model per target, E0862 / E0863 / E0204), `test_main_thread` (off-main + re-entry panics,
  E0863 on a move to `thread::start`, `--test` runner is main), `test_io_stdout_lock` (8 x 10^5
  println lines all parse, fails with the lock removed: 1271 bad lines; lock + nested lock +
  println + eprintln order; E0863), `tests/test_tsan.py` clean program prints from 4 threads +
  static Mutex + thread_local; manual 23 doctests (globals, MainThread, printing).
- Linux (WSL by hand, Debug): the 7 targeted tests + `test_std_sync` pass; `test_tsan.py` race
  66, clean, 325 stress runs clean.
- Perf: 1M `println($"line {i}")` to a file, release, min of 9: 35.4 ms vs 32.3 ms for the same
  std with locking removed (1.10x; startup 6 ms included; host 60% busy). `link-size` pins
  unchanged (hello links no thread runtime); a println program adds the futex import.
- Left: none for R8.5. Debt rows: >1 KiB line interleave, quiet-host 26 ms re-measure, Windows
  library-build main thread, fmt / LSP on `thread_local`, macOS run.

## R8.6 implementation notes
- `stdlib/std/sync.cx`: `AtomicShared<T>` / `AtomicWeak<T>` copy `std::shared`'s block layout
  (strong, weak + 1 for all strong, value) with `Atomic<usize>` counts: increments relaxed,
  decrements release, the last one acquire-loads the count (not a fence: ThreadSanitizer misses
  standalone fences and reported a race in `free`) then drops / frees; `upgrade` is
  a CAS loop that never raises a 0 count. Conditional opt-ins `T: Share + Transfer` for both.
- Channels (D-R8.6, D882): `ChannelState<T>` = `Mutex<Ring<T>>` + `filled` / `emptied` Condvars
  in one `AtomicShared` both ends hold. `Ring<T>` = heap slot block (dangling for a zero-sized
  T), head + count, `senders`, `receiving`; `Ring<T: Transfer> impl unsafe Transfer` is the
  only opt-in, so Sender / Receiver are Share + Transfer structurally iff T is Transfer.
  `full_waits` / `empty_waits` count sleepers: send / recv notify only when one waits (a Linux
  futex wake is a system call even with nobody asleep).
  The wait loops are spelled out (`while (..) { cv.wait(&mut guard); }`): a closure parameter
  inside a method of a generic struct cannot name `T` (E0100, hardening-debt row).
- Tests: `test_std_channel` (4 x 10^6 ordered release, 4 x 10^5 debug, backpressure, disconnect both
  ways, try_send / try_recv, queued drops, capacity 0, E0863 for a non-Transfer T, 10 s stress),
  `test_std_atomic_shared` (differential vs `Shared`, 8 x 10^5 clone / upgrade races, 200
  last-drop-vs-upgrade rounds, E0863), `tests/test_tsan.py` clean program gains 4 producers
  sending AtomicShared clones; manual 23 doctests (channel, AtomicShared). Linux (WSL2) by hand:
  the 4 sync tests + `tests/test_tsan.py` clean.
- Perf: 4 x 10^6 ordered, release, capacity 64: ~2 s Windows, ~17 s WSL2 (sys time: a full ring
  costs a futex wake + wait per hand-off; fixed by D885: 0.8 s / 3.4 s). Tried, not kept: yield backoff before sleeping
  (Linux -27%, Windows +35%), notify after unlock (Linux +40%), Mutex SPINS 100 -> 2000
  (Linux -15%, global tuning). Lock-free ring = debt row.
- R8.5 carries: `crux lsp` document symbols now list `static` / `thread_local static` / module
  `let` / `var` (Variable; old: missing); formatter test on `thread_local static`.
- Left: quiet-host 26 ms println re-measure (R8.5 carry; host busy). Debt rows: closure `T` in
  generic methods, lock-free channel (perf A/B vs Rust `sync_channel`), hover / go-to on module globals, `AllocRef.shared` atomic (D860 carry, done R8 carries).

## R8.7 implementation notes
- Code: `stdlib/std/jobs.cx`: `Pool` (heap `PoolState` = `Mutex<Queue>` + `Condvar`, worker
  `thread::JoinHandle<u8>`s; drop sets `stop`, wakes all, joins, frees), `Pool.scope`,
  `jobs::scope` (shared pool in `static SHARED: Once<Pool>`, built on first call,
  `available_parallelism` workers), `Scope.start` (same type erasure as `thread::Scope.start`:
  closure bytes moved to a cell, the boxed run closure takes them back) -> `Handle<R>` over a
  `Packet` (refs 2 + `done` futex word + result). `help_until(word, until)`: waiters (join,
  scope end) pop and run queued jobs, futex-sleep only on an empty queue.
- No deadlock: a thread sleeps only when the queue is empty, so the job it waits for is running
  on another thread; waits follow parent -> child (or creation-order handle) edges, which form
  a DAG, and a job a waiter runs on top of its stack was queued before it is awaited, so no
  cycle of sleeping threads exists. Checked on `Pool.new(0)` (waiters run every job).
- Checker: `Function::scoped_spawn` also for std.jobs `Scope.start`; `scope_entry` for
  `jobs::scope` and `Pool.scope`; the scope body = the call's last argument (pool first).
- Tests: `test_std_jobs_scope` (native debug + release, nested scopes on the shared pool,
  0 / 4-worker pools, 1000 unjoined jobs, RECHECK_INSTANCES, linux-x64 check; rejects S1 x3,
  S2 x2, S3 x2, S4, R8-5 linear E0102 x2 + join accept; fails on the old checker);
  `tests/test_tsan.py` clean program gains a private pool + nested shared-pool scopes (WSL
  Linux: clean, 10 stress runs). Manual `23-threads.md` `## Job pools`.

## R8.8 safety review (lane B, 2026-11-25)
Scope: S1-S4 for both scope kinds, every `impl unsafe Share` / `Transfer` in std::thread / sync /
jobs / io, `MainThread`, stdout lock under panic. Verdict: no unsound accept found; two residuals
below are debt rows.
- S1-S4 (`src/borrowing.cpp` `scoped_spawn_scan` + the S2 hold, `src/checker.cpp` sealed table):
  one table now covers `thread::Scope.start` and `jobs::Scope.start`; the scope body is the closure
  literal passed last to `thread::scope` / `jobs::scope` / `Pool.scope`. A closure value from
  elsewhere is never a body (its inputs may end first). Rejects pinned per kind
  (`test_std_thread_scope`, `test_std_jobs_scope`); the jobs rejects fail on the pre-R8.7 checker.
- Type erasure (`thread::Scope.start`, `jobs::Scope.start`): the closure's bytes move to a heap
  cell, read back once by the child / job (`F?` slot, `forget` on the original). Holds because
  S1-S2 keep each loan live and exclusive until the scope's wait returns, and the wait is plain
  code after the body (no destructor, panics abort, so nothing skips it). The decrement of the
  scope count is the child's last touch; the wake uses the word's address only as a key.
- Orderings: results are written before a release (`done` store / count `fetch_sub`, seq_cst) and
  read after an acquire load; Mutex / Condvar / Once / Barrier are futex words with acquire /
  release (TSan clean, `tests/test_tsan.py`, now with jobs).
- `impl unsafe` bounds match Rust's: `Mutex<T: Transfer>` Share + Transfer, `MutexGuard<T: Share>`
  Share, `Once<T: Share + Transfer>` Share / `Once<T: Transfer>` Transfer, `AtomicShared` /
  `AtomicWeak<T: Share + Transfer>` both, `Ring<T: Transfer>` Transfer, `JoinHandle` /
  `jobs::Handle<R: Transfer>` Transfer, `ArrayList` per element. `Pool` (both): its state block is
  behind a Mutex + Condvar and freed only by its drop after joining the workers; a scope borrows its
  pool (`Pool.scope(self: &Self)`), the shared pool is never dropped. `jobs::Handle.join` reads
  `done` before touching the pool, so a handle kept past its scope never reaches a dropped pool.
  `OutLock` (stdout): one owner at a time by `state`, re-entry by `owner` id.
- Deadlock: job waiters run queued jobs and sleep only on an empty queue (argument in
  `## R8.7 implementation notes`); thread scopes never wait on a queue.
- stdout under panic: the panic path flushes with a try-lock (skips while another thread holds
  the buffer), then serializes the panic line (first panic prints, later ones park) and aborts.
- Residual 1 (MainThread): `MainThread<T>` is Share for any `T`, so a `MainThread` built on a
  worker thread and reached from main would hand main a `T` made elsewhere. No safe path gives a
  worker-built value a reference main can reach while the worker lives (no safe leak, statics are
  const, borrows cannot flow child -> parent), so it is not reachable today; debt row to pin it
  (record the creating thread, or `T: Transfer` for non-static values).
- Residual 2: S1 refuses a job / scoped thread starting a borrowing sibling on the outer scope
  (over-strict, not unsound); nested scopes are the way (debt row, R8.7).
