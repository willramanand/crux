# R6a OS layer + C interop (minimum for S1 fmt + compiler + Rhift G1)

Status: step 0 design (planner, 2026-11-22). Roadmap: `ROADMAP.md` `## R6` + Order block (R6a / R6b split, Rebalance
lane B item 3, lane C R6a tooling). Spec: §14 (M3a-c, E0601-E0612), §16 (std layers, fs read rules). Done part:
`r6a-tooling.md` (lock entries D-C1, bool C round trip D-C2). Neighbours, no duplicate: `native-interop.md` (H9:
varargs H9.1 = V1, dylib, COM, overlays on bind-c), `raw-memory.md` (H2 ptrs, foreign provenance D572, `Uninit`),
`layout-control.md` (H3 `c struct` / `c union` / bits / `distinct`). Consumers: `crux-fmt-s1.md` slice 8 (CLI),
S2 compiler port, `C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md` §7 R6a-1..R6a-4.

## Problem
Crux programs reach no OS. No `extern C` (decl E0901 `src/parser.cpp:2511`, fn types E0901 `:1354`; capability JSON
`src/main.cpp:154` M3a-c "unsupported"); entry shim `main()` has no argc / argv (`src/codegen/llvm_sink.cpp:705`,
`src/lowering/builder.cpp:585`); output = exit code only. `stdlib/std/` = cell / memory / ops / slice / string. S1
fmt-cx embeds its corpus as array literals (D-C42). Compiler port needs files, dirs, args, env, spawn (linker). G1
needs bind-c Vulkan / Win32, C callbacks with context, waitable OS handle.

## Approach
- **C interop = spec M3 subset.** `extern C fn` / `export C fn` + C scalars (`c_char`..`c_bool`, widths from
  `src/target.cpp`) + H2 raw ptrs first; calls need `unsafe` (H2 E0830 path). New C ABI classifier
  `src/lowering/c_abi.cpp` only for C-convention fns; Crux native ABI (`abi.cpp:30 signature()`) untouched. LLVM is
  no C ABI frontend -> every shape twinned vs clang (IR shape + run, O0 + O2, Win + Linux).
- **std OS layer in Crux** (dogfood; spec §16 layer 3): public `std::io` `fs` `path` `env` `process` `time` `os`;
  private backends `std::sys::windows` / `std::sys::posix` via `@target::os` alternates (D-C51). Backends = narrow
  `extern C` lists; shared policy above (short-op loops, EINTR retry, error map, bounds). D980. Spec mapping
  (std-standards rule 1): POSIX.1-2024 + Win32 path rules, named per module header.
- **Pay for what you use.** std compiled only when imported; linker GC per function already (`link-size` ctest).
  Shim passes argc / argv only when `std::env` is in the program (D982). Gate: hello world bytes + symbols unchanged.
- **OS strings lossless** (D981): `OsString` / `OsStr` (Windows WTF-8, UTF-16 at the call; POSIX bytes);
  `.to_str()` fails on non-UTF-8. Interior NUL refused at every OS call (truncation attack).
- **No arbitrary limits.** Windows long paths via `\\?\` on absolute paths; file size / dir entries / env length
  unbounded (size queries = hints, read to EOF, retry on growth races); only OS / representation limits.
- **Errors:** `io::Error { kind: ErrorKind, code: i32 }` (native code kept). Partial ops documented (`write_all`
  reports written count; `read_file` never returns truncated data).
- **Handles:** every fd `O_CLOEXEC`, every Windows handle non-inheritable; spawn passes explicit pipe handles only
  (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`). Owned handles close in `drop`.
- **bind-c** (M3c, R6a-1): `crux bind-c` C++ subcommand, libclang loaded at run time (D984; LLVM 23 install ships
  `libclang.dll` + `clang-c/`); out = `.cx` + versioned manifest + skip report (spec §14). Header = untrusted (D985).
  H9 modes (COM, SAL, vk.xml) plug in later.
- **Fault injection, zero prod cost:** tests link a C shim defining `ReadFile` / `WriteFile` / `read` / `write` / ..
  (object beats import lib / libc.so), forwarding via GetProcAddress / `dlsym(RTLD_NEXT)` with short ops, EINTR,
  mid-op failure. Release std has no test hooks.

## R6b (rest; one line each, own doc later)
- V1 C variadics -> H9.1a (`native-interop.md` D-C65; D987).
- Generated C headers + ABI manifest + static / shared lib output for `export C` (M3a tail, D989) -> with embeddable.
- Embeddable libraries (`crux_rt_*` hooks, hidden std symbols) + Rhift R6a-5 `--deny-panic-from` gate.
- No-libc runtime option (backends here are the swap point).
- P0007 stack-overflow handler; error-return traces (spec §8); ASan C twin (H1 D84) on real `extern C`.
- Buffered I/O (`BufReader` / `BufWriter`, lines), child stdin piping, `set_var` (unsafe), mmap files.
- `time::Instant` + wall clock + calendar (R6a has `Duration` only).
- SHA-256 / BLAKE3 wrappers over vendored AWS-LC / blake3 (Rhift R6a-4 hash part, compiler cache).
- Durable write (fsync), file locks, permissions / ACLs, symlink / hard-link create, temp dirs.
- `std::dylib` = H9.2, COM = H9.3, ObjC = H9.4; arm64 / macOS C ABI (no targets yet); TLS imports (E0610 stays).
- `_Atomic` -> `Atomic<T>` (after H4), inline / macro C shims + bind-c `.c` output, user library search paths.

## Steps
Slices < 1 h. [S] written down / [O] judgement. Lanes: A core, B frontend / runtime, C tooling / docs (lead
rebalances; lane A keeps its serial chain, Rebalance -> B owns M3). **S1** = unblocks fmt-cx slice 8; **G1** = Rhift
gate. Split: R6a-I = R6a.1-R6a.5 (S1 + compiler files) | R6a-II = R6a.6-R6a.11 (G1 + spawn). "R5 core" = Allocator +
`ArrayList` + `String` landed.

### R6a-I
1. **R6a.1 [O] S1 extern / export C fns + C scalars** (B, rebase on A). Dep: H2 (done).
   - 1a parse + check: `extern C fn` (no body), `export C [unsafe] fn`, `c_*` types per target, ABI-element check
     (native bool / enum / slice / `fails` in C sig -> E0609), call outside `unsafe` -> E0830, dup C name E0611.
     Check: rejection test per code; capability M3a "partial".
   - 1b lowering: unmangled symbol, C-conv scalar / ptr sig (`signext` / `zeroext` per target), `c_bool` 0 / 1;
     port `test_bool_c_round_trip` to real decls (D-C2); scalar twin matrix both directions. Check: twins O0 + O2
     both triples + IR grep vs `clang -S -emit-llvm`.
2. **R6a.2 [O] S1 io core + exit** (B or C). Dep: R6a.1, R5 core.
   - 2a `io::Error` / `ErrorKind`, `Read` / `Write` interfaces, `stdin()` / `stdout()` / `stderr()`, `write_all`,
     `read_to_end`, `process::exit(code): never`; Win GetStdHandle / ReadFile / WriteFile, POSIX read / write + EINTR.
     Check: `crux test` cases, pipe round trip, `link-size` new case (io-only: no fs / process symbols), case 1 same.
   - 2b Windows console (GetConsoleMode -> WriteConsoleW, split UTF-8 sequence carried across writes);
     `std::string::utf16` (`Utf16View` = borrowed `Slice<u16>`, validated; raw `Slice<u16>` for unpaired
     surrogates, lossless via `OsStr`; NUL-terminated owned buffer for `*W` calls) + WTF-8; fault shim
     `tests/std_os/fault_shim.c`. Check: split-sequence unit tests,
     injected short write / EINTR.
3. **R6a.3 [O] S1 args + env + cwd** (B). Dep: R6a.2.
   - 3a `env::args(): ArrayList<OsString>`; Linux shim `main(argc, argv)` -> `crux_rt_set_args` (new
     `runtime/args.c`) only if `std::env` imported (D982); Windows GetCommandLineW + own MSVC-rules parser (no shell32).
     Check: vectors vs test-only `CommandLineToArgvW` oracle (quotes, backslashes, empty, non-BMP, lone surrogate);
     fuzz seeds `tests/fuzz/cmdline/`; hello world IR has no args store.
   - 3b `env::var(name): OsString? fails`, `current_dir()`; Win size-retry loop, POSIX getenv copied at once.
     Check: unicode name / value, empty vs unset, NUL in name refused.
4. **R6a.4 [O] S1 path + fs** (B; C may take 4d). Dep: R6a.3.
   - 4a `PathView` / `Path`: components, parent, join, extension, `is_absolute`, lexical normalize; Win drive / UNC /
     verbatim; `\\?\` at the OS call. Check: vector table (Rust `std::path` cases ported), fuzz seeds, 300-char path.
   - 4b `File` open / read / write / close-on-drop, `fs::read_file` / `write_file` / `write_atomic` (unique temp beside
     target, CREATE_NEW / O_EXCL, MoveFileExW REPLACE_EXISTING / rename(2), no fsync D986), `remove_file`. Check: §16
     read rules (empty, binary, shim-capped short reads), injected failure leaves old file intact.
   - 4c `metadata` (kind, size, raw mtime), `exists`, `canonical` (GetFinalPathNameByHandleW / realpath), `absolute`,
     `create_dir_all`, `read_dir` (owned entries, `.` / `..` skipped), `remove_dir`. Check: symlink / junction kinds,
     create_dir_all race, 10k-entry dir.
   - 4d fault pass over 4b-4c (mid-read fail, ENOSPC, sharing violation, deleted-while-open) -> conformance rows.
     Check: each fault -> named error, ASan no leak.
5. **R6a.5 [O] R6a-I end** (B security, C manual). Dep: R6a.1-4. Security review: args / env / path / fs (NUL,
   verbatim paths, symlinks in canonical + atomic write, handle inheritance). Perf (std-standards rule 5):
   read_file / write_atomic vs C++ / Rust std, paired, host lease. Manual chapter "OS and files" (doc-tested) + ch. 13
   rows; manual console check in sign-off; version bump. Manual also: stdout buffering (D852) - piped output
   arrives in 8 KiB blocks, C `printf` / `putchar` in the same program keep their own buffer (order not kept
   across the two; call `io::stdout().flush()` / C `fflush` at hand-off), hard crash loses unflushed bytes. Check: G1 G8 G2 G7 G3 + Linux green, review PASS.

### R6a-II
6. **R6a.6 [O] G1 `c struct` / `c union` by value** (B, rebase on A). Dep: R6a.1, H3.1b.
   - 6a Win64: 1 / 2 / 4 / 8 bytes in GPR, else ptr to caller copy; results > 8 -> sret; other conventions E0608.
   - 6b SysV x64: INTEGER / SSE / MEMORY per eightbyte, packed / bits / aligned via H3 layout.
   - 6c twin matrix: sizes 1-40, int / float mixes, nested arrays, unions, packed / bits, `i128` / `u128` vs clang
     `__int128` (int128.md D46), both directions. Check: all twins O0 + O2 both triples.
7. **R6a.7 [O] G1 M3b types + callbacks** (B). Dep: R6a.6.
   - 7a fn ptr types `extern C fn(T): R` + `(..)?`, `export C fn` as value, `void*?` context round trip (R6a-2:
     messenger-shaped + `WndProc`-shaped twins, C re-enters Crux). Check: twins run; `:1354` E0901 gone.
   - 7b `c opaque`, `c enum` (open, `from_raw` / `raw`, E0604 / E0605), transparent alias identity. Check: E-code tests.
   - 7c `extern C let / var` (E0601-E0603), Windows DLL data import (dllimport). Check: data twin via test DLL.
8. **R6a.8 [S] G1 link inputs** (B or C). Dep: R6a.1. `crux.toml` `[target.<alias>] libraries = [..]` -> link line
   (`src/codegen/link.cpp:134`); names `[A-Za-z0-9_.+-]+`, no separator / leading `-` `/` (flag injection, D988);
   `@link::name` on `extern C` items (E0611); build-cache key covers both. Check: `user32` `MessageBeep` project,
   rejected-name table, cache miss on change.
9. **R6a.9 [O] G1 `crux bind-c`** (C). Dep: R6a.7, R6a.8, H3 bits / `distinct`.
   - 9a `crux bind-c --header --module --target --include --define --out`, libclang dynamic load, explicit triple /
     sysroot; functions, scalars, structs, typedefs, pointers. Check: fixture header -> golden `.cx`, compiles.
   - 9b enums, unions, opaque, fn-ptr typedefs, numeric object macros via clang eval (else E0606 in report), record
     arrays, bitfields, Vulkan non-dispatchable handles as `distinct`. Check: fixture goldens per kind.
   - 9c manifest (`schema_version = 1`: origin, linkage, conv, size / align / offsets, nullability, ownership unknown),
     skip report, cache key (transitive header hashes, toolchain, flags, generator version). Check: header edit -> miss.
   - 9d real SDKs: `vulkan_core.h` + `vulkan_win32.h` / `vulkan_xcb.h` / `vulkan_wayland.h`, xcb, Win32 window subset;
     `.cx` compiles; generated C TU `_Static_assert(sizeof / offsetof)` per record via clang. Check: both triples, 0 diff.
   - 9e (user-approved direction 2026-11-23, D-C236) `crux.toml` `[c-import.<name>]` headers / defines / include /
     libraries -> build runs bind-c on cache miss (9c key + target), output `.cx` in build cache, source
     `import c::<name>;`. Optional `module = "vk::raw"` key picks the path (user 2026-11-23, D-C237; default
     `c::<name>`): clash with a project / dependency module or a reserved root (`std`, `crux`) -> config error
     naming both; LSP hover marks items "C import from <header>"; calls stay `unsafe` (E0830). libclang loaded only on miss. `crux.lock` records header digests + generator version +
     output digest; `--locked` (CI) fails on drift. `crux bind-c --vendor` commits output instead (no libclang
     needed). LSP / `crux check` never run libclang: read cache, on miss one diagnostic "run crux build" (or
     background build). Skip report shown as build warnings. Check: fresh clone build, header edit -> regen,
     no-edit build = no libclang load, `--locked` drift error, vendored project builds without libclang.
     Editor (user 2026-11-23: sdk_main.cx `import vk` / `import win` unresolved, no completion): tests/bind_c SDK
     sample becomes a `crux.toml` project with `[c-import.vk]` / `[c-import.win]`; LSP test on it: import resolves
     (no diagnostic), completion lists bound fns / structs / consts, hover shows C signature + header, go-to-def
     opens the generated `.cx` in the cache; cold cache -> one "run crux build" diagnostic, never libclang.
   - 9e trust boundary (D985): inclusion-root check, identifier validation + keyword escape, output confined to `--out`,
     hostile seeds `tests/fuzz/bind_c/`, libclang crash -> named error. Check: each seed -> named error, no write outside.
10. **R6a.10 [O] G1 WaitHandle + spawn** (B). Dep: R6a.4.
   - 10a `time::Duration`, `os::WaitHandle` (owned HANDLE / fd, `unsafe from_raw`, `wait(timeout?)` -> `Signaled` |
     `TimedOut`; WaitForSingleObject / poll) (R6a-3). Check: event / eventfd signal + timeout tests.
   - 10b `process::Command` (path, args, env set / remove / clear, cwd, stdio inherit / null) -> `Child` (`wait`,
     `wait_handle()`), `ExitStatus { code?, signal? }`; Win CreateProcessW + quoting (inverse of 3a), `.bat` / `.cmd`
     refused, explicit `find_program` (D983); POSIX posix_spawn (+ `addchdir_np`). Check: echo-child round trip on 3a
     vectors, exit codes, cwd, env.
   - 10c pipes + `output()` both streams, no threads (Win overlapped named pipes + WaitForMultipleObjects, POSIX poll).
     Check: 64 MiB on both streams no deadlock, killed child status, child sees only 3 handles.
11. **R6a.11 [O] R6a-II end** (lead + B, C manual). Security review (header import, link names, spawn quoting / PATH /
   inheritance), reviewer high + verifier; manual "C interop" + E06xx rows; `docs/c_interop_cases.json` seeds advertised;
   version bump. Check: G1 G8 G2 G7 G3 + G4 Linux green -> R6a-1..R6a-3 G1 rows ticked.

## File map
- `src/parser.cpp` (:2511 decls, :1354 fn types, :2341 `c enum` / `c opaque`), `src/checker.cpp` (types, E06xx,
  E0830 path), `src/target.cpp` (C scalar widths, `char` sign), `src/annotations.cpp` (`@link::name` row).
- `src/lowering/c_abi.cpp` (new), `abi.cpp`, `builder.cpp:585`, `src/codegen/llvm_sink.cpp:705` (shim args).
- `src/codegen/link.cpp`, `src/project.cpp` (manifest key), `src/build_cache.cpp` (key), `src/main.cpp:154`.
- `src/bind_c/*.cpp` (new; libclang loader modeled on `src/codegen/llvm_api.*`), `src/project_main.cpp` (subcommand).
- `runtime/args.c` (new); `stdlib/std/{io,fs,path,env,process,time,os}.cx`, `stdlib/std/sys/{windows,posix}.cx`,
  `stdlib/std/string/utf16.cx`.
- Tests: `tests/test_compiler.py` (E-codes, IR rows), `tests/interop_twins/` (shared with H9), `tests/std_os/`
  (+ `fault_shim.c`), `tests/bind_c/` fixtures, `tests/fuzz/{cmdline,path,bind_c}/`, `tests/vendor/test_link_size.py`.
- Docs: `docs/manual/` 2 chapters + ch. 13, `docs/c_interop_cases.json`, `ROADMAP.md` R6 rows.

## Verification
- Per slice: check above; targeted tests per edit, fast tier per commit, full Debug on tip (test tiers).
- C ABI: each shape both directions vs clang, IR shape + run, O0 + O2, x86_64 windows-msvc + linux-gnu (WSL ext4).
- std OS: `crux test` suites per module, Win + Linux; fault-shim matrix; conformance rows; fuzz seeds (HX depth).
- Pay-for-use: `link-size` case 1 bytes + symbols unchanged; io-only case pinned.
- Phase ends: G1 G8 G2 G7 G3 + Linux (R6a-II + G4 Linux), manual-doctest. Live: S1 slice 8 runs fmt-cx on corpus;
  G1 consumes bind-c Vulkan module.

## Format bump plan
- Version patch bump at R6a.5 + R6a.11 (`CMakeLists.txt:2` 0.3.22 convention).
- Capability JSON `src/main.cpp:154`: M3a "partial" after R6a.1, M3b after R6a.7, M3c after R6a.9; seed list filled.
- `crux.toml`: additive optional `libraries` key (R6a.8), schema unchanged; lock digest moves only for users of it.
- bind-c manifest: new format `schema_version = 1`, reader refuses unknown versions, bounded by `metadata_size_limit()`.
- Build cache key + link inputs / bound headers. Native Crux ABI, IR, object formats unchanged.

## Security review points
R6a.5 (args / env / path / fs boundary), R6a.11 (bind-c input, link names, spawn). Each mitigation = named test above.

## Calls (default taken; user may overrule)
- D891 (R6a-3) `std::os::WaitHandle` = one owned waitable object per target: Win32 `HANDLE` (stored and
  lent as `usize`, like `std::sys::windows`) or POSIX fd (`i32`); `unsafe from_raw` / safe `as_raw` are
  per-target fns (`@target`), so one portable type, raw type follows the OS (Rust splits `OwnedHandle` /
  `OwnedFd`). `wait(timeout: Duration): WaitResult fails io::Error` + `wait_forever()`; no `into_raw` yet
  (needs drop-free consume, debt row). Alt: `Duration?` timeout (null = forever), or two OS types.
- D892 (R6a-3) wait semantics: timeout rounds up to whole ms; a timeout past the OS cap (Win 2^32-2 ms,
  poll i32::MAX ms) waits forever. POSIX "signalled" = `poll(POLLIN)` reports any event (readable, hang-up,
  error: a read then does not block); `POLLNVAL` -> `io::Error` EBADF; EINTR waits again for the full timeout
  (no monotonic clock, D877). Win `WAIT_ABANDONED` (owner died holding a mutex) = signalled; `WAIT_FAILED` ->
  `io::Error` from `GetLastError`. Alt: abandoned = error kind; EINTR = shortened remaining wait.
- D893 (R6a-3) `WaitResult` = enum `signalled` / `timeout` impl `Eq` + `is_signalled()`; module `std::os`
  (new, OS objects shared by both families; `std::sys::*` stays private). Alt: `bool` (true = signalled).
- D1004 (R6a-5) gate names: C fn = its symbol, others `module::name` in source spelling (`rhift::hash::mix`,
  `m::Type.method`); a generic instance shows / allowlists as its generic (one entry covers every instance).
  Alt: link names; per-instance entries.
- D1005 (R6a-5) panic sinks = `crux_panic` (every check, trap, `panic`) + `crux_allocate` (allocation
  failure P0005; allowlistable by that name). ASan-only P0009 in `crux_deallocate` / `crux_rt_*` not
  counted (sanitizer builds only). Alt: allocation failure not a panic (hides OOM exits from the host).
- D1006 (R6a-5) callees with no Crux body (`extern C`, runtime) count as returning; C calling back into Crux
  can only enter through an `export C fn`, itself checkable. Alt: refuse every `extern C` call.
- D1007 (R6a-5) a call through a function pointer may panic (no points-to analysis); allowlist the caller
  with the reason. Alt: every address-taken fn of the matching signature as a target.
- D1008 (R6a-5) allowlist file = `name: reason` lines, `#` comments; reasonless line or a name that is no
  program function (nor `crux_allocate`) = E0005 (stale lists fail); 1 MiB cap; an allowlisted fn is not
  entered. Alt: TOML; per-edge entries.
- D1009 (R6a-5) gate = opt-in after ownership on check / build / run (no cost unflagged, new check key
  `panics`), call graph from pre-optimization text IR of the build's own partition + unsafe-checks setting;
  BFS -> shortest chain, one E0613 per failing entry, all reported. No all-exports form yet. Alt: AST call
  graph (misses lowering-added checks); post-opt IR (fewer false hits, unstable across LLVM versions).
- D980 backends = Win32 W-APIs / libc syscall wrappers, never CRT stdio (UTF-8 paths, no hidden buffers, no-libc
  swap). Alt: CRT `fopen` / stdio.
- D981 OS strings lossless (`OsString`: Win WTF-8, POSIX bytes), `.to_str()` fails. Alt: strict UTF-8, refuse rest.
- D982 args: Linux shim passes argc / argv only if `std::env` imported; Win GetCommandLineW + own parser. Alt: always
  pass (+1 symbol in hello world) / `.init_array` hook (global ctor, breaks embeddable rule).
- D983 spawn: no implicit PATH search (`find_program` explicit; Win no cwd, `.exe` / `.com` only); `.bat` / `.cmd` ->
  InvalidInput (CVE-2024-24576 class). Alt: Rust-style search + cmd.exe escaping.
- D984 bind-c in C++ inside `crux`, libclang loaded only by bind-c; Crux port in S. Alt: Crux now (delays G1).
- D985 bind-c trust: every opened file under declared include roots / sysroot else refuse; names = ASCII C idents,
  keyword clash -> trailing `_`, collisions E0611; no decl / file caps; nesting = compiler representation limit.
  Alt: trust SDK headers.
- D986 `write_atomic` atomic, not durable (no fsync; C++ fmt skips too, S1 perf). Alt: fsync file + dir each write.
- D987 V1 variadics stay H9.1a. Alt: pull into R6a.1.
- D988 system libs via `crux.toml [target.<alias>] libraries`, charset rule, SDK / toolchain paths only. Alt: source
  annotation / free linker flags (refused: injection).
- D989 C headers + ABI manifest + lib outputs -> R6b; capability says M3a "partial". Alt: finish M3a here (+3 slices).
- D843 (R6a.2a) `io::Write.write` = short-write count (`usize fails io::Error`), its own interface beside
  `fmt::Writer` (D964, whole or nothing, own `type Error`); no blanket bridge yet (a type naming both `write`
  methods = later, with R5.9d sinks). `io::Error { pub kind, pub code }` (fields, no getters: E0101); kinds
  = io-core subset, fs kinds (already_exists, busy, ..) join with R6a.4. Alt: one Writer for both (forces
  whole-or-nothing OS writes or partial fmt writes).
- D844 (R6a.2a fix 1) SIGPIPE: POSIX std leaves it at the OS default (process ends on a write to a closed
  pipe, as in C); `ErrorKind.broken_pipe` / EPIPE reaches callers on Windows, and on POSIX once the program
  ignores SIGPIPE itself. Documented in manual ch20 + `ErrorKind.broken_pipe`. Setting SIG_IGN at startup
  (Rust's rule) needs the startup shim, which stays pay-for-what-you-use (D982: only when `std::io` writes
  are linked) -> R6a.3 with the Linux startup shim (argc / argv, same D982 gate; debt row). R6a.2b ships only
  the EINTR / short-write fault shim. Alt: SIG_IGN lazily in the first `write_handle`
  (hidden process-wide side effect from a library call).
- D845 (R6a.2b) console text: invalid UTF-8 written to a Windows console shows as U+FFFD (one per maximal
  subpart); an incomplete trailing sequence (<= 3 bytes) is held in the `Stdout` / `Stderr` value and
  counted as written, finished by that value's next write. Carry is per stream value (not process-wide).
  Alt: Rust's rule (non-UTF-8 to a console = `invalid_input` error); process-global carry (needs a lock).
- D846 (R6a.3) env surface: `env::var_os(name: StringView): OsString? fails io::Error` (`var` is a
  keyword); unset and empty name = `null`, NUL in the name = `invalid_input` (no OS call), backend
  failure = `io::Error.from_os`, allocation = `out_of_memory`. `args()` stops the program on allocation
  failure (like `String.push`). Windows split = shell32 `CommandLineToArgvW` rules (program name: leading
  quote to next quote, else to space / tab; `""` inside quotes = literal quote that ends quoting), not
  the 2008+ CRT / Rust rule (`""` keeps quoting); empty command line = no arguments (shell32 gives the
  exe path). SIGPIPE (D844) is ignored for programs importing `std::io` (std::env imports it). Runtime
  hooks live in `runtime/args.c`, included by panic.c (one precompiled object, gc drops unused).
  Alt: name `env::get`; Rust's CRT rule; exe path for an empty line; a separate runtime object.
- D847 (R6a.4b) `write_atomic` temp name `.<name>.<16 hex>.tmp` beside the target; 64 bits from
  `getentropy` (POSIX) or QueryPerformanceCounter ^ pid ^ tid ^ try salt (Windows, not a CSPRNG), mixed
  by xorshift. Safety = exclusive create (CREATE_NEW / O_EXCL: an existing file or symlink is never
  followed), name only avoids clashes; `already_exists` retries up to 64 names, then fails. Alt: BCryptGenRandom
  on Windows (extra import lib); a fixed `<name>.tmp` (two writers clash).
  Permissions: temp is created 0666 & ~umask (Windows default ACL), so the target's mode / ACL / attributes
  are lost on replace (fix in 4c: fstat target + fchmod temp before rename; Windows copy attributes;
  done R6a.4c, D849).
- D848 (R6a.4a) paths: `PathView` borrows a `Slice<u8>` (no StringView constructor: view loans are
  untracked, D557); style = target unless `posix` / `windows` / `with_style`. Rust `std::path` rules for
  components / parent / file_name / extension / push / join (HX1.6: push onto a verbatim path resolves
  the pushed `.` / `..` / root, as Rust's `PathBuf::push` does; was appended literally).
  `normalize()` is Crux's own and lexical: drops `.`, folds `name/..`, keeps leading `..` of a relative
  path, drops `..` at a root, empty -> `.`, verbatim unchanged. Windows long paths: absolute drive / UNC
  >= 248 bytes -> normalize then `\\?\` / `\\?\UNC\` at the OS call; relative ones not prefixed (debt).
  Alt: process long-path manifest opt-in. (Text constructors: D933.)
- D849 (R6a.4c) dirs + metadata shape: `fs::canonical` drops the verbatim prefix of the
  GetFinalPathNameByHandleW answer only when the plain form reads the same (the `dunce` crate rules:
  `\\?\X:\..` or `\\?\UNC\..`, under 260 bytes, no reserved device name (CON PRN AUX NUL COM0-9 LPT0-9,
  any extension, trailing spaces), no name ending in `.` / space, no byte Win32 forbids); Rust keeps
  the prefix always. `absolute` lives in `std::fs`, not `std::path` (`sys` imports `path`: a cycle).
  `read_dir` returns an owned `ArrayList<DirEntry { name, kind }>` (no iterator; fmt-cx walks small
  trees). `Metadata` = kind + size + raw mtime (seconds + nanos since the Unix epoch, no time type).
  Windows symlink = any name-surrogate reparse point (symlinks and junctions, like Rust).
  `create_dir_all`: any failure on a path that is a directory afterwards = success (Rust's rule).
- D933 (so-0, user 2026-11-25) path text API: `PathView.new` / `posix` / `windows` / `with_style` take
  `text: StringView` (zero-cost, `from text`; StringView loans are tracked since D776); byte forms are
  `from_bytes` / `posix_bytes` / `windows_bytes` / `with_style_bytes`. `std::path::PathLike`
  (`fn as_path_view(self: &Self): PathView from self`) is implemented by `StringView` (target style),
  `PathView` and `Path`; `join`, `push`, every `pub` path parameter of `std::fs` and `Library.open` take
  `<ref P: PathLike>`, so `dir.join("lib.cx")` / `fs::exists("out")` need no wrapper. `&Path` is not
  `PathLike` (pass `p.view()`; a by-value `Path` moves). Alt: Rust's `AsRef<Path>` (needs blanket
  `&T` impls); overloads per type (no overloading).
- D855 (fix-g3-main, R6a.5 review nit) `env::var_os` name bytes that are not WTF-8 (only reachable
  through `unsafe` `StringView.from_utf8_unchecked`) = `invalid_input` on Windows, like
  `fs::check_path` (D854), not unset: a refused input stays visible. POSIX passes the bytes.
- D854 (R6a.5 security review) inputs the OS would misread are refused before the call: Windows
  path bytes that are not WTF-8 = `invalid_input` (U+FFFD substitution would alias two names; Rust
  cannot build such an OsStr, so no Rust rule), via `sys::os_bytes_ok` in `fs::check_path`;
  `env::var_os` name with `=` past byte 0 = unset, no OS call (getenv("A=B") matches entry
  `A=B=x`; Rust passes it to the OS). Leading `=` kept (Windows `=C:` per-drive directories).
  Alt: pass through as Rust does.
- D853 (R6a.4d) `io::ErrorKind.device_error` ("input/output error"): EIO and Windows ERROR_CRC /
  WRITE_FAULT / READ_FAULT / IO_DEVICE, so a read or write the device fails mid-file is named,
  not `other`. Rust folds these into `Uncategorized`; Go and C name EIO. Other faults keep the
  OS's own answer, as Rust: write_atomic onto a file open without delete sharing =
  `permission_denied` (MoveFileExW ERROR_ACCESS_DENIED, after up to 7 retries on
  ACCESS_DENIED / SHARING_VIOLATION that ride out short-lived scanner / indexer handles; waits
  double from 5 ms, and Sleep rounds up to the timer tick, so the window is 635 ms at 1 ms timer
  resolution, ~700 ms at the default 15.6 ms; Rust fails at once), create_dir_all through a file = Windows
  `already_exists` / POSIX `not_a_directory`.
- D852 (R6a.4f) global buffered stdout: `print` / `println` share one process-global 8 KiB buffer
  (C stdio rule): line-buffered when stdout is a console (GetConsoleMode) / terminal (isatty),
  block-buffered on a file / pipe. Storage lives in the runtime (`runtime/stdout.c`, Crux has no
  mutable globals); std::io registers its flush on the first buffered write (runtime `atexit` +
  hook). Flushed: normal exit (atexit), `process::exit`, before a panic line, around `crux test`
  cases, before any stderr write (`eprint*`, `Stderr.write`, the `main fails` error line), before
  a raw `Stdout.write`, before `Stdin.read_line`, `Stdout.flush()`. Abnormal end (trap, abort,
  crash, kill) loses what is held, as C (Rust's always-line-buffered stdout loses only a partial
  line). Exit-time flush failure is dropped (exit status unchanged, as C). Flush failure inside a
  print drops the held bytes and fails that print (D851 rule). Single-threaded (no std threads;
  lock with H4 / R8). Alt: Rust's always-LineWriter stdout (1 syscall per line to a file: 20x
  slower here) or per-call unbuffered (D850, 1842 ms / 1M lines). Supersedes D850's "no global
  buffer" and D851's "print* stay unbuffered".
- D851 (R6a.4e slice 2) main `fails E` + `description`: `fn main(): void|i32 fails E` -> on `err(e)`
  std prints `error: {e}` to stderr, exit 1 (Rust prints `Error: {e:?}`; Crux has no Debug). E prints
  through the existing `$"{e}"` hole rules, extended by one: a named type (struct / enum) with
  `description(self: &Self): StringView` formats as that text (Rust's `Error::description` name);
  else E0107. `io::Error.description` = kind text ("not found"), no path (Error stores none; path
  context = SX.3). `BufWriter`: 8 KiB default (Rust), buffer allocated on first write, drop flushes
  and loses a failure (Rust), a failed flush drops the held bytes (Rust keeps them: never repeats
  output), `line_flushed` = Rust `LineWriter`. No global buffered stdout: `print*` stay unbuffered
  (D850). `read_line`: invalid UTF-8 -> U+FFFD (Rust fails InvalidData), one byte per OS call
  (never reads past the line; no global stdin buffer).
- D850 (R6a.4e) print shape: `io::print` / `println` / `eprint` / `eprintln` return `fails io::Error`
  (Rust panics; Crux has no panic for I/O, so `try` it, `discard` it, or `match` it). `$".."` reaches
  them only as a statement form (expression statement, `try`, `discard`, `return`, statement `match`
  scrutinee): the checker adds a hidden `std::io::Printer` local (1 KiB stack array, flush when full,
  newline + flush at the end). One `println` that fits = one OS call; no global stdout lock or buffer.
  Alt: a language-level temporary handler (works in any expression position), or Rust-style buffered
  global stdout (needs statics + exit hook).
  `write_atomic` sets the target's permissions on the open temp handle before writing, never by
  name: POSIX `mode & 0777`, Windows hidden / system / archive / not-indexed (not read-only: a
  read-only target cannot be replaced and a read-only temp could not be cleaned up).
  Alt: Rust's always-verbatim canonical; `ReplaceFileW` (keeps ACLs but is not atomic and fails
  in odd ways); a streaming `ReadDir` iterator (later, if a caller needs it).

Estimate: 11 steps / 27 slices

### R6a.1 (branch `r6a-1-extern`, implementation notes)
- Parse: `extern|export <Word>` before `fn`; word != `C` -> E0608, `extern C let` / `var` -> E0610 (storage = later
  step). `Function::c_abi` (None / Extern / Export). Extern = no body (body / `=>` -> E0603), empty Block, marked
  `unsafe_function` -> existing E0830 path covers calls outside `unsafe`. Checker body pass + borrow checker skip
  extern; lowering never defines it, declares it on first call (`Callee.foreign` -> default visibility, not hidden).
- Symbol = plain fn name (`link_name`), ASCII `[A-Za-z_][A-Za-z0-9_]*` only (E0603; security: no linker-directive
  or quoting chars reach the object file). E0611 = dup across modules, `main`, `crux_*`. Generic C fn -> E0609.
- C scalars resolve in `resolve_type_shape` via `target.cpp c_scalar_type` (c_char u8 on aarch64-linux; c_long /
  c_ulong 32 on Windows, 64 else), spelling kept for messages. Signature check uses the written type: native
  `bool`, `char`, enum, struct, view, ref, `T*?`, i128, `fails` -> E0609 with a hint.
- Lowering `src/lowering/c_abi.cpp`: `signature()` forwards C fns; native ABI untouched. Extension keys on the
  calling convention, not the OS (clang facts): signext / zeroext on 8 / 16-bit ints for x86_64 SysV and Apple arm64
  (`c_extends_small_integers`); none on Win64, AAPCS64 (linux-arm64) or Windows ARM64. bool zeroext on every x86_64
  target + Apple arm64 (`c_bool_zeroext`), plain on linux / windows arm64. bool param stays `i8` (+ zeroext where
  bool is zeroext; clang `i1`, ABI-equal, D-C2 dirty-bit checks), result `i1`. Export linkage external.
  ctest `c-abi-ir` (tests/c_abi_probe.cpp) pins the attribute shape of all 6 targets vs `clang --target` IR.
- Tests: `tests/interop_twins/test_c_scalars.py` (ctest `c-scalar-twins`, 19 scalars x echo + widen both ways,
  O0 + O2, attrs vs `clang -S -emit-llvm`, D-C2 port incl. MSVC dirty upper bits); C side links via the test-only
  vendor fixture (`CRUX_INTERNAL_VENDOR_*`) until R6a.8 `libraries`. Rejections: test_compiler.py
  `test_c_functions_reject`; manual ch17 doctests.
- Calls:
  - D-C234 `c_bool` = native `bool` inside Crux (same type, 0 / 1); distinct only by written spelling in a C
    signature (native `bool` refused there). `.from_bool` / `.to_bool` not added. Alt: own type + conversions.
  - D-C235 extern C fn = `unsafe fn` (every call needs `unsafe`), symbols `main` / `crux_*` reserved for the
    runtime (E0611). Alt: `safe extern` marker; reserve only exact runtime names.
- Debt: `docs/hardening-debt.md` rows `abi | R6a.1`.

### R6a.6 slice 1 (branch `r6a-6-cstruct`, implementation notes)
- Scope: 6a Win64 + i128 debt + refusals + generated twin matrix (Win64 leg). Slice 2 = 6b SysV x64, slice 3 =
  6c matrix on linux-gnu (WSL) + AArch64 rules; see Debt.
- Checker `c_signature`: `c struct` / `c union` (not distinct, not generic) by value accepted when
  `c_aggregate_rule(target)` (src/target.cpp) is Win64; SysV / Unsupported -> E0609 "cannot pass by value .. on
  target X yet; pass a pointer". `i128` / `u128` accepted everywhere except a Win64 result (XMM0 `<2 x i64>`, no IR
  vector type yet) -> E0609. Native structs, arrays by value, `T*?` stay refused (spec allows nullable raw pointers;
  `T*?` still lowers `{i1, ptr}` -> debt row kept).
- Lowering: `CPass {Scalar, Coerce(iN, align), Indirect}` per C param + result on `Callee` (`c_abi`, `c_params`,
  `c_result`; builder.hpp), from `Backend::c_pass` (c_abi.cpp). Sites keyed on `c_callee(call)` / `own.c_abi`:
  `operands` (copy into scratch, Coerce = `raw_load iN` at record align, Indirect = copy pointer), `call_value`
  (copies freed with the statement), `into` Expr::Call (Coerce result `raw_store` at min(dest align, record align)),
  `begin_function` (Coerce arg spilled to the param slot, Indirect = the copy is the slot, sret `%ret`),
  `finish_return` (Coerce = `raw_load` of `%retslot`), deferred calls (`c_argument` from the defer slots).
  Byte-wise coercion = layout-agnostic: packed / bits / aligned records follow H3 storage_layout as is.
- Win64 facts (clang 23 `WinX86_64ABIInfo`, checked by IR shape): size 1 / 2 / 4 / 8 -> `iN` both ways (float-only
  records too), else param `ptr` to caller copy (no byval) and result `sret`; `__int128` param `ptr` to 16-aligned
  copy. LLVM's own Win64 `i128` lowering (RCX:RDX) differs from clang's, so it must never reach the backend raw.
- Tests: ctest `c-struct-twins` (tests/interop_twins/test_c_structs.py, label fast;interop, ~5 s): 73 generated
  shapes (u8[1..40], int / float mixes, nested + arrays of records, 4 unions + union in struct, 3 packed, 3 bitfield,
  2 aligned) x c_/x_ sum, make, echo, 5-arg mix (stack slots), i128 / u128 `wide` both ways, O0 + O2, every
  signature shape (types, sret, byval, ext attrs) == clang `-S -emit-llvm`; E0609 refusals on the other 5 targets.
  test_compiler `test_c_functions_reject` (native struct, array) + Windows accept row; manual ch17 "Records by
  value" + ch13 E0609 row.
- Calls: none new (spec 14 + clang decide every rule).
- Debt: `docs/hardening-debt.md` rows `abi | R6a.6`.

### R6a.6 slice 2 (branch `r6a-6b-sysv`, implementation notes)
- Scope: 6b SysV x64 records + Win64 i128 result + linux-gnu twin leg (6c x86 half). AArch64 = slice 3 (E0609
  kept, debt row).
- Checker `c_signature`: records accepted when `c_aggregate_rule` != Unsupported (Win64, SysV); `i128` / `u128`
  accepted on every target (AArch64 = plain scalar, debt).
- `Backend::sysv_pass` (c_abi.cpp) = clang `X86_64ABIInfo`: walk the record into leaves (bit offset, width, IR
  type, fp, `view` = inside clang's IR shape, bitfield, union `pad`); > 16 bytes or a misaligned field -> MEMORY;
  else class each eightbyte (INTEGER wins merge). Part types = GetINTEGERTypeAtOffset (`i64` / `ptr` / i8-i32 with
  no user data to the eightbyte end / `iN` to the record end) and GetSSETypeAtOffset (`double` / `float` /
  `<2 x float>`); pair widening when hi does not start at byte 8 (GetX86_64ByValArgumentPair). Union IR = best
  member (largest align, then size, first wins) + `[N x i8]` pad leaves: the pad byte types the hi part (`i8`,
  shape U16). A record whose shape starts with an `i128` (both INTEGER) = that one `i128` (clang 23).
- Registers: `CRegisters {6, 8}` threaded through `c_signature` in order: sret takes one INTEGER, scalars take
  one each, a record needs all its eightbytes free else the whole record goes `byval(T) align max(align, 8)`
  (clang getIndirectResult), except an <= 8-byte, 8-aligned record once no INTEGER register is left (`iN`
  direct on the stack). Results: `{ lo, hi }` literal struct (RAX / RDX / XMM0 / XMM1) or sret.
- CPass gained `coerce_hi` + `byval`; Attributes gained `byval(T) align N` (text sink + LLVM C API type
  attribute); IrTypes gained `vector(N, T)`. Two-part Coerce: params = `%argN` + `%argN.hi` (hi stored at +8,
  align min(align, 8)); call sites load both halves (`c_arguments`); results via `c_store_result` /
  `c_load_result` (extract / insert). Win64 i128 result = Coerce `<2 x i64>` align 16 (non-memory value spilled
  through a scratch slot at the call; `return` of a Coerce result stores to `%retslot`).
- Tests: `c-struct-twins` 84 shapes (11 new SysV classing shapes: f32+u8, f32+f64, f64+f32, i64+f32+f32,
  f32+f32+i32, union f32/f64, union u32[3]/f32, `{i128}`, `{i128, u8}`, `u64 a:3`, packed u8+f64) + register
  exhaustion per shape (5 / 6 u64 before, 7 f64 before, a trailing scalar after) + i128 `c_wmul` / `c_umix`
  both ways; checks print `FAILED CHECK n` (exit 1; Linux truncates > 255). IR leg: `crux-c-abi-probe` (now on
  the frontend stack: twin sums nest past the main-thread depth budget, E0002) prints windows-x64 / linux-x64 /
  macos-x64 signatures, each == `clang --target=<triple> -S -emit-llvm`. Run leg: Windows host + linux-gnu in the
  WSL mirror (clang-23), O0 + O2, all green. test_compiler: x86_64 hosts accept a record + i128 by value.
- Calls: none new (psABI + clang 23 decide every rule).
- Debt: `docs/hardening-debt.md` rows `abi | R6a.6 slice 2`.

### R6a.6 slice 3 (branch `r6a-6c`, implementation notes)
- Scope: 6c AArch64 (AAPCS64 linux, Apple arm64, Windows ARM64; non-variadic). `c_aggregate_rule`
  -> `Aapcs64` for every aarch64 target, so no target refuses records by value any more
  (`Unsupported` kept for future arches).
- `Backend::aapcs64_pass` (c_abi.cpp) = clang 23 `AArch64ABIInfo`: HFA / HVA walk like
  isHomogeneousAggregate (base = first leaf: f16 / bf16 / f32 / f64 or a 64 / 128-bit Simd;
  every leaf same vector-ness + size, so f16 + bf16 mix; struct sums, union max, array
  multiplies; any bitfield / integer / padding = no aggregate; 1-4 members). HFA param
  `[N x base]` + `alignstack(8 | 16)` on linux only (Apple / Windows spell none); HFA result =
  literal `{ leaf at each slot }` (clang returns its named record; same leaves = same v0-v3).
  Else <= 16 B: param `i64` / `[2 x i64]` / `i128` (align 16, even x pair), result `iN` of the
  record's bits (<= 8 B) / `[2 x i64]` / `i128`; > 16 B: Indirect (caller copy, no byval;
  result sret = x8, the backend's choice for `sret`). Register exhaustion is the backend's (no
  signature change, unlike SysV).
- CPass gained `bytes` (record size when the Coerce type is wider: `i64` for 1-7 B, `[2 x i64]`
  for 9-15 B): `c_load_coerced` reads only the record bytes + zext, `c_store_coerced` truncs, so
  no load / store past the record. `stack_align` -> Attributes `alignstack(N)` (text sink + LLVM C
  API enum attribute). FunctionBuilder extract / insert accept arrays.
- Checker: f16 / bf16 records accepted on AArch64 only; x86_64 keeps E0609; SysV now also
  refuses a record holding a `Simd` (E0609) — before it reached lowering and threw "C record field
  without a SysV class" (bug, twin `simd.cx` row fails on old code).
- Tests: `c-struct-twins` probe leg on all 6 targets (84 shapes + 19 AArch64-only ARM_SHAPES:
  f16 / bf16 / Simd HFA + HVA, mixes, HVA of 4, near misses, align-16 pair) vs
  `clang --target=<triple> -S -emit-llvm`; result structs compare by leaves; `--full` probe IR of
  both sources per arm64 target compiled by `clang --target=<triple> -c` (IR verifier +
  AArch64 backend). No run leg: no AArch64 runner (no qemu in WSL, no arm64 host) -> debt.
- Calls: none new (AAPCS64 + clang 23 decide every rule).
- Debt: `docs/hardening-debt.md` rows `abi | R6a.6 slice 3`.

### R6a.7 (branch `r6a-7-callbacks`, implementation notes)

- Slice 1 = 7a without the nullable boundary. Type: `Type::FnPointer` with `name` prefixed `extern C ` (so a C
  and a native pointer of one signature differ by name, no new Type field); `Type::c_fn_pointer()`,
  `function_pointer(params, result, c_abi)`. Parser `type_atom`: `extern C fn(..)[: R]` (other words E0608,
  missing `fn` E0003); same D742 / D743 suffix rules. `resolve_type_shape` checks each part as a C ABI element
  (scalar <= 64 bits but not `bool`, raw pointer, C fn pointer, `c struct` / `c union`, `i128`; else E0609).
- Values: `function_pointer_of` gives an `export C` / `extern C` fn the C pointer type (the d2 E0901 refusal is
  gone; an `extern C fn` address is allowed, its call stays unsafe). The checker's C signature rule accepts a
  C fn pointer as a parameter / result (`register(cb: extern C fn(..))`, `get(): extern C fn(..)`).
- Calls: `fn_pointer_call` -> E0830 outside `unsafe` for a C pointer. Lowering: `Backend::c_callee` also
  answers a `fn_pointer_slot` call whose callee type is C: `c_signature` of a shape Function (Export, params =
  the pointer's params) with a leading Scalar `c_params` row for args[0], cached per Expr
  (`c_pointer_callees`); so `operands`, `call_value`, deferred calls and returns reuse the R6a.6 C paths
  (Coerce / Indirect / byval / sret). `pointer_call` passes that Callee to `call_indirect`.
- Tests: ctest `c-callback-twins` (tests/interop_twins/test_c_callbacks.py, clang C lib via the vendor
  fixture): C sort calling a Crux comparator, messenger register + dispatch with a `void*` context the
  callback writes, WndProc-shaped (ptr, u32, u64, i64): i64, Pair (8 B) / Vec2 (2 x f64) / Big (24 B, sret)
  through callbacks both ways, C-returned pointers called from Crux (i32, Pair, Big + Vec2, i8 extension),
  Crux export through a local and an optional; O0 + O2, Windows host. test_compiler
  `test_c_function_pointers` (run O0 + O2, E0830 / E0609 / E0102 / E0608 / E0609 extern param);
  `test_function_pointer_rules` "export C fn" case now E0102 (C pointer vs native). Manual ch17 section.
- Calls:
  - D-C239 [user, approved 2026-11-23] a call through any `extern C fn(..)` pointer needs `unsafe` (E0830),
    also when it points at a Crux `export C fn`: the type cannot tell where a pointer came from (most come
    from C: PFN_vk*, WNDPROC, COM vtables), and direct extern C calls are already unsafe. Safety lives in the
    bind-c safe wrappers (D-C238); Crux-to-Crux callbacks use native `fn(A): R`. Rejected: Rust split (safe
    `extern "C" fn` + `unsafe extern C fn`). Later, only on real friction: overlay marks a function safe
    (like Rust 2024 `safe fn` in `unsafe extern`), no new pointer type.
- Slice 2 (branch `r6a-7b-ctypes`) = the nullable boundary. Optional keeps its `{i1, ptr}` IR; `c_pass`
  gives `T*?` / `(extern C fn ..)?` a Coerce row with `coerce = ptr` and `nullable` set (one INTEGER
  register on SysV), so every R6a.6 Coerce site (operands, export params, call results, returns,
  deferred calls) reuses it; the helpers convert: out = `select flag, payload, null` (None's payload
  is not 0), in = `{ptr != null, ptr}`. New builder / sink op `select` (text + LLVM C API
  `LLVMBuildSelect`). Checker `c_nullable` accepts it in C signatures and C fn pointer parts; another
  optional stays E0609 (message names the nullable pointer rule); a `T*?` `c struct` field stays
  E0609 (layout unchanged). Tests: c-callback-twins NULL handler / context round trip, nullable
  callback stored and called by C, C calling a Crux export taking / returning `void*?`;
  test_c_function_pointers run + `i32?` E0609. Manual ch17 section.
- Slice 3 (branch `r6a-7c-opaque-enum`) = 7b. `c enum E[: T] [impl I] { a = 1, .. }` parses to a
  `distinct` Structure (`c_enum`, `c_enum_members` = name + literal text; T = `c_int` unless
  written, D-C240), so layout / lowering / C ABI reuse H3.1c (E lowers to T). Checker:
  `E.from_raw` / `e.raw()` share the `from_repr` / `repr` path (raw spellings c enum only);
  `E.a` / contextual `.a` (Name or empty Variant, expression_value head) -> "distinct_repr" over
  the literal, then the usual coerce; `distinct_compare` adds `& | ^` wrapped back to E; a match
  rewrites the scrutinee to T and `.a` arms to literal ValuePatterns, then `check_value_match`
  (E0604 without an unguarded `_`); `as` into / out of a c enum E0605; repr must be an integer
  <= 64 bits (E0609), duplicate constant E0101. C signatures and C fn pointer parts accept it
  (`c_enum_value`); `c_signature` extension unwraps distincts (u8 repr -> zeroext on SysV).
  `c opaque N;` = a field-less Structure (`c_opaque`): `resolve_type` refuses it by value
  (E0607) unless `Program::opaque_pointee` (set by the raw pointer branch for its direct
  pointee); field lookup and pointer read / write / arithmetic on it E0607. Alias identity: an
  alias resolves to its target, so `type Fd = c_int` is `c_int` in C signatures (tested).
  Tests: test_compiler `test_c_enum_and_opaque` (run O0 + O2, 12 rejects), c-callback-twins
  (C switch on a Crux enum both ways, unnamed value 42 / 5 round trip, u8 enum, enum through
  a C fn pointer to a Crux export, opaque `Tally*` new / add / get / free in C), manual ch17
  + ch13 rows E0604 / E0605 / E0607.
- Calls:
  - D-C240 a `c enum` without `: T` is over `c_int` (C's own default for an enum whose
    values fit `int`; MSVC always `int`). Spec 14 said a representation is required; changed
    to the default. Alt: keep it required (E0003 without `:`).
- Slice 4 (branch `r6a-7d-extern-data`) = 7c. Parser: `extern C let|var name: T;` is a
  GlobalDeclaration with `c_extern` (no initializer -> E0603 on `=` / missing type; E0610 now only
  `export C let / var`); `directive_attachable` lets `@link::dllimport` precede it (annotation row,
  Static target, D-C241). target.cpp E0901 "global variable storage" skips `c_extern`. Checker:
  `c_symbol_name` shared with C fns (E0603 identifier, E0611 runtime / duplicate across fns + data);
  `c_storage` resolves T, `c_storage_fits` (C scalars <= 128 bits but not `bool`, raw / C fn /
  nullable pointers, c enum, c struct / union of nonzero size, arrays of those; else E0609), then
  `bind_foreign` puts a Binding (`foreign`, `link_name` = C name) in scope 0. Name use outside
  `unsafe` E0601; assign / `&raw mut` to a `let` E0602; `&g` / `&mut g` (root walk through fields /
  elements) E0601. Borrow checker: assignment to a `link_name` Name skips local bookkeeping. Lowering:
  `Backend::constant` falls back to `Partition::foreign_globals` -> `ModuleBuilder::external_global`
  (`@x = external [dllimport] global T`; LLVM sink `LLVMAddGlobal` + `LLVMSetDLLStorageClass`), so
  loads / stores / GEPs reuse the global address path. dllimport only when the target OS is Windows.
  Tests: ctest `c-data-twins` (tests/interop_twins/test_c_data.py, O0 + O2): static-object globals
  (scalar, const via `let`, c struct field, array element, pointer, c_bool, `&raw mut` writes) read
  and written both ways; Windows DLL leg (clang `-shared -nostdlib /NOENTRY`, import lib through the
  vendor fixture) reads / writes `dll_value` via `@link::dllimport` (without it the link fails:
  checked by hand). test_compiler `test_c_foreign_storage` (E0601 x4, E0602 x2, E0603 x2, E0609 x3,
  E0610, E0611 x2, E0901). fmt-cx layout + corpus snippet. Manual ch17 section + ch13 E0601 / E0602.
- Calls:
  - D-C241 Windows DLL data needs an explicit `@link::dllimport` on its `extern C let / var` (load
    through `__imp_name`); unmarked = static object / lib, direct access; other OSes ignore it. Alt:
    guess from the link inputs (R6a.8 `libraries`) or always go through `__imp_` + auto-import thunks
    like MinGW; rejected: never guessed, and lld-link has no data auto-import.
- Left: debt rows `abi | R6a.7 slice 4`; Linux twin leg runs in G4.

### R6a.8 (branch `r6a-8-link-inputs`, implementation notes)
- Libraries: `crux.toml [target.<name>] libraries = [..]` (project.cpp `package_at`): known target
  names only (target.cpp table), only the `libraries` key, array of strings, each
  `valid_link_library` (target.cpp: `[A-Za-z0-9_.+-]`, 1..128 bytes, no leading `-` / `.`, so never
  a flag, path or `..`), <= 256 per target, no repeats; all PKG0001, value never echoed (index
  only). `Package::libraries` joins the resolution table (lock digest) only when present.
  project_main unions every graph package's list for the selected target (first use wins, <= 256)
  -> cruxc `--link-lib=NAME` (re-validated, E0005; `check` refuses it). cruxc: `name.lib` (COFF) /
  `-lname` (ELF / Mach-O) appended to `link_extra`; `link_libraries_key` (`libs=a,b`) joins
  `sanitize_key` (CGU slot, no-op manifest, driver in-process no-op) and `link_identity`, so a list
  edit misses and a revert hits the earlier slot.
- `@link::name("sym")`: annotations row (`CFunction | Static`, `Argument::Symbol`), parser
  `directive_attachable` takes `extern` / `export C fn|unsafe|let|var`, `extern` / `export C fn`
  attach to `Function::annotations`; on a plain `let` / `var` E0801 (parser). Checker
  `link_symbol` -> `Function::link_name` / new `GlobalDeclaration::link_name`; `c_symbol_name`
  checks the symbol (E0603 identifier, E0611 runtime / duplicate) and the Crux name stays a
  plain non-method identifier. `bind_foreign` + `cgu.cpp foreign_globals` key by link_name.
- Tests: test_project `test_link_libraries_manifest` (Windows: user32 `MessageBeep` via
  `@link::name` rename runs, exit 7; key removed -> E9002 link miss; revert -> hit; another
  target's list keeps the key; lock moves only with the key; 17-row rejected-name table + 4 shape
  rows PKG0001, no echo, cruxc never spawned; whole charset accepted). Linux leg (`m` / `cos`)
  same test, runs in G4. test_compiler `test_link_name_and_link_lib` (accept fn / var / export
  rename; E0603 x5, E0611 x3, E0802 x2, E0801 x3, E0803; `--link-lib` E0005 x9 names + count cap +
  check). Manual ch17 section "Symbol names and system libraries", ch13 E0603 / E0611 rows.
- Security (untrusted manifest -> link line): mutant run (valid_link_library -> always true, count
  cap off) failed every rejected-name row of both tests; restored.
- Calls:
  - D-C242 `@link::name` symbols are ASCII C identifiers (same rule as plain C names, E0603).
    Alt: any printable linker name (MSVC `?f@@YAXXZ`, `_f@4`, `f$UNIX2003`); left to bind-c /
    binding config (spec 14 "unusual linker names").
  - D-C243 the library list keys the CGU slot too (via `sanitize_key`), so a list edit recompiles
    objects instead of relinking only. Alt: a separate no-op / link-only key (less plumbing in
    cache_slot callers later).
- Left: debt rows `R6a.8`.

### R6a.9a (branch `r6a-9a-bind-c`, implementation notes)
- `crux bind-c --header H --module M --target PROFILE --out F [--include DIR].. [--define N[=V]]..
  [--sysroot DIR]` (`src/bind_c/bind_c.cpp`, dispatched first in `run_project`, before any project
  work). `--opt=value` accepted. Usage error exit 2, refusal exit 1, nothing written on refusal.
- libclang: `src/bind_c/libclang.{hpp,def,cpp}` = own layout-compatible declarations of the stable
  clang-c ABI (no libclang headers at build), loaded like `llvm_api.cpp` (absolute path,
  LoadLibraryExW DLL dir + System32 / dlopen RTLD_LOCAL). Path = env `CRUX_LIBCLANG` (absolute) else
  CMake `CRUX_LIBCLANG_LIBRARY` (`libclang.dll` next to the configured clang; Linux `libclang-23` /
  `libclang` beside LLVM). Absent -> "cannot load libclang <p>: <os error>". crux never links it.
- Parse: `-x c -std=c11 -target <profile triple> -nostdinc`, `-I` per root, `--sysroot` + `-isystem
  <sysroot>/usr/include`, `-D`; SkipFunctionBodies. Any clang error -> printed + refused.
- Trust (D985): roots = header dir + `--include` + sysroot (weakly_canonical); every file from
  `clang_getInclusions` outside them -> refused (after parse; nothing is written). Bound items = top-level
  decls whose file lies under the header dir or an `--include` root (sysroot types resolve canonically).
  Names: ASCII C identifiers only (else skipped, never echoed), Crux reserved word -> trailing `_`
  (functions keep the C symbol through `@link::name`), `main` / `crux_*` skipped, one Crux namespace for
  functions / structs / typedefs: a second C entity on a taken name -> `error[E0611]`, nothing written.
- Mapping: C scalars -> `c_*` (`_Bool` -> `c_bool`, plain char -> `c_char`, `__int128` -> `i128`,
  float / double -> `f32` / `f64`); `size_t` / `ptrdiff_t` / `[u]intptr_t` / `[u]intN_t` typedef names ->
  `c_size` / `c_ptrdiff` / `[u|i]size` / `[u|i]N`; other typedefs -> `pub type T = ..;` (alias identity,
  R6a.7); struct definitions -> `pub c struct` with `pub` fields (anonymous `typedef struct {..} T` ->
  `T`, `typedef struct T T` -> one item, self-reference and use-before-definition through
  `clang_getCursorDefinition`); constant arrays in fields; pointers `T*` / `const T*` / `void*`,
  nullable in signatures (D-C251). Functions: external linkage, prototype, not variadic (D987), C /
  target convention; result `void` omitted.
- Not bound yet -> `// Not bound:` trailer (kind, name, reason): enums, unions, globals, bit-fields,
  fn pointers (9b), variadics, `long double`, static / inline functions. No version in the text (golden
  stability; 9c manifest carries it).
- Tests: ctest `bind-c` (tests/bind_c/test_bind_c.py, registered only when configure found libclang):
  fixture `tests/bind_c/fixture/shapes.h` -> golden (one per target since 9b) on windows-x64 + linux-x64; golden + main
  run against clang-compiled C (host, O0: 11 checks incl. struct by value, sret-size record, nullable
  pointers, keyword-escaped `type`); include outside the roots refused / accepted with `--include`; E0611 x2;
  C syntax error; usage exit 2; libclang absent -> named error while `crux new` + `check` work; crux
  import table (llvm-readobj) has no clang.
- Calls:
  - D-C251 a C pointer in a function signature binds as nullable `T*?` / `(const T*)?` (C may pass or
    return NULL, a Crux `T*` is never null); in a `c struct` field it stays `T*` (a `T*?` field is E0609)
    until the 9c manifest / overlay carries nullability. Alt: `T*` everywhere (unsound on NULL).
  - D-C252 no default include paths (`-nostdinc`): system headers come only through `--sysroot` /
    `--include`, so every opened file is under a declared root and output does not depend on the host's
    SDK. Alt: trust clang's resource dir + host SDK (D985 alt).
- Left: 9b-9e (Steps 9); debt rows `R6a.9a`.

### R6a.9b (branch `r6a-9b-bind-c-kinds`, implementation notes)
- Enums: named / `typedef enum {..} T` / `typedef enum T T` -> `pub c enum T: R { A = v, .. }`, R =
  `clang_getEnumDeclIntegerType` on the target (windows-x64 `c_int`, linux-x64 `c_uint` when no constant
  is negative, so the fixture has one golden per target), values exact (signed / unsigned getter by R).
  Anonymous enum with no typedef -> `pub const A: c_int = v;` (C11 6.4.4.3 int; wider value keeps R).
- Unions: `pub c union` through the struct path (`record`, kind from the cursor). Record arrays
  (`Point[3]`, `Number[2]`) were already fields; fixture covers them.
- Opaque: an incomplete record reached behind a pointer (`Use::Pointee`) -> `pub c opaque T;` (tag
  name); `typedef struct T_s T;` with no definition -> `pub c opaque T;` for both names; by value ->
  skipped ("incomplete type .. by value"). `typedef struct X_T* X` -> opaque `X_T` + `pub type X = X_T*;`
  (nullable `X?` in signatures).
- Fn pointers: `fn_pointer` -> `extern C fn(A, B): R` (parts map like a signature, so pointers inside
  are nullable); in a signature `(extern C fn ..)?` / typedef `cb?`, in a field plain (D-C251 rule);
  no prototype / variadic / foreign convention -> skipped.
- Bit-fields: `@layout::bits(N) pub f: T;` (D-C253). Unnamed padding bit-field -> record skipped.
- Handles: pass 1 visits macro expansions (`DetailedPreprocessingRecord`); a typedef whose expansion
  location (`clang_getExpansionLocation`) is a `VK_DEFINE_NON_DISPATCHABLE_HANDLE` site and is 8 bytes
  -> `pub distinct T: u64;` (no `?`). Checker: `c_enum_value` -> `c_distinct_value`: any `distinct`
  over an integer <= 64 bits crosses a C signature / fn pointer / extern storage as that integer.
- Macros: object-like, non-builtin, in a bound file, body non-empty (`clang_tokenize` > 1 token; empty
  = guard / flag, not listed); function-like -> listed. Second parse of an unsaved TU next to the
  header (`#include` + `static const __typeof__((M)) crux_bind_c_macro_N = (M);`, `-ferror-limit=0`),
  `clang_Cursor_Evaluate` per var: Int -> exact decimal, Float (finite) -> shortest `to_chars` with a
  `.`; type from the var (`c_int`, `c_uint`, `c_ulonglong`, `f64`, `f32`..) -> `pub const M: T = v;`
  after the items. Else listed `E0606 not an integer or floating constant` (string, type, empty).
- Tests: ctest `bind-c`: fixture adds every kind (3 enums + anonymous, union with array, bit-fields
  incl. 40-bit, record arrays, fn-ptr typedef + struct of callbacks, opaque, dispatchable +
  non-dispatchable handle, 10 macros, skipped padding bit-field / global / string + type macros);
  goldens `shapes.windows-x64.cx.golden` / `shapes.linux-x64.cx.golden`; run test (host O0) calls
  through enums, union by value, bit-field struct by value, callbacks both ways (Crux export into C,
  C-returned pointer called from Crux, struct of callbacks with `void*` context), opaque new / add /
  get / free, both handle kinds, every macro constant; layout parity: every golden record's size,
  align and non-bit-field offsets (`memory::size_of / align_of / offset_of`) == clang (`sizeof`,
  `_Alignof`, `__builtin_offsetof` table in the C TU), golden record set == test table keys.
- Calls:
  - D-C253 C bit-fields bind as `@layout::bits(N)` fields (H3 storage layout = the C layout, R6a.6
    twin-tested), no accessor functions. Alt: accessors over an opaque storage word (bindgen style).
- Left: unnamed padding / zero-width bit-fields, globals (`extern C let`), anonymous nested records,
  32-bit handle form, fn-ptr in a `T*?`-style nullable field: debt rows `R6a.9b`; 9c-9e (Steps 9).

### R6a.9c (branch `r6a-9c-bind-c-manifest`, implementation notes)
- Manifest `<stem>.bind-c.toml` beside `--out` (`src/bind_c/manifest.{hpp,cpp}`), `schema_version = 1`:
  `generator` (1), `target`, `triple`, `module`, `clang` (version, informational), `key`, `output`
  (BLAKE3 of the `.cx`), `[[input]]` per opened header (root index 0 = header dir, then `--include`s,
  then sysroot; relative `/` path; digest), `[[item]]` per bound item in output order (kind, name,
  c_name, origin = path relative to its bound root; functions `linkage` / `conv` / `ownership =
  "unknown"` / `params` + `result_nullability`; records `size` / `align` / `fields` with
  `offset_bits` (+ `bits`); enums / handles `repr`; typedef pointer `nullability`; constants `type`),
  `[[skipped]]` (kind, name, reason). Nullability = `clang_Type_getNullability` (`_Nonnull` ->
  `nonnull`, `_Nullable` -> `nullable`, else `unspecified`).
- Skip report: each skip -> stderr `warning: bind-c: not bound: <kind> <name>: <reason>` (macros E0606);
  the `.cx` `// Not bound:` trailer stays.
- Cache (D-C254): key = BLAKE3 over length-prefixed generator version, target, module, header name,
  sysroot flag, canonical roots, defines, libclang path / size / mtime, every input (root, path,
  digest). Before loading libclang: existing `--out` + manifest -> read (untrusted), re-read each input
  under the current roots (canonical path must stay under its root), recompute key, compare + output
  digest -> `bind-c: <out> is up to date`, skip report replayed, exit 0. Else regenerate.
- Reader (security review, D985 boundary): `read_bounded` 16 MiB, toml++ (nesting bounded by toml++),
  `[[input]]` / `[[skipped]]` <= 2^20 entries each, strings non-empty <= 4096 printable ASCII (no
  terminal escapes in a replayed report), digests 64 lower hex, paths relative / no `..` / no `:` /
  no `\`, root 0..65535 then `< roots.size()`; parse errors name the line only (no file bytes echoed);
  schema_version missing / non-integer / != 1 refused. Any rejection = named warning + regeneration.
- Review nits fixed: restated macro dropped only when its value equals the enum constant's (else
  E0611); checker tests `test_c_distinct_value` (accept export / fn pointer / field, refuse distinct
  over f64 / bool / distinct, E0609).
- Tests: ctest `bind-c` adds manifest goldens per target (`clang` / `key` lines masked), one skip-report
  golden (same on both targets), cache hit / miss (same -> hit + mtime kept; other libclang path ->
  miss; included header edit -> miss; output hand edit -> miss; `--define` change -> miss), 15
  malformed-manifest cases.
- Calls:
  - D-C254 the cache lives in the manifest beside the output (a standalone `crux bind-c` re-run is a
    no-op); libclang identity = file path + size + mtime so a hit never loads libclang. 9e reuses the key
    with output in the build cache. Alt: `clang_getClangVersion` in the key (loads libclang every run).
  - D-C255 pointer / fn-pointer fields in a `c struct` stay non-null `T*` (a `T*?` field is 16 bytes,
    not C's null pointer); the manifest records each field's C nullability until a one-word nullable
    field layout lands (debt, HX). Alt: skip records with pointer fields (loses most real structs).
    Superseded by D890 (H4.2c, memory-model.md): `T*?` is one word now, so fields bind nullable.
- Left: build integration + lock + `--locked` + vendor (9e), TOCTOU digest, fuzz seeds, Linux leg: debt
  rows `R6a.9c`; fn-pointer / pointer field nullability (debt R6a.9b nits (1)); 9d-9e (Steps 9).

### R6a.9d (branch `r6a-9d-bind-c-sdks`, implementation notes)
- Real SDKs on this host: Vulkan SDK 1.4 (`$VULKAN_SDK/Include`), Windows SDK um/shared (MSVC env
  `INCLUDE`), xcb only on a Linux host with `/usr/include/xcb/xcb.h` (Windows host -> SKIP; a
  WSL-copied xcb tree bound once by hand: 2.0 s, 1.17 MB, 433 skips, `cruxc check` ok).
- Numbers (Release, windows host, bind / output / items / skips / check / records / layout diffs):

  | binding | target | bind | `.cx` | items | skips | check | records | diffs |
  |---|---|---|---|---|---|---|---|---|
  | `vulkan_core.h` | windows-x64 | 1.2 s | 1.02 MB | 5077 | 432 | 0.8 s | 1345 | 0 |
  | `vulkan_core.h` | linux-x64 | 1.2 s | 1.02 MB | 5077 | 430 | 0.8 s | 1345 | 0 |
  | `Windows.h` lean + UNICODE | windows-x64 | 6-8 s | 1.85 MB | 24259 | 4129 | 1.9 s | 836 | 0 |
  | `vulkan.h` + `VK_USE_PLATFORM_WIN32_KHR` | windows-x64 | ~7 s | 1.03 MB | - | 441 | 0.8 s | 1368 | 0 |

  Layout parity = `cruxc check --emit-layout` size / align / field offsets vs the clang manifest, every
  record. Bind time on Windows.h is clang parse of ~200 headers (one 14 s outlier under host load).
- Skip categories (asserted by the test for the Vulkan bindings):
  - Vulkan: 417 `*_EXTENSION_NAME` string macros + 3 other expression macros (`E0606`: no C string
    constants yet), 12 function-like macros (`VK_MAKE_VERSION` etc.: no macro functions by design).
  - Windows.h: 1675 function-like macros, 1426 `E0606` macros (strings, casts, types), 314 typedefs /
    161 functions that use a skipped type (cascade), 263 non-const globals (not bound yet), 86
    anonymous struct / union members + 32 uses, 4 records with `__declspec(align)` on a hidden member,
    10 static / inline functions (no symbol), function-type typedefs (`void (DWORD)`), `FARPROC`
    (`int (*)()` has no prototype -> `GetProcAddress` skipped), flexible array members, 2 variadic.
    All 12 functions the window test needs bind.
- What broke at scale and the fix (each covered by `test_bind_c.py` or the SDK test):
  - checker E0609 x32: a `c enum` inside an `extern C fn(..)` alias (Vulkan `PFN_*`) still carries
    an unresolved `c_int` repr -> `c_distinct_value` accepts a C scalar repr name (checker test).
  - vkCmdSetBlendConstants `const float[4]` param = "array by value" -> array params decay to
    `(const E*)?` / `E*?` (C11 6.7.6.3p7).
  - 344 Vulkan `static const VkFlags64` constants skipped as globals -> a const global with an
    initializer clang evaluates is a `pub const` (kind `variable`); `crux_*` names skipped (reserved).
  - Windows.h `INT`, `__C_ASSERT__` restated typedefs = E0611 -> same mapped text aliases the first.
  - Layout: 199 diffs on Windows.h. `__declspec(align(N))` / `#pragma pack` -> `@layout::align(N)` /
    `@layout::packed(N)` from clang align vs natural align. **Bug found:** anonymous struct / union
    members were dropped silently (wrong size + offsets, e.g. `IMAGE_SECTION_HEADER`) -> now skipped
    with a reason. Every record is then replayed field by field (natural offsets, MSVC bit-field units
    on windows) against clang; any mismatch (MS anonymous typedef member, hidden aligned member) =
    skip "a field alignment attribute or hidden member is not bound yet". Result: 0 diffs.
  - SDK / CRT roots must not be bound (vk_win32 would bind all of Windows.h) -> `--system-include DIR`
    (`-isystem`, trusted like `--sysroot`, part of the cache key, never bound).
- Run test (ctest `bind-c-sdk`, label `interop`, `tests/bind_c/test_bind_c_sdk.py` + `sdk_main.cx`):
  bind -> `cruxc check` both targets -> layout parity -> single-file build linking `user32.lib` /
  `vulkan-1.lib` through the vendor env -> run: `layout()` (clang size / align / offset of ~10 records
  via `memory::size_of` / `align_of` / `offset_of`), hidden window (`RegisterClassExW`,
  `CreateWindowExW` without `WS_VISIBLE`, message pump, `DestroyWindow`, `UnregisterClassW`),
  `vkCreateInstance` + `vkDestroyInstance`. Exit 90 (no Vulkan driver) = SKIP. Passes on this host.
- Calls:
  - D-C256 system types an SDK header pulls from a `--system-include` root (`HWND__`, `HINSTANCE__`
    in `vulkan_win32.h`) are bound into the importing module when referenced, so `vk::HWND__` and
    `win::HWND__` are distinct types (cast at the seam). 9e: a `--use other_module` mapping (bind
    against an existing binding). Alt: refuse the reference (loses `vkCreateWin32SurfaceKHR`).
  - D-C257 `--system-include` is a separate flag, not `--include` + an exclude list: trusted + not
    bound is the sysroot rule, per directory. Alt: `--sysroot` only (MSVC has no sysroot layout).
- Left: C string constants for `E0606` string macros; non-const globals; anonymous members (C11
  layout + Crux anonymous field access); cross-binding identity (D-C256); xcb run on a Linux host;
  null in non-null `T*` struct fields needs `--unsafe-checks=off` (D-C255); debt rows `R6a.9d`; 9e.

### R6a.9e slice 1 (branch `r6a-9e`, implementation notes)

- Manifest (`src/project.cpp` `c_imports`, `cp::CImport`): `[c-import.<name>]` keys `header`
  (required), `include = [..]`, `define = ["NAME", "NAME=VALUE"]`, `module = "a::b"` (default
  `c::<name>`). Any other key, a non-table, a missing header -> PKG0001.
- Trust boundary (D985, untrusted manifest): name + module segments = ASCII identifiers, not
  Crux reserved words, not Windows device names (`nul`, `com1`: they become cache file names);
  module >= 2 segments, root `std` / `crux` refused, two tables on one module (ASCII case folded:
  one cache file on Windows) refused; paths relative, no `..` component, no root name / directory, `weakly_canonical`
  (symlinks / junctions resolved) must stay under the canonical package root; header = file,
  include = directory (PKG0002). Bounds: 64 tables, 64 includes, 256 defines, 1024 bytes per
  define (printable ASCII, C identifier NAME), 64 KiB of c-import strings together. Values never
  echoed. bind-c keeps its own D985 inclusion-root check (a header `#include` outside the roots
  -> refusal, nothing written) and identifier / keyword escape of C names.
- Build (`src/project_main.cpp` `generate_c_imports`): `crux build|run|test|fuzz` run bind-c in
  process per table: `--header`, `--include` per root, `--define`, `--target` = build target,
  `--module` = module path minus its first segment, `--out` = `.crux/c-import/<seg>/../<last>.cx`
  (`cp::c_import_output`; segments are identifiers, so output stays under the cache;
  `require_no_links` refuses a link anywhere from the package root down to the output and its
  `.bind-c.toml` manifest first). The 9c manifest beside the
  output is the cache (D-C254): an unchanged header = "is up to date", no libclang load. bind-c
  stdout goes to stderr (JSON reports stay clean); skip report = build warnings.
- Resolution (`cp::attach_c_imports`): one synthetic package per first module segment (id
  `c_import_<seg>`, source root = its cache directory) + the alias on the entry package, after
  `resolve` (lock unchanged). A dependency alias with the same root -> PKG0001 naming both; a
  local module with that name -> E0113 (existing rule).
- Check / LSP (`src/lsp/documents.cpp` `resolved_graph`): attach only, never libclang; a missing
  generated module -> one PKG0002 "[c-import.<name>] is not generated yet; run crux build"
  (LSP: project-context note, file analyzed standalone). Generated outputs are existence stamps
  of the cached graph, so a later `crux build` refreshes it. Hover / completion / diagnostics on
  imported names work through the ordinary dependency path.
- Tests: ctest `c-import` (`tests/bind_c/test_c_import.py`, libclang hosts): cold check ->
  PKG0002 with libclang unloadable, `crux run` exit 0 reading a bound macro, a `define`-driven
  macro and a struct, warm check without libclang, hit, included-header edit -> regen,
  `module = "vk::raw"` run, one LSP
  session (no diagnostics, hover, completion), one cold-cache LSP session (one PKG0002 "run crux
  build" project-context note, libclang never named), 17 manifest rejects + `[c-import]` in a
  dependency (D-C288) + junction leaving the root +
  header include outside roots + linked cache directory.
- Calls:
  - D-C286 c-import modules = synthetic packages over `.crux/c-import/<root>/` attached after
    resolution (not lock entries, not files in `src/`). Alt: generate into `src/` (user edits /
    VCS noise) or a real path dependency (lock churn per header edit).
  - D-C287 include roots must sit inside the package root (SDK roots outside it, Vulkan /
    Windows SDK, wait for slice 2 `system_include` with an explicit trust rule). Alt: allow
    absolute include roots now (any manifest could point bind-c at any directory).
  - D-C288 `[c-import]` is root-package only (slice 1): `package_at` refuses it in any package
    that is not the graph root (PKG0001 "only in the root package"), because attach / generate
    act on the entry package and a dependency's `import c::x` would fail later as an unresolved
    import. Alt: per-dependency synthetic packages (needs per-package cache + id namespace;
    revisit with slice 2 lock digests).
- Left (slice 2): `crux.lock` header / output digests + `--locked` drift error, `crux bind-c
  --vendor`, `system_include` / sysroot keys, `libraries`, SDK sample as a `crux.toml` project
  (`[c-import.vk]` / `[c-import.win]`), hover "C import from <header>" marker + go-to-def test,
  completion `detail` spells the synthetic package id (`c_import_c::demo`), hostile header seeds
  (fuzz corpus, Steps 9e), libclang crash -> named error, pre-open VFS (debt R6a.9a); debt rows
  `R6a.9e`.

### R6a.9e slice 2 (branch `r6a-9ef`, implementation notes)

- LSP hover (`src/lsp/features_navigation.cpp` `Server::hover`): an item whose declaring unit
  belongs to a `c_import_<root>` synthetic package gets "C import from `<header>` (crux bind-c)."
  above its docs; the header comes from bind-c's banner line (`// Generated by crux bind-c from
  <header>. Do not edit.`, written only for an ASCII C-identifier path, capped at 256 bytes), else
  "C import (crux bind-c).". Go-to-definition already reached the generated module through the
  ordinary dependency path; now tested.
- Tests: ctest `c-import` LSP session: hover marker names `demo.h`, definition URI =
  `.crux/c-import/c/demo.cx`.
- Calls:
  - D790 the marker reads the generated banner, not the `[c-import]` manifest (the LSP unit has no
    link back to its table; the banner is what the user sees on go-to-def too). Alt: carry the
    table's header path on the synthetic package.
- Left (slice 3): `crux.lock` header / output digests + `--locked` drift error, `crux bind-c
  --vendor`, `system_include` / sysroot keys (SDK roots outside the package: env-rooted entries
  with a trust rule, D-C287 revisit; libclang builtin include), SDK sample as a `crux.toml` project
  (`[c-import.vk]` / `[c-import.win]`), completion `detail` package id, hostile header seeds,
  libclang crash -> named error, pre-open VFS.

### R6a.9e slice 3 (branch `r6a-9e3`, implementation notes)

- `crux.lock` `[[c_import]]` rows (`src/project.cpp` `read_c_import_lock` / `record_c_import_lock`,
  `src/project_main.cpp` `c_import_lock_row`): one row per table and target: `name`, `target`,
  `generator` (bind-c generator version), `headers` (BLAKE3 over the package-local files bind-c
  opened, from the bind-c manifest's inputs: `len:path=digest` lines, sorted), `output` (BLAKE3 of
  the `.cx`). Build / run / test / fuzz rewrite the rows after generation; `--locked` instead
  compares and fails with PKG0007 "[c-import.X] drifted from crux.lock (generator|headers|output)"
  or "has no crux.lock row for target T". Lock rewrites (stale lock, `crux add`) carry the rows.
- `crux bind-c --vendor` (project mode, `--manifest-path`): generates every table, copies the
  `.cx` + its bind-c manifest under `vendor/c-import/<module path>.cx` (links refused). A module
  root whose `vendor/c-import/<root>` directory exists is vendored: build / check / LSP read it,
  never generate, never load libclang; a missing table file there is PKG0002 "run crux bind-c
  --vendor". Lock rows of vendored tables come from the vendored files.
- Keys: `system_include = [...]` (`-isystem`, declarations not bound) and `clang_builtins = true`
  (bind-c `--clang-builtins`: libclang's `lib/clang/<v>/include`, found beside the configured
  libclang by path arithmetic only). `include` / `system_include` entries may be `${NAME}` or
  `${NAME}/sub` (SDK roots outside the package, D-C287 revisit).
- bind-c `--timeout SECONDS` (default 600): a watchdog thread around the libclang section exits 1
  with "libclang did not finish within N s" before anything is written.
- r6a-9ef nits: one banner constant (`bind_c::banner` / `banner_from` / `banner_end`, generator +
  LSP hover); the D788 `public_symbol` gate measured, no loss (dogfood-fixes notes); debt fix: a
  static call through `import std::ffi::CStr` (a builtin-type alias, not a symbol) resolves via
  the lang item's module (`module_member`) instead of E0110.
- Tests: ctest `c-import` (lock row, `--locked` pass / header-edit drift / update / missing row,
  8 hostile rows, vendor without libclang + output drift + missing file, env root run / unset /
  junction escape, 5 new manifest rejects, `clang_builtins` size_t); ctest `bind-c` (hostile
  seeds `tests/fuzz/bind_c/*.h`: each names its error on line 1, exit 1, nothing written
  anywhere; `--timeout 0` refused); ctest `bind-c-sdk` (the SDK sample project `tests/bind_c/sdk`:
  Vulkan core + Win32 through env roots, cold LSP -> one PKG0002, `crux run` exit 0, `--locked`,
  LSP no diagnostics / completion / hover marker / go-to-def into `.crux/c-import/c/vk.cx`; cold
  build 40-50 s, mostly windows.h).
- Security review (lock = persistence format, headers = untrusted input):
  - Lock rows: read with the lock's size bound (`metadata_size_limit`); <= 1024 rows, exactly five
    keys, string fields, generator 1..2^31, name = C identifier, target `[a-z0-9_-]` <= 64,
    digests 64 lower hex, no repeated name + target; any violation is PKG0007 naming the row
    number, never echoing the value (hostile-row tests incl. an ANSI escape target). Checked on
    every load, not only `--locked`.
  - Env roots: name a C identifier <= 64; sub-path relative without `..`; value absolute; the
    weakly-canonical root must stay under the canonical value (a link out, or another drive /
    UNC root, is PKG0001; tested with a same-drive junction); an unset name is PKG0002 naming only the variable.
  - Vendor: copies refuse links (`require_no_links`); output paths come from validated module
    path segments only.
  - Headers: bind-c's root check (D985) covers includes by `..`, absolute path and directory
    link (seeds); recursion depth is clang's; a never-ending parse is bounded by the watchdog.
  - Not covered (debt): a libclang crash still kills `crux` (no out-of-process parse); reads of
    vendored files through links are not checked.
- Calls:
  - D791 lock rows: digests cover package-local headers only (SDK / system roots vary per machine
    and would make `--locked` fail across hosts; the generator version + output digest still
    catch an SDK change that alters the output); invalid rows fail every build, not only
    `--locked`; `crux check` never verifies the lock (it never generates). Alt: hash every opened
    file; verify in check. Header / output digests read CRLF as LF (`bind_c::text_digest`): a
    Windows `core.autocrlf` checkout and a Linux one give the same row.
  - D792 `--vendor` vendors a whole module root (all tables under `c::`), one target per vendored
    file (the manifest target must match, else PKG0001 "generated for another target"). Alt:
    per-table opt-in key; per-target vendor dirs.
  - D793 env roots accept any variable name (the user wrote it in their own `crux.toml`). Alt:
    an allowlist (`VULKAN_SDK`, `WindowsSdkDir`, ...).
  - D794 bind-c parse budget = wall clock 600 s, process exit (libclang cannot be cancelled).
    Alt: parse in a child process (also isolates crashes; heavier, needs IPC).
  - D795 `clang_builtins` is opt-in (Linux libclang layouts vary; a project that needs
    `stddef.h` says so). Alt: always on when found.
- Left: completion `detail` spells the synthetic package id, libclang crash -> named error,
  pre-open VFS (debt rows `R6a.9e`).

### R6a.9f slice 1 (branch `r6a-9f-cstr`, implementation notes)

- Lexer (`src/parser.cpp` `lex_range`, `tools/fmt-cx/lex.cx` `piece`): `c"` / `w"` at a token start
  open one Text token whose text keeps the prefix; body scanned + escape-checked like `"..."`;
  `decode_c_text` (`src/source.cpp`) refuses a decoded NUL (`\0`, `\u{0}`, raw 0 byte) as E0010.
- Types: `std::ffi::CStr` / `std::ffi::WStr` are compiler-known (`Type::cstr_name` / `wstr_name`,
  `Type::c_string()`), laid out `{ptr, len}` like StringView, Copy, typed without an import;
  `import std::ffi::CStr;` names them (builtin_types, like StringView). Accessors are Cast nodes
  (`c_string_method`): `ptr()` (`const c_char*` / `const u16*`), `len()` (without the NUL),
  `bytes()` (CStr, `Slice<u8>`) / `units()` (WStr, `Slice<u16>`). No coercion to `StringView` or a
  pointer: `c"x"` where either is expected is E0102.
- Lowering: CStr reuses the StringView text global (`text_view`, already NUL-terminated); WStr
  re-encodes UTF-8 -> UTF-16 into an `[n + 1 x i16]` global (`wide_text_view`, 2-aligned).
- Borrows: `bytes()` / `units()` = a shared loan on the static-text root (every CStr is static).
- Tests: conformance `test_c_string_literals` (bytes, escapes, UTF-8 / surrogate pair, NUL,
  `strlen`, rejects); `bind-c` + `bind-c-sdk` use `c"..."` / `w"..."` (window + vkCreateInstance);
  fmt-cx lexer cases + fuzz seed `tests/fuzz/fmt/c_strings.cx`; tree-sitter corpus `C string literals`.
- Calls:
  - D-C270 no raw `c"""..."""` / `w"""..."""` form (E0007): C strings are short names and keys;
    multi-line text goes through an owned CString (slice 2). Alt: raw form with the same NUL rule.
  - D-C271 slice 1 CStr / WStr hold static literal data only, so they carry no borrow facts; the
    owned `CString.as_cstr()` (slice 2) makes CStr a view (StringView-style origin keying).
  - D-C272 `WStr` accessor for the units is `units()` (matches `Utf16View.units`), not `bytes()`.
  - D-C273 interior NUL = new code E0010 (lexer, whole-literal span) rather than an E0007 variant.
- Left (slice 2): owned `std::ffi::CString.from(StringView) fails NulError`, `StringView.to_cstring()`,
  `.as_cstr()`, `WString` (std::string::utf16 `to_wide_nul`), round-trip + NulError tests; spec +
  manual 17 owned-string text.

### R6a.9f slice 2 (branch `r6a-9f2-cstring`, implementation notes)

- All Crux, no compiler change: `stdlib/std/ffi.cx` `CString` (`ArrayList<u8>` ending in its only
  NUL) and `WString` (`ArrayList<u16>` from `utf16::to_wide_nul`), each with `from(StringView)
  fails NulError` (global heap, stops on allocator failure), `try_from_in(StringView, AllocRef)
  fails CStringError`, `ptr()` (`const c_char*` / `const u16*`), `len()` (without the NUL),
  `bytes()` / `units()` (`from self`: a real loan, so a slice outliving its owner is E0204).
  `nul_position(Slice<u8>): usize?` is the shared NUL scan. Drop frees through the list.
- Tests: conformance `test_owned_c_strings` (strlen round trip, UTF-8 / UTF-16, NUL slot, empty,
  NulError position, `try_from_in` refusal, E0204 outlive); manual 17 doctest.
- Calls:
  - D-C275 slice 2 ships no `CString.as_cstr()` / `StringView.to_cstring()`: CStr carries no loans
    (D-C271) and a CStr into an owner needs either the D557 transient-view rule (E0902 on bind /
    return, like `String.view()`) or real view loans; plus `to_cstring` is a method on the
    compiler-known StringView. Owner accessors cover the C call path now. Slice 3 adds both.
  - D-C276 error shape: `from` fails `NulError { position }`; `try_from_in` fails
    `CStringError { interior_nul, alloc_failed }` (no payload variants used; position via
    `nul_position`). Alt: one enum with a position payload.
- Left (slice 3): `as_cstr()` (`CStr` view into the owner, D-C271 revisit: `.bytes()` of a
  non-literal CStr must key on its origin, not the static root), `StringView.to_cstring()`,
  Failing-allocator sweep + ASan run of `try_from_in`.

### R6a.9f slice 3 (branch `r6a-9ef`, implementation notes)

- All Crux: `stdlib/std/ffi/cstr.cx` gains `unsafe CStr.from_bytes_with_nul_unchecked(Slice<u8>)` /
  `WStr.from_units_with_nul_unchecked(Slice<u16>)` (`from` the slice; Rust names);
  `stdlib/std/ffi.cx` `CString.as_cstr()` / `WString.as_wstr()` (`from self`) and
  `StringView.to_cstring()` / `to_wstring()` (= `CString.from` / `WString.from`).
- D-C271 revisit closed by D785: CStr / WStr are std `ref struct`s, so a CStr from `as_cstr` keys
  its loans on the owner like any ref struct; `.bytes()` of it carries them on (no static-root
  special case left). Rejects: view returned past its owner E0204, its bytes kept past the
  owner's scope E0204, owner moved while the view lives E0202.
- Tests: conformance `test_c_string_views` (strlen through `as_cstr().ptr()`, `to_cstring`,
  `to_wstring` + `as_wstr` same pointer, NulError position, 3 borrow rejects, E0830 unchecked);
  manual 17 doctest `interop::views`; spec section 10 C string paragraph.
- Calls:
  - D789 `to_cstring` / `to_wstring` are `StringView` methods declared in `std::ffi`, not in the
    leaf `std::string::view` (which would then load collections for every string user). Alt: free
    fns `ffi::to_cstring(text)`.
- Left: Failing-allocator sweep + ASan of `try_from_in` (debt row); `CStr.from_bytes_with_nul`
  checked constructor.

### R6a.9g byte literals (branch `r6a-9g-bytes`, implementation notes)

- Lexer (`src/parser.cpp` `lex_range`, `tools/fmt-cx/lex.cx` `piece`): `b"` at a token start opens
  one Text token whose text keeps the prefix (like `c"` / `w"`); `decode_byte_text`
  (`src/source.cpp`) decodes it. `b'...'` already existed (char literal scanner); it gains `\xNN`.
- Node: `b"..."` parses to the `Expr::Literal::Bytes` node `@build::embed` uses (text = decoded
  bytes, `embed_pending` false), so typing (`embed_bytes_type`, static `Slice<u8>`), lowering
  (`text_view`: NUL-terminated global, slice len without it) and borrows (shared loan on the
  static-text root) are shared; no new checker / lowering code.
- LSP: hover on `b"..."` = `Slice<u8>` + `len N (bytes, static)`; the long-literal cut never splits
  `\xNN`. Semantic tokens need nothing (Text tokens are strings). Tree-sitter: `b"` opener in
  `string_literal`, `\xNN` in `char_literal`.
- Tests: conformance `test_byte_literals` (every escape, `\x7F` / `\xFF` / `\x00`, empty, match on
  `b'..'`, reject table), LSP `test_literal_hover_char_and_text`, fmt-cx lexer snippets, fuzz seeds
  `tests/fuzz/text/xnn-byte-strings.cx` (named to sort last: an earlier name reshuffles the shared
  mutants into the known `$"` hole-parse gap) + `tests/fuzz/fmt/byte_strings.cx`, tree-sitter corpus
  `Byte literals`, manual 03 doctests. fmt-cx `lex.cx` dogfoods `b'x'` compares.
- Calls:
  - D-C280 `b'a'` is a `u8`, `b"..."` a static `Slice<u8>`; only ASCII source characters (non-ASCII =
    compile error). Alt: `b"..."` as a fixed `[u8; N]` array.
  - D-C281 `b'\xNN'` takes any byte `0x00..=0xFF` (Rust); ASCII-only applies to source characters.
    `'\xNN'` (char) stays E0008. Alt: `b'\x..'` capped at 0x7F.
  - D-C282 `b"..."` has no raw `b"""` form (E0007) and no `\u{...}` (E0007, "write UTF-8 bytes as
    \xNN"), matching D-C270 for C strings. Alt: raw byte strings for embedded binary blobs.
  - D-C283 codes reused: non-ASCII in `b"..."` = E0009 (byte literal outside ASCII), bad byte-string
    escape = E0007 (text escape), bad `b'\x..'` = E0008; no new code.

### R6a.2a (branch `r6a-2a-io-core`, implementation notes)
- All Crux, no compiler change. `stdlib/std/io.cx`: `ErrorKind` (other, not_found, permission_denied,
  broken_pipe, interrupted, invalid_input, unexpected_eof, out_of_memory, write_zero), `Error { pub kind,
  pub code }`, `Read` / `Write` (D843), `Stdin` / `Stdout` / `Stderr` (handle = pointer-width integer, fetched
  at `stdin()` etc.), generic `write_all` (loops short writes, 0 -> write_zero) + `read_to_end` (8 KiB stack
  chunk -> `try_extend_from_slice`, AllocError -> out_of_memory, bytes so far kept). Error map = per-OS
  `@target` `kind_of` in io (policy above backends). `stdlib/std/process.cx`: `exit(code): never`.
- Backends (D980), imported `as sys` behind `@target::os("windows")` / `@target::family("posix")`, same
  surface `std_handle` / `read_handle` / `write_handle` / `exit_process`: `std/sys/windows.cx`
  GetStdHandle / ReadFile / WriteFile / GetLastError / ExitProcess (HANDLE as `c_size`, overlapped 0;
  ERROR_BROKEN_PIPE on read = EOF, Rust rule); `std/sys/posix.cx` libc read / write / exit + EINTR retry,
  errno via `__errno_location` (linux) / `__error` (macos). Both clamp one call to 1 GiB (short op).
- Unbuffered (each `write` = 1 syscall): `exit` loses nothing. Console gets raw bytes (WriteFile) until 2b.
- Tests: `test_io_pipe_round_trip` (child fed 24.8 KB of every byte value via pipe, stdout == input,
  stderr, `process::exit(7)` from `never` helper, empty input; O0 + O2), `test_io_interfaces` (user Read /
  Write impls: short writes, write_zero, read_to_end appends; linux-x64 + macos-arm64 `check` of the echo
  program = posix backend type-checks). ctest `link-size` case 5 io-only: release keeps only `main`, debug
  = exact write path (no read / stdin / process / fs / collection); case 1 unchanged. Manual ch20.
- Left (2b+): console WriteConsoleW + utf16 / WTF-8, fault shim (short write / EINTR injection), Linux run
  (G4), fs kinds; debt rows `R6a.2a`.

### R6a.2b (branch `r6a-2b-console-utf16`, implementation notes)
- `stdlib/std/string/utf16.cx` (all Crux, no compiler change): `Utf16View` (ref struct over a validated
  `Slice<u16>`, `view` / `validate` / `first_error` = unit offset of the unpaired surrogate), `decode_next`
  (WTF-16: a pair, or a lone surrogate as itself), `encode`; WTF-8 `to_wtf8` (exact `wtf8_len` reserve,
  then `push_within_capacity`), `wtf8_first_error` / `wtf8_validate` (utf8 rules + 3-byte surrogate forms,
  a high form followed by a low form = `surrogate` error: must be the 4-byte form), `from_wtf8` (lossy for
  invalid stretches: one U+FFFD per maximal subpart, so any input is safe; validate first to refuse),
  `to_wide_nul(bytes, AllocRef)` (exact reserve + NUL). `Utf8ToUtf16` streaming converter: <= 3 held bytes,
  joined with the next piece in a 4-byte stack array; a held prefix is well-formed so the next sequence or
  ill-formed subpart always covers it; needs `out.len() >= 2` for progress. Bounds: every index checked
  against `bytes.len()` / `out.len()` before use, outputs sized from exact counts.
- `std::io`: `Stdout` / `Stderr` gain `console: bool` (`console_of` = Win `GetConsoleMode` at `stdout()` /
  `stderr()`, POSIX false) + `text: Utf8ToUtf16`. Console write = one 4096-unit stack chunk converted,
  `WriteConsoleW` looped until the chunk is out, returns bytes read (D845). `std/sys/windows.cx`:
  `is_console`, `write_console`.
- Fault shim: C file in `tests/std_os/`, ctest `std-os-fault` (fast). Linked via the vendor fixture
  (module `app`). Windows: `fault_install()` patches the `__imp_WriteFile` IAT slot (a second `WriteFile`
  definition = duplicate symbol with kernel32.lib, the CRT imports it); Linux: static `write` interposition,
  real call = `syscall(SYS_write)`, every other call EINTR. Program checks shim counters (bypass = fail).
- Tests: conformance `test_utf16_wtf8` (every split point of 2 / 3 / 4-byte sequences + byte-by-byte, invalid
  -> U+FFFD, held prefix + invalid byte, tiny out, view, WTF-8 round trip / rejects, wide NUL; O0 + O2),
  `test_io_split_write_pipe` (pipe keeps bytes); `std-os-fault` O0 + O2; link-size io-debug pin grows by the
  Windows console branch (release / hello world unchanged, banned list unchanged).
- Real console not testable in ctest (no console attached): converter + carry tested directly; console
  smoke = manual. Left: SIGPIPE startup shim (D844 row, retargeted R6a.3), Linux shim run (G4), debt rows `R6a.2b`.

### R6a.3 (branch `r6a-3-args-env`, implementation notes)
- `stdlib/std/ffi.cx`: `OsString` (owns `ArrayList<u8>`) / `OsStr` (ref struct over `Slice<u8>`):
  `from_bytes`, `as_bytes`, `as_os_str`, `len`, `is_empty`, `to_str` (validate then
  `from_utf8_unchecked`; the view rule D557 applies: pass it straight to a call or `try`),
  `to_string_lossy`.
- `stdlib/std/env.cx`: `args()`, `var_os()`, `current_dir()` (D846) over the per-OS backend surface
  `args(out) fails i32`, `env_var(name, out): bool fails i32`, `current_dir(out) fails i32`,
  `NO_MEMORY = -1`; `io::Error.from_os(code)` (new, public) gives the kind.
- Windows (`std/sys/windows.cx`): `GetCommandLineW` scanned to its NUL, capped at 32768 units, copied,
  then `std/sys/cmdline.cx` `split` (pure Crux, every index checked, an argument never longer than
  the line, WTF-8 out so lone surrogates survive). `GetEnvironmentVariableW` with `SetLastError(0)`
  first (0 + error 0 = set but empty; 203 = unset) and `GetCurrentDirectoryW`: size-retry loops
  (`grow_to`: the size asked for, else doubling).
- POSIX (`std/sys/posix.cx`): `crux_rt_args_count` / `crux_rt_arg` (runtime/args.c, argv never copied
  there, copied per call into `OsString`s), `getenv` copied at once, `getcwd` doubling on ERANGE.
- Compiler: `lowering::StartupHooks { args, ignore_sigpipe }` set in `Backend::emit_entry_point`
  (abi.cpp) for non-Windows targets when a shipped std unit `std.env` / `std.io` is in the program;
  with hooks the shim is `main(i32 %argc, ptr %argv)` calling `crux_rt_set_args` / `crux_rt_ignore_sigpipe`
  first (TextSink + LlvmSink). Checker: shipped std may name `crux_rt_*` C symbols (E0611 exemption).
- Tests: conformance `test_cmdline_split` (23 vectors + 400 seeded random lines vs shell32
  `CommandLineToArgvW` via ctypes, test-only; O0 + O2), `test_env_args_var_cwd` (args with quotes,
  empty, backslashes, non-BMP, tab; set / empty / unset / unicode-name / empty-name vars, NUL name
  refused, non-ASCII cwd; O0 + O2; linux-x64 + macos-arm64 `check`), `test_startup_hooks_ir` (shim
  signature + hook calls per program; Linux assertions run in G4), ir-builder hook text, link-size case 6
  (args-only: args path kept, no var / cwd / stream code). Hello world unchanged (case 1).
- Left: debt rows `R6a.3`.

### R6a.4ab (branch `r6a-4ab-path-file`, implementation notes)
- `stdlib/std/path.cx` (4a, D848): `Style`, `PrefixKind`, `Component { kind, start, end }` (byte range into
  the view), `PathView` (ref struct: `Slice<u8>` + style) and `Path` (owns an `OsString`). One private
  `layout()` (prefix, verbatim, physical / implicit root, body start) drives `next_component`, `parent`
  (end of the previous component), `file_name` / `extension` / `file_stem` (`name_range`), `is_absolute`
  (Windows: root and prefix; implicit root for non-verbatim UNC / device), `push` / `join` (Rust rules)
  and `normalize`. POSIX style splits only on `/` (`body_end`), verbatim only on `\`.
- `stdlib/std/fs.cx` (4b): `OpenOptions` (pub bools; bad mixes = `invalid_input` before any OS call),
  `File impl io::Read, io::Write` closed by `drop fn`, `read_file(path, allocator)`, `write_file`,
  `write_atomic` (D847 temp name, D986 no fsync; temp removed on every failure path), `remove_file`.
  `check_path`: empty = `not_found`, NUL anywhere = `invalid_input`.
- Backends: Windows `CreateFileW` (share read / write / delete, no inheritable handle), `DeleteFileW`,
  `MoveFileExW(REPLACE_EXISTING)`; `wide_path` builds the NUL-terminated wide path and, for absolute
  drive / UNC paths of 248+ bytes, normalizes and prefixes `\\?\` / `\\?\UNC\`. POSIX `open` (O_CLOEXEC,
  mode 0666, EINTR retry; per-OS flag values Linux / macOS), `unlink`, `rename`, `getentropy`.
  `io::ErrorKind` gains `already_exists`, `is_a_directory`, `not_a_directory`, `directory_not_empty`,
  `storage_full`, `read_only_filesystem`, `invalid_filename`, `busy` (Win32 codes + errno, per-OS ENOTEMPTY
  / ENAMETOOLONG in `os_kind`).
- Tests: `test_path_vectors` (48 vectors ported from Rust `library/std/src/path/tests.rs`: unix + windows
  decompositions, push; O0 + O2), `test_fs_files` (empty, 70 KiB binary round trip, not_found, NUL refused,
  create_new clash, append, bad option mix, atomic replace, atomic onto a directory leaves no temp, no file
  name, 400+ byte path; directory listing checked exact; O0 + O2; linux-x64 + macos-arm64 `check`),
  std-os-fault fs leg (7-byte reads, disk-full writes mid `write_atomic` keep the old file and leave no
  temp; O0 + O2), link-size case 7 (read-only fs program has no write / atomic / remove / entropy code).
  Manual ch20 paths + files sections doctested. Hello world unchanged (case 1).
- Left: 4c metadata / directories; debt rows `R6a.4ab`.

### R6a.4c (branch `r6a-4c-fs-dirs`, implementation notes)
- `stdlib/std/fs.cx` (D849): `FileKind`, `Metadata` (+ `is_file` / `is_dir` / `is_symlink`),
  `metadata` / `symlink_metadata`, `exists` (only `not_found` = false), `canonical` (+ private
  `simplify_verbatim`), `absolute` (per-OS `absolute_of`), `create_dir`, `create_dir_all` (recursive on
  `parent()`), `remove_dir`, `DirEntry` + `read_dir` (DT_UNKNOWN -> lstat of the joined path).
  `write_atomic` stats the target once (follows symlinks; only a regular file's mode is copied) and
  `fill` sets it on the temp handle before writing.
- Windows backend: `open_meta` (FILE_READ_ATTRIBUTES, BACKUP_SEMANTICS, OPEN_REPARSE_POINT when not
  following), `stat_path` (GetFileInformationByHandle + FileAttributeTagInfo for the tag; FILETIME ->
  Unix seconds / nanos), `full_units` / `full_path` (GetFullPathNameW), `final_path`
  (GetFinalPathNameByHandleW, size loop), `create_dir` / `remove_dir`, `read_dir` (FindFirstFileW /
  FindNextFileW; ERROR_FILE_NOT_FOUND on the first call = empty, like Rust), `set_permissions`
  (SetFileInformationByHandle FileBasicInfo). `wide_path` sends relative / drive- / root-relative
  paths of 248+ bytes through GetFullPathNameW, then `\\?\` / `\\?\UNC\`.
- POSIX backend: `stat` / `lstat` into a 256-byte buffer read at `stat_layout()` offsets (linux x64,
  linux arm64, macOS), `realpath(path, NULL)` + `free`, `mkdir` 0777, `rmdir`, `opendir` / `readdir`
  (errno cleared before each call to tell end from error) / `closedir`, `fchmod` (EINTR retried).
- Windows folds `..` before the lookup, so `canonical("missing/..")` succeeds there (POSIX fails);
  documented on `canonical`. A forward-slash relative symlink target (`os.symlink("a/b")`) does not
  resolve on Windows (ERROR_INVALID_NAME): OS behavior, the test uses `\`.
- Tests: `test_fs_dirs` (file / dir / junction / file symlink kinds (symlink only when the host
  allows it), mtime vs Python, `..`-heavy canonical and canonical through a junction vs
  `os.path.realpath`, `con` / `dot.` stay verbatim, absolute, create_dir_all twice + trailing `/` +
  file in the way, create_dir without parent, read_dir of 10 000 entries + kinds + errors, remove_dir
  not empty, write_atomic keeps hidden / 0600, relative 270-byte path through create_dir_all /
  write_file / write_atomic / remove_file, two processes racing create_dir_all over 200 trees; O0 + O2;
  linux-x64 / linux-arm64 / macos-arm64 `check`). Manual ch20 directories section doctested.
  Hello world unchanged (link-size case 1).
- Left: 4d fault pass; debt rows `R6a.4c`.

### R6a.4e design (IO DX; slice 1 = branch `r6a-4e-io-dx`)
- API (rule 9 names = Rust): `io::print` / `println` / `eprint` / `eprintln(text)` `fails io::Error`
  (D850); `Stdout.write_str` / `Stderr.write_str` + generic `io::write_str(&mut w, text)` (whole text,
  = `write_all(text.bytes())`); slice 2: `main(): .. fails E`, `io::BufWriter<W: Write>`,
  `Stdin.read_line(&mut String): usize`.
- Lowering: `$".."` uses the R5.9a handler protocol (`fmt_begin` / `fmt_literal` / `fmt_text` /
  `fmt_bool` / `fmt_char` / `fmt_unsigned` / `fmt_signed` / `fmt_finish`), now accepted on
  `std.io.Printer` as well as `std.fmt.Buffer`. A handler needs a place, so `checker.cpp`
  `print_statement` turns `[try] io::println($"..");` into `{ var $printN = $io.Printer.to(kind);
  [try] $printN.try_write($".."); }` before checking; `$io` is a hidden import alias of the callee's
  module (also covers `import std::io::println;`). Callee must resolve to `std.io` print* (a user
  `println` keeps its own call). Other positions (`let r = io::println($"..")`) keep E0901.
- Calls: Printer = per-call `GetStdHandle` (+ `GetConsoleMode` on Windows), then one `write_os` /
  `write_console` loop per 1 KiB (short writes looped, failure kept and returned by `fmt_finish`).

### R6a.4e slice 1 (branch `r6a-4e-io-dx`, implementation notes)
- `stdlib/std/io.cx`: `Printer` (handle, console, `Utf8ToUtf16` carry across flushes, 1 KiB array),
  integer / text / bool / char holes formatted straight into it (same rules as `fmt::Buffer`, D602 /
  D605). `src/checker.cpp`: `print_statement` + the handler target check.
- Tests: `test_io_print` (holes, alignment, > 1 KiB line, plain view, bare import, discard, return,
  write_str; O0 + O2), `test_io_print_unhandled` (E0301), `std-os-fault` prints through the 7-byte
  short-write shim. Hello world + io link-size pins unchanged.
- Left (slice 2+): main `fails E` (needs an error-printing protocol: no Display interface yet),
  `BufWriter`, `read_line` (+ `lines()` after DF.3), `Write.write_str` as an interface default (L7),
  perf println loop vs C printf, SIGPIPE / closed-stdout test, manual ch20 common-tasks rewrite.

### R6a.4e slice 2 (branch `r6a-4e2-io-dx`, implementation notes)
- main `fails E` (D851): `parser.cpp` `failing_main` renames the user fn to `$main`, adds a hidden
  `import std::io as $io` and a synthesized `fn main(): i32` (`match $main() { ok => 0 / v,
  err($e) => { discard $io.eprintln($"error: {$e}"); return 1; } }`, every node on main's span), so
  the checker's `print_statement` + hole code do the rest. `checker.cpp` hole: `description()` rule
  + E0107 when the `$e` hole cannot print. Codegen / entry point unchanged.
- `stdlib/std/io.cx`: `BufWriter<W: Write>` (`new` / `with_capacity` / `line_flushed` / `flush` /
  `write_str` / `buffered` / `capacity` / `get_ref`, drop flush), `Stdin.read_line`,
  `Error.description`.
- Tests: `test_io_main_fails` (io::Error, user enum + BufWriter drop on the error path, i32 status,
  E0107), `test_io_read_line_bufwriter` (multibyte, CRLF, last line without newline, empty input,
  bad UTF-8, line_flushed stderr), `test_io_closed_stdout` (reader closes -> `error: broken pipe`,
  exit 1), `std-os-fault` BufWriter flush + drop over 7-byte writes; link-size unchanged.
- Perf (1M `line {i}` lines to a file, Release, Windows, 5 interleaved runs, min; host not leased):
  C `printf` (MSVC /O2) 96 ms; Crux `io::println` 1842 ms (one WriteFile per line, unbuffered by
  design D850 / D980); Crux `BufWriter` + `fmt::Buffer` 24 ms (0.25x C); Rust `BufWriter` +
  `writeln!` 32 ms. Printer zero-fill / by-value copy: invisible next to the per-line syscall, not
  changed.
- Line counts (common tasks, body lines): hello Crux 4 / Rust 1 / Go 1 (+ `return ok();`, `try`);
  read a line Crux 2 / Rust 2 / Go 3; error from main Crux 1 (`try`) / Rust 1 (`?`) / Go 4.
- Left: BufWriter as a `$".."` target (`out.println($"..")`), Windows console `read_line` via
  ReadConsoleW (now ReadFile bytes in the console code page), `lines()` after DF.3, global buffered
  stdout, path in `io::Error` text (SX.3).

### R6a.4d (branch `r6a-4d-fault-pass`, implementation notes)
- R6a.4f review nits first: out_write indent, `BufWriter.line_flushed` doc (LineWriter tail),
  `StdoutState.bytes: u8[OUT_CAPACITY]` + test `test_io_stdout_capacity_matches_runtime` ties it
  to runtime `CRUX_STDOUT_CAPACITY`, D852 debt row says where an exit flush's cut UTF-8 tail goes.
- D853 `device_error` kind. Fault shim gains `fault_fail_reads_after(n)` (Windows ERROR_CRC,
  POSIX EIO).
- Conformance rows (each prints the kind's text, rule 9f):
  - shim (`std-os-fault`, O0 + O2): read failing mid-file -> `device_error`; plain write_file
    out of space -> `storage_full` (prefix left, no atomicity promised); write_atomic out of
    space -> `storage_full`, old file kept, no temp (4b); print filling the 8 KiB stdout
    buffer while writes fail -> `storage_full`; failing exit flush dropped (exit 0, no stderr);
    the fs program again under `--sanitize=address` runs clean.
  - real OS (`test_fs_faults`, O0 + O2; linux-x64 / macos-arm64 `check`): Windows file open
    with no sharing -> read_file `busy`, write_atomic `permission_denied` + target intact + no
    temp; open file removed then read to its end -> all bytes, `exists` false; create_dir_all
    through a file -> Windows `already_exists` / POSIX `not_a_directory`, nothing created;
    canonical of a dangling symlink -> `not_found` (when the host allows symlinks); read_dir
    x 50 while the harness deletes 2000 entries -> never fails, metadata there or gone;
    metadata under a directory the user may not list (Windows deny ACL, POSIX mode 0) ->
    `permission_denied`.
- Windows delete-pending: metadata of a file whose delete is pending fails ERROR_ACCESS_DENIED
  (STATUS_DELETE_PENDING; Rust the same) -> counted as gone in the listing row; debt row.
- Link-size unchanged (`link-size` passes; the new kind is one match arm).
- Left: debt rows `R6a.4d`.

### R6a.4f (branch `r6a-4f-fast-println`, implementation notes)
- D852 global buffered stdout. `runtime/stdout.c` (included by `panic.c`, own sections): `struct
  CruxStdout` (used, handle, mode, 8 KiB bytes), `crux_rt_stdout_hook` (stores the flush + one
  `atexit`), `crux_rt_flush_stdout` (re-entry guarded; called by `crux_panic` before the panic
  line and by `crux_test_main` after each case). `stdlib/std/io.cx`: `c struct StdoutState` +
  `extern C var crux_rt_stdout`, `out_mode` (first use: handle, mode, hook), `out_write` (copy,
  flush when full, line mode flushes after a newline), `out_flush` (console keeps an incomplete
  UTF-8 tail for the next flush), `export C fn crux_rt_io_flush_stdout`, `Stdout.flush`; Printer
  kinds 0/1 format into their 1 KiB array then hand it to `out_write` (no GetStdHandle /
  GetConsoleMode per call any more). `crux_rt_flush_stdout` is declared once, in the new
  target-neutral `std::sys::rt` (io + process both call it; a second declaration is E0611, and
  the doc build loads both `sys` backends). The hook takes the flush fn as an `extern C fn()`
  (S1.8b reverted a `usize` + `memory::transmute` workaround for an old tools/fmt-cx limit).
  POSIX `sys::is_terminal` (isatty). Link: a program that never prints links none of it
  (`link-size` io-only pin unchanged: Stdout / Stderr writes call only the C hook).
- R6a.4e s2 nits: `description()` hole rule now needs `self: &Self` (checker, E0107 otherwise);
  `BufWriter.line_flushed` writes up to the last newline and keeps the tail (Rust LineWriter);
  `process::exit` doc + manual: a live BufWriter loses held bytes, the global stdout does not.
- Tests: `test_io_stdout_buffer` (pipe = block-buffered: libc putchar overtakes `println`;
  stdout + stderr on one pipe keep order; raw `Stdout.write_str` after `print`; `Stdout.flush`;
  `process::exit`; `main fails` line after stdout text; panic line after stdout text),
  `test_io_read_line_prompt` (parent reads the prompt before sending input),
  `test_io_line_writer_tail`, `test_io_description_needs_shared_self`; `std-os-fault` println
  now flushes through the 7-byte shim at exit; closed-stdout test unchanged (error at the 8 KiB
  flush).
- Perf (1M `line {i}` lines to a file, Release, Windows, min of 7 interleaved, host not leased):
  Crux `io::println` 26 ms (was 1842 ms); C `printf` (MSVC /O2) 102 ms (text mode CRLF); Rust
  `writeln!` on locked stdout 1998 ms (LineWriter: syscall per line); Rust `BufWriter` 32 ms and
  Crux `BufWriter` 24 ms (slice 2 numbers). Output bytes == Rust's.
- Left: console run not automated (mode selection covered by the pipe test; POSIX pty test after
  G4), a console flush at exit with an incomplete UTF-8 tail drops it, threads (H4 / R8).

### R6a.5 (branch `r6a-5-phase-end`, implementation notes)
- First commit: R6a.4d review nits in `tests/std_os/test_fault_shim.py` (missing-file row checks
  `not_found` + its text; harness asserts f.txt needs > 3 FAULT_CHUNK reads).
- Security review seams (args / env / path / fs / io), each with its test or reason:
  - NUL in paths / env names -> `invalid_input` before the OS call (`check_path`, `var_os`;
    test_fs_files, test_env_args_var_cwd, test_fs_dirs `exists`).
  - Windows non-WTF-8 path bytes -> `invalid_input` (fixed here, D854; test_os_boundary_security).
  - env name with `=` past byte 0 -> unset (fixed here, D854; same test).
  - Length bounds / UTF-16 conversion: `from_wtf8` reserves `wtf16_len` (<= byte count) through
    `try_reserve`; command line scan capped at 32768 units; env / cwd / final-path size loops use
    the OS's needed size, `grow_to` never wraps; console writes clamp to MAX_CHUNK. No change.
  - Verbatim paths: user `\\?\` paths go to the OS as written; std adds `\\?\` only for 248+ byte
    absolute paths after lexical normalize (Windows folds `..` the same way for plain paths).
  - write_atomic temp name: `.<file_name>.<16 hex>.tmp` in the target's parent; `file_name` has
    no separators, `..` / `.` / root targets are `invalid_input`, so no traversal. Temp opened
    CREATE_NEW / O_EXCL (never follows a planted file or symlink), mode set through the handle,
    rename replaces a symlink at the target instead of writing through it (test_os_boundary_security
    `link` row). Predictable Windows name bits = denial only (debt D847 row).
  - canonical: GetFinalPathNameByHandleW / realpath answer for the moment of the call (documented;
    no access check). Dangling symlink -> `not_found` (test_fs_faults).
  - Handle inheritance: CreateFileW without SECURITY_ATTRIBUTES, POSIX O_CLOEXEC (code review; a
    child-side test waits for spawn, R6a-II, debt row).
  - Global stdout buffer (D852): `out_write` copies at most `OUT_CAPACITY - used` per round
    through a bounds-checked view; `used` read back after each flush; capacity tied to the runtime
    by `test_io_stdout_capacity_matches_runtime`. No change.
- Perf (std-standards rule 5), Windows, twins in Release (Crux `--release`, MSVC `cl /O2`, `rustc
  -O`), 7 interleaved runs, process CPU time min (host shared and loaded, lease not taken):
  read_file 1 MiB x2000: Crux 703 ms, C++ ifstream 1125 ms, Rust `fs::read` 500 ms;
  write_atomic 64 KiB x2000 (twins: write temp + rename): Crux 1078 ms, C++ 1000 ms, Rust 922 ms.
  read_file gap = 8 KiB chunk copy without a size hint (debt row); write_atomic pays the extra
  stat + set_permissions + entropy call.
- Manual: chapter 21 "OS and files" (env / path / fs sections moved from ch20 by script, intro on
  refused inputs, "Standard output next to C code" section, doctested). Version 0.4.1.

### fix-g3-main (implementation notes)
- Phase-end G3 found two failures on main: conformance `test_params_rejections` (DF.1a made arrays of
  destructor elements storable, so `params xs: Slice<D>` is legal per spec §params "packs like an array
  literal"; row was stale, as was `(own i32)[2]` in `test_unsupported_and_cli`) and ir-sink-equivalence
  ICE "W1b" in `std.io$out_flush` (first field load from a global, R6a.4f; fix in the sinks, see
  fast-builds-p1b-capi-audit.md W1b). New `test_params_noncopy_elements` (drops once, O0 + O2).
- Review nits: D855 `var_os` WTF-8 check + `env` row in test_os_boundary_security; its symlink row
  prints why it did not run instead of passing silently.

### R6a-3 os::WaitHandle (branch `g1-rows-b`, implementation notes)
- `stdlib/std/os.cx` (new module `std::os`): `WaitHandle` { raw: usize } + per-target `from_raw` / `as_raw`,
  `wait` / `wait_forever`, drop = `sys::close_handle` (CloseHandle / close). `WaitResult` (D893).
- Backends: `sys::windows::handle_wait` (WaitForSingleObject, D892 cap + abandoned), `sys::posix::fd_wait`
  (`c struct PollFd`, `poll` with POLLIN, EINTR loop, POLLNVAL -> EBADF).
- Test `test_std_os_wait_handle`: Windows event (timeout, SetEvent -> signalled, wait_forever, process handle
  count +1 then back after drop), Linux eventfd (timeout, eventfd_write -> signalled, fd number reused after
  drop), O0 + O2 on the host, other target type-checks; `from_raw` outside unsafe = E0830. Linux leg run by
  hand in WSL (mirror build): both modes exit 42. Manual ch21 "Waiting on OS objects" (doctested).

### R6a-5 panic gate (branch `r6a-6c`, implementation notes)
- Rhift need (rhift-design.md §7): a C host must never see a Crux library end the process.
  `cruxc check|build|run --deny-panic-from=SYM,.. [--panic-allowlist=FILE]`.
- `src/codegen/panic_gate.cpp` `check_panic_reachability`: runs after ownership (check key `panics`),
  only when flagged (D1009). Lowers every CGU of `partition(program, release)` to text IR with the
  build's `unsafe_checks`, parses `define` bodies for `call` edges (`@sym(` direct, `%reg(` indirect,
  `llvm.*` skipped), unions linkonce instances across CGUs. BFS from each entry; first sink on the
  frontier ends it -> shortest chain + the `@.panic.Pxxxx` code of the raising call.
- Sinks (D1005-D1007): `crux_panic`, `crux_allocate`, indirect call. Bodyless callees return (D1006).
- Names (D1004): display map from program functions (`crux_fn_<module>$` prefix stripped, module dots
  -> `::`), `$g<hash>` instance suffix -> generic. Entries must be `export C fn` symbols (E0005).
- Allowlist (D1008): validated before lowering; allowlisted node never enqueued; an allowlisted entry
  passes outright.
- Diagnostics: E0613 on the entry's span (location from its unit, other modules too), all entries
  reported, then Stop. Schema gains `checks.panics`.
- Tests: `test_deny_panic_from` (direct P0001, transitive P0002 via 2 helpers, fn pointer, several
  entries + one safe, allowlist accept, 3 reasonless forms, unknown name, non-export / module-qualified
  / missing entry, build O0 + O2 stop before codegen), `test_deny_panic_from_rhift_shape` (multi-module
  C API with c struct result + generic + wrapping math passes; a checked add two modules down fails
  with the chain and the api.cx span). Old code: E0005 unknown option.
- Debt: `docs/hardening-debt.md` rows `panic gate | R6a-5`.
