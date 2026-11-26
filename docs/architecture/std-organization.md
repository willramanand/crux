# Std organization (SO.0)

Status: user reviewed 2026-11-25: D934-D941 accepted + additions below (time split, `std::os::windows`,
gaps table, exit-code fix). Nothing moved yet; SO.1-SO.3 next.

## Problem

User 2026-11-25: std is "just functions and files thrown about". 40 files, 14,164 lines: a flat `std/*.cx`
plus six sub-trees (`collection/`, `memory/`, `string/`, `ffi/`, `sys/`, `win/`). OS code is split over `os`,
`env`, `process`, `dylib`, `sys/*`, `win/*`; `sync.cx` holds seven concepts; `io.cx` is 1,249 lines. Rhift
(G1), Ptah, the self-hosted compiler and Vortex are the first big std consumers: reorganize once now, before
thousands of call sites exist. Nothing is frozen (no compat shims, memory autonomy-refactors).

Spec 16 stays: one public root `std` (no separate `core` / `alloc` roots); layers are a dependency rule
inside it; using one facility pulls in nothing else (memory pay-for-what-you-use).

## Audit (2026-11-25, `find stdlib -name '*.cx'` + `pub` counts + module headers)

| module (file) | lines / pub | holds | finding |
|---|---|---|---|
| `std::ops` | 162 / 25 | operator interfaces, `Ordering`, `Range` | ok (core) |
| `std::iter` | 14 / 1 | `Iterator` | ok; adapters missing (SO.2 scope note) |
| `std::cell`, `std::atomic` | 65 / 7, 61 / 7 | `Cell`; `Atomic`, `MemoryOrder` | ok; both core |
| `std::hash` | 316 / 26 | `Hash`, `Hasher`, `SipHash13`, primitive impls | ok |
| `std::slice` | 384 / 26 | split borrows + free fns (`eq`, `starts_with`) | free fns -> methods on `Slice<T>` (D937) |
| `std::math` | 44 / 19 | f64 constants only | name ok; methods are built-in |
| `std::ascii` | 84 / 14 | sealed `u8` class / case methods | text concept -> `std::string::ascii` |
| `std::string` (+ `view`, `utf8`, `utf16`) | 302 + 25 + 310 + 439 | `String`, `Split`, `StringView`, codecs | ok tree; `utf16` is Windows text, stays (WTF-8) |
| `std::fmt` | 296 / 19 | `Writer`, `Describe`, `Buffer` | ok |
| `std::memory` (+ `core`, `alloc_ref`, `testing`) | 38 + 309 + 183 + 155 | facade, `Allocator`, `Heap`, `AllocRef`, test allocators | ok; `InteriorMut` beside `Cell`? keep (raw) |
| `std::arena` | 278 / 6 | `Arena` | allocator -> `std::memory::arena` |
| `std::shared` | 177 / 12 | `Shared` / `Weak` (Rc) | ok name; Arc twin lives in `sync` (dupe concept, split names) |
| `std::collection` (+ `hash_map`, `hash_set`) | 410 + 934 + 271 | `ArrayList` in the facade file, `Map`, `Set` | `ArrayList` -> own leaf `array_list` |
| `std::io` | 1,249 / 50 | `Error`, `Read` / `Write`, stdio, `Printer`, `BufWriter` | split: `io::{error, stdio, buffered}` leaves, facade keeps names |
| `std::fs`, `std::path` | 789 / 27, 856 / 48 | files, dirs, metadata; lexical paths, `PathLike` | ok (D933 text API done) |
| `std::ffi` (+ `cstr`) | 260 + 66 | `OsString` / `OsStr`, `CString`, `WString`; `CStr`, `WStr` | ok (Rust `std::ffi` shape) |
| `std::env`, `std::process` | 92 / 3, 20 / 1 | args / vars / cwd; `exit` | ok; `process` grows with R6a.5 spawn |
| `std::os` | 146 / 10 | `WaitHandle` only | name too broad -> `std::os::wait` leaf, `os` = facade |
| `std::dylib` | 355 / 12 | `Library`, `Symbol` | ok |
| `std::thread`, `std::time` | 579 / 22, 65 / 9 | threads, scope; `Duration` | ok |
| `std::sync` | 841 / 48 | `Mutex`, `Condvar`, `Once`, `Barrier`, `AtomicShared`, `AtomicWeak`, channel | split leaves; facade keeps names |
| `std::sys::{posix, windows}` | 1,422 / 61, 1,648 / 51 | OS backends | `pub` only for std (visibility, D939) |
| `std::sys::cmdline`, `std::sys::rt` | 117 / 1, 7 / 1 | Windows argv split; runtime hooks | `cmdline` -> `sys::windows::cmdline` |
| `std::win::{com, ole}` | 315 / 31, 80 / 3 | COM, apartments | ok (user-facing Windows API) |

Dupes / misplaced: `ArrayList` in a facade file; `arena` beside `memory`; `ascii` beside `string`; `Shared` vs
`AtomicShared` in two layers (fine: Rust `rc` / `sync::Arc`, names say it); slice free fns vs methods;
`sys/cmdline` (Windows only) at `sys` root. Docs: every file has a header (40/40), none states its layer.

## Target tree (layers = allowed imports, lower never imports higher)

```
core      ops iter cell atomic hash slice math time::duration fmt(Writer, Describe)
          string::{view, utf8, utf16(views), ascii}           no allocator, no OS
alloc     memory::{core, alloc_ref, arena, testing} shared    allocator only
coll/text collection::{array_list, hash_map, hash_set} string(String, Split) fmt(Buffer)
os        io::{error, stdio, buffered} fs path env process ffi(+cstr) dylib thread sync::{..}
          time::{instant, clock}  os::{wait, windows::{com, ole}, posix (later)}
platform  sys::{posix, windows(+cmdline), rt}  (std-internal)
```

SO.3 adds a ctest: each module's imports respect the layer table (a `core` module importing `collection` fails).

## Naming rules

- Modules: singular snake_case concept (`collection`, `string`, `path`); one module = one concept; a facade
  file (`collection.cx`) only re-exports and documents its leaves; leaves are named for the type they hold.
- Types PascalCase nouns; interfaces name a capability (`Hash`, `Read`, `PathLike`); no `I` prefix.
- Constructors (Guava + modern C#, memory collections-api-style): `new()` empty, `with_capacity(n)`,
  `using(alloc)`, `from(x)` copy-convert, `from_bytes` / `from_utf8` checked, `of(a, b, ..)` small literal lists,
  collection literals where the language has them; builders for >3 options (`OpenOptions`, `thread::Builder`).
- Conversions (Rust): `as_*` free borrow, `to_*` copies / allocates, `into_*` consumes; `view()` = borrowed twin.
- Queries: `len`, `is_empty`, `contains`, `get(k): V?` (C# `TryGetValue` folded into an optional), `entry`.
- Failure: `fails E` result; `try_*` only beside an infallible twin that panics or allocates; `*_or` defaults.
- Quality bar: docs/architecture/std-standards.md (RFC conformance, vectors, fuzz, perf parity).

## Prelude / auto-import

Today: only `StringView` is implicit (literals). Proposal D934: prelude = names, not loading: `StringView`,
`String`, `ArrayList`, `Map`, `Set`, `Ordering`, `Iterator`; a name resolves (and its unit loads) only on use,
so hello world stays at 156,672 B (size gate). Everything else needs `import`.

## Module doc header rule (SO.3 ctest)

First doc line: `/// <Concept> (<design doc>, <step>): <one sentence>.` Second paragraph line `/// Layer: core|alloc|
coll|os|platform.` Leaves name their facade. Checker: every std source file has both; layer matches the table.

## Visibility

`pub` = user API. Std-internal items (all of `sys::*`, `sys::rt`, `memory::core` raw helpers, test hooks) need a
std-only visibility: D939 `pub(std)` (visible to shipped std units only, as sealed StringView methods are). Done
SO.2 slice 3: every top-level `pub` of `sys::{posix, windows, rt}` + the D945 helpers is `pub(std)`
(`scripts/mark_std_internal.py`, 116 items); `sys::windows::cmdline.split` stays `pub` (its MSVC vectors are a user-level test).

## Comparison

| | layering | prelude | OS split | collections |
|---|---|---|---|---|
| Rust std | `core` / `alloc` / `std` roots | large (Vec, String, Option..) | `std::os::{unix, windows}`, `sys` private | `std::collections` + Vec in prelude |
| .NET BCL | assemblies, `System.*` namespaces | `global using` per project | `RuntimeInformation`, P/Invoke | `System.Collections.Generic` |
| Go std | flat packages, internal/ | none (builtins only) | `syscall`, `golang.org/x/sys` | slices / maps builtin + `container/*` |
| Zig std | one root, lazy | none | `std.os`, `std.posix` | `std.ArrayList`, `std.HashMap` |
| Crux (target) | one root, layer rule + ctest | 7 names, lazy | `sys` internal, `os::windows` public | `std::collection` facade + leaves |

## Old -> new move map (SO.1, by script)

| old | new | status |
|---|---|---|
| `std::arena::Arena` | `std::memory::arena::Arena` (facade `std::memory::Arena`) | done SO.1 (D-B2) |
| `std::ascii` | `std::string::ascii` | done SO.1 |
| `ArrayList` in `collection.cx` | leaf `std::collection::array_list` (facade path unchanged) | done SO.1 |
| `std::io` one file | leaves `io::error`, `io::stream`, `io::stdio`, `io::buffered` (facade paths unchanged) | done SO.1 (D944) |
| `std::sync` one file | leaves `sync::{mutex, once, barrier, arc, mpsc}` (facade paths unchanged) | done SO.1 (D942, D943) |
| `std::sync::atomic_shared` (R8 D860) | `std::sync::arc` leaf (facade `std::sync::AtomicShared` unchanged) | done SO.1 |
| `std::os::WaitHandle` | leaf `std::os::wait` (facade `std::os` = public platform APIs) | done SO.1 |
| `std::win::{com, ole, bstr}` | `std::os::windows::{com, ole, bstr}` (Rust `std::os::windows` shape; user 2026-11-25) | done SO.1b |
| `std::time` one file | `time::duration` (core) + `time::{instant, clock}` (os layer); facade unchanged | duration done SO.1 (D-B1) |
| `std::sys::cmdline` | `std::sys::windows::cmdline` | done SO.1 |
| `slice::eq(a, b)` / `slice::starts_with` | methods `a.equals(b)` / `a.starts_with(b)` (SO.2, D937) | SO.2 |

Facade-preserving moves change file layout only; user import paths change for `arena`, `ascii`, `cmdline`,
`win::*`. Every move above is `scripts/std_move.py` (re-runnable: a done move is skipped).

SO.1 calls (lane B):
- D942 `Condvar` stays in the `sync::mutex` leaf: its wait unlocks / relocks through `MutexGuard.mutex` and
  `Mutex.acquire` / `release`, private to the module (field / method privacy is per module). Alt: own
  `sync::condvar` leaf with those made `pub` (unsound to expose: `release` without a guard).
- D943 the channel leaf is `sync::mpsc` (Rust's name; bounded multi-producer, one receiver): a leaf named
  `channel` would share the path `std::sync::channel` with the `channel` fn. Alt: `sync::channel_ring`.
- D944 io gets a fourth leaf `io::stream` (`Read`, `Write`, `write_all`, `read_to_end`, `write_str`): a leaf
  never imports its facade (spec: an import cycle through re-exports is an error), so the interfaces every
  leaf implements need a leaf of their own. Name avoids `read` (link-size gate filters symbols by it).
- D945 a private helper a sibling leaf calls becomes `pub` with a `/// Std-internal` doc line (`sync::mutex::key`,
  `io::error::os_error`, `io::buffered::after_last_newline`) until `pub(std)` (D939). Alt: copy the helper.
- D-B1 `time` split = `time::duration` only: no `Instant` / clock code exists yet (SO.4 adds them as leaves).
- D-B2 `memory::arena` imports `memory::core` / `memory::alloc_ref`, not the `std::memory` facade that now
  re-exports `Arena` (no cycle), as `alloc_ref` and `testing` already do.
- D-B3 module files resolve case-exact on Windows / macOS (`src/modules.cpp` `exact_case`): on a
  case-insensitive FS `import std::time::Duration` hit the new leaf file `time/duration.cx` (E0112). Leaf paths
  now show in type names (hover, debugger: `std::collection::array_list::ArrayList`); facade import paths unchanged.

SO.2 calls (lane B):
- D-B4 `main` returns any integer type (friction fix 6): the entry shim converts the result to the C `int`
  status (wider: `trunc`; narrower: `sext` signed / `zext` unsigned), so the platform sees the low 32 bits
  (POSIX parents the low 8). `fails E` main keeps `T` (the synthesized wrapper returns `T`, `1` on error).
  `bool` stays E0107. Alt: `as i32` in a synthesized wrapper (traps on a value outside `i32`).
- D-B5 `process::exit(code: i64)`: every integer up to `i64` / `u32` passes without `as` (D935); `u64` /
  `usize` still cast (no integer bound to be generic over). Status = low 32 bits, same as D-B4. Alt: keep
  `i32`.
- D-B6 (RF1.h, Rhift F-001 / F-002) package tooling: each `tests/*.cx` program = entry of a copy of the root
  package (id `<root>_tests`, same source root, so `import <src module>;` still works) + dependency alias
  `<package name>` (`-` -> `_`; no valid alias = stderr warning) -> root package; `import rhift;` = consumer view. Library = root entry stem `lib`
  (`crux new --lib` layout): `crux build` runs `cruxc check`, no executable, `-o` / `--timings` PKG0001.
  Alt: manifest `kind = "lib"` field; `cruxc build --emit-obj` for libraries (needs a no-main build mode).
- D-B7 (RF1.h, F-003): configure falls back to versioned sonames (`libclang-23.so.23`, `.so.1`) under
  `/usr/lib/llvm-23/lib` when `find_library` misses (no `-dev` symlink); runtime `CRUX_LIBCLANG` unchanged.
- D938 done (slice 2): `pub interface Text { fn view(self: &Self): StringView from self; }` in the leaf
  `std::string::view` (`StringView impl Text` on its declaration; `String impl Text`). Text params, each a
  one-line shim over a private `*_view` fn (fix 7): `String.from` / `try_from`, `push_str` /
  `try_push_str`, `env::var_os`, `Path.from`, `CString.from`, `WString.from`; plain one-line bodies:
  `Stdout` / `Stderr` / `BufWriter.write_str`, `SipHash13.write_str`. Left `StringView`: `print` family
  (`@runtime::print` lowering), `fmt_*` (compiler-generated calls), `PathView.new` / `posix` / .. (`from
  text` loans), `io::write_str` (already generic over `W`). Code size (`g.cx`: from / push_str / var_os
  mix): `--release` 169984 B before and after, O0 218112 -> 218624 B; print hello `--release` 159232 B
  before and after.
- D-B8 (slice 2, found by D938: `Text` alone still needs `s.view()` for a `String`) `&T` / `&mut T` meets a
  bound when `T` does and every requirement takes `self: &Self` and names `Self` nowhere else (checker
  `reads_through_shared_self`; instance lowering reads the `& &T` receiver once). So `&string` is `Text`
  and `&path` is `PathLike`; `Eq`-like (`other: &Self`) stays E0414. Alt: `&String` -> `StringView`
  coercion (L, D938 alt; a hidden conversion, rule 11) or `impl Text for &String` (needs compound
  conformance, D937 gap).
- D-B9 (slice 2, redundant `as`): the checker marks a written `x as T` checked against a fixed `T` (a
  non-generic call argument, a `return`) when x already is T or widens to it (D935); `cruxc check --lint`
  reports W0921 with the operand as fix. Generic parameters (infer T from the cast), arithmetic operands
  (compute in the cast's type) and unannotated `let` stay quiet. Applied to std / tools / examples by
  `scripts/drop_redundant_casts.py`: 37 casts (std 32, fmt-cx 5). Alt: a type-blind text script (unsound: `let y = x as u64`).
- Slice 2 scan (49,679 lines; before = 49,552 at `rf1-h` base): `as` 984 -> 973 (std 188 -> 172, tools 59
  -> 54; tests +10 from the new tests), `.view()` 58 -> 47 (tools 15 -> 7, tests 35 -> 20; std 5 -> 17 =
  the private shims' own `text.view()`), `x.bytes()` 124 -> 120. Left for slice 3: W0921 on the Crux
  embedded in tests / manual fences (spans in Python strings), exit-code `as i32` (main result type
  rewrite), D939 `pub(std)`, renames / dedupe.
- D-B10 (RF1.l F-028) no second once type: `sync::Once<T>` already is Rust's `OnceLock` (lazy, Share), so
  it gains `get(): (&T)?` (never blocks) and `set(v): T?` (null = stored, else `v` back; waits for a
  racing maker) instead of a `OnceCell` twin; `Atomic<T*>` / `Atomic<(extern C fn(..))?>` already worked
  (manual 17 example now). Alt: `OnceCell` (unsync) + `OnceLock` names as Rust (two types, one concept).
- D-B11 (RF1.l F-024 / F-025) placement: `StringView.parse<T: ParseInt>()` + `ParseIntError {empty,
  invalid_digit, pos_overflow, neg_overflow}` in `std::string` (Rust `str::parse` / `IntErrorKind`; one
  interface with a static `parse_int` per integer type, decimal only); `T.from_le_bytes` / `to_le_bytes`
  / BE on u16-u64 / i16-i64 in `std::math` (numeric concept, core layer; no new module). Alt: a
  `std::num` module (Rust `core::num`), or `parse_u32`-style names (10 methods, no generic).
- D-B12 (RF1.l F-020 / F-021) `ArrayList<T: Plain>.try_resize_zeroed` / `resize_zeroed` (Plain = all-zero
  valid; a padded C struct needs lane C's `memory::c_zeroed` rule to join); `CStr.from_ptr_bounded(anchor,
  ptr, max)` borrows an anchor like `Slice.from_raw_parts(anchor, ..)` (no unbounded borrow), plus
  `CStr.eq` and `to_ascii_lossy(out)` (no allocation). Stable `pUserData` = `&raw mut *owner` (`new`
  never moves its block; manual 17 "C callbacks with user data"). Alt: Rust-style unbounded `from_ptr`.
- D-B13 (RF1.l slice 2, F-020) fallible box = `try new T { .. }` (spec 6): the `new` keyword under `try`
  becomes `own T fails AllocError` (runtime `crux_try_allocate`, NULL -> `out_of_memory`; payload built
  first, dropped on failure), so it only appears under `try` (a local `match` on it needs a helper fn).
  No allocator-taking form: `new` stays the global allocator (spec 6), others keep their own APIs. Alt:
  `memory::try_new(v): own T fails AllocError` std fn, or a `new?` spelling usable without `try`.
- D-B14 (RF1.l slice 2, F-022) `T?` methods: sealed owner `Option` (`fn Option.ok_or<E>(self: Self, e:
  E): T fails E`, Self = `T?`) in a new leaf `std::option` (import hint on a missing method, like
  std::slice). Only `ok_or`; no `map_err` (spec 8 `wraps`). Alt: methods on `T?` always loaded (prelude).

## Call-site friction audit

`python scripts/std_friction_scan.py` over 48,519 Crux lines (std, fmt-cx, examples, manual / agent fences,
Crux programs embedded in tests). Ranked (2026-11-25, after D933):

| # | pattern | total | std | tools | manual | tests | fix |
|---|---|---|---|---|---|---|---|
| 1 | `as` cast | 970 | 185 | 59 | 96 | 624 | L: lossless widening implicit (D935) |
| 2 | `.get()` | 364 | 61 | 0 | 28 | 273 | keep: `Cell` / atomic / guard reads are the visible cost |
| 3 | `x.bytes()` | 266 | 42 | 179 | 1 | 44 | API: `StringView.byte(i)` (D936) |
| 4 | `"lit".bytes()` | 148 | 24 | 3 | 14 | 107 | API: `Bytes` interface on byte-sink params (D937) |
| 5 | `.as_slice()` | 122 | 67 | 28 | 2 | 25 | API: slice methods + `Bytes` (D937) |
| 6 | `&*` re-borrow | 107 | 18 | 0 | 0 | 89 | keep: borrow-checker tests |
| 7 | `.as_bytes()` | 92 | 21 | 25 | 0 | 46 | API: `Bytes` (D937) |
| 8 | wrapper ctor around literal | 60 | 1 | 0 | 16 | 43 | API: text params (D938) |
| 9 | `.view()` | 58 | 5 | 15 | 3 | 35 | API: text params (D938) |
| 10 | `.len() as ..` | 38 | 0 | 0 | 3 | 35 | keep: narrowing must stay visible |
| 11 | `'c' as u8` | 32 | 0 | 0 | 4 | 28 | none: use `b'c'` (scripted in SO.2) |
| 12 | `.to_path()` | 12 | 6 | 5 | 0 | 1 | keep: allocates |
| 13 | `Some(..)` | 1 | 0 | 0 | 1 | 0 | none: `T` -> `T?` is implicit |

D933 (this step) already cut wrapper ctors 75 -> 60 and `"lit".bytes()` 185 -> 148 (scan at main 7396e4a1).
Top receiving APIs: `"lit".bytes()` -> `io::write_all` 21, `fs::write_atomic` 14, `fs::write_file` 6,
`collection::extend_from_slice` 7; `x.bytes()` -> fmt-cx `src.bytes()[i]` (179 in tools); `as` -> `as i32` 422
(test exit codes), `as usize` 121, `as u64` 106, `as u32` 104, `as u8` 91.

Fixes, before -> after:

1. Widening (D935, L route; visible-cost rule holds: free + lossless; spec rule 11 filter: removes noise, adds no
   concept). Only same-sign-or-unsigned-to-wider-signed, never narrowing / sign change / int<->float.
   `self.fmt_unsigned(value as u64);` -> `self.fmt_unsigned(value);`
2. Byte of text (D936, API): `if (src.bytes()[i] == b'_')` -> `if (src.byte(i) == b'_')` (bounds-checked, u8).
3. Byte sinks (D937, API): `pub interface Bytes { fn as_bytes(self: &Self): Slice<u8> from self; }` on
   `Slice<u8>`, `StringView`, `String`, `ArrayList<u8>`, `OsString`; `io::write_all`, `fs::write_*`,
   `extend_from_slice` take `<ref B: Bytes>`.
   `try fs::write_file("a.txt", "hi".bytes());` -> `try fs::write_file("a.txt", "hi");`
   `io::write_all(&mut o, out.as_slice())` -> `io::write_all(&mut o, &out)`
4. Text params (D938, API, same pattern as D933 `PathLike`): `Text` interface on `StringView` / `String`; params
   that only read text take `<ref T: Text>`. `env::var_os(name.view())` -> `env::var_os(&name)`.
5. Literal chars: `'-' as u8` -> `b'-'` (no API change; SO.2 script).
6. Exit codes (user 2026-11-25; 422 `as i32`, mostly test `main` returns narrowing i64 / bool, which D935 does
   not cover): `main` may return any integer type (exit code = value truncated per OS; `bool` not allowed,
   `true` = 1 = failure reads wrong) + `process::exit` takes any integer.
   Spec rule + checker, then scripted call-site cleanup. `fn main(): i32 { return n as i32; }` ->
   `fn main(): i64 { return n; }`.
7. Generic sink cost (compile speed): every `Bytes` / `Text` / `PathLike` entry point = one-line generic shim
   over a private non-generic `*_view` fn (pattern from D933 review); checked in SO.2 review.

Re-run the scan after SO.2: rows 1, 3, 4, 5, 7, 8, 9, 11 must drop; numbers go here.

SO.2 slice 1 (`so-2`, scan 49,402 lines; before = same tip without the slice): `x.bytes()` 267 -> 124 (fmt-cx
179 -> 36, D936 `byte(i)`), `'c' as u8` 32 -> 0 (fix 5); `as` 982 -> 982 (D935 / D-B4 / D-B5 make casts
optional, the call-site removal needs the checker's types: slice 2). Rows 4, 5, 7, 8, 9 wait for slice 2.

D937 gap (found SO.2 slice 1): `Slice<u8> impl Bytes` is E0901 (no conformance for a compound type) and
`ArrayList<u8> impl Bytes` needs conditional conformance (one instance of a generic, D705). Both are language
work (L route) before a `<ref B: Bytes>` byte sink can take a slice, a list and text alike. D938 `Text`
(`StringView` / `String`, both non-generic) has no such block.

## Gaps (user 2026-11-25: route every missing piece to a roadmap slot)

| gap | today | slot |
|---|---|---|
| iterator adapters (`map filter zip enumerate take skip chain fold collect rev`) | `Iterator` only, 14 lines | SO.2b (after SO.2; Rhift G1 needs) |
| sorted map / set (B-tree) | none | SO.4 collections pass |
| deque, binary heap, bitset, small-vector | none | SO.4 collections pass |
| `math` free fns beyond built-in methods (gcd, integer pow / sqrt, checked ops index) | constants only | SO.4 |
| `time::Instant` / monotonic + wall clock | `Duration` only | SO.1 split + SO.4 impl |
| `process` spawn / pipes | `exit` only | R6a.5 (exists) |
| `fmt` format-spec (width, precision, hex) | basic `Describe` | SO.4 or L route if it needs macros |

## Decisions (user 2026-11-25: all accepted)

- D934 prelude = 7 names (lazy). Alt: none (Go / Zig), or Rust-size.
- D935 implicit lossless integer widening (L / GE route). Alt: keep every `as` (Rust).
- D936 `StringView.byte(i)`. Alt: `Index<usize>` on StringView (Rust refuses: bytes vs chars).
- D937 `Bytes` interface + slice free fns -> methods. Alt: `Slice<T>` coercion from `&ArrayList<T>` (L, hidden).
- D938 `Text` interface for text params. Alt: `&String` -> `StringView` coercion (L).
- D939 `pub(std)` visibility for `sys::*`. Alt: doc-only "std-internal".
- D940 facade + leaf rule (files may split, import paths stay). Alt: user-visible leaf paths everywhere.
- D941 layer ctest blocks upward imports. Alt: doc-only layers.
- Added: `time` split (core / os), `win::*` -> `std::os::windows::*`, gaps table, `main` exit-code rule,
  generic-shim rule. (D-numbers assigned by the SO.1 / SO.2 builder from its lane range.)

## Steps

- SO.1 moves by script per the move map (files, imports, std-index, manual, tests, LSP / fmt fixtures); no
  behavior change; G1-G3 green.
- SO.2 API per accepted calls (D935-D940), naming rules, dedupe, friction fixes (1-7); spec / manual / import
  hints; re-run `scripts/std_friction_scan.py`, record counts above. D935 widening + exit-code rule are
  language changes: spec + checker + diagnostics first.
- SO.2b iterator adapters.
- SO.4 collections + math + time + fmt gaps (own design section, then steps).
- SO.3 module doc headers + layer line, std-index sections per layer, header + layer ctest (D941).
- Sign-off: user reads std-index tree + one sample module.

## Verification

Scan script committed (`scripts/std_friction_scan.py`, numbers above reproducible); SO.1 = no-diff behavior (G1-G3,
size gate 156,672 B); SO.2 = scan counts drop; SO.3 = header + layer ctest fails on a planted violation.
