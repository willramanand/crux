# R5 Allocation + collections + owned text

Status: step 0 plan (planner 2026-11-22). Roadmap `ROADMAP.md` `## R5 Allocation + collections + owned text`.
Inputs: spec §6 (global allocator, arena loans, Handles, Shared), §10, §16 `:1469` paths, rule 11; string-format.md F1;
variadics.md V0; r2-text.md (lossy -> R5); raw-memory.md; std-standards.md; rhift-design.md §7 R5-1..R5-4;
crux-fmt-s1.md slice 7. memory-model design doc (H4) not written yet; H4.1 `InteriorMut<T>` core already on main (GE.1b).

## Problem
- Only alloc path = `new`: global malloc, 16-byte align cap (E0843 `src/checker.cpp:7266-7279`); runtime
  `crux_allocate(bytes, type, file, line, col)` `runtime/panic.c:190` takes no align, free `:214` no size / align.
- No owned text (`String` = E0901 `src/checker.cpp:2162`), no growable array, map, shared owner, arena, handle store.
- Blocks: S1 fmt slice 7 (tables -> `ArrayList`, output -> `String`, caps D-C81 / D-C84 / D-C88 dropped); R6a std
  wrappers (files / Path / buffered I/O wait R5) -> S1 slice 8; Rhift G1 (R5-1, R5-3, R5-4); F1 runtime holes.
- Std today: `stdlib/std/{memory,cell,ops,slice}.cx`, `string/utf8.cx` (validate, decode_next, encode, view).
  Done: generics c1-c7, `Index` / `IndexMut` (c7d), generic dtors (c5e). Pending: R4d (`&I`, fn ptrs), L1, L7.

## Approach
- Std written in Crux (dogfood). Compiler only for: raw alloc intrinsics, aligned `new`, F1 lowering, V0 `params`,
  sealed arena fresh-loan rule. Rule 11: alloc visible at call (`push` / `try_push` / `using(a)`); freestanding-able
  (H8.2 hooks route to the same runtime symbols); C-writable lowering; sealed lists, no new user syntax beyond V0 / F1.
- Layers: `std::memory` raw intrinsics (`alloc(size, align): u8*?`, `unsafe free / realloc`; table
  `src/memory_ops.hpp:18`) -> `Layout`, `AllocError`, `interface Allocator` (`&Self` receivers), `Heap` (ZST, global)
  -> `AllocRef` = type-erased owned handle (Heap = null-data direct path, or retained `Shared<A>`; D950) -> containers
  store `AllocRef` (spec §6: owned / shared / static allocator context only, never a borrowed one).
- `ArrayList<T>` {ptr, len, cap, alloc}: `new()` (Heap, no alloc until first push), `using(a)`, `reserve` /
  `try_reserve`, `push` (P0005 on OOM) / `try_push fails AllocError` / `push_within_capacity` (never allocates, D953),
  `as_slice` / `as_mut_slice` `from self`, `Index` / `IndexMut`. Growth while a view lives = ordinary borrow error.
- `String` = `ArrayList<u8>` + UTF-8 invariant: `String.from(view)`, `view(): StringView from self`, `push(char)`,
  `push_str`, `from_utf8(ArrayList<u8>) fails Utf8Error` (no copy), `from_utf8_lossy` (U+FFFD maximal subparts, R2
  D92). Retype = R2 reviewed unsafe primitive.
- `Shared<T>` / `Weak<T>` (`std::shared`): one block {strong, weak, value}, counts in `Cell`; count IR only in
  `clone` / drop / `downgrade` / `upgrade`; `.get(): &T`; mutation = `Shared<Cell<T>>`; linear / `ref struct` T
  rejected by generic-param rules (D-C216, spec §6 storage).
- `Arena`: chunked bump over an `AllocRef`; `create<T>(self: &Arena, v: T): &mut T from self` = sealed audited fresh
  loan (D958): shared loan on arena + exclusive loan on a fresh disjoint place; `reset(&mut self)` / drop / move
  conflict with live results. Arena-backed containers (`ArenaList<ref T>`, Rhift R4-5) = G2, not R5.
- R5b: F1 handlers + `std::fmt::Writer`, V0 `params`, `std::hash` + `Map` / `Set`, `Store` / `Handle`, `std::bytes`,
  page allocator.
- No arbitrary limits: capacity bound = `isize::MAX` bytes (Layout overflow -> AllocError / P0005); arena chunks
  grow unbounded. Pay for use: std only when imported; runtime fns in function sections (`CMakeLists.txt:182`);
  hello-world size gate unchanged.
- Lanes (Order "Split 2" + split rule): B = allocator core + runtime + F1 / V0; A = generic collections, text,
  borrow rule; C = tooling / docs follow-ups + hash / Map (lane C any work; A fallback).

## File map
- Runtime: `runtime/panic.c:190-222` (+ `crux_rt_allocate(size, align)`, `crux_rt_deallocate(p, size, align)`,
  `crux_rt_reallocate`; trace header padded to align); decls `src/lowering/module.cpp:145-146`,
  `src/codegen/llvm_sink.cpp:172-173`, `src/lowering/text_sink.cpp:32-33`.
- `new` / drop: `src/lowering/expressions.cpp:626` (align), `src/lowering/module.cpp:23` (size + align); E0843 lift
  `src/checker.cpp:7266-7279`.
- Intrinsics: `src/memory_ops.hpp:18` (15 -> 18 rows), checker `src/checker.cpp:~5990-6045`, lowering
  `src/lowering/expressions.cpp:907`, LSP `src/lsp/features_completion.cpp:722` (reads table).
- Fresh loan: `src/borrowing.cpp` (call loans), returned-borrow source `src/checker.cpp:10116-10145`, shared
  receiver rule `src/checker.cpp:4872`. String E0901 removal `src/checker.cpp:2162`.
- F1: `src/parser.cpp` `scan_interpolated`, checker `concatenate_text` (E0901 holes), lowering. V0: variadics.md map.
- Std (new / grown): `stdlib/std/memory.cx` (Layout, AllocError, Allocator, Heap, AllocRef, Arena, Pages),
  `stdlib/std/memory/testing.cx` (Counting, Failing), `stdlib/std/shared.cx`, `stdlib/std/collection.cx` (ArrayList,
  Map, Set), `stdlib/std/string.cx` (String), `stdlib/std/{fmt,hash,store,bytes}.cx`.
- Tests: `tests/test_std_alloc.py` (new; prelude pattern `tests/test_compiler.py:8689`), `tests/vectors/` (+ fmt .NET,
  SipHash), `tests/test_sanitizers.py`, `tests/vendor/test_link_size.py`, `tests/fuzz/`, `scripts/benchmark_runtime.py`.
- Docs: spec §6 (audited arena list), §16 `:1469` (`std::collection::Array` -> `ArrayList`), manual chapters,
  `runtime/debug/crux.natvis` + gdb / lldb scripts (ArrayList / String views), std-standards.md map rows.

## Steps
[S] = fully written down, [O] = judgement. {S1} = on S1 fmt slice 7 path (slice 8 = R6a, needs the same {S1} set).
{G1} = Rhift G1 gate. Each slice < 1 h, own branch, check listed. Phase rule 5-8 steps -> split R5a / R5b.

### R5a - allocator core, ArrayList, String, Shared, Arena (7 steps / 15 slices). Split point: after R5.7 (G1 + S1 done)
- R5.1a [O] B {S1}{G1} runtime aligned trio (align <= 16 -> malloc path, else `_aligned_malloc` / `aligned_alloc`);
  `new` passes align, drop passes size + align; E0843 gone. Deps: none (start now). Check: `@layout::align(64)` /
  `(4096)` `new` -> addr % align == 0, O0 / O2, Win + Linux; trace alloc / free pairs equal; ASan; link size same;
  cached program rebuilds after runtime change; old E0843 test flipped.
- R5.1b [S] B {S1}{G1} intrinsics `alloc(size, align): u8*?` (safe), `unsafe free(p, size, align)`,
  `unsafe realloc(p, old, align, new): u8*?`; bad align = panic (constant -> error). Deps 1a. Check: size 0,
  huge size -> null, realloc keeps bytes, E0830 outside `unsafe`, LSP completion shows 18 rows.
- R5.2a [O] B {S1}{G1} `Layout` (`of<T>`, `array<T>(n) fails AllocError`), `AllocError`, `interface Allocator`
  (alloc / unsafe free / unsafe realloc; L7 default body for realloc once L7 lands), `Heap`.
  Deps 1b. Check: Layout overflow vectors (usize max, align 2^63), Heap round trip ASan, bad impl -> E0411.
- R5.2b [S] B {G1} `std::memory::testing::{Failing, Counting}` (fail k-th alloc; live blocks / bytes / peak).
  Deps 2a. Check: sweep k = 0..n over a 5-alloc fn -> each `AllocError`, Counting live == 0 after each.
- R5.3a [O] B `Shared<T>` / `Weak<T>`. Deps 1b. Check: `scripts/ir_snapshot.py` count ops only in clone / drop /
  downgrade / upgrade; upgrade after last strong -> null; cycle = safe leak (trace log); ASan; Linear / ref struct T
  -> errors. H4.1 Share rejection test = debt row, lands with H4.1.
- R5.3b [O] B {S1}{G1} `AllocRef.heap()` / `AllocRef.shared<A: Allocator>(Shared<A>)`, `impl Allocator`; erasure via
  R4d d1 `&I` vtable raw parts (H2 bitcast, one documented unsafe invariant). Deps 2a, 3a, R4d d1. Check: Failing
  through AllocRef fails at k; strong count back to 1 after holder drop; O2 IR Heap path = no indirect call.
- R5.3c [S] B {S1}{G1} (user ask 2026-11-22: safe memcpy) `std::slice`: `SliceMut<T: Copy>.copy_from(src: Slice<T>)`
  (len mismatch -> panic, lowers to `copy_nonoverlapping` = memcpy; overlap impossible by borrow rules), `.fill(v)`
  (memset for bytes), `copy_within(range, dest)` (memmove). Check: O2 IR = one llvm.memcpy / memset, len-mismatch
  panic test, borrow reject of `s.copy_from(s)`, GPU-upload shape `bytes_of(&verts)` -> mapped `SliceMut<u8>`.
- R5.4a [O] A {S1}{G1} ArrayList core (Approach list) + drop. Deps 3b. Check: ZST no alloc; own-T dtor log once, in
  order; push while `as_slice` live -> E02xx (guard); Failing sweep on `try_` forms, no leak; `push_within_capacity`
  full -> panic; Counting 0 allocs in a hot loop after `reserve`; O0 / O2 Win + Linux; ASan.
- R5.4b [O] A insert / remove / swap_remove / truncate / extend_from_slice (Copy) / shrink_to_fit / `ops::Eq`.
  Deps 4a. Check: 10^5 seeded op sequences vs C++ `std::vector` model; bench push / index / pop vs C++ vector +
  Rust Vec (`scripts/benchmark_runtime.py`), parity or named cause.
- R5.4c [S] C manual collections chapter, conformance cases, LSP hover / completion `ArrayList<T>`, natvis + gdb /
  lldb view, spec `:1469` path fix. Deps 4a. Check: `tests/test_manual.py`, `tests/test_debugger.py` view case,
  `scripts/check_doc_links.py`.
- R5.5a [O] A {S1} String core, `stdlib/std/string.cx` next to built-in `StringView` + `string/utf8.cx`. Deps 4a.
  Check: `tests/vectors/utf8.json` via `from_utf8` (offset + kind equal); `import std::string::StringView` still
  resolves; `==` with StringView; live `view()` blocks `push` (guard); O0 / O2.
- R5.5b [O] A `from_utf8_lossy` + `try_` twins. Deps 5a. Check: Kuhn stress replacement count = Unicode best-practice
  table; libFuzzer differential lossy vs C++ `src/utf8.h` 10^6 runs, 0 diffs.
- R5.5c [S] C manual ch 3 String section, r2-text.md note, conformance, natvis String as text. Deps 5a.
- R5.6a [O] A {G1} sealed fresh-loan rule (spec §6 audited list = `Arena.create` / `try_create`). Deps R4a+ sp6j.
  Check: two results mutated together OK; reset / drop / move with a live result -> error; escape past arena scope
  -> error; result inside `ref struct` OK; user fn `&self -> &mut` still E0102 (guard); borrow fuzz seeds.
- R5.6b [x] B {G1} `Arena` std: chunks double, oversize gets its own chunk, `reset` keeps first chunk, T with dtor /
  Linear -> error (D959). Deps 6a, 3b. Check: align 1..4096 vectors; 10^6 creates; Counting allocs stable over a
  reset loop; `try_create` Failing sweep; ASan.
- R5.7 [x] A (+B, C) R5a phase end: `scripts/phase_end.ps1` gates, security review (below), tick R5 row 1 + Rhift
  R5-1 / R5-3 / R5-4, bump, hand S1 slice 7 to lane C.

### R5b - formatting, variadics, maps, handles, bytes (6 steps / 15 slices)
- R5.8a [x] B V0 `params` core (D615-D620). Deps none (only `Slice<T>`). Check: variadics.md Verification list.
- R5.8b [S] C formatter, grammars (Zed re-pin), LSP signature help + hover, manual, fuzz seeds. Deps 8a.
- R5.9a [x] B F1 core: `Writer` (D964), `Buffer` (`try_write fails FormatOverflow`), handler lowering, int / bool /
  char / text holes, `D X x B` + alignment, D614 checks; E0901 lifted for handler targets (D600 stays). Deps 5a.
  Check: .NET invariant int vectors (`tests/vectors/fmt_int.json`); every hole runs on overflow (D608); Counting 0
  allocs; hole borrowing receiver -> E0202; `$"{i}"` into Buffer within 10% of hand loop.
- R5.9b [x] B float shortest round-trip (D965; done `float-fmt` 2026-11-29 together with R5.9c's `F[n]`,
  string-format.md `## R5.9b`). Deps 9a. Check: Ryu vectors + 10^7 random round trips via strtod
  oracle; `NaN` / `Infinity` / `-Infinity`.
- R5.9c [O] B `E e G` precision forms (`F[n]` done in R5.9b, D1116). Deps 9b. Check: committed .NET vectors, precision up to the .NET cap.
- R5.9d [O] B `String.format(alloc?, ..)`, `String.append`, `ArrayList<u8>` Writer, lazy `assert` (D609), `{x:?}`
  built-ins (D625). Deps 9a, 5b. Check: holes not run when the assert holds (counter); Failing -> AllocError.
- R5.9e [S] C grammars, LSP hover on format specs, manual text chapter, conformance. Deps 9a.
- R5.10a [x] C `std::hash::{Hash, Hasher, SipHash13}` + built-in conformances. Check: SipHash reference vectors.
- R5.10b [O] C (A fallback) `Map<K: Hash + Eq, V>` (D962, D963): insert / get / get_mut / remove / reserve / `try_`;
  iteration per L1 protocol. Deps 10a, 3b, L1. Check: 10^5 ops vs C++ `unordered_map` model; V dtor log; live `get`
  blocks insert (guard); Failing sweep; ASan.
- R5.10b / R5.10c bar (user 2026-11-23, collections-r5c.md D-R5c.9): both also meet collections-r5c.md "Perf + DX
  bar" P1-P6 (refs absl `flat_hash_map` + hashbrown + `std::unordered_map`), X1-X5, C1-C2; R5.10c creates
  `scripts/bench_collections.py` + the Rust / C++ twin projects.
- R5.10c [O] C `Set<K>` + bench vs hashbrown / absl flat_hash_map / std::unordered_map + manual. Check: parity
  or named cause (SIMD group probe -> H7).
- R5.11a [O] A `Store<T>` / `Handle<T>` (spec §6; id u64, per-slot u32 generation, retire at max). Deps 4a, H4.2 +
  H4.3 (D961). Check: stale / foreign handle -> null; remove while loan live -> borrow error.
- R5.11b [S] A exhaustion tests via `Store.with_first_generation(g)`; tick Rhift R5-2. Check: slot retired at max,
  never resurrected.
- R5.12a [S] B `std::bytes::{ByteWriter, ByteReader}` (D966). Check: LE / BE round trips at every width;
  `Truncated` at each cut; fuzzed reader never panics.
- R5.12b [O] B `std::memory::Pages` (reserve / commit / decommit / release via runtime `crux_rt_pages_*`) + `impl
  Allocator` (D960). Check: reserve 1 GiB, commit 64 KiB, write / read, release, Win + Linux; link size same.
- R5.13 [O] A (+B, C) R5b phase end: gates, security review, tick remaining R5 rows, bump.

## Verification
- Tiers (memory `test-tiers`): targeted per edit, fast per commit, full Debug on tip; std tests O0 + O2, Win + Linux;
  ASan pass (`tests/test_sanitizers.py`) on every alloc / collection test; guards shown failing on old code.
- Gates: link size (`tests/vendor/test_link_size.py`), perf parity benches (4b, 10c, 9a), fuzz (5b, 12a, 10b model).
- Risks: R4d d1 lateness gates R5.3b -> every {S1} / {G1} container; fresh-loan soundness in borrow engine (6a);
  `std::string` module file next to compiler-known `StringView` (5a check).

## Bump + security
- Formats: `crux-cache-5` kept (R5.1a proves a runtime change rebuilds, else bump to `crux-cache-6` in that slice);
  module interface hash unchanged (D958 sealed by path, no new signature attribute); `capabilities` JSON
  (`src/main.cpp:128-140`) gains `allocators`, `collections`, `owned_text`, `interpolation_handlers`,
  `params_variadics` (additive, no schema bump). Version: patch bump at R5.7 and R5.13.
- Security review: R5.7 = std unsafe boundary (AllocRef erasure, Arena bump, ArrayList growth), size / count
  overflow at `Layout`, `from_utf8` / lossy on untrusted bytes. R5.13 = Map HashDoS seed, ByteReader untrusted input,
  untrusted text in holes. Each mitigation has one named test.

## Calls (planner defaults; user may overrule; [L] = language-shaping)
- D950 Containers hold type-erased `AllocRef` (Zig-style, one instance per T, fast builds, Rhift one allocator per
  device). Alt: Rust generic `ArrayList<T, A>` (needs struct param defaults, D728 E0102 lift; infects Rhift types).
- D951 `Allocator` methods take `&Self`; stateful allocators use `InteriorMut`; single-thread until H4.
- D952 `.new()` / `String.from` = `Heap` (documented default, spec §10); `.using(a)` explicit; plain methods panic
  P0005 on OOM (like `new`), `try_` twins fail `AllocError`.
- D953 `push_within_capacity` panics when full (hot-path bug signal, Rhift R5-4). Alt: hand the value back.
- D954 Growth `max(4, 2 * cap)` elements; limit = `isize::MAX` bytes only.
- D955 Explicit views (`as_slice`, `view`); no `&list` -> `Slice<T>` / `&s` -> `StringView` coercion (friction log).
- D956 `String.from_utf8` consumes the `ArrayList<u8>`; bytes dropped on error; lossy takes `Slice<u8>`.
- D957 `Shared` / `Weak` live in `std::shared`, global allocator only (one pointer wide), access `.get()`, no
  auto-deref.
- D958 [L] Arena fresh loans = sealed std-only audited list recognized by path (spec §6 "audited APIs"); no user
  annotation. Alt: `@borrow::fresh` for user arenas.
- D959 `Arena.create` rejects T with a destructor or Linear T (no drop list). Alt: drop list run at reset.
- D960 Page allocator moved to R5b (not a G1 gate), via runtime calls until C interop M3.
- D961 Store identity = process-unique u64 (H4 static + atomic counter), so R5.11 waits for H4.2 / H4.3. Heap-address
  identity rejected: an address reused after free can bring a stale handle back to life.
- D962 Map hash = keyed SipHash-1-3; `Map.new()` uses a fixed key until R6a OS random, then a random key per process
  (debt row + security note); `with_seed(k)` for reproducible builds (compiler).
- D963 Map = SwissTable-style open addressing with scalar control groups; SIMD probe at H7.
- D964 `interface Writer { type Error; fn write(self: &mut Self, bytes: Slice<u8>) fails Self.Error; }`; String /
  `ArrayList<u8>` Error = `AllocError`, Buffer = `FormatOverflow`; handler keeps first error, still runs all holes.
- D965 Float shortest round-trip = own Ryu-class port in Crux (no vendored C).
- D966 Binary primitives = `std::bytes::{ByteWriter, ByteReader}`, endian named per call (`write_u32_le`), reader
  `fails Truncated`.
- D967 ArrayList / Map / Set share one `std::collection` module (spec `:1469` flat paths).
- D816 (R5.1b builder) Constant non-power-of-two align = new code `E0844` (E0843 stays retired, not reused);
  runtime one = new panic `P0010` (always on: `alloc` is safe, not a `--unsafe-checks` P0008).
- D817 (R5.1a builder) Windows align > 16 = malloc(size + align) + raw pointer stored below the payload, not
  `_aligned_malloc` (pulls libucrt align.obj: hello world 114688 -> 121856 bytes, link-size gate fails). Linux
  keeps `aligned_alloc`. Over-aligned realloc = allocate + copy + free (no in-place growth above 16).
- D818 (R5.1b builder) Raw trio blocks carry no trace header and print no `crux.alloc` lines (std
  `testing::Counting` R5.2b counts instead); size 0 = a unique 1-byte block; size > isize::MAX = None.
- D819 (R5.2a builder) `AllocError` = enum `{ out_of_memory, invalid_layout }` (one error type for `Layout`
  constructors and allocators, so `try Layout.array<T>(n)` works inside `fails AllocError`). Alt: Rust-style
  separate `LayoutError` + ZST `AllocError`.
- D820 (R5.2a builder) `Allocator.realloc(block, old: Layout, new_size: usize)` keeps `old.align()` (matches
  the raw intrinsic; no align change on resize). Alt: a full new `Layout` (align change = alloc + copy).
- D821 (R5.2b builder) `Failing.new(inner, k)` fails exactly request `k` (0-based; `alloc` + `realloc`
  counted together, `free` never), later ones pass. Alt: fail every request from `k` on.
- D822 (R5.2b builder) `Failing<A: Allocator>` / `Counting<A: Allocator>` wrap their inner allocator by value
  (`inner()` borrows it), so they stack (`Counting.new(Failing.new(Heap {}, k))`). Alt: Heap-only wrappers.
- D823 (user-decided 2026-11-22) raw trio `memory::allocate / deallocate / reallocate` and the `Allocator`
  methods renamed `alloc` / `free` / `realloc` (C names; no compat aliases). `realloc` may move the block (C
  semantics); a future in-place `resize` is a separate method. Runtime C symbols keep `crux_rt_allocate` /
  `crux_rt_deallocate` / `crux_rt_reallocate` (internal, not user-visible).
- D824 [L] (R5.3a builder) A `<linear T>` value passed to a generic function / method whose parameter is not
  `<linear P>` = E0102 "is linear ... does not admit linear types" (D-C216 had no admission check, so
  `Shared.new(move v)` took a linear `v`). Owner generics keep the prefix (`struct S<linear T>` methods);
  `Uninit<linear T>` (D589). Alt: rely on per-instance checks once `linear struct` declarations land.
- D825 (R5.3a builder) `Shared` count overflow and block OOM stop with `assert` (`P0009` "reference count
  overflow" / "allocation failed"): std has no P0005 trap yet. Counts may reach `usize::MAX - 1` (Rust
  caps at `isize::MAX`). Alt: a `memory::` OOM-trap intrinsic giving `P0005` (also wanted by R5.4 `push`).
- D826 (R5.3a builder) `Shared` extras beyond the plan: `strong_count`, `weak_count`, `ptr_eq`,
  `Weak.strong_count`, `Weak.clone`. No `Weak.new()` (dangling) and no `try_new` until a caller needs them.
- D827 (R5.3c builder) Safe bulk copies are free functions in `std::slice` like `slice::swap`:
  `copy_from<T: Copy>(dest: SliceMut<T>, source: Slice<T>)`, `fill<T: Copy>(dest, value)`,
  `copy_within<T: Copy>(view, start, end, dest)` (half-open `start..end` like `.slice(a, b)`; no std `Range`
  type yet). The plan's method spelling (`s.copy_from(src)`) needs std methods on built-in view types (slice
  methods are compiler built-ins today). Guards = `assert` (`P0009` + message), not `P0006`. Alt: compiler
  inherent methods on `SliceMut<T>` dispatching to these fns.
- D829 (R5.3b builder) [superseded by D834: users write `std::memory::AllocRef`; the item still lives in the
  leaf `std::memory::alloc_ref`] `AllocRef` lives in `std::memory::alloc_ref` (not `std::memory`: it needs
  `std::shared`, which imports `std::memory`; no import cycles). Layout = two words {`word`, `table`} as `usize`: `table` 0 =
  Heap, else the exposed vtable address of a private `ByShared<A> impl Allocator { inner: Shared<A> }`, `word` =
  that ByShared's bits (the block pointer). One pointer wide, so a copy of `word` is a valid `&ByShared<A>`
  (asserted at `shared` from the vtable size / align slots). Calls rebuild `{&copy, table}` as `&Allocator`;
  drop calls the drop slot on a copy. Copies keep `self`'s address from escaping (O2 folds the Heap test).
  Cost: Shared path = one indirect call per request (into `ByShared<A>`, whose calls into A are direct) and two
  loads (vtable slot, block). Alt: `&A` data + A's vtable + a release fn (3 words, no ByShared).
- D830 (R5.4a builder) `push` / `reserve` failure = `assert` (`P0009` "ArrayList: allocation failed"), not
  `P0005`: std has no way to raise the runtime's `P0005` (only `new` does). `try_push` drops the rejected
  value (AllocError carries no payload). Growth = max(len + n, 2 * cap, 4). Alt: a `memory::alloc_failed()`
  intrinsic -> `P0005`; `try_push` returning the value back (`fails PushError<T>`).
- D831 (R5.4a builder) [L] views are free fns `collection::as_slice(&list)` / `as_mut_slice(&mut list)` with
  `T: Copy`, not methods: `Slice<T>` of a non-Copy `T` in a signature is E0901 ("arrays of .. noncopyable
  elements"), and a method cannot add a bound on the owner's `T`. `list[i]` / `&mut list[i]` work for any `T`.
  Methods `list.as_slice()` once views of non-Copy elements land (move-out / assign-drop through a view).
  Alt: lift E0901 for views now (checker + lowering work, soundness-sensitive).
- D832 (R5.3d builder) [L] re-exports are item-only: `pub import a::X [as Y];`. `pub import a::b;` (a whole
  module) is E0901 and grouped `import a::{X, Y};` is not parsed yet (spec-simple first; neither is needed for
  the `std::memory` facade). Re-exporting through a non-`pub` import is E0110, a private item E0111.
  Alt: module re-exports (`facade::b::X`) + grouped imports in the same step.
- D833 (R5.3d builder) a unit's cache key (`deep_import_order`) now includes the defining unit of every symbol
  import (before: module imports only, so `import left::Value;` never keyed on `left`'s interface). Through a
  facade the key names the defining module, not the facade: an importer that never names a re-exported item
  is not rebuilt by its signature edit. Alt: key on the facade too (barrel fan-out, the cost R5.3d avoids).
  Fix round 1: the key also folds what every symbol import resolves to (alias, kind, defining package + module
  + item name, `imported_symbol_identities`), else rebinding `pub import left::one as pick;` to `left::two`
  left the importer's key unchanged (stale reuse). The facade's own deep hash folds its `pub import` bindings,
  so qualified `facade::X` importers rekey too. Hash tags `crux-deep-8` / `crux-cgu-unit-3`.
- D834 (R5.3d slice 2 builder) `std::memory` = facade of `pub import`s over two leaves: `std::memory::core`
  (swap, Uninit, InteriorMut, AllocError, Layout, Allocator, Heap; imports nothing) and
  `std::memory::alloc_ref` (AllocRef). `std::shared` stays where it is (not `std::memory::shared`: no user
  path changes) and imports `std::memory::core as memory`, as do `std::cell` / `std::slice` /
  `std::memory::testing` (Failing / Counting stay in `testing`). The compiler-provided `memory::` operations
  and the Uninit / InteriorMut identities answer to both `std.memory` and `std.memory.core`
  (`is_memory_module`, `src/memory_ops.hpp`), so the leaf needs no facade import and the facade keeps
  `memory::transmute` etc. Link names follow the defining module (`std.memory.core.Heap`).
  Alt: `std::memory::shared` (moves `Shared` under the facade; one more re-export).
- D835 (R5.4b builder) [L] list equality = free fn `collection::equal<T: ops::Eq>(&a, &b)`, not
  `ArrayList<T> impl ops::Eq`: conditional conformance (`Holder<T: X> impl I;`) is a later addition (spec
  section 11), and a plain conformance would need `T: Eq` for every `T`. `extend_from_slice` /
  `try_extend_from_slice` are `T: Copy` free fns like D831. Growing ops get `try_` forms (`try_insert`,
  `try_extend_from_slice`) beside the stopping ones (D830); index out of range on insert / remove /
  swap_remove = `assert` (`P0009` "ArrayList: <op> index out of range"); `shrink_to_fit` keeps the larger
  block when the allocator cannot shrink (no error, no stop); `clear()` added (= `truncate(0)`).
  Alt: `a == b` once conditional conformance lands (then `equal` becomes the `eq` method).
- D837 (R5.5b builder) Lossy decode = one U+FFFD per maximal ill-formed subpart (Unicode 3.9 best
  practice, = WHATWG / CPython / Rust): `utf8::maximal_subpart(bytes, at)` exposes the decoder's
  failing length; C++ twin `crux_utf8_maximal_subpart` in `src/utf8.h` (it had no replacement logic;
  added as the differential reference). The core is the method `push_utf8_lossy(Slice<u8>)` (any
  allocator, sizes first, grows once, atomic on failure); `from_utf8_lossy(Slice<u8>): String` always
  copies onto the global heap (no Cow). `try_` twins: try_push / try_push_str / try_reserve /
  try_push_utf8_lossy / try_from / try_with_capacity / try_from_utf8_lossy, each `fails AllocError`
  with the string unchanged; plain forms call them and stop with P0009 "String: allocation failed".
  Alt: Rust-style `Cow` borrow when input is valid (needs a Cow type), lossy constructor taking an
  allocator.
- D838 (R5.6a builder) [L] Fresh-loan seal = shipped std unit `std.arena` + receiver `&Arena` + name
  `Arena.create` / `Arena.try_create` (checker `fresh_loan`); a same-named user module stays E0204. Result
  place = {input loan path, fresh origin}: disjoint from the arena place and other results (`overlaps`),
  permits keep the input's shared loan live (reset / move / drop -> E0202, outliving scope -> E0204). The
  audited body skips the returned-origin check (it returns new storage). Arena not there yet -> minimal
  `stdlib/std/arena.cx` stub (`create<T: Copy>`, one block per value, never freed, `reset` no-op) that
  R5.6b replaces. Alt: test-only audited fn (needs a second std root; compile-time root), `@borrow::fresh`.
- D836 (R5.5a builder) [L] `ops::Eq` gains `Rhs = Self` like `Add` (`interface Eq<Rhs = Self>`, `eq(self:
  &Self, other: &Rhs)`), so `s == "text"` / `s == view` is the conformance `String impl Eq<StringView>`
  (`fn String.Eq<StringView>.eq`); no compiler change (mixed `Add<Rhs>` dispatch already picks by right
  operand). `Order` keeps no Rhs. `String.view()` returns a plain `StringView` (StringView carries no loans
  yet, D557): the call is a transient view, so binding / returning it is E0902 and only passing it straight
  to a call or `.byte_len()` works -> that is the "live view blocks push" guard until views carry loans.
  String = `{ bytes: ArrayList<u8> }`; `from_utf8` error = `utf8::Utf8Error` (offset + kind). Alt: no `==`
  with views (`s.view() == v` is E0902 today), or `String.eq_view(v)` method.
- D839 (R5.6b builder) Arena chunk policy: first bump chunk 1024 bytes (lazy, on the first `create`),
  each new bump chunk doubles; a request that cannot fit a fresh next-size chunk (or aligns past 16) and
  misses the current chunk gets an own chunk (`round_up(header, align) + size`, aligned to the request).
  `reset` keeps the first bump chunk and restarts doubling at 2048. D959 check = E0102 at the call (no new
  code) on a T that needs cleanup, or a non-Copy type parameter (it may have a destructor); linear T is
  E0102 too. Alt: keep the largest chunk on reset (fewer reallocs per round), new E-code for D959.
- D840 (R5.7 security review) [L] DECIDED (default, R5.7b; user review): `interface Allocator` was a
  safe interface and `memory::alloc` is safe, so safe code could write an allocator that hands back a block
  smaller than the `Layout` (or the old block from `realloc` without growing it); ArrayList / Arena /
  AllocRef trust the contract and wrote past it (repro: safe `Liar` + `ArrayList.push` loop = segfault).
  Now: `unsafe interface I` (language) + `impl unsafe I` at each conformance (the existing per-item list /
  statement marker, not a Rust `unsafe impl I for T` block: E0701 form stays gone). Missing `unsafe` =
  new E0422; `unsafe` on a safe interface = E0102 (kept, message names the interface); Share / Transfer
  stay E0901. Both report and continue (conformance registers, no E0414 cascade). Calls, bounds, `&I`
  stay safe. std: `pub unsafe interface Allocator`; Heap / ByShared / AllocRef / Failing / Counting
  `impl unsafe Allocator` + one-line invariant `///`. Alt: seal `Allocator` to std (no user allocators),
  or keep safe and document (rejected: breaks "safe code cannot corrupt memory").
- D841 (R5.8a) DECIDED (default; user review): `params` details variadics.md leaves open. (1) `params` is a
  contextual keyword (only before a parameter name), so existing `params` identifiers keep working; (2) new
  code E0124 for bad declarations (not last / second one, type not `Slice<T>` incl. `SliceMut<T>`, on a
  closure); `params` interface requirements E0901 (impl / dyn matching not designed); (3) a written `&[..]`
  argument is the pass-through form and types itself from `T` (an ordinary `&[..]` still needs `T[N]`);
  (4) a generic `T` unbound by explicit / expected types is bound by the first element (`count(1, 2)`
  -> i32); zero elements then E0102 "cannot infer"; (5) zero arguments pass `{align as ptr, 0}` (never
  null: `Slice<T>?` niche), no array. Alt: reserve `params` as a full keyword (breaks identifiers).
- D842 (R5.9a) DECIDED (default; user review): F1 Buffer details string-format.md leaves open.
  (1) `Buffer` = `ref struct` over caller storage (`Buffer.over(&mut storage)`, C# `Span` shape; no const
  generics for an owned `u8[N]`); `try_write` appends; on overflow the buffer rolls back to where that call
  started (all or nothing, like `Writer.write`), so it never holds half a message. (2) `FormatOverflow` =
  one-variant enum `full`. (3) Alignment = signed integer literal only in F1 (`+n` allowed, .NET's
  `String.Format` refuses `+`; const names later); cap +-999,999,999 like precision. (4) New code E0125
  for every D614 format error; floats / `F E e G` = E0901 until R5.9b; unsupported hole types E0102.
  (5) Handler target = `try_write` on a receiver path (local / field / deref) of type `std::fmt::Buffer`;
  any other receiver keeps the ordinary method lookup. Alt: Buffer owns heap storage (one allocation).
- D-C269 (R5.10a builder) `Hash.hash(self: &Self, state: &mut SipHash13)` names the concrete hasher: an
  interface member cannot be generic yet (E0901), and a `&mut Hasher` interface reference would dispatch
  every write dynamically on the Map hot path. Integers feed little-endian bytes (Rust: native-endian; the
  same bytes on every Crux target, so hashes are target-independent), signed ones their two's complement;
  `bool` 1 byte, `char` its scalar as `u32`, text `write_str` = bytes + `0xff` (Rust `str` parity). Alt:
  `Hash<H: Hasher = SipHash13>` interface parameter (every conformance repeated per hasher).
- D-C287 (R5.10b builder) `Map` lives in leaf `std::collection::hash_map`, re-exported by the
  `std::collection` facade; slice 1 probes one control byte at a time (D963 groups = slice 2) and
  `try_insert` returns no old value (E9000 workaround, friction-log 2026-11-24 R5.10b). Iteration yields
  `&KeyValue<K, V>` (C# `KeyValuePair`; tuples wait for L2). Alt: Rust `(&K, &V)` once tuples land.
- D-C289 (R5.10c builder) `Set<T>` = `Map<T, Present>` (zero-sized value) in leaf
  `std::collection::hash_set`: one probe / growth / allocator implementation, no copied table code;
  set ops = borrowing `intersection` / `difference` iterators + `is_subset` / `is_superset` /
  `is_disjoint`; owned `union` / `intersection` sets wait for a `Clone` interface (friction-log
  2026-11-24 R5.10c). Alt: a raw table shared by both (only worth it if `Set` needs its own layout).
- D-C290 (R5.10b slice 2 builder) `Map.entry(k)` returns one `Entry` ref struct (occupied flag +
  slot + hash + owned key) instead of Rust's `Occupied` / `Vacant` enum, with `&mut self` methods
  (`or_insert` returns `&mut V from self`, D-C293): a by-value ref struct cannot return its `&mut`
  loan yet (E0204, friction-log 2026-11-24 R5.10b s2). `iter_mut` yields `KeyValueMut { key: &K,
  value: &mut V }` (no tuples before L2). Alt: Rust's enum + consuming methods once the checker
  takes a by-value ref struct as an exclusive input.
- D-C291 (R5.10b slice 3 builder) `Map.extend` / `Set.extend` take a whole `Map` / `Set` by value
  instead of Rust's `IntoIterator<Item = (K, V)>`: a generic bound on an iterator's `Item` type
  cannot be written (friction-log 2026-11-24 R5.10b s3). `try_extend` reserves `other.len()` first
  (may over-reserve when keys overlap) so it never fails midway. `drain` items are owned
  `KeyValue<K, V>` (no tuples before L2). Alt: `extend<I: Iterator<Item = KeyValue<K, V>>>` once
  the bound exists.

Estimate: 13 steps / 30 slices

## Implementation notes

### R5.1
- Runtime `runtime/panic.c`: `crux_allocate(bytes, align, type, file, line, col)`, `crux_deallocate(p, bytes,
  align, type)`; shared `crux_block_allocate` / `crux_block_free` (align <= 16 malloc, else D817). Trace header
  area = max(16, align), id in its last 8 bytes (old union header was 8 bytes on Windows -> 16-aligned types
  were misaligned under `--trace-resources`). Guards: align power of two, size <= isize::MAX, size + align and
  header + size never wrap.
- Raw trio `crux_rt_allocate(size, align)` / `crux_rt_deallocate(p, size, align)` / `crux_rt_reallocate(p, old,
  align, new)`: NULL on failure (old block stays live). Declared on first use through `module.resolve`
  (`src/lowering/module.cpp`), so programs without them get no extra IR.
- Checker `raw_allocation` (`src/checker.cpp`, before the copy / provenance branch): `alloc` safe, the others
  E0830 outside `unsafe`; constant align -> E0844 (D816). Lowering `pointer_method` emits the P0010 guard
  only for non-constant align; `u8*?` present = result != null.
- Cache: link identity already hashes the embedded runtime bytes (`src/main.cpp` `crux-runtime-6`), so a
  runtime change relinks; `crux-cache-5` kept. Link-size gate equal (114688 = C twin).
- Tests: `test_aligned_new` (64 / 4096, O0 + O2, traced pairs), `test_raw_allocation` (size 0, huge -> None,
  realloc keeps bytes both paths, P0010, E0844, E0830, arity), sanitize-address aligned + raw run, LSP 18 rows,
  manual ch14 `## Raw allocation` doctest. Linux (WSL) run not done in this step (debt row).

### R5.2
- Std only, no compiler change: `stdlib/std/memory.cx` (`AllocError` D819, `Layout`, `interface Allocator`,
  `Heap`), `stdlib/std/memory/testing.cx` (`Failing` D821, `Counting`; generic wrappers D822).
- `Layout` fields are private `bytes` / `alignment` (a field named like its accessor is E0101). Guards in
  `Layout.from_size_align`: align 0 / not a power of two / > isize::MAX (2^63) -> `invalid_layout`;
  `size > isize::MAX - (align - 1)` -> `invalid_layout` (checked before any add). `Layout.array<T>(n)`: element 0
  -> size 0; else `n > (isize::MAX - (align - 1)) / element` -> `invalid_layout` before the multiply. So every
  `Layout` reaching `Heap` is valid and the intrinsic's P0010 guard never fires from std.
- `realloc` is a required method (L7 default bodies not landed); default body = alloc + copy + free
  when L7 lands (D820 keeps align). `Heap.realloc` re-checks `new_size` through `from_size_align`.
- Bad conformance = E0412 (missing method) / E0413 (wrong signature, e.g. `alloc` without `fails`): the
  plan's E0411 was retired by D706 (interface-syntax-revert.md).

### R5.3
- R5.3a (slice 1): `stdlib/std/shared.cx`: private `Block<T>` {strong, weak: `Cell<usize>`, value} from
  `memory::alloc` (retyped by `transmute` + aliases: fmt-cx gap); `weak` = Weak count + 1 for all strongs (Rust scheme). Last strong drop reads the value
  out (drops it) then gives up the shared weak unit; last weak frees. Access = private `inner(): &Block<T>
  from self` through a one-element `Slice.from_raw_parts(self, p, 1)` anchored view (`&*self.block` returning
  from self = E0902, D662). Increments go through `increment` (assert != usize::MAX, D825).
- Checker (D824): `check_call` generic inference rejects a linear argument for a non-linear parameter via
  `holds_linear`; `adopt_owner_generics` copies `linear`; `Uninit<linear T>`. Instance-site check
  (`check_instance_bounds`) never sees `S<T>` in signatures / annotations -> debt row.
- `ref struct` / `linear struct` declarations do not exist yet: the reject tests use `<linear T>` (E0102) and
  a borrowed `T` (E0204 "generic type arguments cannot be borrowed references").
- Count-op check uses `--emit-llvm` (same IR `ir_snapshot.py` freezes): functions calling `Cell.set` or
  `increment` = exactly increment / clone x2 / downgrade / upgrade / drop x2 (`test_std_shared_count_ops`).
- Tests: `test_std_shared` (O0 + O2 counts, `Shared<Cell<i32>>` mutation, upgrade after last strong -> null,
  trace: value dropped once inside the 2nd Shared drop, its box freed; cycle trace = 2 allocs, 0 frees, no
  Node drop; rejects), `test_std_shared_count_guard` (counts poked to usize::MAX -> clone / downgrade /
  upgrade P0009), sanitize-address Shared + Weak run, manual ch14 `## Shared ownership` doctest.
- R5.3b (AllocRef) not started: d1 coercions done (d1b slice 1); drop-slot call open (see `### R5.3b`).

### R5.3b
- `stdlib/std/memory/alloc_ref.cx` (D829): `AllocRef.heap()`, `AllocRef.shared<A: Allocator>(Shared<A>)`,
  `is_heap`, `impl Allocator` (alloc / free / realloc: `table == 0` -> `Heap {}` direct, else
  `transmute<&Allocator>(RawParts { &copy_of_word, vtable })`), `drop fn` = vtable slot 3 (drop glue of
  `ByShared<A>`) on a copy of `word` -> the Shared strong reference goes back.
- Erasure = R4d d1b slice 2 (r4-foundations.md `### d1b`): `transmute<RawParts>(&Allocator)` raw parts, slot
  reads as `usize`, `transmute<fn(u8*)>(glue)`. No compiler change.
- Gotchas: a `let` holding a transmuted `&I` is E0902 (no loan to anchor it) -> use the transmute as the call
  receiver directly; `memory::without_provenance(0)` panics P0008 under unsafe checks -> Heap = integer 0; aliased
  pointer type has no methods (bind `let bits: u8* = ..`); passing `&raw self.word` made `self` escape so O2
  re-read `table` after every Heap call (4 indirect calls left) -> copy `word` to a local first.
- O2 check: `--release --emit-llvm` IR is pre-opt, so the test runs `clang -O2 -S -emit-llvm` on it: Heap-only
  program -> 0 indirect calls, `crux_rt_allocate` direct (emitted IR has them = control). Shared over Failing
  devirtualizes too at O2 when the AllocRef is local.
- Tests: `test_std_alloc_ref` (O0 + O2: heap 4 round trips; Failing k = 0..5 through `AllocRef.shared` fails at
  round trip k / 2; strong 2 while held, 1 after; `AllocRef.shared(move g)`; trace: AllocRef -> ByShared ->
  Shared drop order), `test_std_alloc_ref_heap_path_has_no_indirect_call`, sanitize-address `alloc_ref`
  (shared + heap round trips, Counting live 0, strong 1). Manual ch14 `## Allocator handles: AllocRef`
  doctest. ch13 unchanged (no new codes). Link size unchanged: std not linked by hello world, no runtime change.

### R5.3c
- `stdlib/std/slice.cx` (D827): `copy_from` (assert equal len -> `memory::copy_nonoverlapping`),
  `fill` (`size_of<T>() == 1` -> `set_bytes` with the value's byte; else store loop), `copy_within`
  (`start <= end && end <= len`, then `dest <= len - count`: no add, so `dest + count` never wraps ->
  `memory::copy`). Overlap for `copy_from` = E0202 (exclusive dest loan vs source view), no runtime check.
- Gotcha: a pointer returned through a type alias (`transmute<ConstBytePtr>(..)`) has "no methods" (E0102 on
  `.read()`); bind it to a typed `let p: const u8*` and deref (debt row).
- O2 IR (`--release --emit-llvm`): `copy_from` body 1 `llvm.memcpy`, `fill<u8>` 1 `llvm.memset`,
  `copy_within` 1 `llvm.memmove`. The `fill<i32>` instance still holds the dead `set_bytes` branch in the
  emitted (pre-opt) IR; runtime path = store loop.
- Tests: `test_std_slice_copy` (O0 + O2 runs incl. GPU-upload shape `bytes_of(&verts)` -> `u8[24]`,
  zero-count `copy_within` at the end, overlapping move; IR counts; P0009 per guard x 5 incl. dest =
  usize::MAX; E0202 `copy_from(&mut a, &a)` / `(s, s)`). Manual ch 11 `## Copying and filling` doctest.
  Link size unchanged (std not linked by hello world).
- `defer` takes a statement, not `unsafe { }`: tests free through a safe generic `release(a, p, l)` helper.
- Tests: `test_std_allocator` (O0 + O2: Layout vectors usize max / 2^63 / 0 / 3 / 2^60 * 8 / isize::MAX, Heap
  round trip + realloc keeps bytes, huge alloc -> out_of_memory, E0412 / E0413), `test_std_testing_allocators`
  (k = 0..4 sweep over a 5-request fn -> out_of_memory + live 0 + request count; k = 5 peak 112 / 4 allocs),
  sanitize-address Heap + Counting round trip, manual ch14 `## Allocators` doctest. Link size unchanged (std
  not linked by hello world).
- Rename (D823): intrinsic table `src/memory_ops.hpp`, checker / lowering string compares, std impls, tests,
  spec, manual ch 13 / 14 + diagnostic index. Kept: `@runtime::allocate` / `deallocate` / `reallocate` hook
  role names (spec section 16, not implemented yet; rename with the hooks), `crux_rt_*` runtime symbols.

### R5.3d (slice 1: `pub import` re-exports)
- Parser: `pub import` sets `Import.public_symbol`. Loader (`src/modules.cpp`): `symbol()` falls back to the
  dependency's bound `imported_symbols` entry when it is `reexported` (copy keeps the defining unit + name +
  declaration span, so identity, LSP definition / hover / rename reach the real declaration). `follow()` defers
  a symbol import whose dependency binds that name by an import until the dependency's visit completes (the
  frame's `next` steps back); cycles are caught first (E0901 as before).
- Checker `module_member` / `exact_member`: `facade::X` maps to the defining module via the facade unit's
  re-exported binding (`exact_member` serves interface bounds, impl homes, `&I` referents, statement interfaces).
- Cache: D833 (`deep_import_order` in `src/checker.cpp`). Tests: `test_pub_import_reexports`,
  `test_pub_import_cache_keys_follow_defining_module` (test_compiler.py), `test_navigation_through_pub_import_facade`
  (test_lsp.py); tree-sitter corpus `declarations.txt`, fmt-cx `layout.cx`, manual ch10 "Re-exports".
- Slice 2 (D834): `stdlib/std/memory.cx` -> `stdlib/std/memory/core.cx` (git mv, module renamed);
  `stdlib/std/memory.cx` = 8 `pub import`s + the intrinsic doc list. std `cell` / `shared` / `slice` /
  `memory::testing` / `memory::alloc_ref` import the leaf (`import std::memory::core as memory;`), so
  `std::memory` -> `alloc_ref` -> `shared` -> `cell` -> `core` has no cycle; `collection` imports the facade.
  Checker / LSP: `is_memory_module` at the 6 `"std.memory"` compares (intrinsic qualifier, bare intrinsics
  inside the module, Uninit never_drops, InteriorMut interior_root x2, hover, `memory::` completion).
- LSP fix: `facade::` completion listed only the unit's own declarations -> `module_items` adds its
  `pub import` bindings (`imported_names(.., reexported_only)`, `src/lsp/features_completion.cpp`); caught
  by `test_memory_names_complete` / `test_memory_module_completion` (Uninit missing).
- Tests: `test_std_memory_facade_paths` (symbol + qualified facade paths, `core::Heap` passes as
  `memory::Heap`, swap / Uninit / size_of through the facade); `test_std_alloc_ref` drop trace expects
  `std.memory.core.Heap`; LSP Uninit definition -> `memory/core.cx`. Old paths in tests / manual ch14 moved
  from `std::memory::alloc_ref::AllocRef` to `std::memory::AllocRef`. Cycle test unchanged (passes).

### R5.4a
- `stdlib/std/collection.cx`: `ArrayList<T>` {ptr, count, room, alloc: AllocRef} (fields are not `len` / `cap`:
  a field named like its accessor is E0101). `new()` (heap) / `using(AllocRef)`, `len` / `capacity` /
  `is_empty` / `allocator`, `try_reserve` / `reserve`, `try_push` / `push` / `push_within_capacity`, `pop(): T?`,
  `Index` / `IndexMut` (`type ArrayList.Output = T;`), free fns `as_slice` / `as_mut_slice` (`T: Copy`, D831),
  `drop fn` (elements first to last, then `free` with `Layout.array<T>(room)`). Empty / ZST `ptr` =
  `without_provenance(align_of<T>())`; ZST `room` = usize::MAX, so it never allocates. Failure = D830.
- Checker (2 fixes, first generic owner with `ops::Index`): the `a[i]` type hint read the template's `&T`
  (so `xs[3] != 1000` was E0102 "needs T to implement ops::Eq") -> `method_hint` binds the owner args from the
  receiver; `mutable_index` switched to the template `index_mut` link name (E9000 "call to undeclared
  ..ArrayList.index_mut") -> clones the `index` InstanceCall for `index_mut` and links the instance.
  `src/checker.cpp` hint `Expr::Index` + `mutable_index`.
- Tests: `test_std_arraylist` (O0 + O2: heap 100 pushes, index / index_mut / `+=` / mut view, pop, empty pop
  null, ZST x1000 = 0 allocations through Counting, reserve(64) then 64 pushes = 1 allocation, Tracked drop log
  12345 after scope + live 0, Failing k = 0..3 sweep on `try_push`: list keeps n elements, rejected value
  dropped once, live 0), `test_std_arraylist_guards` (push_within_capacity full -> P0009; push while
  `as_slice` / `&xs[0]` live -> E0202), sanitize-address `arraylist` (200 `own` elements, growth + pop + drop).
  Manual ch 11 `## Growable lists: ArrayList` doctest. Linux O0 / O2 not run (debt row).

### R5.4b
- `stdlib/std/collection.cx`: `insert` / `try_insert` (shift right via `memory::copy` = memmove, private
  `place`), `remove` (read + shift left), `swap_remove` (read + one `copy_nonoverlapping` of the last),
  `truncate` (count set first, then the tail dropped first to last) / `clear`, `shrink_to_fit` (empty ->
  `free` + dangling + room 0; else `realloc` down to `count`; private `shrink_block`), free fns
  `extend_from_slice` / `try_extend_from_slice` (`T: Copy`, one reserve + one memcpy) and `equal`
  (`T: ops::Eq`). Calls = D835. No compiler change.
- Tests: `test_std_arraylist_ops` (O0 + O2: insert / remove / swap_remove order, extend, truncate past len
  = no-op, shrink to len, empty shrink frees (live 0), equal true / false on value + length, ZST insert /
  swap_remove, Tracked log 456 after truncate(3), removed values moved out and dropped by the caller,
  456123 at scope end; Failing k = 0..3 sweeps on `try_insert(0, ..)` (rejected value dropped once) and
  `try_extend_from_slice` (len unchanged), live 0), `test_std_arraylist_ops_guards` (P0009 per op),
  `test_std_arraylist_differential` (xorshift64-driven push / pop / insert / remove / swap_remove /
  truncate / extend / shrink sequences on `ArrayList<i64>` vs a Python list model, one folded hash, O0 + O2;
  10^5 sequences in conformance (~1.5 s), 2000 in conformance-smoke via `CRUX_ARRAYLIST_SEQUENCES`),
  sanitize-address `arraylist` extended (insert / remove / swap_remove / truncate / shrink / clear on `own`
  elements). Manual ch 11 "Changing the middle of a list" doctest. Model = Python list (simpler than a C++
  vector harness; same semantics). Perf bench part deferred (debt row), Linux not run (debt row).

### R5.5a
- `stdlib/std/string.cx` (`module std::string`, next to `std/string/utf8.cx`): `String { bytes:
  ArrayList<u8> }` impl `Eq`, `Eq<StringView>` (D836). `new` / `using(AllocRef)` / `with_capacity` / `from(view)`
  / `from_utf8(ArrayList<u8>) fails utf8::Utf8Error` (validates via `utf8::first_error`, moves the list in, no
  copy; error drops it), `len` (bytes) / `is_empty` / `capacity` / `clear` / `reserve`, `push(char)` (`utf8::encode`
  into a 4-byte buffer + `extend_from_slice`), `push_str(StringView)`, `view(): StringView`
  (`from_utf8_unchecked` over `as_slice`), `==` with String and StringView. Drop = the ArrayList's. OOM = D830
  (`P0009` "ArrayList: allocation failed").
- `import std::string::StringView` stays compiler-known (`src/modules.cpp` short-circuits that path before
  loading `std::string`), so `std::string::utf8` importing it does not cycle into `string.cx`.
- Checker: unknown `String` = E0100 "import it with `import std::string::String;`" (was E0901 "not
  implemented"). `std/ops.cx` `Eq<Rhs = Self>` (manual ch 16 table).
- Tests: `test_std_string` (O0 + O2: Counting: new = 0 allocations, push / push_str / scalars of 1..4 bytes,
  `==` / `!=` with literal, StringView and String, clear keeps capacity, from_utf8 ok = no new allocation,
  error offset, live 0 after scope; with_capacity; `string::String` qualified), `test_std_string_utf8_vectors`
  (every `tests/vectors/utf8.json` decode vector via `String.from_utf8`: ok length / err offset + kind, O0 + O2),
  `test_std_string_guards` (bound / returned view = E0902; no import = E0100; Failing k = 0 on push / push_str
  = P0009), sanitize-address `string` (growth, clear, from_utf8 error drop, live 0). Link-size gate unchanged.
### R5.5b
- `std/string/utf8.cx`: decoder `step` failure carries `length` = maximal ill-formed subpart (lead
  failures 1, in-sequence failures = bytes taken); `pub fn maximal_subpart(bytes, at): usize` (0 = valid
  or past end). `src/utf8.h` `crux_utf8_maximal_subpart` = independent C twin (range table walk).
- `std/string.cx` (D837): `try_reserve` / `try_push` / `try_push_str` / `try_push_utf8_lossy` /
  `try_from` / `try_with_capacity` / `try_from_utf8_lossy`, plain forms on top via `grown(bool)` assert
  ("String: allocation failed", P0009). Lossy: `lossy_len` sizes (valid runs + 3 per subpart via
  `first_error` + `maximal_subpart`), one `try_reserve`, then appends that cannot allocate.
- Tests: `test_std_string_lossy_vectors` (`tests/vectors/utf8_lossy.json`: 72 cases = Markus Kuhn
  UTF-8-test.txt sections 2.3 / 3 / 4 / 5 + Unicode 3.9 Tables 3-8..3-11, 386 replacements; expected
  bytes + U+FFFD count, O0 + O2), `test_std_string_lossy_differential` (seeded xorshift64 inputs vs
  `crux-utf8-tests --lossy-hash N`, C++ `src/utf8.h` reference: 10^6 in full conformance, 5000 in
  conformance-smoke; O0 + O2, 0 diffs; mutation `maximal_subpart -> 1` fails both lossy tests),
  `test_std_string_try` (heap happy path of every twin + Failing k = 0..3 sweep over try_push /
  try_push_str / try_reserve / try_push_utf8_lossy: failed call leaves text unchanged, live 0),
  guards (+ reserve / push_utf8_lossy P0009 + message), `utf8-core` (Unicode 3.9 example via the C++
  reference), sanitize-address `string` (+ lossy over truncated tails, try_reserve).
- libFuzzer leg not run: the repo's libFuzzer harnesses are C++ only (`tests/fuzz`), no harness links
  Crux-compiled code -> seeded differential instead, debt row.
### R5.4c
- Manual `19-collections.md` (new chapter; ch 11 keeps a pointer): API table, owning elements (index_mut, pop /
  remove / insert move out, drop order, `Counting` live 0), `try_` vs P0009 (`Failing`), free fns `as_slice` /
  `extend_from_slice` / `equal` (D831 / D835); 6 doctests. Spec section 16 path fix is at `:1474` (plan said
  `:1469`).
- Tests: `test_std_collections_composed` (ArrayList<String>, nested lists, nested Tracked drop order, Counting
  live 0; O0 + O2), LSP `test_std_collection_and_string_hover_and_completion` (hover on type / method / local,
  completion on `xs.` / `s.`; no server change, generic std owners already resolved).
- Debug views: natvis `ArrayList<*>` (`[capacity]` + items), lldb synthetic + summary (`len=N`), gdb printer;
  fixture `tests/debugger/lists.cx`; `test_debugger.py` lldb-formatters, cdb `dx` and natvis cases.
### R5.5c
- Manual ch 3 "Owned text: `String`": String vs StringView table, E0902 bound-view block, `from_utf8` /
  lossy, `try_` + `Failing`. r2-text.md R5.5c note. Stale "owned String E0901" wording dropped.
- Tests: `test_std_text_pipeline` (push_utf8_lossy, join, bytes back through from_utf8, lossy decode, Failing
  try_push_str; O0 + O2).
- Views: natvis / lldb / gdb show `String` as quoted text (`text = "hello list"`).

### R5.6a
- Seal (D838): checker signature pass sets `Function::fresh_loan` (shipped `std.arena`, `&Arena` receiver,
  `Arena.create` / `try_create`) and skips "a mutable returned borrow requires an exclusive input" only for
  it; calls copy it to `Expr::fresh_loan`.
- Borrow engine (`borrowing.cpp`): the call's returned-origin step appends `fresh_origin + origin` (range
  [2^62, 2^63)) instead of the returned projection and takes the `&mut` output from the shared input loan;
  `overlaps` treats a path whose next field is fresh as disjoint from its prefix. Both engines share
  `overlaps`; dense = sparse on the seeds. `verify_return` skips the audited body.
- `stdlib/std/arena.cx` stub: `Arena.new(AllocRef)`, `create<T: Copy>`, `try_create` (`fails AllocError`),
  `reset` (no-op); body anchors a one-element `SliceMut` on a local pointer copy.
- Tests: borrow_model seeds A1-A9 (RECORDED; accept / E0202 / E0204 incl. the seal), conformance
  `test_std_arena_fresh_loans` (ref struct, `&Arena` param, try_create; O0 + O2), manual ch 6 section.

### R5.6b
- `stdlib/std/arena.cx` (D839): fields = `AllocRef` + `Cell`s (`head` / `first` / `current` chunk,
  `used`, `room`, `next_size`), so `create(&self)` bumps through a shared receiver. Every chunk block
  starts with `ChunkHeader { prev, size, align }` (list newest first; free reads the layout back). `bump`
  tries the current chunk (`addr()` rounding, any alignment), else a doubled bump chunk, else an own chunk.
  `reset`: free head..first, then the own chunks older than first, relink first. Drop frees the list.
  `chunk_bytes()` = test / tuning hook.
- Checker (`generic_call`): `f.fresh_loan` + T `needs_cleanup()` or non-Copy param -> E0102 (D959).
- Gotchas: optional pointers do not compare (`!=` on `u8*?` is E0102) -> `address(p)` helper; `own` is a
  keyword; a `match` on a generic call's `&T fails E` result is E9000 (pre-existing, debt row) -> tests
  use `try` in helpers; `block.cast<H>()` trips tools/fmt-cx (exit 6) -> typed `let` + transmute.
- Tests: `test_std_arena_chunks` (align 1..4096 x 3 rounds, no overlap; own chunk 1024 + 8192; doubling;
  reset loop Counting allocations 4 per round, live 1; 10^6 creates; drop live 0; O0 + O2),
  `test_std_arena_try_create_failing_sweep` (k 0..5: one error while k < 4, live 0; create OOM -> P0009),
  `test_std_arena_rejects_destructors` (drop type, field, unbounded T, try_create, linear T; `T: Copy`
  passes), sanitize-address `arena` (resets + own chunks + drop). Manual ch19 `## Arenas: Arena`.
  ch13 unchanged (no new code).

### R5.7
R5a phase end: security review of the std unsafe boundary, capabilities `allocators` / `collections` /
`owned_text` (additive), 0.3.24, phase gates, `phase_bench.py` record.

Security review (R5.7 row of `## Bump + security`). New guard tests were each shown failing with their
guard removed (RED), then the guard restored.

| Surface | Risk | Mitigation | Test |
|---|---|---|---|
| `Layout.from_size_align` | align 0 / not 2^k / 2^63; size rounds past isize::MAX | `invalid_layout` before any add | `test_std_allocator` |
| `Layout.array<T>` | `count * size_of<T>` wraps | divide-first check -> `invalid_layout` | `test_std_allocator` |
| `Heap.realloc` | huge `new_size` handed to the C heap | `new_size` re-checked as a `Layout` (new, RED: 1 != 42) | `test_std_heap_realloc_rejects_invalid_size` |
| `AllocRef` erasure | forged / rewritten data word or vtable address -> call through any address | fields module-private, only `heap()` / `shared()` build one (new, RED with `pub`: no E0111) | `test_std_alloc_ref_parts_are_sealed` |
| `AllocRef` drop | holder leak / double release | vtable drop slot runs once per AllocRef | `test_std_alloc_ref` (drop trace) |
| `ArrayList.try_reserve` | `count + additional` wraps; capacity * size past isize::MAX -> small block, writes past it | `additional > MAX - count` + `block_layout` -> `invalid_layout`, list unchanged; ZST too (new, RED: P0001 overflow) | `test_std_arraylist_capacity_overflow` |
| ArrayList insert / remove / swap_remove | index past len -> out-of-bounds copy | P0009 assert before the copy | `test_std_arraylist_ops_guards` |
| ArrayList views | push while a view / element borrow lives (dangling after realloc) | borrow check E0202 | `test_std_arraylist_guards` |
| Arena bump | over-align, oversize, header rounding | own chunk `round_up(header, align) + size` checked vs isize::MAX, `Layout` check first | `test_std_arena_chunks` (align 1..4096, no overlap) |
| Arena reset / drop | use after reset; chunk leak | fresh-loan seal (reset with live result = error); free list walk | `test_std_arena_fresh_loans`, `test_std_arena_chunks` (live 1 / 0), ASan `arena` |
| `from_utf8` | truncated, overlong, surrogate, > U+10FFFF, F5..FF leads | strict decoder, error offset + kind | `test_std_string_utf8_vectors` (`tests/vectors/utf8.json`) |
| `from_utf8_lossy` | same input, replacement count | U+FFFD per maximal subpart | `test_std_string_lossy_vectors`, `test_std_string_lossy_differential` (10^6 vs `src/utf8.h`) |

Not tested (unreachable today, by construction): Arena chunk doubling stops at `MAX / 2` (every alloc
fails long before); `AllocRef.shared` one-pointer assert (ByShared is always one `Shared`).

Finding (open, D840): `interface Allocator` is safe, so a safe allocator returning a short block makes
ArrayList / Arena write past it (safe repro: `Liar.alloc` -> `memory::alloc(1, 1)`, 10^5 pushes =
segfault). Needs `unsafe interface` / `unsafe impl` (language feature, not std) -> ROADMAP R5 row, debt row.

Gates (`phase_end.ps1 -Only A1,A2,A3,B0,B1,B,B2` on main 900fcc30, time box): G1 pass, G3 Win Debug full
ctest 130/130, G4 Linux Debug 118/125 = 7 pre-existing Linux-only failures (Windows-host test assumptions,
stale Linux perf-gate expected, fmt-cx mirror git; debt row `R5.7 phase end G4`), stopped during A3
(G10 TSan, Release suites, libFuzzer not run; T1-T3 timed not in scope). Final tip: `gates.ps1` G1 G8 G2 G7.
`phase_bench.py` record `benchmarks/performance/2026-11-23b/` vs `2026-11-23` (host contended, 43% CPU,
3 lanes): no 2x flag; 100k cold x1.96 / link-only x1.72, rest x1.02-1.43 (noise suspected, measure only).
`phase_bench.py` fix: a second record on the same day goes to `<date>b` instead of overwriting.

### R5.7b
D840 soundness fix (branch r5-7b-unsafe-iface). `unsafe interface I { .. }`: parser flag
`Interface::unsafe_interface` (`[pub] unsafe interface`), `StatementRecord::unsafe_marker` carries a
statement's `impl unsafe`; `check_conformance_safety` (checker, after `resolve_interface`, list +
statement paths) reports E0422 / E0102 and continues. Public-interface fingerprint spells `unsafe
interface` (dependents re-check when it flips). fmt: C++ formatter passes the token through; fmt-cx
`layout.cx` eats `unsafe` before `interface`; tree-sitter `interface_declaration` gets an optional
`unsafe` field (corpus case; Zed pin: lead re-pins). LSP: interface hover reads `unsafe interface X`.

RED (FAST MODE bug-fix rule): the R5.7 `Liar` repro (safe `impl Allocator`, 1-byte blocks, 10^5
`ArrayList.push`) built and segfaulted (exit 139) with the old std; now E0422 only
(`test_unsafe_interface_allocator`, which also covers: user `unsafe interface` list / statement
missing `unsafe` = E0422, `impl unsafe` on a safe interface = E0102, bounds on an unsafe interface
run, a correct user `impl unsafe Allocator` behind ArrayList O0 + O2). Spec section 11 "Unsafe
interfaces" + table row E0422, section 15 note; manual ch14 (unsafe chapter + Allocators), ch4,
ch13 (E0422 + index), ch19.


### R5.8a
V0 `params` core (branch r5-8a-params, D841). Parser: `Parameter::params` (contextual `params` before a
name), E0124 checks in `signature` + closure / requirement refusals. Checker: `params_arguments` (call site,
before the argument-count check) picks pass-through (`Slice<T>` view hint, `&arr`, `&[..]`) or wraps the
trailing arguments in `Borrow{params_pack}(ArrayLiteral)`; the Borrow case calls `params_pack`, which types
the elements (expected element, else the first element: generic `T`), wraps the literal in a `Temporary`
(lives for the statement) and types the node `Slice<T>`. Generic calls work unchanged (`infer_from` checks
the pack with no expected type, unify binds `T`). Lowering: the existing Borrow -> view path; zero elements
emit `{align as ptr, 0}` (no alloca). Bare `T[N]` argument = E0102 "write `&arr`".

Tests: `test_params_variadics` (0 / 1 / N, pass-through view + `&arr` + `&[..]`, generic, method, O0 + O2;
IR: `[3 x i16]` / `[2 x i32]` allocas, no `[0 x`, no `crux_alloc`), `test_params_rejections` (E0124 x5,
E0102 bare array / element type / cannot infer, E0202 element vs `&mut` arg, E0901 dtor elements),
`test_params_parameter_round_trips` (C++ fmt). Spec section 4 line, manual ch11 "Variadic `params`", ch13 E0124.

Left (blocked, debt R5.8a): `own T` / destructor elements and `Slice<&T>` / slice-of-slice elements hit the
existing E0901 "arrays of noncopyable / borrowed elements" in `Slice<T>` itself, so the destructor-order and
slice-of-slice ambiguity cases wait for those arrays. R5.8b: formatter polish, grammars, LSP signature help /
hover, fuzz seeds.

### R5.8b
Params tooling (branch r5-8b-params-tooling). C++ formatter already kept `params` (8a); test adds
`params` after another parameter and `params` as a plain name. fmt-cx `layout.cx signature` takes a
contextual `params` when the next token is a non-reserved word (C++ `signature` rule), so std may now use
`params` (not rewritten yet); `test_fmt_cx.py` LAYOUT_SNIPPETS `params` keeps layout + render
byte-identical. Tree-sitter `parameter`: optional `params` field `variadic`, a lone `params` aliased to
`identifier`; highlights (tree-sitter + Zed) = `@keyword.modifier`; Zed `rev` re-pinned. LSP:
`display_function` spells `params ` (hover, symbols, signature label); signature help clamps the active
parameter to the `params` slot for any later argument. Fuzz seeds `tests/fuzz/regressions/params-*.cx`
(replayed by every `fuzz-replay-*` stage). Manual ch11 notes the contextual keyword + generic form.

### R5.9a
F1 core (branch r5-9a-fmt-core, D842). `stdlib/std/fmt.cx`: `interface Writer { type Error; write }` (D964), `ref struct
Buffer impl Writer` over caller storage (`over` / `len` / `capacity` / `clear` / `as_bytes`, `write` whole or
nothing), enum `FormatOverflow { full }`, handler steps `fmt_begin` / `fmt_literal` / `fmt_text` / `fmt_bool` /
`fmt_char` / `fmt_unsigned` / `fmt_signed` (bool result) + `fmt_finish(steps: Slice<bool>) fails FormatOverflow` (lowering builds the R5.8a pack; no `params` in std: tools/fmt-cx cannot parse it yet)
(rolls back on overflow). Digits written backwards into a 64-byte stack scratch.
Parser: hole `,align:format` text kept on the join (`link_name`, range in `field_indices`); E0901 moved to
`concatenate_text` (no handler target, D600). Checker `interpolation_handler` (top of `expression_value`):
`recv.try_write($"..")` (dotted Call or MethodCall, receiver = path, type `std.fmt.Buffer`) becomes
`recv.fmt_finish(recv.fmt_begin(), step..)` with `operands_first` (steps run before the receiver borrow, D608);
holes checked once and marked `Expr::prechecked`; `hole_format` = D614 checks (E0125). Signed holes pass
their bit width so `X` / `x` / `B` print two's complement of the type (checked `as` cannot reinterpret).
Hole reading the buffer (`{buf.len()}`) = E0202 for free (step call holds `&mut buf`).

Tests: `test_fmt_buffer_interpolation` (all hole kinds, alignment, overflow rollback + both holes ran,
Counting 0 allocations, `&mut Buffer` param receiver, plain literal, Writer.write, i64::MIN; O0 + O2),
`test_fmt_int_vectors` (`tests/vectors/fmt_int.json`: 1343 .NET 10 invariant `String.Format` cases, i8..u64 x
17 holes, `scripts/gen_fmt_int_vectors.ps1`; O0 + O2), `test_fmt_rejects` (E0125 x7, E0901 floats x2, E0102
D603, E0202, E0901 no target). Manual ch3 "Formatting into a `Buffer`" + ch13 E0125; spec section 10 line.

Left (debt R5.9a): generic `w.write($"..")` Writer sink handler; 128-bit holes; perf A/B vs hand loop.

### R5.10a
`std::hash` (branch r5-10a, D962, D-C269). `stdlib/std/hash.cx`: `interface Hash { hash(self, &mut SipHash13) }`,
`interface Hasher { write, finish }`, `struct SipHash13 impl Hasher` (`new` / `with_keys(k0, k1)` / `write` /
`finish` (state kept) / `write_u8..u64` / `write_usize` / `write_str`), free `hash_one<T: Hash>(k0, k1, &v)`
(Rust `BuildHasher::hash_one`). Streaming core = Rust `sip.rs` shape: tail word + `short_write` for integers,
whole 8-byte words compressed straight from the slice. Conformances: `u8 u16 u32 u64 usize i8 i16 i32 i64 isize
bool char impl Hash;` statements in `std::hash` (spec section 11 coherence). Signed -> unsigned via private
`twos` (checked `as` cannot reinterpret; friction-log 2026-11-24 R5.10a). Standard mapping (std-standards rule
1): SipHash paper (Aumasson + Bernstein 2012) section 2, c = 1 / d = 3 variant, 64-bit output, 128-bit key as
two little-endian u64 halves; no deviation in the function itself.

Tests: `test_siphash13_vectors` (all 64 SipHash-1-3 vectors of `tests/vectors/siphash.json`, from Rust core
`sip.rs` and checked against a Python model of the paper by `scripts/gen_siphash_vectors.py`, which also
checks the 64 SipHash-2-4 reference vectors; byte-at-a-time stream, mixed `write_u*` split, signed = unsigned
bytes, key sensitivity, bool / char, `write_str` boundary; O0 + O2), `test_hash_struct_conformance` (user
struct field by field through `T: Hash`; missing conformance = E0414). Manual ch19 "Hashing: `std::hash`";
spec section 10 line; `hash_one` doc example runs in doc-examples-std.

Perf (no gate; C reference = paper-shaped one-shot `sip13`, clang -O2 freestanding, same checksum; best of 5
paired, wall, shared host): 2e7 `hash_one` of a u64 key 0.125 s vs C 0.122 s (1.02x); 2e5 x 1 KiB buffers
0.037 s vs 0.036 s (1.02x). Whole words load through `word_le` (a byte loop LLVM folds to one load); a
hand-written 8-term `|` expression measured 1.29x / 1.10x.

Left (debt R5.10a): `StringView` / `Slice<u8>` / `String` / raw pointer conformances (std cannot conform
compound built-ins, R5c.1); `fn hash<H: Hasher>` (generic interface methods);
O2 Linux + fuzz not run (FAST MODE).

### R5.10b
Slice 1 (branch r5-10b, D962, D963, D-C287). `stdlib/std/collection/hash_map.cx` = leaf module
`std::collection::hash_map` re-exported by the `std::collection` facade (`Map`, `KeyValue`, `MapIter`,
`Keys`, `Values`). The leaf is not named `map.cx`: on a case-insensitive file system
`std::collection::Map` then resolves to that file (E0112), so leaf files must not share a name with a
facade item (D-C287).

Layout + policy: `ctrl: u8*` (one byte per slot: `EMPTY` 0x80, `DELETED` 0xfe, full = 7-bit tag
`hash & 0x7f`) and `slots: KeyValue<K, V>*`, two blocks from the map's `AllocRef`; slot count 0 or a
power of two >= 8; linear probe from `hash >> 7`, key compared only on a tag match; load limit
`room - room / 8` counting tombstones; an insert at the limit rebuilds (at least double, or the same
size when tombstones are most of the load: `needed <= limit / 2`); a rebuild rehashes every key into
fresh blocks and frees the old ones (failure -> map unchanged); `remove` writes `EMPTY` when the next
slot is empty, else a tombstone. Hash = `hash::hash_one(k0, k1, &key)` (SipHash-1-3); `Map.new()` /
`using(a)` use a fixed key (D962, debt row), `with_seed(k0, k1)` picks one.

API: `new` / `using` / `with_seed` / `len` / `is_empty` / `capacity` / `allocator` / `get` / `get_mut` /
`contains_key` / `insert(k, v): V?` / `try_insert(k, v) fails AllocError` / `get_or_insert(k, v): &mut V`
/ `remove(&k): V?` / `reserve` / `try_reserve` / `clear` / `iter` / `keys` / `values`; `for (kv in map)`
goes through `iter()` (L1 protocol); items are `&KeyValue<K, V>` / `&K` / `&V` borrowing the map.
Deviation (std cannot express, friction-log 2026-11-24 R5.10b): a generic `V? fails E` result is
E9000, so `try_insert` drops the old value and there is no `try_get_or_insert`; fallible callers use
`try_reserve(1)` first (then `insert` / `get_or_insert` cannot allocate).

Tests: `test_std_map` (basic API; 20000 seeded random ops on a user-struct key vs a direct-indexed
model; value drop log: replace / remove / clear / map drop each once; `try_insert` under `Failing` at
every request k < 12 leaves the map unchanged, `Counting` no leak; O0 + O2; E0202 for a live `get` /
`for` loan + insert / clear, E0414 for a key without `Hash`). Manual ch19 "Hash maps: `Map`"
(doctested). Perf: not measured in slice 1 (no gate on the bar line; bench project = R5.10c).

Slice 2 (branch r5-10b2, D963, D-C290). First the R5.10c review nits: `Set.insert` = one
`Map.insert` (its `null` result says "new"), `Set.try_insert` = one `Map.entry` probe,
`Set.intersection` walks the smaller set. SWAR probe: the control block is 8-aligned; `find` loads
one `u64` per aligned group, matches the tag in all 8 bytes (`(x - 0x01..) & !x & 0x80..`, false
positives only on full bytes, so keys are compared), stops at a group with an `EMPTY` byte
(`EMPTY` = 0x80 has bit 6 clear, `DELETED` = 0xfe set), and steps triangularly over groups.
`free_slot` / `rebuild` share `free_in`; `remove` writes `EMPTY` when the slot's group already has
an `EMPTY` byte, else a tombstone (an 8-slot table never gets one; `test_std_map_hardening` now
builds its tombstone with 28 keys in 4 groups). Lowest match byte = isolate the low bit and
multiply by `0x0001020304050607` (spec `trailing_zeros` / `from_le` missing, H7.1, friction-log).

API added: `entry(k): Entry` (one probe; `is_occupied` / `is_vacant` / `or_insert` /
`try_or_insert` / `or_insert_with` / `get_mut` / `and_modify` / `insert` / `remove`), `retain(f)`
(`Fn(&K, &mut V): bool`, never allocates), `iter_mut()` (items `KeyValueMut { key: &K, value: &mut
V }`), `values_mut()`. Deviations (friction-log 2026-11-24 R5.10b s2, D-C290): entry methods take
`&mut self`, `and_modify` returns nothing (no chain), `iter_mut` items cannot read `kv.key`, and a
`for` over `values_mut()` needs a named iterator moved in. Tests: `test_std_map_entry` (word
count, lazy `or_insert_with`, entry insert / remove, `retain` + `iter_mut` / `values_mut`, 3000
ops on a constant-hash key vs a model (one run across groups + tombstones), value drop log,
`try_or_insert` Failing sweep k < 12 + Counting no leak, O0 + O2, E0202 for a live entry). Manual
ch19 "Hash maps" entry example (doctested). Perf: no A/B (FAST MODE; bench = slice 3).

Slice 3 (branch r5-10b3, D-C291). First the r5-10b2 review soundness finding: `Entry.try_fill`
took the key out of `wanted` before `try_add` grew the table, so after a failed `try_or_insert` the
entry was vacant with no key and a later `or_insert` / `insert` / `or_insert_with` returned an unset
slot (`test_std_map_entry_after_failed_fill`, P0006 on the old code). Now `try_fill` reserves first
and only then takes the key; `Entry.stored` asserts the entry is occupied. Other entry methods never
take then fail.

API added: `Map.drain(): MapDrain` / `Set.drain(): SetDrain` (owned `KeyValue` / `T` items in slot
order; each taken slot becomes `EMPTY`; the drain's `drop fn` runs `clear`, so the collection is
empty even when the loop stops early; blocks kept), `Map.extend(other: Map)` / `try_extend` and
`Set.extend` / `try_extend` (D-C291: `try_reserve(other.len())` first, then infallible `insert`s, so
failure leaves the map unchanged). Tests: `test_std_map_drain_extend` (owned drain, early-stopped
drain drop log, reuse after drain, extend overlap + later value wins, Set drain / extend, try_extend
Failing at request k < 6 unchanged + Counting no leak, O0 + O2, E0202 live drain). Manual ch19
drain / extend example (doctested).

Bench (P1 + P6 small rows): `scripts/bench_collections.py` + twins in `benchmarks/collections/map/`
(Crux, Rust std `HashMap` + hashbrown 0.15 pinned by `Cargo.lock`, C++ `std::unordered_map` via
clang++ + MSVC STL); u64 keys, n = 8 / 64 / 10^3 / 10^5 / 10^6, interleaved, median of 5. Numbers +
named cause in `docs/PERFORMANCE.md` "R5.10b: Map / Set vs Rust + C++": parity with Rust std (same
SipHash-1-3) on insert, 1.2-1.4x on hits, 1.3-1.4x on remove; 3-6x behind hashbrown, whose
foldhash costs ~1 ns where SipHash-1-3 costs ~5 ns. Not a gate (bar: a miss = named cause + ROADMAP
row). absl not on the host (never installed): noted by the script.

Left (slice 4, debt R5.10b s3): fast default hasher option (foldhash-class, D962 revisit) + rerun;
P2 O2 codegen, P3 allocations, P4 bytes / entry, C1 code size rows; n = 0 / 1 rows, 32 B / String
keys, 10^7; absl twin (fetch to bench-ref); Set rows beyond insert / contains; X3 LSP row, X4 natvis /
lldb / gdb views, X5 names test; `extend` from any iterator (needs an `Item` bound); SIMD groups at
H7; `char` keys (no `ops::Eq`); Linux + ASan + fuzz (FAST MODE).

D774 carry (branch r5c-1, D-C293). Lane A's D774 split rule made `Map` stop building (E0204 x3):
a `from self.field` result on an exclusive field is now a disjoint split at the caller, so it must
be a split at the impl. `MapIterMut.next` moves `slots` out, `split_at_mut` to the next full slot,
`split_first_mut`, restores the rest (`slots` now views `at..room`; `kv_parts` turns the split
`&mut KeyValue` into `KeyValueMut`); `ValuesMut.next` = `move kv.value` of `inner.next()`. Items
of different calls may now live at once (two live items written). `Entry` results cannot be a
split (two calls name one slot), so they borrow the entry (`from self`, below).
- D-C293 (r5c-1 builder) `Entry` results (`or_insert` / `try_or_insert` / `or_insert_with` /
  `get_mut`) borrow the entry (`from self`), not the map (`from self.map`): under D774 a `from
  self.map` result would be a disjoint split, so two results of one entry would alias one slot
  (unsound). `*m.entry(k).or_insert(0) += 1` still works in one statement; keeping the result past
  it needs a named entry (`var e = m.entry(k); let v = e.or_insert(0);`), else E0204 "a retained
  reference cannot borrow a temporary receiver". Alt: consuming `or_insert(self: Entry)` returning
  the map's loan (Rust), once a by-value ref struct is an exclusive input (ROADMAP R5.10 carry).
  Test `test_std_map_split_items` (O0 + O2: two live `iter_mut` items, three live `values_mut`
  items, named entry result; rejects: two live entry results E0202, temporary entry result E0204,
  map read while an item lives E0202 x2).

### R5.10c
Slice 1 (branch r5-10c, D-C289). First the R5.10b review shoulds: `Map.rebuild` computes both layouts
before allocating (a slot-layout overflow left the control block live), `Map.try_reserve` compares
`tombs <= limit - needed` instead of summing (near-MAX overflow trap); `test_std_map_hardening` (fake
allocator under `Counting`, tombstones + near-MAX request, key drop log) fails on the old code.

`stdlib/std/collection/hash_set.cx` = leaf `std::collection::hash_set` re-exported by the facade (`Set`,
`SetIter`, `Intersection`, `Difference`). `Set<T: Hash + Eq> { map: Map<T, Present> }`; `Map` gains
`get_entry` (Rust `get_key_value`) and `remove_entry` for `Set.get` / `Set.take`. API: `new` / `using` /
`with_seed` / `len` / `is_empty` / `capacity` / `allocator` / `contains` / `get` / `insert(v): bool` /
`try_insert(v): bool fails AllocError` (contains, then `try_reserve(1)`, then an insert that cannot
allocate) / `remove(&v): bool` / `take(&v): T?` / `reserve` / `try_reserve` / `clear` / `iter` (for-in) /
`is_subset` / `is_superset` / `is_disjoint` / `intersection` / `difference`.

Tests: `test_std_set` (basic API + set ops; 20000 seeded random ops vs a bool model; drop log for
duplicate insert / remove / take / clear / set drop; `try_insert` under `Failing` at every request
k < 12 leaves the set unchanged, `Counting` no leak; O0 + O2; E0202 live `get` / `for` + mutation,
E0414 value without `Hash`). Manual ch19 "Hash sets: `Set`" (doctested).

Left (slice 2 = R5.10b slice 2 + these): a bench_collections.py script + Rust / C++ twin projects
(P1-P6 vs hashbrown / absl / `std::unordered_map`, Map and Set rows, C1 code size); owned `union` /
`intersection` / `symmetric_difference` sets + `union` iterator (needs `Clone` / a chain adapter);
`retain` / `drain` / `extend`; X3 LSP + X4 debugger views for `Set`.
