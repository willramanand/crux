# Vortex mid gaps: file watch, crash + signals, foreign threads, hot reload, spawn (RO)

Input: lead gap audit 2026-11-27 (G12, G13, G14, G15, "process spawn"). Scope approved by user 2026-11-27. Runs after
P2 and the Vortex-go group (VG: Instant, random, c-source, Caller, TypeId), which it uses. Not here: anything VG covers,
macOS backends, sockets / IOCP (R9 rows).

## Problem
- Spawn: only `process::exit` exists (stdlib/std/process.cx:15). R6a.10b/c is written down
  (r6a-os-interop.md:143-151, D983 at :221), but ROADMAP has no row for it (R6a.9 rows end at ROADMAP.md:1388).
  PV runs slangc through CreateProcessW, and the server restarts tools.
- File watch: none. DX target: "save -> visible <= 500 ms" (vortex-rewrite.md:581). PV `FileWatchWin32.cpp`.
- Crash: a panic prints, traces and exits 3 (runtime/panic.c:248-305). There is no hosted override: spec:1679 allows
  `@runtime::panic` for crash reporters, but H8.2 (ROADMAP.md:1410) is unbuilt. No fault handler and no minidump. The
  P0007 row (ROADMAP.md:1299) is open, and spec:477 says "fault ends the process without the message". No Ctrl-C /
  SIGTERM handling. Sec 10.5 wants "clean exit with dump" (vortex-rewrite.md:599).
- Foreign threads (audio, Tracy, msquic, the console-ctrl thread):
  - Panic serialization only switches on once std::thread starts a thread (`crux_rt_threads_started`, panic.c:208;
    thread.cx:260; D868). Two C-thread panics in a program that never spawned a thread interleave their lines.
  - No rule says what state a callback may touch. Spec:1216 covers only unwinding and main-thread-only callbacks.
  - No sigaltstack on a foreign thread, so P0007 cannot report there.
- Hot reload: the G row is one line (ROADMAP.md:1907).
  - Each shared lib carries its own hidden runtime and std (library-output.md:44, D-C381 :104). That means separate
    allocator, stdout buffer and panic owner per DLL.
  - `load_table` gives a C table (dylib.cx:284), but nothing checks layout or state across a swap.
  - Windows locks a loaded DLL, and a debugger locks its PDB.

## Approach

### 1. Process spawn (`std::process`, re-opens R6a.10b/c)
- `Command` builder (self-consuming, like `thread::Builder`, thread.cx:380) -> `Child` + `ExitStatus`.
  - No shell, ever.
  - No implicit PATH search. `find_program` is explicit: it searches PATH entries only, never cwd or empty entries
    (D983).
- Windows:
  - `CreateProcessW` with `lpApplicationName` = the resolved absolute path (so CreateProcess never searches).
  - The command line is built as the inverse of cmdline.cx:45 `split`. Argv[0] gets the program-name rule (quote
    only; a `"` inside is refused).
  - Extension allowlist `.exe` / `.com`, checked after stripping trailing dots and spaces. A `:` past the drive is
    refused. So `.bat` / `.cmd` -> `invalid_input` (CVE-2024-24576 + CVE-2024-43402 bypass class).
  - Env block: UTF-16, sorted case-insensitively. Refused: `=` in a name (except at position 0) and NUL anywhere.
  - Handle inheritance: STARTUPINFOEX + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` = exactly the 3 stdio handles
    (r6a:34).
- POSIX:
  - `posix_spawn`, plus `addchdir_np` and `addclosefrom_np(3)` when glibc has them; otherwise CLOEXEC covers.
  - `POSIX_SPAWN_SETSIGMASK | SETSIGDEF` resets the mask and the RO.5 signal handlers in the child.
- Wait / kill:
  - Windows: the process handle is waitable.
  - Linux: `pidfd_open` (5.3+) gives a pollable fd. `ENOSYS` -> a waiter thread signals an eventfd (D-GX.45).
  - Either one becomes an `os::WaitHandle`, so `Child.exited()` is a `task::Operation` on `OsReactor` (reactor.cx:69,
    task.cx:148).
  - `kill` = TerminateProcess / `pidfd_send_signal(SIGKILL)` (no pid-reuse race).
- Pipes:
  - Windows: overlapped named pipes. Name = `\\.\pipe\crux-<pid>-<n>-<random 64 bit>`, `FIRST_PIPE_INSTANCE`,
    `REJECT_REMOTE_CLIENTS`, owner-only DACL.
  - POSIX: `pipe2(O_CLOEXEC)`.
  - `output()` drains both streams with no threads (WaitForMultipleObjects / poll).
  - Async `read` ops register their event / fd with the reactor.

### 2. File watch (`std::fs::watch` leaf, os layer)
- Windows backend:
  - Open the dir with `FILE_LIST_DIRECTORY`, all share modes, `BACKUP_SEMANTICS | OVERLAPPED`.
  - `ReadDirectoryChangesExW(ExtendedInformation)` (1709+), falling back to `ReadDirectoryChangesW`. Subtree is
    native. 64 KiB buffer.
  - `OVERLAPPED.hEvent` = the WaitHandle.
  - A 0-byte completion = `overflow`.
- Linux backend:
  - `inotify_init1(NONBLOCK | CLOEXEC)`. The fd = the WaitHandle.
  - Recursive by walking the tree. On `IN_CREATE | IN_ISDIR`: add the watch, then scan the new dir and synthesize
    `created` for files that landed before the watch.
  - `IN_Q_OVERFLOW` -> `overflow`. `ENOSPC` -> `io::Error` kind `limit`, message names `max_user_watches`.
- Renames: Windows OLD/NEW pairs, inotify cookies -> one `renamed { from }` event; an unpaired half = removed /
  created.
- Kernel bytes are parsed with every length and offset bounds-checked (they are fuzzed). Names stay lossless
  `OsString` paths (D981).
- `Debouncer` = a pure layer with an injected clock (VG Instant).
  - Window 50 ms per path.
  - Coalescing: created+modified = created; created+removed = nothing; modified+removed = removed; rename chains
    fold.
  - Editor saves (temp + rename, truncate + write) -> one `modified`.
- Queue cap 4096 events by default, configurable. Past the cap -> one `overflow`, then drop; the user rescans.
  No silent loss.
- `Watcher.polling(interval)`: a stat-scan backend for WSL drvfs / network shares, which do not deliver kernel events
  (D-GX.47).

### 3. Crash handling
- Panic override = the existing spec hook, not a dynamic `set_hook` (D-GX.34). We pull H8.2's hosted slice forward:
  - Shape: root-exe `@runtime::panic fn(info: &panic::PanicInfo): never` (spec:1665-1688). A library defining it =
    E0810.
  - The runtime still CASes the owner and parks losers (panic.c:271-286), then calls the hook instead of printing.
  - `panic::report(info)` prints the default line + trace. `panic::exit_panicked(): never` exits with status 3.
  - A panic inside the hook traps (spec:1683).
- Faults, `crash::install(config)`:
  - Root exe only. The entry shim emits `crux_rt_mark_executable` only when `std::crash` is imported (hook pattern,
    llvm_sink.cpp:812-822). A library image gets `err(unsupported)` (embeddable rule, ROADMAP.md:1237-1241).
  - Windows:
    - `SetUnhandledExceptionFilter` (not vectored, so it never sees first-chance SEH that C libs handle).
      `SetThreadStackGuarantee(64 KiB)` on main and std threads.
    - A pre-started `crux-crash` thread is parked on an event. The faulting thread fills a record, signals, waits
      at most 30 s, then calls the filter install replaced or returns `CONTINUE_SEARCH`, so WER and debuggers
      still see the fault. `dump_now` waits at most 30 s too; a stuck worker makes later dumps skip, never hang.
    - The dump thread calls `MiniDumpWriteDump` (MS advises a separate thread or process). dbghelp is loaded at
      install via `LoadLibraryExW(SEARCH_SYSTEM32)`, never at load time, so there is no import.
  - Linux:
    - `sigaction` SEGV/BUS/ILL/FPE/ABRT with `SA_ONSTACK | SIGINFO | RESETHAND`. A 64 KiB mmap sigaltstack on the
      installing thread, and on each std / adopted thread through the stack-init hook install registers
      (thread.cx `run_job`, `adopt_current`); a pthread key frees it at thread exit.
    - P0007 = the fault address lies in the thread's stack or up to 1 MiB below it (bounds from
      `pthread_getattr_np` at hook time, kept in a header at the bottom of the signal stack, not TLS: the runtime
      object also links into `--lib shared`). Not `SEGV_ACCERR`, which is a write to a read-only page.
    - The handler opens a fresh 0600 `O_EXCL | O_NOFOLLOW` report with async-signal-safe calls only, then restores
      the previous disposition and re-raises, so a core is written if system policy allows it and the parent sees
      the signal.
    - Std never raises RLIMIT_CORE. Linux minidump = follow-up RO-F1 (D-GX.36).
  - Report format: a `crux-crash-1 kind=<fault|stack-overflow|panic> code= addr= thread=` line plus the H1.6 trace
    lines (panic.c:30-35), so `crux symbolize` works on it.
  - P0007: guard-page faults print `P0007 stack overflow` + trace. This closes ROADMAP.md:1299.
  - `crash::dump_now(reason)` lets the panic hook write a dump.
  - Privacy:
    - Default dump kind `small` = Normal | ThreadInfo | UnloadedModules: no heap, no PEB/env (D-GX.38).
    - The dir is given by the app. Std names the files (`<16-hex ns time>-<pid>-<seq>` + `.dmp` / `.txt`), creates
      them CREATE_NEW / O_EXCL | NOFOLLOW with an explicit protected owner-only DACL (`D:P(A;;FA;;;OW)`) / 0600, and
      keeps the last `keep_last` (default 5; one slot stays free for a fault report while installed). Pruning
      (Windows: `*.dmp` + its `.txt`; POSIX: std-named reports only) stops at the first file it cannot delete. Std never uploads.
- Ctrl-C (`std::os::signal`, exe only):
  - One `SignalListener` per process. It owns an event / eventfd (WaitHandle) and pending counters.
  - Std's own handler is an `export C fn` that only does atomics + SetEvent / `write(eventfd)`. No user code runs in
    it, and it is checked by `--deny-panic-from` (D1009).
  - Windows: `SetConsoleCtrlHandler`. C / BREAK -> `interrupt`.
    - CLOSE / LOGOFF / SHUTDOWN -> `close`: the handler blocks until `finish()` or a 4.5 s budget (the OS kills at
      about 5 s).
  - Linux: SIGINT / TERM / HUP via `sigaction(SA_RESTART)`.
  - A second interrupt while one is still unread -> default action, i.e. force quit (D-GX.39).

### 4. Callbacks on foreign threads (spec section 12 amendment + runtime)
- Holds today, pinned by tests:
  - `thread_local static` is const-init with no destructors (D-R8.9). The OS TLS image covers any thread, including
    DLL general-dynamic TLS (D879).
  - The stdout lock keys on the OS thread id (D880).
- Runtime: the owner CAS always runs, using GetCurrentThreadId / pthread_self in panic.c. Labels still need the hooks,
  so D868 output is unchanged for single-threaded programs (D-GX.41).
- `thread::adopt_current(name)` (optional, for long-lived foreign threads): sets the OS name and installs
  sigaltstack / stack guarantee when crash is installed. It is idempotent and allocation-free.
- Rule text:
  - A callback that may run on another thread reaches Crux state only via `ffi::UserData<T: Share>` (`&T` across
    threads, the Share rule).
  - Main-thread-only state uses `MainThread<T>`.
  - Panics abort; this already holds.
  - C calling conventions cannot prove the threading, so the wrapper bound is the check (D-GX.42).

### 5. Hot reload of game DLLs (`std::dylib::reload`, dev profile only)
- Shared std image (D-GX.49):
  - `[lib] kind = "reloadable"` builds the game DLL and its host exe against one `crux_std-<hash>.dll` /
    `libcrux_std-<hash>.so`. That image holds the runtime plus all non-generic std. It is built once per
    (compiler, target, profile) and cached.
  - Generic instances stay in each image (D116). This is sound because generic statics are banned
    (memory-model.md:82).
  - Std statics are reached through dllimport; `thread_local` statics only through non-generic std accessors (TLS
    imports stay E0610).
  - Result: one allocator, one stdout, one panic owner, one thread registry.
  - Ship builds are unchanged: one static image, hidden std.
- Boundary:
  - A user `reflect c struct` table loaded by `load_table` (dylib.cx:284), plus a required
    `crux_reload_info(): reload::Info` export (version, `layout_id` of table and state, std image id).
  - The host refuses on any mismatch before it touches the table.
- `reflect::layout_id<T>()`: a 128-bit BLAKE3 of the canonical layout (size, align, each field's name / offset /
  layout_id, enum tags). It reuses the VG G11 canonical text and is const-foldable.
- State:
  - Engine-held opaque block (ptr, size, align, layout).
  - Same layout -> reused.
  - Different -> the new DLL's `migrate(old, old_layout)` if exported; otherwise the reload is refused, and old code
    and state keep running (D-GX.50).
- `ReloadSafe`: an inferred marker, like Share / Transfer / Plain (spec:1479).
  - Not ReloadSafe: fn pointers, interface values, closures, borrowed views (`StringView` into DLL rodata), raw
    pointers. Anything else can opt in with `impl unsafe ReloadSafe`.
  - Required by `reload::info<Api, S: ReloadSafe>()`. One new E-code (D-GX.51).
- Old images are never unloaded in dev, so stale code pointers stay valid and a swap mid-job is safe (D-GX.52).
- Files:
  - Hot links write `<name>.<hash8>.pdb` (a debugger lock never blocks the next link), then a `<name>.reload` stamp
    last. `Reloadable` watches the stamp (section 2).
  - Copy-before-load into `.crux/hot/<gen>/` (0700) -> dlopen / LoadLibrary a unique path.
  - Stale PDBs are pruned, keeping 4 and skipping locked ones.

## API sketch
```c
// std::process (os layer; leaves command.cx, child.cx)
pub fn Command.new<ref P: PathLike>(program: P): Command;     // used as given, never searched
pub fn find_program<ref T: Text>(name: T): Path? fails io::Error;
pub fn Command.arg<ref T: Text>(self: Self, arg: T): Command;
pub fn Command.arg_os(self: Self, arg: OsStr): Command;
pub fn Command.env<ref K: Text, ref V: Text>(self: Self, key: K, value: V): Command;
pub fn Command.env_remove<ref K: Text>(self: Self, key: K): Command;
pub fn Command.env_clear(self: Self): Command;
pub fn Command.cwd<ref P: PathLike>(self: Self, dir: P): Command;
pub fn Command.stdin(self: Self, s: Stdio): Command;           // Stdio.inherit / null / piped
pub fn Command.spawn(self: &Self): Child fails io::Error;
pub fn Command.output(self: &Self, allocator: AllocRef): Output fails io::Error;
pub fn Child.wait(self: &mut Self): ExitStatus fails io::Error;
pub fn Child.try_wait(self: &mut Self): ExitStatus? fails io::Error;
pub fn Child.kill(self: &mut Self) fails io::Error;
pub fn Child.wait_handle(self: &Self): &os::WaitHandle from self;
pub fn Child.exited(self: &mut Self): ChildExit from self;     // task::Operation, Output = ExitStatus fails io::Error
pub fn ExitStatus.success(self: &Self): bool;
pub fn ExitStatus.code(self: &Self): i32?;                     // null when a signal ended it
pub fn ExitStatus.signal(self: &Self): i32?;                   // POSIX only; null on Windows
// std::fs::watch
pub struct WatchEvent { pub kind: WatchKind; pub path: Path; }
pub enum WatchKind { created, modified, removed, renamed { pub from: Path }, overflow }
pub fn Watcher.new<ref P: PathLike>(root: P, options: WatchOptions): Watcher fails io::Error;
pub fn Watcher.polling<ref P: PathLike>(root: P, interval: Duration): Watcher fails io::Error;
pub fn Watcher.next(self: &mut Self, timeout: Duration?): WatchEvent? fails io::Error;
pub fn Watcher.changed(self: &mut Self): WatchNext from self;  // task::Operation
pub fn Debouncer.new(window: Duration): Debouncer;
pub fn Debouncer.push(self: &mut Self, event: WatchEvent, now: Instant);
pub fn Debouncer.ready(self: &mut Self, now: Instant): WatchEvent?;
// std::panic (core) + root-exe hook (spec:1673)
pub struct PanicInfo { pub code: u16; pub message: StringView; pub file: StringView; pub line: u32; pub column: u32;
                       pub thread: StringView?; }
pub fn report(info: &PanicInfo);
pub fn exit_panicked(): never;
@runtime::panic
fn on_panic(info: &panic::PanicInfo): never { panic::report(info); crash::dump_now("panic"); panic::exit_panicked(); }
// std::crash (os layer, exe only)
pub struct CrashConfig { pub dir: Path; pub kind: DumpKind; pub keep_last: u32; }   // DumpKind.small / with_heap / none
pub fn install(config: CrashConfig): CrashGuard fails io::Error;
pub fn dump_now(reason: StringView);
// std::os::signal (exe only)
pub enum Signal impl ops::Eq { interrupt, terminate, hangup, close }
pub fn SignalListener.new(signals: Slice<Signal>): SignalListener fails io::Error;   // second listener: `in_use`
pub fn SignalListener.take(self: &mut Self): Signal?;
pub fn SignalListener.wait(self: &mut Self, timeout: Duration?): Signal? fails io::Error;
pub fn SignalListener.next(self: &mut Self): SignalNext from self;                    // task::Operation
pub fn SignalListener.finish(self: &mut Self);                                       // lets a `close` end the process
// foreign threads
pub fn thread::adopt_current(name: StringView);
pub struct ffi::UserData<T: Share> { .. }
pub fn UserData.new(value: T): UserData<T>;
pub fn UserData.as_raw(self: &Self): void*;
pub unsafe fn UserData.borrow_raw(raw: void*): &T;   // SAFETY: from as_raw of a live UserData<T>
// std::dylib::reload + reflect
pub struct LayoutId impl ops::Eq, hash::Hash { hi: u64; lo: u64; }
@runtime::builtin
pub fn reflect::layout_id<T>(): LayoutId;
pub fn reload::info<Api, S: ReloadSafe>(): reload::Info;
pub unsafe fn Reloadable.open<ref P: PathLike>(dll: P): Reloadable<Api> fails DylibError;
pub fn Reloadable.poll(self: &mut Self): ReloadOutcome? fails DylibError;  // swapped / refused { reason } / null
pub fn Reloadable.fns(self: &Self): &Api from self;
```

## File map
- Spawn: stdlib/std/process.cx (facade) + process/{command,child,pipe}.cx; sys/windows.cx (CreateProcessW,
  CreateNamedPipeW, TerminateProcess; events at :1676); sys/windows/cmdline.cx (add `join`); sys/posix.cx
  (posix_spawn*, pidfd, pipe2; eventfd at :1535); tests/fuzz/cmdline (join -> split); tests/std_os/fault_shim.c.
- Watch: stdlib/std/fs.cx (re-export) + fs/watch.cx + fs/debounce.cx; sys/{windows,posix}.cx;
  tests/fuzz/watch_decode.
- Crash / signal / panic:
  - runtime/panic.c:248-305 (owner CAS always, hook dispatch, P0007); runtime/crash.c (new: filter, dump thread,
    sigaltstack, report writer);
  - stdlib/std/{panic,crash}.cx, os/signal.cx; src/annotations.cpp + checker (hosted `@runtime::panic`, E0810);
  - src/codegen/llvm_sink.cpp:812 + lowering/text_sink.cpp:161 (`crux_rt_mark_executable` hook).
- Foreign threads: runtime/panic.c:174-219; stdlib/std/thread.cx:117/159 (adopt, sigaltstack); stdlib/std/ffi.cx
  (UserData); spec section 12; tests/interop_twins (C-created threads).
- Hot reload:
  - src/project.cpp (`[lib] kind`); src/main.cpp + src/codegen/link.cpp + scripts/link_command.cmake (std image,
    PDB name, stamp);
  - src/lowering/module.cpp:399 (linkage) + crux.hpp:2503 (`LoweringOptions` std-image mode, dllimport std statics);
  - checker (ReloadSafe inference, `layout_id` builtin beside VG `type_id`);
  - stdlib/std/dylib.cx + dylib/reload.cx; examples/hot_reload/.
- All: tests/test_compiler.py, tests/test_project.py, docs/manual (processes, watching, crashes, hot reload),
  docs/std-index.md, ROADMAP rows (RO.1-RO.8, tick :1299 + :1907, H8.2 note "hosted slice done in RO.5").

## Steps (lanes: A = 1, 2; B = 4, 5, 6; C = 3, then 7, 8)
1. [O] RO.1 Spawn core: Command / Child / ExitStatus / find_program, Windows join + allowlist, posix_spawn,
   wait / try_wait / kill / wait_handle. **Security review here.**
   Check:
   - echo-child round trip on the cmdline vectors;
   - join -> split identity fuzz, 1e5 cases (quotes, trailing backslashes, empty, tab, non-BMP, lone surrogate);
   - fixtures `x.bat`, `x.CMD`, `x.bat .`, `x.bat::$DATA`, `x.bat ` -> `invalid_input`;
   - child sees 3 handles / fds; env set / remove / clear; cwd;
   - exit codes 0 / 7 / 255; Windows 0xC0000005; killed status;
   - hello world + an exit-only program: no CreateProcessW import, size gate unchanged.
2. [O] RO.2 Pipes + `output()` + async: `Child.exited`, pipe read ops, pidfd + ENOSYS waiter fallback.
   Check:
   - 64 MiB on both streams, no deadlock;
   - a squatted pipe with the same prefix does not capture the child;
   - 3 children awaited under `OsReactor.block_on`; drop = deregister;
   - fault shim forces ENOSYS -> fallback passes;
   - `crux bench --ab` spawn + wait vs a C twin, ratio <= 1.05.
3. [O] RO.3 Watcher (both backends + polling), Debouncer, async `changed`.
   Check:
   - create / modify / remove / rename rows, Win + Linux;
   - mkdir + file inside within 1 ms -> both events;
   - forced overflow (1 KiB buffer / `max_queued_events`) -> `overflow`;
   - VS Code / vim / truncate-write save patterns -> one `modified` (injected clock, deterministic);
   - save -> event p95 <= 60 ms;
   - decoder fuzz 500 seeds, 0 fail.
4. [O] RO.4 Foreign threads: always-on owner CAS, `adopt_current`, `ffi::UserData`, spec rule.
   Check, with a C twin calling `export C fn` from 8 CreateThread / pthread threads (exe + DLL builds):
   - `thread_local` values per thread;
   - 2 concurrent panics, no std::thread -> exactly one line, status 3 (old code: interleaved; shown failing);
   - println lines whole;
   - `UserData<Cell<u32>>` = E0863;
   - size gate unchanged or the delta recorded for D-GX.41.
5. [O] RO.5 Hosted `@runtime::panic` + `std::panic` + `std::os::signal`.
   Check:
   - hook writes a file then exits 3; hook panic -> trap; library hook -> E0810;
   - `kill(SIGINT / TERM / HUP)` and `GenerateConsoleCtrlEvent` to a CREATE_NEW_PROCESS_GROUP child -> listener sees
     each;
   - second interrupt -> default exit;
   - CLOSE: `finish()` inside the budget;
   - async `next` under OsReactor;
   - `--deny-panic-from` on the handler exports passes;
   - listener in a lib image -> `unsupported`.
6. [O] RO.6 `crash::install`, P0007, dump thread, report, retention. **Security review here (privacy).**
   Check, on subprocess faults (null write, stack overflow on main + on a std thread, ud2):
   - report written; `.dmp` header `MDMP` + exception stream thread id = faulting thread (cdb `-z` row when present);
   - `crux symbolize` names the faulting fn;
   - `P0007 stack overflow` line (old code: silent; shown failing);
   - dump ACL owner-only / 0600; `keep_last` prunes;
   - no dbghelp import without install (`llvm-readobj --coff-imports`); lib image -> `unsupported`.
7. [O] RO.7 Reload toolchain: `kind = "reloadable"`, shared std image, unique PDB + stamp, `reload::Info`,
   `layout_id`, `ReloadSafe`.
   Check:
   - second hot build compiles 0 std objects;
   - host + DLL share stdout order, allocator (alloc in DLL, free in host under the trace build: no P0009) and panic
     owner;
   - `layout_id` rows: reorder / retype / rename differ, same decl in 2 CGUs equal;
   - ReloadSafe rejects fn ptr / interface / `StringView` / closure / raw ptr;
   - non-hot exe bytes + symbols unchanged.
8. [O] RO.8 `Reloadable` + sample + phase end.
   Check, on examples/hot_reload, Win + Linux:
   - 10 swaps keep a counter; layout change without `migrate` -> refused, old code runs; with `migrate` -> migrated;
   - PDB held open with no sharing -> next link still succeeds;
   - edit -> running <= 2 s (vortex-rewrite.md:580); 0 leaks (trace build);
   - manual + std-index + ROADMAP ticks; gates full; phase_bench; security sign-off.
- Follow-ups (over cap, roadmap rows):
  - RO-F1: out-of-process crash helper for both OSes + Linux minidump writer (breakpad format; port the MIT
    `minidump-writer` or breakpad BSD-3).
  - RO-F2: reflect-driven auto state migration (needs R4-12 field iteration).
  - RO-F3: macOS FSEvents / kqueue.
  - RO-F4: pty, process groups / job objects, `kill_tree`.
  - RO-F5: IOCP pipes once R9 sockets land.

## Verification
- Per step: targeted rows, then the fast tier per commit, then full Debug on the tip. Every new guard is shown
  failing on old code.
- Std quality bar:
  - conformance vectors: cmdline round trip vs the `CommandLineToArgvW` oracle;
  - kernel-event decoders fuzzed; fault shim on every OS call's failure path;
  - perf: spawn + watch latency paired A/B vs C twins.
- Pay for what you use: size gate + import lists unchanged for hello world and for programs that import none of the
  new modules (dbghelp, bcrypt, CreateProcessW absent).
- User-visible: the Vortex agent uses a watch-driven shader reload plus the hot-reload sample at V7 / V8. Manual
  check: Ctrl-C on a dedicated server flushes its save.

## Format-bump plan
- RO.7:
  - `crux-link-N` +1 after VG's -4 -> -5 (std image id + PDB name + stamp in the link identity);
  - CGU key context gains `std_image=shared`, only on hot builds (precedent `library=<kind>`,
    library-output.md:148);
  - `[lib] kind` gets an additive value, so the lock format is unchanged.
- Versioned record domains: `reload::Info.version = 1`, `crux-layout-id-1`, crash report `crux-crash-1`.
- Runtime changes are covered by the runtime fingerprint. Report JSON is additive.
- RO.1-RO.6, RO.8: no cache-format bump.

## Security review
- RO.1-RO.2 (spawn):
  - quoting inverse proven by fuzz; batch refusal including trailing dot / space / ADS; no PATH or cwd search;
  - absolute `lpApplicationName`; handle allowlist; NUL / `=` refusal; signal reset in the child;
  - pipe-name squatting + DACL.
- RO.6 (dumps):
  - kind `small` by default; app-chosen dir; std-generated names; CREATE_NEW / O_EXCL | NOFOLLOW; owner-only;
    retention cap; never uploaded;
  - dbghelp loaded from System32 only; RLIMIT_CORE untouched.
- RO.8: loads only from the configured build dir and the 0700 hot cache; dev profile only (refused in release).
- Each mitigation gets a fixture. Reviewer effort high on RO.1, RO.2, RO.4, RO.6, RO.7.

## Open calls (D-GX.34..D-GX.53, renumbered from RO-1..RO-20)
- D-GX.34 Panic customization = the spec's root-exe `@runtime::panic` (H8.2 hosted slice pulled forward). No dynamic
  `set_hook`: no fn-pointer static (D1080), no library handlers.
- D-GX.35 The override replaces the default print; `panic::report` restores it in one call.
- D-GX.36 Linux v1 = text report + system core policy. Minidump goes to RO-F1.
- D-GX.37 Windows dumps are written in-process from a pre-started dump thread. Out-of-process goes to RO-F1.
- D-GX.38 Default dump kind `small` (no heap, no PEB / env). `with_heap` is opt-in.
- D-GX.39 One listener per process. A second interrupt while one is unread = force quit.
- D-GX.40 Windows `close` blocks until `finish()` or 4.5 s.
- D-GX.41 The panic owner CAS is always on (runtime thread id). Labels stay hook-gated.
- D-GX.42 Cross-thread callback state goes through `ffi::UserData<T: Share>`. No compiler inference of C threading.
- D-GX.43 `thread::adopt_current` is optional. Without it, P0007 on a foreign thread is a plain fault report.
- D-GX.44 Windows spawn: `.exe` / `.com` allowlist, no `raw_arg`, no cmd.exe escaping (Rust's alternative).
- D-GX.45 Linux child wait = pidfd (5.3+), with a waiter-thread fallback.
- D-GX.46 `kill` = this process only. Trees go to RO-F4.
- D-GX.47 Polling watcher = explicit opt-in (no auto-detect of drvfs / NFS).
- D-GX.48 Watch queue default 4096, then `overflow`. Debounce 50 ms.
- D-GX.49 Hot reload = shared std image for dev builds. Alternative: a plain-data boundary + host allocator table
  (weaker: no owned std types in state).
- D-GX.50 Layout mismatch without `migrate` -> refuse and keep running (no silent reset).
- D-GX.51 `ReloadSafe` = inferred marker + one E-code. Raw pointers opt in via `impl unsafe`.
- D-GX.52 Old images stay mapped in dev. `unload_old` is opt-in.
- D-GX.53 Unique PDB name per hot link + stamp file written last.
- D-GX.54 `Command.start` instead of `Command.spawn` (`spawn` is a reserved keyword in Crux; matches
  `thread::Builder.start` and `jobs::Scope.start`). Alternative: parser context keyword exception (breaks
  uniform keyword rule).
- D-GX.55 Shared runtime state across hot-reloaded guest DLLs uses a host-bound `CruxHostRt` forwarding table
  (`crux_rt_bind_host` / `crux_rt_host_table` exported only on `--lib reloadable`, bound once by
  `Library.bind_host_runtime()`) instead of splitting `std` into a `crux_std.dll` shared runtime DLL;
  `Reloadable<Api>` lives in `std::dylib::reload` (separate submodule because `pub import std::dylib::reload::*`
  from `std::dylib` triggers `E0901` cyclic import), and the guest metadata export is named `reload_info`
  instead of `crux_reload_info` because user `extern "C"` names starting with `crux_` are reserved (`E0611`).
  Alternative: split `crux_std.dll` + relax `crux_*` export prefix checks for macros; deferred to a dedicated
  dynamic-stdlib phase.
- D-GX.56 `Reloadable<Api>.poll_migrating(self: &mut Self, ctx: u8*, migrate: fn(&Api, &Api, &ReloadInfo, &ReloadInfo, u8*): bool)`
  takes an opaque `ctx: u8*` and a plain `fn(...)` callback instead of a `&mut FnMut` closure, because Crux
  forbids borrowing `self` (`&mut Reloadable<Api>`) alongside a closure that mutably borrows caller state across
  the generic call (`E0204`). Alternative: split borrow / closure-less two-phase poll; kept single atomic
  swap+migrate helper with explicit `unsafe` around raw context pointer.


## Implementation notes
(filled when done)
