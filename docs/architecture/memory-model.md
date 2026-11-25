# H4 memory model, atomics, statics (H4.0 gate doc)

Spec: `docs/Crux_Language_Spec.md` section 12 "Memory model gate" + "Atomics, memory model and statics" rules 1-9,
section 4 `static` (line 115). Roadmap: `ROADMAP.md` `## H4`. Threads on top: docs/architecture/concurrency.md (R8.0).

## Problem

- Gate (section 12) wants orderings, ops + widths, happens-before, publication, join/exit edges, C interop before
  threads. Rules 1-9 fix the shape; open: lock-free table per profile, exact marker inference, generic markers,
  lowering route, static emission, litmus method.
- Today: `InteriorMut<T>` landed GE.1b (`stdlib/std/memory/core.cx:85`; trait bits `src/crux.hpp:369-372`;
  no noalias / readonly `src/lowering/abi.cpp:98-100`). `impl unsafe Share/Transfer` = E0901
  (`src/checker.cpp:14586-14591`, `src/checker.cpp:15101-15106`). `static` not reserved (`src/parser.cpp:19-25`).
  E0860-E0863 only in spec section 19, absent from `src/diagnostic_index.inc`. No atomic LLVM calls
  (`src/codegen/llvm_api.def:208` = LLVMSetVolatile only). CPU fixed `"x86-64"` (`src/codegen/emit.cpp:214`) -> no cx16.

## Approach

### A. Model (rule 1)
- C11 / C++20 as LLVM implements it: relaxed -> monotonic, acquire, release, acq_rel, seq_cst. No consume.
  Plain ops = seq_cst.
- Happens-before: release store / RMW -> acquire load reading it (C++20 release sequences); fence pairs
  (`fence(.release)`; relaxed store ... relaxed load; `fence(.acquire)`); seq_cst total order. R8 adds
  spawn -> child start, child end -> join return, unlock -> lock, send -> recv.
- Data race = UB; safe code cannot reach it (Share / Transfer + borrows). Unsafe-only UB: mixed-size access
  (overlapping atomics of different width / partial), concurrent atomic + non-atomic access to one location,
  atomic op on a misaligned pointer.
- Publication: statics are constant-initialized image data -> visible to every thread, no edge needed.
- Volatile is not atomic (rule 9): MMIO = volatile, cross-context sync = atomics + fences.

### B. `Atomic<T>` (rules 2-4)
- T: bool (i8 0/1), u8-u64, i8-i64, usize, isize, `T*`, `T*?`, u128/i128 where the table says so. Pointer atomics:
  load / store / swap / CAS only (no fetch arithmetic, provenance; D-H4.5). bool: no add / sub / min / max.
- Ops per rule 4 + `new` (const), `into_inner`, `get_mut(self: &mut Self): &mut T` (exclusive), `as_ptr(self: &Self): T*`
  (C handoff; deref unsafe), `is_lock_free()` constant. `compare_exchange` `fails T` = current value.
- Lowering: compiler-provided methods (table next to `src/memory_ops.hpp:18-39`, same LSP detail route), not std
  bodies: order must be constant at the call (E0861) and O0 emits one instruction, no switch (D-H4.3).
- E0861: load with release / acq_rel; store with acquire / acq_rel; CAS failure order release / acq_rel; fence relaxed;
  non-constant order.
- Sink: atomic load / store / rmw / cmpxchg / fence beside `src/lowering/sink.hpp:122-126`; LLVM sink beside
  `src/codegen/llvm_sink.cpp:1017-1035` (+ LLVMSetOrdering, LLVMBuildAtomicRMW, LLVMBuildAtomicCmpXchg, LLVMSetWeak,
  LLVMBuildFence in `src/codegen/llvm_api.def`); `src/lowering/text_sink.cpp` mirrors.

| T | windows-x64 | linux-x64 | windows / linux / macos arm64 (IR-only now) |
| --- | --- | --- | --- |
| bool, 8-64-bit ints, usize / isize, pointers | lock-free | lock-free | lock-free |
| u128 / i128 | E0860 until H5.2 baseline gets cx16 (D-H4.4) | E0860 unless cpu >= x86-64-v2 (H5.2) | lock-free (LDXP/STXP; LSE2 cpu -> LDP/STP) |

- macos-x64 = linux-x64 row. No outline atomics on aarch64 (no libgcc `__aarch64_*` dependency, D-H4.8); LSE via H5.2 cpu.
- x86-64 128-bit load = `lock cmpxchg16b` (writes) -> atomics must sit in writable memory (section F places them).
- E0860 text names target + missing feature: "u128 atomics on linux-x64 need cx16 (cpu = \"x86-64-v2\")".

### C. Fences, signals, ISRs (rule 5)
- `fence(order)` -> LLVM fence; `compiler_fence(order)` -> single-thread fence (no instruction).
- `std::atomic`: no OS import, no allocation -> legal in signal handlers + `extern interrupt fn`. Manual: a handler
  touches only lock-free atomic statics + compiler_fence; a Mutex in a handler deadlocks.

### D. C `_Atomic` interop (rule 3)
- Layout = T, align raised to size = C `_Atomic T` (lock-free). `src/bind_c/`: `_Atomic T` -> `Atomic<T>`;
  non-lock-free `_Atomic` (struct, long double) and `atomic_flag` (impl-defined size) -> E0860 at import (D-H4.10).
- `extern C var flag: Atomic<u32>` allowed. Same instruction mapping as clang / MSVC (x86 seq_cst store = xchg,
  aarch64 ldar / stlr) -> C and Crux may race-free share one object.

### E. InteriorMut / Share / Transfer (rules 6-7)
- Scalars, bool, floats, fn pointers, payload-free enums: Share + Transfer. Raw pointers (`T*`, `const T*`, `T*?`): neither.
- `InteriorMut<T>`: neither (spec rule 7 as written, D-H4.1). `Cell<T>` -> neither (`stdlib/std/cell.cx:12`).
  `Shared<T>` / `Weak<T>` hold raw pointers -> neither (`stdlib/std/shared.cx:40`), correct for non-atomic counts.
- `&T`: Share iff T Share; Transfer iff T Share. `&mut T`: Share iff T Share; Transfer iff T Transfer.
  `Slice<T>` as `&T`, `SliceMut<T>` as `&mut T`.
- `own T`, arrays, optionals, results, struct fields, enum payloads (private too), generic instances after
  substitution: all-of. Closures = struct of captures (rules above). Interface refs / `own Fn..`: neither in H4.
- Override: `impl unsafe Share` / `impl unsafe Transfer` (list or statement) + `///` invariant comment (E0863 without).
  List form = every instance. Conditional = statement with bounds in the type's own module (marker-only exception to
  E0415): `Mutex<T: Transfer> impl unsafe Share;` (D-H4.2). `Atomic<T>`: unconditional `impl unsafe Share, Transfer`.
- Bounds `T: Share` / `T: Transfer` hold structurally (like `Plain`); failure = E0863 with field path
  ("Job.counter: Cell<i32> holds InteriorMut").
- Code: `share` / `transfer` bits beside `interior` (`src/crux.hpp:371-372`), computed in `settle_traits`
  (`src/checker.cpp:1391-1405`) + traits fixpoint (`src/checker.cpp:15486-15530`), published in `interface_text`
  (`src/checker.cpp:16123`). The GE.1b noalias rule is unchanged.

### F. Statics (rule 8)
- `[pub] static NAME: T = const_expr;` module scope, not generic. `static` joins reserved words (corpus scan for
  identifiers named `static`).
- E0862: T not Share, initializer not constant, or `NAME = v` (hint: mutate through T's API). Constant = literals,
  const items, aggregates of constants, compiler-known constructors `Atomic.new`, `InteriorMut.new` (std only); R8 adds
  `Mutex.new`, `Once.new`, `MainThread.new` until `const fn` (D-H4.6).
- T a ref struct (StringView, CStr, WStr, user `ref struct`): E0207, a static holds no loans (D786; a literal
  view in a static waits for a static-text form).
- T with a destructor: allowed, never dropped (Rust; D-H4.7). `&NAME` loans never expire inside a function; returning
  `&NAME` = E0204 until a `from static` contract exists.
- Emission (`src/lowering/module.cpp`, `src/codegen/cgu.cpp`): one LLVM global in the defining module's CGU; no
  InteriorMut -> `constant` (.rodata), else writable (.data / .bss when zero). Other CGUs: external hidden declaration
  (P1c D34 route). Private -> internal. `@layout::align`, `@link::` directives (as H6.2 lands them) apply.
- Interface text: name + type, not initializer -> editing an initializer rebuilds only the defining module.
- Gate: no `.init_array` / `.CRT$XC*` entries in non-sanitizer builds (sanitizer ctors `src/codegen/emit.cpp:99` excluded).

### G. Litmus plan (H4.4)
- Harness: C twin (new tests/interop_twins/test_litmus.py + C driver) starts 2-4 threads (pthread / CreateThread),
  spin barrier per round, calls Crux `export C fn` litmus bodies; 10^6 rounds; outcome histogram.
- Forbidden = 0: MP (rel / acq), SB (seq_cst), LB (rel / acq), CoRR (relaxed), IRIW (seq_cst).
- Sensitivity control: SB with rel / acq must show r1 = r2 = 0 at least once on x86-64, else "harness blind" fail.
- aarch64: IR + object checks now; run rows open until an ARM host. R8.2 reruns on Crux threads.

## Format bumps, security
- `interface_text` gains `share=` / `transfer=` per type + static items -> deep interface hashes change -> old slots
  miss; no `crux-cache-5` bump (`src/noop.cpp:141`). Capabilities JSON (`src/main.cpp:209`): additive per-target
  `atomic_lock_free` byte sizes. No lock / manifest change.
- Spec security list has no H4 point (no untrusted parsing). H4.6 = soundness review (high), extends H2's unsafe
  boundary: E0863 bypass hunt (generic instance, enum payload, alias, C struct with pointer fields, closure capture),
  static placement, order validation.

## File map
- Checker: `src/checker.cpp` (markers, E0863, statics, E0860-E0862), `src/crux.hpp`, `src/parser.cpp`, `src/diagnostic_index.inc`.
- Lowering / codegen: `src/memory_ops.hpp` (op table), `src/lowering/sink.hpp`, `src/lowering/builder.cpp`,
  `src/lowering/text_sink.cpp`, `src/codegen/llvm_sink.cpp`, `src/codegen/llvm_api.def`, `src/lowering/module.cpp`.
- Std: new stdlib/std/atomic.cx (`Atomic`, `MemoryOrder`, `fence`, `compiler_fence`); `stdlib/std/cell.cx` doc line.
- Docs: spec section 12 amendment (D-H4.2 statement, compiler-provided ops, placement), new
  docs/manual/21-atomics-statics.md, `docs/manual/15-interior-mutability.md` pointer.
- Tests: `tests/test_compiler.py` (rejection / IR), `tests/interop_twins/` (C twin, litmus).

## Steps
- H4.0 [O] This doc. Check: lead review; spec amendment list agreed.
- H4.1 [O] Share / Transfer inference, `impl unsafe` + `///` (E0863), conditional statement, structural bounds,
  E0860-E0863 index rows, `interface_text`. Check: rejects (Cell not Share, raw-pointer struct, missing `///`,
  Cell in generic instance / enum payload / closure capture); accepts (documented impl, conditional Mutex-shape);
  private Cell field flips the interface hash; GE.1b IR scan test still green.
- H4.2 [O] `Atomic<T>` ops + `_explicit` + `fence` / `compiler_fence`, E0860 / E0861. Check: IR per op x order;
  x86-64 asm (`lock xadd`, xchg seq_cst store, `mfence`); aarch64 IR + object (ldar / stlr / ldaxr / stlxr);
  C `_Atomic` twin, both sides fetch_add one object; E0860 u128 linux-x64; E0861 table.
- H4.3 [O] Statics. Check: multi-module statics; llvm-readobj: no `.init_array` / `.CRT$XC*` (Win + Linux);
  .rodata vs .data placement; P1c cache: initializer edit rebuilds only definer; E0862 tests.
- H4.4 [O] Litmus (section G). Check: forbidden 0 in 10^6 per test; sensitivity control observed.
- H4.5 [S] CI:23 / CI:83 C atomics import note, R8 pointer, manual chapter. Check: doc link + manual fixture tests.
- H4.6 [O] Phase end: soundness review high + gates.

## Verification
Per step checks above; each commit builds + fast tier; full Debug at step end; H4.6 = all gates + reviewer high.

## Decisions (default taken; user may overrule)
- D-H4.1 `InteriorMut` -> neither marker (spec as written). Alt: Rust UnsafeCell (Transfer iff T Transfer) -> Cell
  structs movable to threads, but MainThread then needs an opt-out marker type + spec change.
- D-H4.2 Conditional markers = bounded statement in own module. Alt: implicit "every type argument has the marker"
  (breaks `Atomic<T*>` unless special-cased).
- D-H4.3 Atomic ops compiler-provided. Alt: raw intrinsics + std bodies (order switch at O0).
- D-H4.4 u128 atomics E0860 on x86-64 until H5.2; then windows-x64 baseline cx16 (Win 8.1+ requires it).
  Alt: `+cx16` for windows-x64 now.
- D-H4.5 No pointer fetch arithmetic in H4.
- D-H4.6 Compiler-known constructor list until `const fn`.
- D-H4.7 Static T with destructor allowed, never dropped. Alt: E0862.
- D-H4.8 No outline atomics on aarch64.
- D-H4.9 Litmus via C-twin threads now, Crux threads at R8.2.
- D-H4.10 Non-lock-free `_Atomic` / `atomic_flag` imports -> E0860.
- D856 (H4.1 slice 1) Markers computed on demand (`marker_rule`, like `plain_rule`), not `TypeTraits` bits;
  coinductive on cycles. `unsafe` per list item (`impl unsafe Share, unsafe Transfer`, grammar as is); safe
  `impl Share` = E0863; statement form = E0901 until H4.1b. `interface_text` gains no `share=` line: the
  property is a function of already-hashed inputs (field types incl. private, `conform unsafe` lines, deps'
  deep hashes). `///` = the line directly above the declaration's first token. Alt: TypeTraits bits + explicit
  `share=` text (needs Program in `interface_text`).
- D857 (H4.2 slice 1) Ops = checker rewrite to `Expr::PointerMethod` `atomic.<op>` (receiver -> `&Atomic<T>`,
  orders folded into `link_name`, order args dropped); `MemoryOrder` lives in std::atomic (std already has a
  comparison `Ordering`); an order is constant only as a case written at the call (a `const` naming one = E0861
  until `const` folding of enum values); `bool` atomics work on the i8 byte (zext / trunc); x86-64 seq_cst
  `fence` = `lock or $0, (%rsp)` (LLVM generic tuning, a full barrier like `mfence`; clang C does the same);
  u128 on windows-x64 also E0860 until H5.2 (D-H4.4). Alt: std bodies over raw intrinsics (D-H4.3 alt).
- D858 (H4.1b) Conditional marker head names every type parameter by its declared name, in order
  (`Mutex<T: Transfer>`; a plain `Wrap<T>` head = every instance), bounds `Share` / `Transfer` only;
  an unmet head bound = no marker (no fallback to the fields, like an explicit impl); one opt-in per
  (type, marker) across list + statement (E0418); a bounded head on any other interface = E0102.
  Generic bodies check parametric instances on substituted fields (no "depends on a type parameter").
  Alt: fresh head names (Rust `impl<T>`) -> `Wrap<i32>` reads as one instance; fallback to fields.
- D859 (H4.1b lead call) Keep the `ArrayList<T: Share/Transfer>` opt-ins (String / Path / ... gain both markers)
  although `AllocRef.shared` (non-atomic Shared count) makes them unsound for shared-allocator lists; no API
  consumes Transfer yet. R8.1 first commit closes it before spawn lands: split AllocRef (heap-only vs shared)
  or allocator param on ArrayList; fallback = drop the opt-ins. Alt (A): drop opt-ins now, std loses markers.
- D860 (R8.1, closes D859) Fallback taken: `AllocRef` = neither (zero-sized `thread_bound: u8*[0]` field), ArrayList
  opt-ins dropped -> `ArrayList` / `String` / `OsString` / `CString` / `WString` / `Path` / `DirEntry` /
  `BufWriter` / `Map` lose both markers. Why: split needs an allocator type param on every container (no default
  type params -> every `ArrayList<T>` spelling changes) and shared stays unsound without an atomic count. Re-gain
  path: R8.6 `AtomicShared` -> `AllocRef.shared` over an atomic count with `A: Share + Transfer` -> AllocRef both
  -> restore the two statements. Alt: allocator type param (`ArrayList<T, A>`) once default type params exist.
  Done (R8 carry): `AllocRef.shared<A: Allocator + Share + Transfer>(AtomicShared<A>)`, `thread_bound` gone,
  ArrayList opt-ins back; `AtomicShared` / `AtomicWeak` moved to `std::sync::atomic_shared` (re-exported by
  `std::sync`; alloc_ref -> sync -> sys -> collection was an import cycle); `testing::Failing` / `Counting`
  count in relaxed `Atomic<usize>` (both when `A` is).
- D865 (H4.2b) `Atomic.is_lock_free(&self): bool` = std method returning `true` (a non-lock-free instance is
  E0860 where formed, so the answer never varies). Alt: compiler-provided associated const / `const fn`
  (`Atomic<T>.IS_LOCK_FREE`) once `const fn` lands (D-H4.6).
- D866 (H4.2b, superseded by D889) `Atomic<T*?>` = E0860 with a hint (`use Atomic<T*> with null`): `T*?` is a 16-byte {tag, ptr}
  pair in memory (null niche only at the C boundary, R6a.7), so no one-word atomic fits. Re-gain path: null-niche
  storage layout for `T*?` (ROADMAP row), then `Atomic<T*?>` = ptr ops + select at the op. Alt: compiler-special
  `Atomic<T*?>` storage (one word, convert per op) without touching the general `T*?` layout.
- D867 (H4.2b) `import std::atomic::fence;` / `compiler_fence` = an import hook (modules.cpp `symbol`: the
  fence names of `std.atomic` bind with no declaration; checker `atomic_fence` takes the bare call). Lane C's
  `@runtime::builtin` bodiless std declarations (D-C296) were not on main yet; once they land, declare both
  fences that way in std/atomic.cx and drop the hook. Alt: wait for D-C296.
- D886 (H4.4) Litmus run limits: each test stops at 10^6 rounds, 10 s (`CRUX_LITMUS_MS`) or the stop file
  (`CRUX_LITMUS_STOP`, default `<work>/STOP`), whichever comes first, and passes with >= 20000 rounds when
  stopped early (a loaded host still runs, the forbidden check covers what ran). O0 runs a tenth of the
  rounds; the sensitivity control is required on x86-64 native runs only (not under TSan). Cells are
  `static Atomic<u32>` read by `export C fn` bodies; per-thread jitter (0-7 spins, varies per round) shifts
  the start skew. Alt: fixed 10^6 with no time limit, litmus7-style batched arrays.
- D887 (H4.5) `_Atomic` import stays a note: spec section 14 says C atomics are `Atomic<T>`, manual 22
  documents the shared layout + `as_ptr()` route, and `crux bind-c` keeps `_Atomic` declarations in its
  "not bound" list (unchanged). The mapping (`clang_Type_getValueType`, `import std::atomic::Atomic`,
  D-H4.10 E0860 for non-lock-free) goes to the R6a bind-c work: lane A owns bind-c now (r6a-9e3). Alt:
  map it here.
- D888 (H4.6) litmus SB rel / acq control stays in the `fast` label: a blind run reruns the whole
  program up to 2 times (every check again, forbidden outcomes included); still blind on a host with
  < 2 CPUs -> skip with a printed message, else fail. Moving the test off `fast` would drop the only
  per-commit real-thread atomics check. Alt: label `full` only, or a fixed retry count without skip.
- D889 (H4.2c) `T*?`, `(const T*)?` and `(extern C fn ..)?` are one pointer word with a null niche
  everywhere (locals, fields, arrays, statics, generics): None = null, Some = the address (`T*` / a C
  code pointer is never null by type). Lowered as an SSA `ptr` (not a memory aggregate); `if let` / `??`
  / `== null` test `!= null`. `Atomic<T*?>` = pointer-word atomics (load / store / swap /
  compare_exchange; no fetch ops, D-H4.5) and matches C `_Atomic(T *)`; a `T*?` field is C-compatible
  (E0609 lifted). A native `(fn(..))?` stays a tagged {i1, ptr} (Crux fn values are not promised
  non-null at the ABI). The debugger shows a niche optional as its raw pointer. Alt: niche only in
  `c struct` / `Atomic` storage, convert per access (D866 alt; two layouts for one type).
- D890 (H4.2c) bind-c maps a C pointer / fn-pointer field (and a field array's elements) as nullable
  (`T*?`, `(extern C fn ..)?`, `cb?`, `(T*?)[N]`), except a `_Nonnull` field, which stays `T*`;
  typedef targets stay bare (nullability added at the use). Signatures keep D-C251 (all nullable,
  `_Nonnull` not trusted yet). Alt: trust `_Nonnull` in signatures too (unsound if the header lies,
  same as fields; revisit with the manifest overlay).

## H4.6 phase end
- Gates on the final tip: G1 build, G8 check-cpp, G2 fast ctest, G7 perf gate (Windows); Linux (WSL
  mirror) by hand with `CRUX_INTERNAL_RECHECK_INSTANCES=1`: ctest `litmus` (C twin + Crux threads +
  TSan part), `sanitize-thread`, `c-atomic-twins`, test_compiler std sync / channel / thread rows.
  Hello world `--release` 156672 B (unchanged vs h4-4).
- h4-4 review nits fixed: litmus C driver releases + joins started workers when a thread fails to
  start (hook `CRUX_LITMUS_FAIL_THREAD`, part 1b; old driver hangs); blind control rerun / 1-CPU skip
  (D888); stop path escapes quote / CR / LF in the Crux literal; `--icf=none` only when a sanitizer
  runtime is linked (llvm-smoke). Debt BUG fixed: a `&mut T` capture passed to a `&mut T` parameter
  reborrows exclusively (checker `passes_mutably`; other callee shapes = debt row).
- Security review (spec security list, H4 scope): no network protocol, no persistence / file format
  change (interface text gains share / transfer per type; cache keys change, no `crux-cache` bump,
  section "Format bumps, security"), no untrusted-input parsing: atomics, statics, litmus and the TSan
  runtime twins read only compiler-trusted source + toolchain archives. The only env inputs
  (`CRUX_LITMUS_*`) are test-only, read by the test driver. Nothing to bound -> no mitigation tests.
  Soundness (E0863 bypass hunt, static placement, order validation) = the phase-end reviewer (high).
- Left: aarch64 litmus rows, bind-c `_Atomic` mapping (lane A), `Scope.start` with `R = void` (debt
  rows); H4.2c null-niche `T*?` stays open.

## H4.2c implementation notes
- `Type::null_niche()` (crux.hpp) = Optional of Pointer / ConstPointer / C fn pointer. Layout {8, 8}
  in `layout_step` and `measure_layout` (--emit-layout, nominal records); lowering: niche optionals are
  non-memory scalars (types.cpp `ptr`, expressions.cpp `optional_present` / `optional_payload` /
  `optional_none` / `optional_pointer`, if-let in statements.cpp), no drop, C ABI passes the word
  as-is (c_abi.cpp), SysV classifies it as an INTEGER pointer leaf; a static `= null` is all zero.
- `Atomic<T*?>`: lock-free like `Atomic<T*>`; `atomic_operation` loads memory-typed operands. LSP lists
  the pointer table for it.
- bind-c: `Use::Field` = struct field (nullable), new `Use::Alias` = typedef target (bare); D890.
- Tests: test_compiler `test_optional_pointer_null_niche_run` (RECHECK_INSTANCES, O0 + O2), atomic IR
  shapes, E0609 / E0860 rows moved; c-callback-twins Hook (layout vs clang, NULL both ways, by pointer
  and by value); c-atomic-twins `_Atomic(int32_t *)` share; bind-c goldens + NULL-terminated list walk.
- h4-6 nits: closure capture `passes_mutably` resolves a shadowing closure parameter / outer fn-pointer
  binding by its type (`$param.` / `$outer.` callee keys; a body-local alias = unknown = not mutating);
  litmus blind rerun reports the final run; llvm-smoke asserts `--icf=none` iff a runtime is linked.
- Left: WSL / SysV leg of the twins by hand (debt row); debugger formatter for niche optionals.

## H4.4 / H4.5 implementation notes
- H4.4: ctest `litmus` (tests/interop_twins/test_litmus.py, labels fast / interop / threads). One Crux
  module of `export C fn` bodies over `static` X / Y; part 1 = clang-compiled C driver (CreateThread /
  pthread, sense-reversing spin barrier, yield after 4096 spins, outcome histogram of the OR of the bodies'
  shifted read bits), O2 10^6 + O0 10^5 rounds; parts 2 / 3 = the R8.2 slice 2 rerun on Crux threads
  (concurrency.md `## R8.2 implementation notes`). Forbidden codes: MP 1, SB 0, LB 3, CoRR 1, IRIW 5;
  control SB rel / acq code 0 > 0. Windows: ~18 s whole test; sample O2 10^5: SB-rel/acq both-0 ~16%.
  Linux (WSL2) by hand: all three parts pass (TSan part 5 x 10^4 rounds). D886.
- aarch64 rows stay open (no ARM host); x86-64 is TSO, so MP / LB / CoRR / IRIW forbidden outcomes
  check the compiler (reordering, fences), not the hardware.
- H4.5: manual 22 retitled "Atomics and statics" (static items: constant init, `@layout::align`, E0862
  Share + no assignment doctests; sharing an atomic with C; litmus summary), R8 pointer to chapter 23;
  `_Atomic` import note D887.
- Left: none for H4.4 / H4.5 (aarch64 runs, bind-c `_Atomic`: debt rows).

## H4.3 implementation notes
- Code: parser `static` item (reserved word; `thread_local` E0901 until R8, `@link::` E0901 until H6.2) ->
  `GlobalDeclaration::is_static`; checker `static_signature` / `bind_static` (module-scope binding carrying the
  link name `crux_static_<module>$<NAME>`), qualified `m::NAME` in `lookup` (E0111 when private), `static_path`
  (`m::S.x` / `m::S.m()` -> member / method chain on the place), assignment E0862, `static_value` / `static_image`
  (Share, layout, `@layout::align`, byte image, writable = InteriorMut inside); `Partition::statics` +
  `Cgu::statics` (`src/codegen/cgu.cpp`); `Backend::define_statics` / `constant()` external route
  (`src/lowering/types.cpp`); `ModuleBuilder::static_storage` -> `Sink::static_storage` (TextSink, LlvmSink:
  hidden visibility, `LLVMSetGlobalConstant`, `LLVMSetAlignment`).
- Tests: `test_static_atomic_counter_modules` (two modules, one counter, O0 + O2, IR shapes, no
  `llvm.global_ctors`), `test_static_rejections`; registry test: align effective on `static`.
- D-C297: statics are always `hidden` (doc said private -> internal): a unit over 64 KB splits into bucket CGUs
  (D36) that share its private statics. Privacy stays a checker rule (E0111).
- D-C298 (superseded R8.5 D878: struct / array literals and the std lock constructors are constant): aggregate
  initializers (struct / array literals) are E0901 in this slice; scalars, const items,
  `Atomic.new(c)`, `InteriorMut.new(c)`. A call stays the constant evaluator's E0901 until `const fn` (D-H4.6).
- D-C299: the compiler-known constructors match by struct identity (`std.atomic` Atomic, memory-module InteriorMut)
  plus a one-argument `.new`; the argument's image lands at offset 0 (both are laid out like `T`).
- D-C300: storage is a `[size x i8]` byte image (little-endian targets), not a typed initializer: one shape for
  every `T`, empty image -> `zeroinitializer` (.bss when writable). The place is read as `T` through the address.
- D-C301: `@layout::align` on a module `let` / `var` is E0801 (only a `static` has storage to align); the D695
  "(H4.3)" refusal is gone, no layout row is pending.
- Left (hardening-debt.md): fmt-cx / formatter / LSP `static`, `import m::NAME` of a static, object-level
  `.init_array` gate, interface-text cache test, move out of a non-Copy static, destructor statics.

## H4.2 implementation notes
- Code: table `atomic_methods` / `atomic_fences` in `src/memory_ops.hpp`; checker `atomic_method` /
  `atomic_fence` / `atomic_order` (E0861) / `atomic_width` (E0860) beside `c_string_method`
  (`src/checker.cpp`); lowering `Backend::atomic_operation` (`src/lowering/expressions.cpp`); builder
  `atomic_load` / `atomic_store` / `atomic_rmw` / `cmpxchg` / `fence`; Sink + TextSink + LlvmSink mirrors
  (`LLVMSetOrdering`, `LLVMBuildAtomicRMW`, `LLVMBuildAtomicCmpXchg`, `LLVMSetWeak`, `LLVMBuildFence`).
  Std: `stdlib/std/atomic.cx` (`MemoryOrder`, `Atomic<T> impl unsafe Share, unsafe Transfer` over
  `InteriorMut<T>`, `new` / `as_ptr` / `into_inner`). Manual 22.
- Tests: `test_atomic_operations` (run debug + release, IR per op x order, x86-64 objdump `lock xadd` /
  `xchg` / full fence), `test_atomic_rejections` (E0861 table, E0860 f32 / u128 windows / i128 linux-x64,
  E0102 pointer / bool ops); manual 22 doctests.
- H4.2b slice 1 done: aarch64 object check in `test_atomic_operations` (host IR retargeted to
  `aarch64-unknown-linux-gnu`, compiled by the CMake-cached `CRUX_CLANG`, objdump: `ldar` / `stlr` /
  inline `ldaxr`-`stlxr` loop / `dmb ishld`, no `__aarch64_*` outline helpers; skipped without clang);
  `get_mut` / `is_lock_free` std bodies (D865); `T*?` = E0860 with hint (D866); LSP `a.` lists the table's
  ops + `_explicit` forms (MemoryOrder params in detail), `atomic::` lists the fences
  (`features_completion.cpp` `atomic_members`); E0860 at the type mention was already done (H4.2,
  `make_instance`). Tests: `test_atomic_rejections` T*? row, lsp `test_atomic_completion`, manual 22.
- H4.2b slice 2 done: LSP `a.` lists only the ops T has (`atomic_method_allowed`, one rule with checker
  E0102), `_explicit` detail built from the table's parameters / result; aarch64 check = own test
  `test_atomic_aarch64_object` (skipTest with reason); bare `import std::atomic::fence` (D867 import hook,
  test `test_atomic_fence_symbol_import`, manual 22 Fences); ctest `c-atomic-twins`
  (tests/interop_twins/test_c_atomics.py: Crux fetch_add + C `_Atomic` CAS thread on one object, size /
  align pinned; H4.4 litmus twins reuse its `build_and_run`); debugger: tests/debugger/atomics.cx in
  `debug-info-lldb-vars`. Native aarch64 codegen (vendored LLVM X86-only) stays with cross-compilation.
- Left: none (D867 hook -> `@runtime::builtin` decls when D-C296 lands, debt row).

## H4.1 implementation notes
- Code: `marker_rule` / `marker_type` / `bound_failure_tail` beside `plain_rule` (`src/checker.cpp`);
  `register_marker_overrides` runs before `desugar_statements` so every later bound sees the flags
  (`Structure` / `Enumeration` `unsafe_share` / `unsafe_transfer`, instances read `instance_of`); bound
  parse beside `Plain` in `resolve_bounds`; checks at generic calls + `check_instance_bounds`.
- Tests: `test_share_transfer_markers`, `test_impl_unsafe_marker_rules` (`tests/test_compiler.py`); manual 15
  `## Share and Transfer` doctests.
- Std today (slice 1): Share + Transfer = `FormatOverflow`, `OpenOptions`, `File`, `FileKind`, `Metadata`,
  `io::ErrorKind` / `Error` / `Stdin` / `Stdout` / `Stderr` / `Printer`, `Uninit<i32>`, `AllocError`, `Layout`,
  `Heap`, `AllocRef` (neither D860, both again R8 carry), `Ordering`, `path::Style` / `PrefixKind` / `ComponentKind` / `Component` / `Cursor`.
  Neither (correct): `Cell`, `InteriorMut`, `Arena` (Cell inside), `Shared` / `Weak` (raw ptr, non-atomic count).
- H4.1b (D858): parser `bounded_statement_head` -> `ConformanceDecl::statement_generics`;
  `register_marker_overrides` + `marker_needs` set `share_needs` / `transfer_needs` (MarkerNeed bits per
  parameter) beside the flags; `marker_rule` `override_holds` checks instance args; interface_text
  hashes the head's bounds. Std: `ArrayList<T: Share> impl unsafe Share;` + Transfer
  (`stdlib/std/collection.cx`) -> `String`, `OsString`, `CString`, `WString`, `Path`, `DirEntry`,
  `BufWriter<W>` (W both) followed; removed by D860 (AllocRef neither). Audit: no other std raw-pointer owner needs one (no Box / Map / Set;
  `own T` builtin structural; `RawParts` internal, neither; `Block` / `Shared` / `Weak` / `ByShared`
  neither (non-atomic count); `Failing` / `Counting` neither (Cell)). Tests:
  `test_conditional_marker_statement`, `test_marker_interface_hash`; manual 15 conditional doctest.
- Left: (closed by D860: `AllocRef` neither, std buffers neither until an atomic-count AllocRef); RECHECK_INSTANCES
  hash path for conditional heads; marker heads in another unit of a multi-file module.
