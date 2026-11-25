# H2 Raw memory + unsafe

Status: H2.0 design (lane B, 2026-11-21). Spec: `docs/Crux_Language_Spec.md` §15 "Unsafe operations and optimizer
contracts" + "Raw memory" (folded from Systems Hardware amendment §3), §7 "`never` result", §13 "Static assertions and
layout queries" (amendment §0), §14 "C pointer and callback contracts". Roadmap: `ROADMAP.md` `## H2`.
Consumers: Rhift G0 needs H2-1..H2-5 (`C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md` §7 `### H2`), R4-10
(`Plain` bound), std `utf8::view` retype (R2 step 5, D554-D557), R5 allocator core, R6a C interop M3.

## Problem

Crux today has `unsafe fn` + `unsafe { }` (R2 step 5, D556) with exactly two unsafe ops: calling an unsafe fn and
`StringView.from_utf8_unchecked` (`src/checker.cpp:3222`, `:3307`). No pointer types (`Type::Form` has no pointer,
`src/crux.hpp:458`), no `extern C` (`src/parser.cpp:845` -> E0901), no layout queries, no `never`. Std, allocators,
C interop and Rhift's Vulkan / D3D12 layer all need raw memory with a contract the optimizer cannot turn into
surprise UB.

## Approach

Pointers + layout built into the compiler (no user generics needed; Split 2 rule). Every rule from spec §15 is local:
no new analysis pass. Unsafe is a checker property (E0830) + lowering that never emits an attribute it cannot prove.

### Types + representation
- `Type::Form` gains `Pointer` (`T*`) and `ConstPointer` (`const T*`); `element` = pointee. `T*?` = `Optional` over a
  pointer form; spec repr = null (one `ptr`, no tag); H2.1a lowers the generic optional `{i1, ptr}` until M3 (D592).
  Copyable, no cleanup, not `Plain`, never a borrow (`contains_borrow` / `stores_borrow` stop at pointers).
- LLVM type: opaque `ptr` (addrspace 0). Pointee type only drives GEP element type + load/store type.
- `const T*` -> `T*` only via `p.cast_mut()` (D586). `T*` -> `const T*` implicit (widening, like `&mut` -> `&`).

### Provenance lowering (strict, explicit expose; spec §15 Raw memory rule 5)

| Source op | Lowering | Provenance |
|---|---|---|
| `&raw place` / `&raw mut place` | address of the place (alloca / GEP), no load | place's allocation |
| `p.add(n)` / `p.sub(n)` / `p.offset(n)` | `getelementptr inbounds T, p, n` (sub: `-n`) | kept |
| `p.wrapping_add/sub/offset(n): T*?` | `getelementptr T, p, n` (no flags); null result = None (D588) | kept |
| `p.cast<U>()`, `cast_mut`, `cast_const` | no-op (opaque ptr) | kept |
| `p.addr(): usize` | `ptrtoaddr` (LLVM 23 opcode 69 via `LLVMBuildCast`; fallback `ptrtoint`, sound over-approx) | dropped, NOT exposed |
| `p.with_addr(a): T*?` | `getelementptr i8, p, (a - ptrtoaddr(p))` (no `inbounds`); `a == 0` = None (D588) | p's kept |
| `p.expose_provenance(): usize` | `ptrtoint` | allocation marked exposed |
| `memory::with_exposed_provenance<T>(a)` | `inttoptr` | any exposed allocation or non-Crux memory (MMIO) |
| `memory::without_provenance<T>(a)` | `getelementptr i8, ptr null, a` | none: deref = UB, only ZST / sentinel use |
| `p.diff(origin): isize` | `(ptrtoaddr p - ptrtoaddr origin) sdiv exact size_of<T>`; ZST pointee = constant `0`, no division (D590) | n/a |
| `==` `!=` `<` on pointers | `icmp` on `ptr` (eq/ne/ult) | address compare (Rust parity; LLVM folding caveat, catalogue A4) |
| `(*p).field`, `*p` place | `getelementptr inbounds` field projection, load/store `align` = natural | needs valid p |
| extern C returns / out-params | opaque value from the call | foreign allocation (D572) |

Rule: `inttoptr` appears only from `with_exposed_provenance`; `ptrtoint` only from `expose_provenance`. H2.2a IR
check greps both.

### Unsafe operations (E0830 outside `unsafe { }`)
Spec §15 Raw memory rule 3, plus the D-calls below. Full list (H2.1 rejection test per row):
1. calling an `unsafe fn` (incl. unsafe methods) — exists (D556)
2. `*p` as a place: read, write, field / index projection, `&raw *p` is safe (no access)
3. `p.add` / `p.sub` / `p.offset`, `p.diff`
4. `p.read` / `write` / `read_unaligned` / `write_unaligned` / `read_volatile` / `write_volatile`, `p.drop_in_place()`
5. `memory::copy`, `copy_nonoverlapping`, `set_bytes`
6. `memory::with_exposed_provenance`, `without_provenance`
7. `memory::transmute<U>(v)`, `u.assume_init()`
8. `Slice<T>.from_raw_parts` / `SliceMut<T>.from_raw_parts_mut` (D573)
9. `StringView.from_utf8_unchecked` (R2 retype, moves onto this list in H2.5)
10. `asm(...)` (E0821, §15 Codegen control; not H2)
Safe: `&raw`, `wrapping_*` / `with_addr` (return `T*?`: safe code never makes a null `T*`, D588), `cast*`, `addr`,
`expose_provenance`, pointer compare, `memory::forget`,
Plain byte ops (`bitcast`, `bytes_of[_mut]`, `zeroed`, `read_from`), `Uninit.new/as_ptr/as_mut_ptr/write` (`write`
unsafe when T is Linear, D589),
`s.as_ptr()` / `as_mut_ptr()` on slices. `p + n` / `p[i]` -> E0830 note "use `p.add(n)`" (rule 10).
Unsafe fn body is NOT an unsafe block (spec, D556): every op inside needs its own `unsafe { }`.

### Borrow interplay (rebase on lane A each step)
- `&raw place`: checked like a read of the place's root for move state (moved / partly moved -> E0201/E0206), except
  `Uninit<T>` contents; creates NO loan, so allowed under a live loan (spec rule 2). `&raw mut` needs a mutable place
  (E0104 / E0106). Non-place operand -> E0836.
- Address-taken locals: lowering must keep them in memory and never forward an earlier stored value across an
  unsafe op / unknown call (catalogue A12). Today all locals are allocas; any future frontend store-forwarding pass
  must exclude address-taken locals (note for P2 backend).
- `p.read()` of a non-Copy `T` = bitwise move-out; source stays "initialized" to the checker (caller's contract).

### Attribute audit (IMPLEMENTATION.md:100 "Safety before optimization", decision 3)

| Promise today | Holds with H2? | Action |
|---|---|---|
| overflow intrinsics / guards before UB instrs | yes | `add(n)` scaling `n*size`: in-bounds contract makes it UB-free; unsafe-check (H2.4) uses `umul/uadd.with.overflow` |
| no unproved `nsw` / `nuw` | yes | GEPs: `inbounds` only on `add`/`sub`/`offset` and `*p` field projection; no `nuw` GEP flag in H2 (D583) |
| no pointer alias promises | yes | raw pointer params / returns get NO `nonnull`, `noalias`, `align`, `dereferenceable`, `!nonnull` (D582) |
| Indirect arg `noalias` (fresh caller copy) | yes | raw pointers from `&raw param` are "based on" the arg: allowed by `noalias` |
| sret `noalias` | yes | sret slot not nameable in source, `&raw` cannot reach it |
| Indirect param `readonly captures(none)` (immutable, no cleanup) | **NO** | `&raw param` (any projection) can escape it -> drop `captures(none)` for that param when the body takes `&raw` of it; `readonly` stays (write via `cast_mut` = UB, D586). H2.1b test + extend the IR scan |
| E0204/E0902 "no reference outlives the call" | refs only | raw pointers untracked by design; captures rule above covers it |
| no TBAA | yes | keep: `cast<U>()` + read of valid bytes is defined; never emit `!tbaa` |
| `volatile` | new | LLVM `volatile` load/store; not atomic; native width = one access |

### Unsafe checks (`--unsafe-checks=on|off`; default on at O0 / dev, off at O2 / release; P0008)
Each lowered before the op, `P0008 unsafe precondition violated: <check>` + location. Fire only on UB (spec rule 9).

| Check | Ops | Lowering |
|---|---|---|
| alignment | `*p`, `read`, `write`, `read_volatile`, `write_volatile`, `drop_in_place`, `copy*`, `set_bytes`, `from_raw_parts` (D587) | `ptrtoaddr & (align-1) != 0` |
| address overflow | `add`, `sub`, `offset`; `copy*` / `set_bytes` count (D688) | `umul.with.overflow(n, size)` + `uadd/usub.with.overflow(addr, bytes)`; also bytes > isize::MAX (count alone for copy / fill) |
| overlap | `copy_nonoverlapping` | `|dst - src| < count*size` |
| zero address | `with_exposed_provenance`, `without_provenance` into `T*`, `transmute<T*>`, `from_raw_parts` data (D685) (direct pointer target only, D587) | `addr == 0`; `T*?` result exempt. Every safe pointer-making op is non-null by construction or returns `T*?` (D588) |
| slice length | `from_raw_parts[_mut]` | `len * size_of<T> > isize::MAX` (D587) |
Not checked (documented UB, catalogue): out-of-allocation in-bounds offsets, use-after-free, uninit reads,
invalid bool / enum bit patterns, cross-allocation `diff`, aliasing a live `&mut`. Dev builds lean on H1 ASan for these.

### Plain + byte ops (spec §15 Raw memory rule 7)
- Inferred per type during layout, published in the module interface next to copy eligibility. Plain = ints, floats,
  f16/bf16, Simd of Plain with no tail padding (D691), arrays of Plain, `distinct` over Plain, structs of all-Plain fields with no padding and
  no destructor. Not Plain: bool, enums, pointers, refs, owners, optionals, views.
- Generic bound `T: Plain` = compiler marker interface like `Copy` (D121, D575). User `impl Plain` -> rejected.
- `bitcast` / `transmute` size mismatch -> E0831; byte op on non-Plain -> E0832. `read_from` bounds-checked (P0006),
  lowered as unaligned load (`align 1`).

### Uninit<T> (rule 8)
Struct with size / align of T, no destructor, no init. `new()` = alloca, no store. `write(v)` safe (store, no drop).
`assume_init()` unsafe = load (or move of the slot for aggregates). `Uninit<T[N]>` + `as_mut_ptr().cast<T>().add(i)`
gives in-place array init. Linear T allowed inside (Uninit never drops; obligation returns at `assume_init`), but
`write(v)` is unsafe for Linear T (D589): a safe write then scope end would be a safe forget, which D584 rejects.

### Rhift H2 needs (G0 §7) — each met or answered
| Need | Answer |
|---|---|
| H2-1 pNext chain + safe `ref struct Chain` | met: `&raw mut *link` is safe, `T*` / `void*?` fields in `c struct` safe, `p.cast<void>()` safe; `ref struct` borrows links so they outlive the call; only the FFI call is unsafe. Test H2.2c (Crux-side fake consumer; real `extern C` twin in R6a M3, D578) |
| H2-2 `Uninit<T>` out-params, one unsafe block | met: `var s = Uninit<Dev>.new(); unsafe { check(create(.., s.as_mut_ptr())); let d = s.assume_init(); }`. Test H2.3c |
| H2-3 `read_from<T>` + Plain | met: H2.3b (+ `T: Plain` bound, R4-10, D575) |
| H2-4 slice from raw parts | gap -> added: D573 / D574, H2.2c |
| H2-5 foreign pointer provenance | gap -> answered: D572 |

### Std / vendored C cross-check (main 2026-11-21)
- `stdlib/std/string/utf8.cx`: one `unsafe { }` around `from_utf8_unchecked` (R2 step 5). H2.5 keeps it; SAFETY
  comment rule stays.
- Debt rows `unsafe | unsafe on methods / drop / export C` + `unsafe | ... unsafe_depth` (`docs/hardening-debt.md`): unsafe on methods / drop / export C, `--unsafe-checks`,
  formatter / grammars / LSP, manual chapter, `unsafe_depth` not restored on abort -> H2.1c (methods; drop + export
  C wait for M3), H2.4, H2.5.
- Debt row `test_unsupported_and_cli ... E0901` (stale unsafe E0901 row): test still expects `unsafe {}` -> E0901 -> fix as H2.1c first commit if still red.
- Vendored C (`vendored-c.md`): libs link through `vendor-cruxc-link` but no std module binds them yet ("Open: first
  std module binding vendored C"); bindings need `extern C` (M3) + H2 pointers. No extra H2 surface needed beyond
  `T*?`, `const u8*`, `Slice.from_raw_parts` (buffers back from C) and `Uninit` out-params.

## Adversarial catalogue (Rust UCG / Miri cases -> Crux)
Each row: case — expected Crux behaviour — test (step). "UB-doc" = documented UB, no check; test proves the
defined neighbour.

- A1 Misaligned `read` of `u32` at odd address (Miri alignment) — P0008 alignment (dev); `read_unaligned` fine —
  O0 + O2 run, release IR has no check (H2.4a)
- A2 `add` past one-past-end / wrap (`offset` overflow) — wrap: P0008 overflow; in-range OOB: UB-doc —
  `p.offset(isize::MIN)` fires; `wrapping_add` out and back = same address, no `inbounds` in IR (H2.2a, H2.4b)
- A3 int -> ptr without expose (UCG provenance) — `addr()` does not expose; `with_exposed_provenance` of an
  unexposed address = UB-doc — IR: `ptrtoint` only for expose, `inttoptr` only for with_exposed (H2.2a)
- A4 `&a + 1 == &b` across allocations (LLVM pointer-compare folding) — address compare; result may differ O0 vs O2
  (UB-free but unspecified, Rust parity) — documented, no test asserts the value (H2.2a note)
- A5 `with_addr` round trip (`p.with_addr(p.addr() + 4)`) keeps provenance — access within allocation defined —
  run + IR GEP from p (H2.2a)
- A6 Write through `&raw mut x` while `&mut x` loan live, then use the loan (Stacked Borrows) — UB-reserved, not
  exploited in H2 (no noalias on refs) (D585) — test: accepted, reads latest value at O0 + O2 (H2.1c)
- A7 Write through `cast_mut` of `&raw x` (immutable) — UB-doc (D586) — `readonly` kept on Indirect params; no test
  of the UB, test that `cast_mut` needs nothing else (H2.2a)
- A8 `transmute<bool>(2u8)` / enum out of range (Miri validity) — UB-doc; `bitcast<bool>` -> E0832 (H2.3b)
- A9 Read of `Uninit<u32>` before write (`assume_init`) — UB-doc (LLVM poison); no MSan on Windows — test happy path
  only (H2.3c)
- A10 `bytes_of` on struct with padding (uninit bytes leak) — E0832 (not Plain) (H2.3b)
- A11 `zeroed<&T>()` / `zeroed<T*>()` — E0832 (not Plain) (H2.3b)
- A12 Address-taken `var x`; write via `p` in unsafe; read `x` directly — sees new value O0 + O2 (H2.1c)
- A13 `copy_nonoverlapping` with overlap — P0008 overlap O0 + O2 (H2.4b)
- A14 `with_exposed_provenance<u32>(0)` -> `T*` — P0008 zero; into `u32*?` -> null option, no check (H2.4a)
- A15 Double drop: `let v = p.read();` on a local with destructor, then scope end — UB-doc; ASan double-free in
  dev (H1 sanitizer test, H2.2b)
- A16 `p.write(v)` over a live value — old value leaked, no destructor (spec) — destructor count test (H2.2b)
- A17 Dangling: `&raw` of a local returned / used after scope — accepted (raw untracked); ASan stack-use-after-scope
  in dev — sanitizer test (H2.2b)
- A18 `&raw x` then `move x`, deref old pointer — UB-doc (moved place dead) (H2.1b note)
- A19 Two `write_volatile` to one address, O2 — both stores kept, not merged (objdump) (H2.2b)
- A20 ZST pointee (`size_of` = 0): `add(n)` = same address, `read` touches no memory, `diff` = 0 (no `sdiv` by 0,
  D590), alignment check still runs (H2.2a, H2.4a)
- A21 `drop_in_place` / `read` of a Linear T — allowed in unsafe (obligation = caller contract); safe `forget` of a
  Linear value rejected (D584) (H2.2b)
- A22 `diff` across allocations — UB-doc; same-allocation value test (H2.2a)
- A23 `&raw param` escaping an immutable Indirect param — IR has no `captures(none)` on that param (H2.1b)
- A24 `from_raw_parts` with misaligned / null / huge len — P0008 (H2.4b); view escaping its anchor -> E0204 (D574,
  H2.2c)
- A25 `read_from` offset past end — P0006 (H2.3b)
- A26 `&raw` of packed field + `*p` read — P0008 alignment; `&` to it -> E0833 (H3, cross-test there)

## Steps (each < 1 h; ROADMAP ids kept, sub-letters = slices)
- H2.1a pointer types: parse `T*` / `const T*` / `T*?`, `Type::Form::{Pointer, ConstPointer}`, copy, compare,
  lowering `ptr`, `p + n` / `p[i]` -> E0830 note. Tests: type round trip, compare O0, E0830 note.
- H2.1b `&raw [mut]`: E0836, mutability, move-state check, no loan; drop `captures(none)` on `&raw`'d Indirect params.
  Tests: under live loan accepted, E0836, A23 IR.
- H2.1c `*p` places in unsafe + general unsafe (methods, `unsafe impl` methods; debt rows "unsafe_depth not restored" +
  "stale E0901 test", cited by text). Tests: E0830 per op row 1-2, A6, A12.
- H2.1d `never` result + E0815 + reachability. Tests: never fn ends path, E0815 on reachable end / return.
- H2.2a arithmetic + provenance: add/sub/offset/wrapping/diff/addr/with_addr/expose/cast*/with_exposed/without.
  Tests: IR shape (`inbounds` only on add/sub/offset, ptrtoint / inttoptr placement), A2-A5, A20, A22.
- H2.2b access: read/write/unaligned (`align 1`)/volatile, drop_in_place, forget, memory::copy /
  copy_nonoverlapping / set_bytes. Tests: C twin O0 + O2, A15-A17 ASan, A19 objdump, A21.
- H2.2c raw views: `Slice.from_raw_parts` / `SliceMut.from_raw_parts_mut` (D573, D574), `s.as_ptr()`; Rhift H2-1
  pNext chain fake. Tests: view round trip, anchor E0204, chain compiles with unsafe only at the call.
- H2.3a `size_of` / `align_of` / `offset_of`, `static_assert` E0835, E0834. Tests: clang `sizeof` / `offsetof`
  twins on 6 profiles (analysis) + Win / Linux run.
- H2.3b `Plain` inference + interface publish + `T: Plain` bound (D575); bitcast / transmute / bytes_of[_mut] /
  zeroed / read_from; E0831 / E0832. Tests: A8, A10, A11, A25.
- H2.3c `Uninit<T>` + `T[N]` placement + assume_init. Tests: array init, Rhift H2-2 out-param fake, A9 happy path.
- H2.4a `--unsafe-checks` flag (O0 on / O2 off), P0008, alignment + zero address. Tests: A1, A14 fire O0 + O2
  (flag on), release IR none, fail-on-old.
- H2.4b overflow + overlap + slice-length checks. Tests: A2, A13, A24.
- H2.5 [S] R2 retype moved onto general unsafe; formatter + grammars (lane C); manual chapter "Unsafe and raw
  memory" (doc-tested). Tests: manual-doctest + R2 utf8.
- H2.6 phase end: security review (unsafe boundary) + reviewer high + gates.

## File map
- `src/crux.hpp` — `Type::Form` pointer forms, `TypeTraits` plain bit; Expr kinds raw-addr / deref
- `src/parser.cpp` — `T*` / `const T*` types (after `type()` path), `&raw [mut]`, `*expr` deref, `never`
- `src/checker.cpp` — E0830 op table (one helper, replaces the two ad-hoc sites `:3222` / `:3307`), E0836, E0815,
  E0831-E0835, Plain inference, built-in pointer method table, `memory::` intrinsics
- `src/resolution.cpp` — `std::memory` built-ins, layout queries as constants
- `src/borrowing.cpp` / `src/borrow_place.cpp` — `&raw` = move-state read, no loan; deref places untracked
- `src/lowering/expressions.cpp`, `statements.cpp`, `types.cpp`, `abi.cpp` — GEP / ptrtoaddr / inttoptr / volatile,
  P0008 checks, captures audit; `src/lowering/builder.*` + `src/codegen/llvm_api.def` (append: `LLVMBuildGEPWithNoWrapFlags`,
  `LLVMSetVolatile`, `LLVMBuildCast` if missing)
- `runtime/` — P0008 panic text
- `stdlib/std/memory.cx` (new: `Uninit`, docs; intrinsics compiler-provided), `src/std_ops.cx` — `Plain` marker
- `tests/test_compiler.py` (+ fixture dirs), `tests/test_sanitizers.py` (A15/A17), objdump volatile in test_compiler
- `docs/manual/` unsafe chapter + ch. 13 rows (lane C), `docs/IMPLEMENTATION.md` decision 3 + 4 updates

## Verification plan
- Per step: tests named in Steps; FAST MODE (example tests; checks + soundness rows keep full tests: unsafe
  boundary = soundness).
- IR shape tests via `--emit-llvm` grep (inbounds placement, no `nonnull`/`noalias` on raw params, `volatile`,
  `align 1`, ptrtoint / inttoptr only where listed, no P0008 at O2 without flag).
- C twins (clang) for layout + read/write/copy semantics; Win + Linux (WSL mirror) at H2.3a / H2.6.
- Phase end H2.6: security review of the unsafe boundary (every safe op proven not to reach UB; P0008 coverage),
  G1 G8 G2 G7 G3 + G4 Linux.

## Calls (lane B D572-D592; user review = language-shaping marked [L])
572. D572 [L] Foreign provenance (Rhift H2-5): a pointer returned by, or written by, `extern C` code carries the
     provenance of the foreign allocation it points into; no `with_exposed_provenance` needed. A Crux pointer
     passed to `extern C` is implicitly exposed (its allocation may then be reached by foreign-returned
     pointers). Lowering needs nothing: LLVM treats call results / escaped args the same way.
573. D573 [L] Raw views (Rhift H2-4): unsafe `Slice<T>.from_raw_parts(p: const T*, len: usize)` and
     `SliceMut<T>.from_raw_parts_mut(p: T*, len)`; safe `s.as_ptr(): const T*`, `s.as_mut_ptr(): T*` (SliceMut).
     Obligations: non-null, aligned, `len * size_of<T> <= isize::MAX`, one allocation, initialized, exclusivity
     for mut. `len == 0` still needs non-null aligned p (dangling allowed, e.g. `without_provenance(align)`).
574. D574 [L] Raw view lifetime: Crux has no lifetime params, so the view returned by `from_raw_parts` borrows an
     explicit anchor: overload `from_raw_parts(anchor: &A, p, len) from anchor` (and `&mut A` for mut). Without an
     anchor the view is scoped to the enclosing block (cannot be returned or stored past it; E0204). Rhift
     `fn Mapping.bytes(self: &mut Mapping): SliceMut<u8> from self` uses the anchor form.
575. D575 [L] `Plain` as a generic bound (Rhift R4-10): compiler marker interface `Plain` in `src/std_ops.cx`, like
     `Copy` (D121); satisfied exactly when the inferred property holds; user `impl Plain` rejected.
576. D576 pNext chains (Rhift H2-1): no new language feature; met by safe `&raw mut`, pointer fields in `c struct`,
     `ref struct` borrowing links. Std `Chain` helper deferred to the Vulkan bindings (G1), pattern test in H2.2c.
577. D577 Uninit out-params (Rhift H2-2): spec API suffices (`new` / `as_mut_ptr` / `assume_init`); no extra sugar.
578. D578 H2 lands before `extern C` (R6a M3): FFI-shaped tests use Crux functions taking pointers; the clang-twin
     FFI tests for D572 / D576 / D577 become M3 rows.
579. D579 `&raw place` checks move state (moved / partly moved -> E0201 / E0206) except `Uninit` contents; it is
     never a loan (spec rule 2).
580. D580 `addr()` lowers to `ptrtoaddr` (LLVM 23) through `LLVMBuildCast`; if the pinned C API rejects it,
     `ptrtoint` (over-exposes, sound). Verified in H2.2a.
581. D581 `--unsafe-checks=on|off`, default on at O0, off at O2; part of the cache key; listed in `capabilities`.
582. D582 [L] No LLVM attribute on raw pointers (`nonnull`, `noalias`, `align`, `dereferenceable`, `!nonnull`) in
     H2, although `T*` is non-null by type; revisit with data in P2 (perf, measure first).
583. D583 No `nuw` GEP flag on `add` in H2 (Rust emits `inbounds nuw`); add later with an IR A/B.
584. D584 [L] Safe `memory::forget(v)` rejects a Linear `T` (linear values end only through their consuming API);
     unsafe `p.read()` / `drop_in_place` on Linear T allowed.
585. D585 [L] Raw access conflicting with a live loan (catalogue A6) is UB-reserved: not exploited in H2 (no
     `noalias` on refs), so the door to reference `noalias` later stays open. No Stacked / Tree Borrows model yet.
586. D586 [L] `p.cast_mut(): T*` / `p.cast_const(): const T*` added (spec has only `cast<U>`); writing through
     `cast_mut` of memory reached only as `const` (immutable binding, `&raw x`, `&T`) is UB.
587. D587 Unsafe checks widened beyond spec rule 9 list: alignment also on volatile / copy / set_bytes /
     drop_in_place / from_raw_parts, zero check also on `transmute` into a pointer type, slice-length check.
     Fire only on UB, so semantics unchanged.
588. D588 [L] Null hole (H2.0 review): safe code never makes a null `T*` (non-null by type, spec 15 rule 1).
     `p.with_addr(a)` and `p.wrapping_add/sub/offset(n)` return `T*?` (None when the address is 0; free with the
     null repr); the other safe makers (`&raw`, `cast*`, `Uninit.as_ptr`, `s.as_ptr`) are non-null by construction;
     null-capable makers (`with_exposed_provenance`, `without_provenance`, `transmute`) stay unsafe with the zero check.
589. D589 [L] `Uninit<T>.write(v)` is unsafe when T is Linear (H2.0 review: safe write + drop of the Uninit =
     safe forget, against D584); safe for every other T. Uninit<Linear> itself stays non-linear.
590. D590 `p.diff(origin)` on a ZST pointee is defined as `0` (lowered as a constant, no `sdiv` by 0; Rust panics
     instead). Ops: catalogue A20.
591. D591 [L] No pointer suffix in the type after `as` (no cast makes a pointer): `x as u64 * 2` stays a
     multiplication. A pointer cast target needs parentheses (and is refused by the checker anyway):
     `x as (u8*)` parses and reports E0102 "'as' requires numeric types". `let q:i32*=p;` splits `*=`.
592. D592 H2.1a lowers `T*?` as the generic optional `{i1, ptr}`; the null repr (spec 14: `T*?` = one `ptr` at the
     C boundary) lands before `extern C` (R6a M3) with the optional rework (debt row).
595. D595 [L] `raw` is contextual right after `&`: `&raw` / `&raw mut` start a raw address when an operand follows
     (`mut`, a non-keyword word, an operand keyword `true` / `false` / `null` / `move` / `new` / `match` /
     `try` / `await`, a literal, or `*`), so `&raw *r` is the spec form. `&raw`, `&raw.f`,
     `&raw(x)`, `&raw as T`, `&raw else` stay borrows of a name `raw` (a parenthesized operand needs a name first:
     `&raw (x)` is the call `raw(x)` borrowed). Spec rule 2 has no grammar line; this is the minimal one.
596. D596 `T*` -> `const T*` widens one level only (like C++ / Rust `*mut T` -> `*const T`); `T**` does not
     become `const T**` (it would let a `const T*` be stored through the outer pointer), and `T*?` ->
     `(const T*)?` is not implicit yet (debt row; the optional rework, D592).
597. D597 "`unsafe impl` methods" (H2.1c row) = `unsafe fn` members of `interface` / `impl` blocks; unsafety is
     part of the requirement signature (mismatch either way = E0413, like Rust), a bound call to an unsafe
     requirement needs `unsafe { }`. Spec `unsafe impl Share for T` (E0863) is the threading marker, not H2.
     `&*p` (safe reference from a pointer) stays E0902 until a lifetime story exists (debt); `&raw (*p).f` is
     not writable today (D595 parenthesized operand = call), so field addresses wait for `p.field` sugar or H2.2.
598. D598 `never` is a result marker, not a type (spec T7 "smallest form"): `Function::never_result`, `result`
     becomes `void`, a call has type `void` (so `let x = g();` = E0102 like any void value). Only a call
     statement `g();` ends the path; `_ = g();`, `defer g();` and a call nested in an expression do not.
     `never` anywhere else (parameter, field, local, `never?`, interface requirement) = E0102 "valid only as a
     function result type". `fn main(): never` stays E0107 (entry points: spec use, later).
599. D599 E0815 sits on the `return` statement, or on the function for a reachable end; reachability = the
     checker's existing `returns` walk (literal `while (true)` without break, `return`, exhaustive if / match,
     now `never` calls). The borrow CFGs end the path at the call (liveness: edge to exit; forward: next block
     has no predecessors, so no return-time drop / obligation checks run).

653. D653 Pointer arithmetic (`add` / `sub` / `offset` / `wrapping_*` / `diff`) on a `void*` / `const void*`
     pointee = E0102 "cast<u8>() first" (no element size; C's GNU `void*` arithmetic is an extension).
     `addr` / `with_addr` / `expose_provenance` / `cast*` work on any pointee.
654. D654 The D588 None test of a `wrapping_*` result is `ptrtoaddr(result) != 0` (no expose, no null
     constant in the builder); `with_addr(a)` tests `a != 0` directly. `cast_mut` only on `const T*` and
     `cast_const` only on `T*` (Rust shape; the other direction = E0102 naming the form it already has).
655. D655 `std::memory` functions are compiler-provided: `stdlib/std/memory.cx` is a doc-only module (later
     `Uninit<T>`), `import std::memory;` loads it, and a call `memory::name(..)` whose path resolves into
     `std.memory` with a known name becomes `Expr::PointerMethod`. Makers need the explicit `<T>` (E0102).
656. D656 Argument order = Rust: `memory::copy(src: const T*, dst: T*, count)` /
     `copy_nonoverlapping(src, dst, count)`, `memory::set_bytes(dst: T*, value: u8, count)`; `count` in
     elements (bytes = count * size_of<T>); `T` from the first pointer or `<T>`.
657. D657 Safe `memory::forget` of a `T: Linear` parameter (D584) = E0102 (no new code); owners need
     `forget(move v)` (E0205 like any call). `p.write*` / `set_bytes` on `const T*` = E0102 "cast_mut()".
658. D658 H2.2b slice 1 reads / writes scalar, pointer, bool and char pointees only; aggregates and owners
     = E0901 until the aggregate slice (volatile Plain aggregates as access sequences, spec rule 6).
659. D659 Safe `memory::forget` refuses any value whose type holds a `T: Linear` parameter: the type
     itself, array / optional / result / `own` parts, struct instance fields, enum instance payloads
     (recursive instances visited once). Pointers and references never own their referent
     (`forget(p: T*)`, `P<T>{p: T*}` accepted). E0102 as before.
660. D660 [L] Anchorless raw view scope (D574 "enclosing block"): the view borrows the pointer
     operand's own place (a shared loan on `p`, like `view.bytes()` D429), so it lives at most as long
     as the pointer variable (returning it, or storing it past `p`'s scope = E0204) and `p` cannot be
     reassigned while it lives. A computed pointer operand (`p.add(1)`) without an anchor = E0902
     "bind the pointer first". Looser than "enclosing block" when `p` lives in an outer block.
661. D661 [L] `&raw (` always starts a raw address (`&raw (*p).f`, `&raw (a.b)`); borrowing the result
     of a call to a fn named `raw` is spelled `&(raw(..))`. `&raw mut (` already parsed.
662. D662 [L] `&*p` / `&mut *p` / `&(*p).f` (unsafe, raw `p`) make a safe reference that borrows the
     pointer's place, shared even for `&mut` (pointee exclusivity is the unsafe block's contract):
     scoped like `&p`, so `return &*p` = E0204. A computed pointer (`&*p.add(1)`) stays E0902.
     Unbounded-lifetime references (Rust `&*p` -> `'a`) are not offered; use an anchored view.
663. D663 (H2.2b slice 2) `p.read*` / `p.write*` take every sized pointee: structs, enums, arrays,
     generic instances and owners (replaces D658's E0901). Read = bitwise copy out (the pointee keeps
     its bytes: a second owner, A15 UB-doc); write = store without dropping the old value (A16) and the
     written value is consumed (owners need `move`, E0205). An aggregate write is built in scratch
     first, so `p.write(S{a: p.read().b, ..})` reads the old bytes. Unaligned / volatile aggregates =
     one aggregate `load` / `store` with `align 1` / `volatile` (LLVM splits; no per-field sequence).
664. D664 A15 / A17 run in `sanitize-address` (Windows + Linux): A15 = `attempting double-free`;
     A17 = returned local read later, `stack-use-after-return` with
     `ASAN_OPTIONS=detect_stack_use_after_return=1`. The block-scope A17 form is not caught (Crux
     emits no lifetime markers) -> debt.
665. D665 [L] `p.read*` on a pointee holding a borrow (`&T`, `&mut T`, a view, StringView, or an
     optional / result of one) = E0102, also per generic instance (`rd<&u32>` at build): the copy
     would be a reference with no lifetime tie. Spec section 15 keeps borrows checked inside
     `unsafe` and D660 / D662 give the scoped forms (`&*p`, anchored views); Rust's unbounded
     `ptr.read()` lifetime is not offered. Writes of a borrow stay allowed (the loan cannot come
     back out by `read`). `ref struct` pointees join when `ref struct` lands.
666. D666 (H2.3a slice 1) `memory::size_of<T>()` / `align_of<T>()` = the alloc size / ABI
     alignment of the IR shape lowering gives `T` (IrTypes, one layout family on all 6 targets,
     pinned by clang twins). Folded in the checker when `T` is concrete (static_assert, `==`
     folding); a generic `T` answers per instance in lowering, so it is not a constant inside the
     generic body (static_assert there = E0835). Enum layout = {i32 tag, one record per variant}
     (not a union) as lowered today. `const` items / array lengths keep E0901 / E0501 until slice 2
     (constants check before struct fields resolve). Expression type args accept postfix `*` and
     `const` (`size_of<const u8*>()`).
667. D667 [L] A value read of a place rooted at a raw `*p` (`let r = *p`, `f(*p)`, `(*p).f`
     / `(*p)[i]` read as a value) whose type holds a borrow = E0102, like `p.read()` (D665),
     also per generic instance (`Expr::raw_value_read`). Places stay places: assignment
     targets (`*p = r` writes are allowed), `&` / `&raw` operands, member / index / deref
     bases; a plain field of any pointee reads (`(*p).a: u32`). `&*p` of such a pointee keeps
     E0902 (references to reference-containing storage).
668. D668 One Type -> IrType walker (`lowering/layout.hpp` `ir_shape` + `named_body`): lowering's
     `ir_type` / `define_named` and the checker's folded layout queries both call it, so a
     folded size can never drift from emitted IR. Pinned three ways in the twin test: fold ==
     clang `sizeof` == LLVM DataLayout GEP stride (`st<T>()`).
669. D669 [L] `memory::offset_of<T>(.field.path)`: a usize constant, field names only, through
     by-value struct fields (generic instances included). A step into a pointer / reference /
     view / enum / array / scalar, an unknown field, a non-path operand or a generic `T` =
     E0834; a private field = E0111 (same as `x.f`). No per-instance fold for a generic `T`
     yet (size_of / align_of have one).
670. D670 [L] `static_assert` is reserved: both forms always mean the assertion; `fn
     static_assert` = E0101; a use outside an expression statement or module item (`let b =
     static_assert(..)`, an argument, a return value) = E0102.
671. D671 Layout queries in `const` items: such a const item is checked in a pass after
     signatures (fields and instances resolved), so array lengths in struct fields /
     signatures cannot name it (E0102 "declared before use"), and a layout query written
     directly in a struct field or signature array length = E0901. Body array lengths fold
     the queries (`var b: u8[memory::size_of<S>()]`).
672. D672 [L] Plain membership (spec section 15 rule 7, exact list): integers (incl. `usize` /
     `isize`), `f32` / `f64`, sized arrays of Plain, structs (and generic instances) whose fields
     are all Plain with no padding bytes and no destructor. `char` is NOT Plain (surrogate /
     out-of-range bit patterns are invalid scalar values), alongside the spec's bool / enums /
     pointers / references / owners / optionals / views; results and void not Plain either.
673. D673 Interface publish: Plain is recomputed from the struct layout the module interface
     already carries (fields, types, layout directives), so no separate interface bit; a
     field change flips Plain exactly where it flips the layout hash.
674. D674 A generic side in `bitcast` / `transmute` (`bitcast<U>(t)` with `t: T`) = E0831 "not
     sized here": the size check needs concrete types; `zeroed` / `bytes_of` / `read_from` work
     on `T: Plain` (lowered per instance). Per-instance bitcast checks = debt.
675. D675 Byte ops are Expr::PointerMethod rewrites; bitcast / transmute lower through a scratch
     slot of the source reread as the target with `align 1` (the target may need more
     alignment); `zeroed` = memset of a slot; `read_from` checks `offset > len || len - offset
     < size_of(T)` (P0006) then an `align 1` load. `bytes_of(&v)` / `bytes_of_mut` borrow their operand
     like an anchored raw view (D574), so it cannot outlive `v` (E0204).
676. D676 An unmet `T: Plain` bound and a user `impl Plain for X` are both E0832 (the spec's
     non-Plain code), not E0414 / E0102 like other bounds: one code for "not Plain".
677. D677 `T: Plain` implies copyable (every Plain type is): its values copy and it
     satisfies a callee's `U: Copy` bound; `T: Plain + Copy` stays legal.
678. D678 [L] The keyword `new` is accepted as a member name after `.` (`Uninit<T>.new()`,
     `fn Uninit.new`, `v.new()`): `new X` is prefix-only, so `.new` never allocates. Fields
     and locals still cannot be named `new`.
679. D679 [L] `assume_init(self: &mut Self): T` (not by-value `self`): a bitwise read out of
     the slot, which stays (never dropped). Crux has no implicit receiver move, so a by-value
     self would need `(move s).assume_init()` for non-Copy T and copy whole arrays; the cost:
     a second `assume_init` of a non-Copy T duplicates it (UB-doc like A15, unsafe anyway).
     Needs a `var` slot (the spec / H2-2 examples already use `var`).
680. D680 `Uninit<T>` = a real generic `pub struct` in `std/memory.cx` with a private field
     (outside access / literal = E0111, existing visibility rule); `new` = std::memory-internal
     `uninit_value<T>()` (no store; poison in SSA). Instances carry `TypeTraits::never_drops`:
     no cleanup whatever T holds, never Linear (holds_linear stops there), copyable iff T is.
     Read before write: no checker rule (UB-doc A9); the only safe reads are none. An Uninit is never
     Plain (plain_type: never_drops), so safe bitcast / bytes_of cannot read it (E0832). The D589
     Linear-write check sits on the resolved `Uninit.write` call: method and path forms alike.
681. D681 `--unsafe-checks` keys only a non-default setting (`unsafe-checks=on` at O2, `=off` at O0)
     into the CGU keys + no-op manifest, like `sanitize`: default builds keep their keys and slot.
682. D682 Panic text `P0008: unsafe precondition violated: alignment` / `: zero address` (colon form
     of P0001-P0006); check names = Unsafe checks table rows.
683. D683 `&raw *p` / `&raw (*p).f` are not alignment-checked (no access; Rust `&raw const` alike);
     loads inside the operand (index, inner `*pp`) still are. Value write (`p.write(v)` of an
     aggregate) checks after the value is built; scalar write checks before it.
684. D684 A pointer maker into `T*?` (`let q: u32*? = memory::with_exposed_provenance<u32>(0)`)
     = None at address 0, no check (A14, D588); previously a present null.
685. D685 `from_raw_parts[_mut]` with a null data pointer -> P0008 `zero address` (A24; a `T*` is
     never null, D588), checked before alignment and slice length. The zero address table row
     gains `from_raw_parts`.
686. D686 Address overflow lowering: `add` / `sub` (usize count) = `n > isize::MAX / size` or
     `uadd` / `usub.with.overflow(addr, n * size)`; `offset` (isize count) = `smul.with.overflow(n,
     size)` or the address wraps (`addr + bytes < addr` xor `bytes < 0`). One `umul` + `> isize::MAX`
     compare folded into the constant divide. ZST pointee: no IR (never moves); slice length alike.
     Panic texts `address overflow` / `overlap` / `slice length` = table row names (D682).
687. D687 R2 retype (H2.5): `StringView.from_utf8_unchecked(bytes)` is an ordinary unsafe
     operation (list item 9), no longer std-only (D556): any unit where `StringView` names the
     std type (import, any alias) calls it inside `unsafe { }`, else E0830. Shipped std keeps
     the bare name without an import; elsewhere an unimported `StringView.` stays E0110.
     Contract: `bytes` is well-formed UTF-8 (`// SAFETY:` comment by convention, manual ch. 14).
     The result drops the slice's loan, so outside shipped std it is a transient view (D557):
     E0902 on bind / return, allowed only as a call argument, `try` or `.byte_len()`.
688. D688 (H2.6 security review) `memory::copy` / `copy_nonoverlapping` / `set_bytes` with
     `count * size_of<T>() > isize::MAX` -> P0008 `address overflow` (no region of that size fits
     one allocation; Rust's `copy_nonoverlapping` check alike). Checked after alignment, before
     overlap: the wrapped byte count used to defeat the overlap test and copy a small prefix.
689. D689 (H2.6d) Module-wide function attributes (`sanitize_address` under `--sanitize=address`)
     come from lowering (`ModuleBuilder::every_function`), appended after a definition's own and
     passed to both entry-point shims; no post-lowering pass on the LLVM module. Both sinks print /
     build the same headers, so the sink check holds for sanitizer builds.
690. D690 (H2.3b leftovers) A const naming a layout-query (late) const of an imported module
     (`d::SZ`, item import, or a chain there) is late too: `Constant::late` marks D671 consts,
     units check deps first in both passes, so it folds after its source. Forward const refs
     stay unsupported, so a cycle (`A = size_of<S>() + B; B = A`) is E0100 on the forward name;
     import cycles cannot form one across modules. Struct-field / signature lengths stay E0901.
691. D691 [L] (H2.3b leftovers) Plain for types not in the language yet, decided now so they
     land consistent with D672 (spec section 15 rule 7 lists f16 / bf16 / Simd / distinct; tuples
     are not listed): a tuple is Plain iff every element is Plain and the tuple has
     no padding bytes (like a struct, L2); `Simd<T, N>` is Plain iff `T` is Plain and
     `N * size_of<T>() == size_of<Simd<T, N>>()` (no tail padding: LLVM rounds `<3 x f32>` up to
     16 bytes, so a padded non-power-of-two N is NOT Plain, same no-padding rule as structs;
     H7.3 re-decides the padded-N case when N lands); `f16` / `bf16` are Plain (every bit pattern is a value, like f32; H7.2);
     a `distinct` type is Plain iff its base is. Auto-derived (no `impl Plain`, D676), no user
     opt-out. Implemented with each type's step (plain_rule in checker.cpp); no code today.
894. D894 (Rhift H2-4 close) The raw-view constructors keep their D573 names
     `Slice.from_raw_parts` / `SliceMut.from_raw_parts_mut` (Rust parity); the ROADMAP row's
     `from_raw` is shorthand, no alias. Mapped memory (vkMapMemory: `void**` out-param + byte size)
     needs nothing new: `p.cast<T>()` + `size / size_of<T>()` length; the P0008 null / misaligned /
     `len * size` > isize::MAX checks (H2.4b) cover the foreign pointer like any other.
895. D895 [L] (Rhift H2-5 close) A proc address (`GetProcAddress` / `dlsym` / `vkGetInstanceProcAddr`,
     typed `void*?` or a generic `(extern C fn())?`) becomes a callable typed pointer by
     `unsafe memory::transmute<F>(p)` with `type F = extern C fn(..): R` (the alias is needed while
     `<extern C fn ..>` is not accepted inside `<..>`, hardening-debt R6a.7 row); no dedicated
     cast. D572 needs no lowering: extern C declarations and their results carry no `noalias` /
     provenance attributes (O2 IR checked: only internal `sret` params are `noalias`).

## Implementation notes
### H2.1a (branch `h2-1a-ptr`, D588-D592)
- Parser `type_head`: one suffix loop for `[N]` and `*` (left to right: `T[4]*`, `T*[4]`); a leading `const`
  makes the first `*` a `ConstPointer` (spec: const qualifies the innermost pointee). `const T` without `*` and
  a spelled `const T*?` -> E0003 (write `(const T*)?`). No `*` suffix inside an `as` type (D591). `*` marked
  `Suffix` so the formatter prints `u8*`, `const u8**`.
- `Type::Form::{Pointer, ConstPointer}` (crux.hpp), names / display `T*`, `const T*`, `(const T*)?`, `(&T)*`,
  `const (T*)*`; resolve any pointee (incl. `void`); layout 8/8; copyable, no cleanup, no result positions.
- Compare: both operands checked against one pointer type -> `icmp eq/ne/ult/ule/ugt/uge ptr` (existing
  `arithmetic` path, unsigned). Other operators and `p[i]` (array_base) -> E0830 with the `use p.add(n)` note in
  the message (`pointer_operator`). Lowering `ptr`, debug info = pointer type. No attributes on ptr params (D582).
- Tests: `test_raw_pointer_types` (conformance; O0 + O2 run, IR icmp, 11 spelling round trips, E0830 x5, E0003
  x2; fails on old parser with E0901), formatter `test_raw_pointer_types`. Pointer values exist only as `null`
  optionals until `&raw` (H2.1b), so run-level compare + `T*` -> `const T*` widening move there (debt).

### H2.1b (branch `h2-1b-raw`, D595-D596)
- `Expr::RawAddress` (text `&raw` / `&raw mut`, args = {place}); parser `raw_address_follows` (D595), `&` marked
  `Prefix` so the formatter prints `&raw mut x`.
- Checker: operand checked plainly; `!is_place` -> E0836, `&raw mut` of an immutable place -> E0104; type
  `compose(ConstPointer | Pointer, place.type)`. The root through `Member` / `Index` (stopping at a reference base)
  that names a parameter sets `Parameter::raw_address`. `coerce`: `T*` -> `const T*` retype (D596).
- Borrow engine (`borrowing.cpp` expression): `places(operand)` only, which raises E0201 / E0203 / E0206 for moved
  roots and fields; no `access` (no loan conflict query) and no loan, result `Value{}` (no references). Alias-class
  pass keeps its default (unifies the operand: over-approximate, sound).
- Lowering: `address(place).value` (no load). `abi.cpp begin_function`: immutable Indirect param without cleanup =
  `noalias readonly` when `raw_address`, else `noalias readonly captures(none)` (catalogue A23).
- A18 (`&raw x`, `move x`, deref old pointer) = UB by contract; nothing to check until `*p` (H2.1c). `Uninit`
  contents exception (D579) waits for `Uninit` (H2.3).
- Tests: conformance `test_raw_pointer_address` (O0 + O2 run: under live `&mut`, widening, `&raw *r`, array element
  compare `<` / `==` / `<=`, `&raw` as a borrowed name; IR: `keep` param no `captures(none)` + `readonly`, `plain`
  keeps both, shown failing with the abi hunk disabled; E0836 x2, E0104 x2, E0102 x2, E0201 x2, E0206), formatter
  `test_raw_pointer_types` `&raw` spacing, manual ch. 4 run + E0836 fences, ch. 13 row.

### H2.1c (branch `h2-1c-deref`, D597)
- Carries first: `raw_address_follows` takes a non-keyword word or an operand keyword (D595 text), tests for
  `&raw else`, `&raw true`, `&raw G` of a constant + in a global initializer (E0901).
- Checker `Dereference` on `T*` / `const T*`: E0830 when `unsafe_depth == 0` unless the node is the projected root
  of a `&raw` operand (`raw_operands` set, filled by `RawAddress` through `Member` / `Index` bases only, so an
  index operand `&raw a[*p]` still counts). Place type = pointee, mutable only through `T*`; assignment through
  a `const T*` root = E0104 "cannot write through a `const T*`". `hint` passes pointers through.
- `unsafe_depth`: RAII `DepthRestore` in `Block` and `body` (restored on a Stop, saved across a nested body);
  debt row "unsafe_depth not restored" closed.
- Parser: `unsafe fn` members in `interface` + `impl` blocks (checker already compared + propagated
  `unsafe_function` for bound calls).
- Borrow engine `place_paths(Dereference)`: a pointer operand gives no paths (untracked raw place, no E0902);
  A6 (write via `&raw mut x` under a live `&mut x`, read through the loan) reads 9 at O0 + O2 (no noalias, D585).
- Lowering unchanged: `referent` = the pointer value; IR = plain `load i32, ptr` / `store i32 .., ptr`.
- Tests: `test_raw_pointer_deref` (O0 + O2 run with A6, A12, `bump`, struct field write `(*pp).a`, array
  `(*pa)[1]`, `&raw *pp`, unsafe interface method direct + bound; IR plain load / store; E0830 x9 for rows 1-2,
  E0413 x2, E0104 const write; fails on old (`unsafe` member E0003, `*p` E0102)), manual ch. 4 run + E0830 fences.

### H2.1d (branch `h2-1d-never`, D598-D599)
- Checker: signature phase turns a plain `never` result into `never_result` + `void` (instances copy the flag);
  `resolve_type_shape` refuses `never` elsewhere (E0102). Call sets `Expr::terminates` from the callee; a
  `Stmt::Expression` call returns it as "path ends". `body`: `never_result && !returns` = E0815; `Return` in a
  never fn = E0815 (before the value check). E0108 after a never call is gone (same `returns` bit).
- Borrow CFG (`borrow_cfg.cpp`): both builders end the path after a never call statement (D599).
- Lowering: `Attribute::NoReturn` on the definition (`abi.cpp`), `unreachable` + ended after the call (no
  temporaries / scope cleanup / defers), fallthrough end of a never fn = `unreachable` not `ret void`.
- Std: no panic / abort / exit fns exist yet (no extern C), so nothing to switch; abort-like test = a never fn
  that divides by zero (P0002) then loops.
- Tests: `test_never_result` (O0 + O2 run: never call in an `if` after `take(move i)` with `i` used after the
  join = no maybe-moved, `pick` with no return after `die(0)`; P0002 abort O0 + O2; IR `noreturn` attribute +
  `call void ..die(i32 0)` then `unreachable`; E0815 x4, E0102 x4, accept; fails on old: `never` = E0101),
  manual ch. 1 run + E0815 fences, ch. 13 index row.

### H2.2a (branch `h2-2a-arith`, D653-D654; slice 1 = pointer methods)
- Checker `pointer_method_info` table (unsafe bit, arithmetic bit, operand kind) + `pointer_method_type`
  (shared with `hint()`; `hint` also answers `&raw` now). A MethodCall whose receiver hint is a pointer and
  whose name is in the table becomes `Expr::PointerMethod` (text = method, args = {receiver, operand?}).
  Operands: `usize` (add / sub / wrapping_add / wrapping_sub / with_addr), `isize` (offset /
  wrapping_offset), `const T*` same pointee (diff; `T*` widens). E0830 for add / sub / offset / diff outside
  `unsafe` (message names the `wrapping_*` safe form).
- Borrow engine: default case (operands as values, result carries no reference). No change.
- Lowering `Backend::pointer_method`: `FunctionBuilder::pointer_offset` (`getelementptr [inbounds] T, ptr,
  i64 n`; sub = `0 - n`), `CastOp::{PtrToAddr, PtrToInt, IntToPtr}`, `BinOp::ExactSDiv`
  (`LLVMBuildExactSDiv`, appended to `llvm_api.def`). `T*?` results via `construct` (`{i1, ptr}`, D592).
- D580 verified: the pinned LLVM 23.1.1 C API takes opcode `LLVMPtrToAddr` (69) in `LLVMBuildCast`; O0 + O2
  build + run, `CRUX_INTERNAL_SINK_CHECK=1` agrees (text sink prints `ptrtoaddr ptr %v to i64`).
- A4 (cross-allocation `==`) stays a doc note: no test asserts the value. A2 overflow check (`offset(isize::MIN)`)
  = H2.4b. `inttoptr` has no producer yet (slice 2: `memory::with_exposed_provenance`).
- Tests: `test_raw_pointer_arithmetic` (O0 + O2 run: array walk via `&raw mut a[0]` + add, sub / offset,
  A22 diff both signs, A2 wrapping out + back, A5 with_addr round trip, with_addr(0) = None, expose == addr,
  cast<u8>, A7 cast_mut, A20 ZST add / diff; IR per op: inbounds only on add / sub / offset, ptrtoaddr in
  addr / wrapping / with_addr, ptrtoint only in expose, no inttoptr, `sdiv exact i64 .., 4`, ZST diff
  `ret i64 0`; E0830 x5, E0102 x9; old compilers: E0100 for every method), manual ch. 4 run + E0830 fences.
- Slice 2 left: `memory::with_exposed_provenance<T>(a)` / `without_provenance<T>(a)` (needs `std::memory`
  module + generic intrinsic call resolution); carries `&*p` / `&raw (*p).f` not taken (debt rows `H2.2a`).

### H2.2a slice 2 + H2.2b (branch `h2-2b-access`, D655-D658; H2.2b slice 1 = scalar access)
- Debt first: Member nodes take explicit type args (`p.f().cast<u8>()`), MethodCall exempt from the
  validate_qualification E0901; instance E0102 names `const void*`.
- Checker `memory_intrinsic_name` / `memory_intrinsic` (D655): `memory::with_exposed_provenance<T>` /
  `without_provenance<T>` (unsafe, `usize` -> `T*`), `copy` / `copy_nonoverlapping` / `set_bytes` (unsafe,
  D656), `forget` (safe, D657). Pointer method table gains `read` / `read_unaligned` / `read_volatile` /
  `write*` (operand kind Value = pointee) / `drop_in_place`, all unsafe + sized; writes need `T*`.
- Lowering `Backend::pointer_method`: `inttoptr` only for with_exposed; without = `getelementptr i8, ptr
  null, a` (new `Sink::null_pointer`); copy family = `llvm.memmove` / `memcpy` / `memset` over count *
  size_of (`FunctionBuilder::raw_memory`); reads / writes via new `Sink::load_access` / `store_access`
  (`align` 1 for unaligned, `LLVMSetVolatile` appended to `llvm_api.def`); drop_in_place = `drop_at` on
  `referent(p)` (no new Addr escape, lowering-escapes max kept); forget = `consume(arg)` (the owned temporary is never dropped).
- Borrow engine: default case (operands as values). `forget(x)` on an owner needs `move x` (E0205).
- Tests `test_raw_memory_access`: O0 + O2 run (A3 expose -> with_exposed round trip, read / write /
  volatile / unaligned, set_bytes, copy_nonoverlapping, overlapping memmove, without_provenance addr,
  forget); `--trace-resources` drop_in_place frees once + forget(move) skips scope-end drop (debug +
  release); IR (one `inttoptr`, GEP from null, `align 1`, `volatile`, three intrinsics); A19 llvm-objdump
  O2: both volatile immediates kept, plain pair merged; E0830 x8, E0102 x4 (const write, void read,
  maker without `<T>`, A21 forget Linear); A21 drop_in_place of Linear accepted. Old compiler: E0110.
- Left (debt rows `H2.2b`): aggregate / owner reads + writes (A16 destructor count), A15 / A17 ASan,
  void-instance E0102 for access ops, `&*p` / `&raw (*p).f`. Spec 15 UART example (`with_exposed_provenance<u32>`
  + `write_volatile(byte)`, u8 widens) checks clean.

### H2.2c (branch `h2-2c-views`, D659-D662)
- First commit (H2.2b review SHOULD, soundness): checker `holds_linear` walks the forget argument's
  type (D659); tests `test_raw_memory_forget_linear` (W<T>, W<W<T>>, struct holding W<T>, enum
  payload, T? refused; T*, P<T>{p: T*}, unbounded W<T> accepted), failing on the old compiler.
  Same commit: void* access wording, G8 `result` shadow renamed, expression switch lists
  `PointerMethod` with the checked-twice kinds (throws, never default-swallowed).
- Checker `raw_view_call` / `raw_view`: `Slice.from_raw_parts` / `SliceMut.from_raw_parts_mut`
  (2 or 3 args) -> Expr::PointerMethod text `from_raw_parts[_mut]`, type `&T[]` / `&mut T[]`;
  `s.as_ptr()` / `as_mut_ptr()` on slices (array_method hint + MethodCall rewrite, receiver via
  `array_base`) -> PointerMethod. Explicit `Slice<T>.from_raw_parts` waits on lane A c5 slice 2
  (args on the type); `T` comes from the pointer.
- Borrow engine default case: anchored = reborrow of each anchor loan (a `&mut` Name anchor is
  inspected, not moved; `ignore_local` + `held_limit` like call args); anchorless = shared loan on
  the pointer's place (D660). Borrow case: an empty place under `Member` / `Index` chains rooted at
  `*p` borrows `p`'s place (D662).
- Lowering `pointer_method`: views = poison + 2 `insertvalue`; `as_ptr` = `array_storage().first`.
- Parser `raw_address_follows` accepts `(` (D661).
- Tests: `test_raw_views` (round trip, anchored method `from self`, O0 + O2; E0830 x2, E0102 x3,
  E0902, E0204 x3), `test_raw_view_pnext_chain` (Rhift H2-1: safe `&raw mut` links + `void*?`
  fields, only the consumer call unsafe, O0 + O2; plain structs, `c struct` is still E0901),
  `test_raw_pointer_reborrow` (`&*p`, `&mut *p`, `&raw (*p).y` run O0 + O2; `return &*p` E0204).
  Manual ch. 4: run fence `structs::raw_view`, E0204 fence `structs::raw_view_escape`.
- Left (debt rows `H2.2c`): P0008 runtime checks (null / misaligned / huge len, H2.4b), tree-sitter /
  fmt-cx for `&raw (`, LSP hover for the view makers + `as_ptr`.

### H2.2b slice 2 (branch `h2-2b2-agg`, D663-D664)
- First commit (H2.2c review nits): `test_raw_memory_forget_linear` functions use `U` / `V` (wrappers
  `T`, `O<V>`) + two-param cases, so a hit proves field substitution. The anchorless view operand
  nit was no bug: `places()` evaluates index operands and `borrow()` of a moved place = E0201;
  adding `expression()` would evaluate `ps[idx(move h)]` twice (false E0201). Two guard tests.
- Checker `pointer_method`: the D658 E0901 pointee filter is gone (D663).
- Lowering: memory-typed reads in `construct` (`Expr::PointerMethod`: `read` = `copy` from
  `referent(p)`, unaligned / volatile = aggregate `load_access` + store); writes in
  `pointer_method` (before the receiver, like drop_in_place: no new Addr escape, max 3 kept): memory values `into` scratch, then `copy` (plain) or aggregate `store_access`;
  every write `consume`s its value. `memory::forget` moved before the receiver `expression()`
  (a struct operand was lowered as SSA: internal error) and builds memory values in scratch.
- Tests `test_raw_memory_aggregates`: struct / array / enum / `G<u32>` via generic `rd<T>` /
  `wr<T>` / owner read + write, self-referencing write, volatile + unaligned struct, O0 + O2;
  `--trace-resources` A16 (write over live D: one drop), owner read + write (each freed once),
  `drop_in_place` on `H{a, b: own Item}` (glue order 2, 1) + `forget(move h)`, D drop once;
  `std::memory::forget` full path; owner write without `move` E0205. Old compiler: E0901.
  `sanitize-address`: A15 + A17 (D664). Manual ch. 4: run fence `structs::raw_aggregate`.
- Left (debt): A17 block-scope form (no lifetime markers), volatile aggregate per-field
  sequences, `import std::memory::forget;` item import (E0110).

### H2.3a slice 1 (branch `h2-3a-layout`, D665-D666)
- First commit (H2.2b s2 review SHOULD, soundness): `p.read*` of a pointee holding a borrow =
  E0102 in checker `pointer_method` + per instance in `codegen/instances.cpp` clone (D665);
  `stores_borrow` moved to `crux.hpp`. Test `test_raw_memory_read_borrow_pointee` (refused:
  `&u32`, `&mut S`, Slice, `(&u32)?`, StringView, `rd<&u32>` / `rd<SliceMut>` at build;
  accepted: plain struct, `G<u32*>`, `u32*`, array, `rd<G<S>>`, borrow write), fails on old.
- Checker `layout_type` mirrors `lowering/types.cpp` (`ir_type` + `define_named`) into IrTypes
  literals; `layout_query` rewrites the call to Expr::PointerMethod `size_of` / `align_of`
  (cast_type = T, constant when laid out); `hint()` types it usize. `static_assertion`: E0102
  shape, E0835 false / not constant, then the call becomes the constant `true`. Module items
  (`Module::static_asserts`, parsed in the item loop) check after the bodies.
- Lowering `pointer_method`: unfolded (generic) queries = `alloc_size` / `alignment` of
  `ir(cast_type)` per instance.
- Parser `scan_type_arguments`: postfix `*` (next token `>`, `,`, `*`, `?`, `[`, `)`) and
  `const` after `<` / `,` / `(`.
- Tests: `test_layout_queries_vs_clang` (13 twins x 6 triples, module + block asserts, generic
  `sz<T>` / `al<T>` run O0 + O2), `test_static_assert` (E0835 x4 with message, E0102 x3).
  Manual ch. 4: run fence `structs::layout`, E0835 fence `structs::layout_wrong`.
- Left (slice 2): `offset_of<T>(.field.path)` + E0834, layout queries in `const` items and
  array lengths (pass order), Linux run of the twins, LSP / fmt-cx / tree-sitter for
  `static_assert` items.

### H2.3a slice 2 (branch `h2-3a2-offset`, D667-D671)
- First commit (debt `h2-3a-layout (soundness)`): checker `place_operands` (PlaceMark RAII)
  marks assignment targets, Borrow / RawAddress operands, Member / Index / Dereference bases;
  `raw_value_check` on Dereference / Member / Index refuses a raw-rooted value read whose type
  `stores_borrow` (E0102, D667) and sets `raw_value_read`; `codegen/instances.cpp` clone
  re-checks the substituted type. Test `test_raw_memory_deref_borrow_pointee` (fails on old).
- One layout source (D668): `src/lowering/layout.hpp` (`ir_shape`, `named_body`,
  `field_offset`) in `lowering/types.cpp`; checker free `laid_out` is the named-body expander.
- static_assert (D670): `assert_statement` = the Stmt::Expression being checked; reserved name
  check in `constants()` function registration.
- offset_of (D669): free `offset_path` (checker.cpp, near `fold_length_value`) walks the path,
  rewrites the call to an Integer constant. Tests: `OFFSET_TWINS` (8 x clang
  `__builtin_offsetof`, 6 triples, module asserts + runtime O0 / O2), `test_offset_of_paths`.
- Consts (D671): `Checker::late_constants` + `Phases::layout_constants()` after signatures;
  `fold_length_value` Call case folds layout queries outside phase_constants /
  phase_signatures. Test `test_layout_queries_in_constants` (O0 + O2, struct-field E0901).
- Left: offset_of per instance in generic bodies, layout queries in struct field /
  signature array lengths (needs lazy field resolution), Linux run of the twins, LSP / fmt-cx /
  tree-sitter for `static_assert` / `offset_of` paths (debt rows).
### H2.3b (branch `h2-3b-plain`, D672-D677)
- First commit (debt `H2.3a s2 review` bug): `Checker::late_names` = names of late (layout-
  query) consts; `holds_layout_query` treats a Name of one as late, so a chain folds in module
  order in `layout_constants()`. Test: chain of 3 + body array length in
  `test_layout_queries_in_constants` (fails on old: E0100 'A'). Manual 04 stale line,
  expressions.cpp shadow (`source` -> `pointee`).
- Plain: free `plain_type(program, t)` (checker.cpp after `laid_out`): padding = struct
  alloc size vs sum of field alloc sizes (all-Plain fields have no inner padding). Bound
  `Plain` = `GenericParam::plain_bound` (resolve_bounds), checked in `check_instance_bounds`
  (struct / enum instances), call bounds (`generic_call`) and counted in `make_instance`'s
  `bounded`; `impl Plain` refused in the impl pass (D676).
- Byte ops: `Checker::byte_operation` (memory_intrinsic dispatch), lowering
  `Backend::byte_operation` (into() for aggregate targets, pointer_method for SSA); borrow:
  borrowing.cpp raw-view branch treats `bytes_of[_mut]` as anchored. Test
  `test_plain_byte_ops`: each op O0 + O2, A8 / A10 / A11 / A25, E0831 / E0830, generic
  instance pass / fail, struct bound, impl Plain, escape E0204, Rhift H2-3 header parse.
- `T: Plain` gives the parameter a traits object (copyable, D677); Copy-bound check accepts
  a declared `plain_bound`.
- Left: debt rows `h2-3b-plain` (cross-module late consts, generic bitcast, Linux, editors).
### H2.3c (branch `h2-3c-uninit`, D678-D680)
- First commit: h2-3b review nits (Plain + Linear -> E0102, byte_operation early return
  for non-byte ops, generic Plain instance pass / padded fail tests).
- `stdlib/std/memory.cx`: `pub struct Uninit<T> { value: T; }` + methods (new / as_ptr /
  as_mut_ptr / write / unsafe assume_init) written in Crux over raw pointer ops; checker:
  `uninit_value` intrinsic (memory_intrinsic, std.memory only), `never_drops` set in
  make_instance and honored by settle_traits + holds_linear, Linear write E0830 at the
  MethodCall dispatch (D589). Lowering: `uninit_value` = no store in into(), poison in SSA.
  Parser: `member_name()` (D678).
- Test `test_uninit`: each op O0 + O2, `Uninit<u32[64]>` placement, Rhift H2-2 out-param
  (`create(.., d.as_mut_ptr())` then `assume_init` in one unsafe block), A9 happy path,
  generic `wrap<T>`, destructor count (0 for an unread Uninit<D>, 1 after assume_init),
  rejects (assume_init E0830, `.value` / literal E0111, wrong type, `let` slot E0104,
  internal name E0901, Linear write E0830; unsafe Linear write + forget accepted). Fails on
  old: E0003 (`.new`).
- Soundness probes: copy (Uninit<T> copyable iff T; copying uninit bytes is a memcpy, reads
  still need assume_init); return / struct field (no cleanup: a struct holding Uninit<D>
  never drops D); field read / literal E0111; match (structs are not matched); closures
  (not in the language yet, R4d); `as_ptr` from `&self` + `cast_mut` write = UB-doc (D586).
- Left: debt rows `h2-3c-uninit` (chained `u.as_mut_ptr().cast<U>()`, struct-field drop test,
  editors, Linux).
### H2.4a (branch `h2-4a-checks`, D681-D684)
- First commit: chained `u.as_mut_ptr().cast<U>()` (h2-3c debt): `method_hint` binds the
  owner generics (D476) from the receiver instance when the method has none of its own.
  Test in `test_uninit`; old: E0102 "type 'u32[4]*' has no methods".
- Driver (`src/main.cpp`): `--unsafe-checks=on|off` -> `LoweringOptions::unsafe_checks`
  (default `!release`); non-default -> `CguKeyContext::unsafe_checks` + `NoopRequest::unsafe_checks`
  (D681); `capabilities.unsafe_checks` {settings, default, checks}; help line.
- Lowering: `Backend::aligned(ptr, pointee, span)` (no IR when align <= 1 or `void`) and
  `nonzero(ptr, span)` in `ir.cpp`, both via `guard` with categories `P0008.alignment` /
  `P0008.zero` (D682). Sites (`expressions.cpp`): `address()` Dereference of a raw pointer unless
  `raw_place` (set by RawAddress, cleared for index / pointer operands, D683); `into()` read;
  `pointer_method` aggregate + scalar read / write / volatile, drop_in_place, copy /
  copy_nonoverlapping (both pointers) / set_bytes, from_raw_parts (data), makers, transmute to
  `T*`. `into()` Present of a maker -> present = addr != 0, no check (D684).
- Test `test_unsafe_checks`: 16 checked ops each fire at O0 and O2 + `--unsafe-checks=on`, none
  at O2 / O0 + `off`; unaligned / `&raw *p` / aligned / `T*?` makers run clean; IR has `P0008`
  only with checks; same output + cache across flag flips (on / off / on / O2 / O2 + on) gives the
  right behavior each time; bad value E0005; capabilities. Old: E0005 on the flag. Manual ch. 4
  `raw_misaligned` (expect-panic) + ch. 2 flag line + ch. 13 row.
- Left: debt rows `h2-4a-checks` (crux.exe manifest setting, Linux run, A20 ZST test).
### H2.4b (branch `h2-4b-checks`, D685-D686)
- First commit (h2-4a review nits): `raw_place` cleared by `Backend::ValueScope` at every
  `expression()` / `into()` entry (was: only the Dereference operand + Index index), so values
  reached through other `address()` cases are checked; `&raw g(*p)[0]` (old: exit 7) fires.
  `T*?` makers via return / call argument = None at 0 (D684) tested.
- Lowering (`ir.cpp`): `offset_checked` (D686; `pointer_method` add / sub / offset before the
  GEP; wrapping_* never), `disjoint` (copy_nonoverlapping, A13: both wrapped differences `<
  bytes`), `slice_length` (from_raw_parts, A24) + `nonzero` on its data (D685). Categories
  `P0008.overflow` / `.overlap` / `.slice`; capabilities `unsafe_checks.checks` lists all five.
- Test `test_unsafe_checks_overflow`: 11 checked bodies (offset(isize::MIN), negative offset
  wrap, add > isize::MAX bytes, byte add wrap, sub below 0, 3 overlaps, 2 slice lengths, null
  view) fire at O0 and O2 + on, none at O2 / O0 + off; 5 clean bodies (wrapping, in-range
  chain, adjacent copies, length 0 / 16 bytes) exit 7 both modes; IR: wrapping_add body has
  no `inbounds` / P0008, add has `inbounds` and P0008.overflow only with checks. Manual ch. 4
  text + `raw_overlap` (expect-panic), ch. 13 row.
- Left: debt rows `h2-4b-checks` (Linux run, ZST no-IR test, count * size overflow in overlap).

### H2.5 (branch `h2-5-unsafe-doc`, D687)
- First commit (h2-4b nit): `count > isize::MAX / size` branch tested on sub / offset, element
  size 1 and 4096 (`u64[512]`), and the from_raw_parts slice length for both sizes.
- R2 retype (D687): `retype_primitive` (`src/checker.cpp`) matches `<alias>.from_utf8_unchecked`
  where the alias is an import of `std::string::StringView` (`Unit::builtin_types`), or bare
  `StringView` in shipped std; E0830 outside `unsafe { }` as before. No other R2-era special
  case existed. `utf8.cx` keeps its unsafe block + SAFETY comment. Test
  `test_unsafe_fn_rules`: aliased import runs (exit 2), outside unsafe E0830, no import E0110,
  bind / return of the result E0902 (review fix: it was accepted and could dangle).
- Manual: new `14-unsafe-raw-memory.md` (ch. 4 `## \`unsafe\` blocks` moved by script, modules
  `structs::raw_*` -> `raw::raw_*`): unsafe blocks / fns, raw pointers, arithmetic + provenance,
  reads / writes / copies, raw views + `from_utf8_unchecked`, layout + `static_assert`, Plain, Uninit,
  unsafe checks (P0008 table), diagnostics summary -> ch. 13 code index. Ch. 4 keeps a link
  section; ch. 13 E0830-E0836 / P0008 rows, ch. 2 flag link, LSP hover links
  (`src/lsp/features_builtins.cpp`) and `src/diagnostic_index.inc` (regen) point at ch. 14.
- Left: formatter / grammars = lane C (editors/ untouched); project manifest `unsafe_checks`
  setting -> debt row retargeted HX.

### H2.6 (branch `h2-6-phase-end`, D688; phase end)
- First commit (main red): v0 seed `raw_pointer_dereference_requires_unsafe` expected E0401; the
  live spec numbers a raw op outside `unsafe` E0830. `conformance_cases.json` is hash-pinned ->
  approved amendment in `design_extensions_manifest.json` (code renumber only, original bytes in
  `archive/original`), case + `generic_cannot_hide_borrowed_storage` (already E0204) join
  `supported_seed_cases` (`src/main.cpp`).
- Security review (untrusted input = source text; ~160 hostile programs, `cruxc check` / build +
  run O0): results below. One finding fixed (D688), one debt row.
  - Gating: every spec list-item-3 op (`*p` read / write / compound / `&*p`, add / sub / offset /
    diff, read / write + unaligned / volatile, drop_in_place, copy / copy_nonoverlapping /
    set_bytes, with_exposed / without_provenance, transmute, assume_init, from_raw_parts[_mut],
    unsafe fn / method / static / interface calls, `try` of one) -> E0830 outside `unsafe { }`,
    also reached through an `unsafe fn` body (not an unsafe context, spec section 15), defer,
    generic / method / destructor bodies, conditions, after a closed block. `p + n` / `p[i]` E0830.
    Const / static_assert / array-length positions refuse raw ops (E0830 / E0901). Safe ops
    (wrapping_*, cast, addr, expose, `&raw`) stay safe; `&raw mut` of an immutable place E0104.
  - Plain / size: bitcast / zeroed / bytes_of[_mut] / read_from on bool, enum, pointer, reference,
    optional, view, padded struct (also nested / generic instance), dtor struct -> E0832;
    `T: Plain` bound with bool (explicit + inferred + generic struct) E0832; size mismatch E0831
    (bitcast + transmute); generic bitcast / transmute E0831 (sizes unknown); unbounded generic
    zeroed refused.
  - Uninit: field private, literal refused, `as_ptr().read()` unsafe, `write` of Linear unsafe
    (D589, existing test).
  - Views: raw-part view / `&*p` escape E0204; `from_utf8_unchecked` bind E0902 (H2.5 test).
  - Checks (P0008, O0 default; O2 + `--unsafe-checks=on` in tests): alignment on read, volatile,
    drop_in_place, set_bytes, from_raw_parts, field of `*p`, `&*p` use; zero address on
    with_exposed / without / transmute / null view; overflow on add / offset; overlap; slice
    length both views; read_from P0006 (incl. wrapping offset).
  - Finding (fixed, D688): `copy*` / `set_bytes` byte count `count * size` wrapped silently: a huge
    count copied / filled a short prefix and passed the overlap test. Now P0008 address overflow
    (`Backend::count_checked`, `src/lowering/ir.cpp`); 3 rows in `test_unsafe_checks_overflow`
    (old: exit 7, shown failing).
  - Hostile shapes: 2000-deep `*` types, 5000 derefs, 3000 `&raw`, 3000 nested `unsafe`, 3000-deep
    `offset_of` paths, huge array `size_of`, recursive struct -> E0002 / clean diagnostics, no crash.
  - Std trusted items: `Uninit.write` / `assume_init` (`std/memory.cx`) and `utf8::view`
    (`std/string/utf8.cx`, SAFETY comment) are the only std `unsafe` blocks; each sound under its
    stated contract.
  - Debt (not unsafe-boundary; Linear inert): a `T: Linear` value passes an unbounded `U` (`sink<T>`
    / `Uninit<U>.write`), so a Linear value can be dropped through a generic. Waits on linear types
    (spec 9 / section 11, lane A).
  - Test `test_unsafe_boundary_review` pins the gating shapes (14 bodies).

### H2.6b (branch `h2-6b-main-red`; main-red fixes before the H2 push)
- G3: a generic instance names its IR struct `crux_user_Holder<Pair<u8, i32>>`; text IR printed it
  unquoted -> sink check parse error (E9000). `lowering::llvm_name(sigil, name)` (builder.cpp; was
  text_sink's function_name) now spells both `@fn` and `%type`; `IrTypes::named` quotes, the API
  sink strips quotes (`unsigiled`), `Backend::define_named` accepts `%"crux_user_..."`. Test
  `test_sink_check_quotes_generic_named_types` (fails on old); `test_generic_types` pins quoted.
- G8: checker.cpp tidy (reserve, `+=` message, shadow renames, constexpr name array), ir.cpp
  `disjoint` param shadow. No NOLINT.
- Nits: `slice_length` + `count_checked` -> `Backend::byte_span_checked(count, element, category,
  span)`; ROADMAP Sign-off (H2) rewrapped. No D-ids used (D689 still free).
- Found on the rebased tip (other lanes): `check_cpp.py` stops at the first failing file, so the
  H2.6 G8 list was partial. Fixed here: instances.cpp reserve (`c struct` E0003 -> E0901 was
  fixed on main by lane A ec69fbe3 meanwhile). Left as debt rows (lane A / C): Program
  exception-escape, parser + lsp + lex_probe tidy, E0411 vs E0003 privacy test.

### H2.6c (branch `h2-6c-g8`; G8 sweep across lanes, push blocker)
- `check_cpp.py` tidy loop runs every source, then fails listing all red files (checked with a
  fake clang-tidy failing two seeded files: both listed, exit 1).
- Program / checker `Conformance` / `ResolvedInterface` / `ListConformance`: implicit move hits
  MSVC's allocating std::set / std::map move (only bad_alloc escapes) -> NOLINTNEXTLINE + reason,
  same as `Partition` (codegen/cgu.hpp). Not unique_ptr (debt row's idea): every use changes while
  lane A edits checker.cpp; a noexcept wrapper would be flagged itself. No D-id (D689 still free).
- Rest local: shadow renames (parser `depth` x3, checker `resolved`, lsp `params` / `pending` /
  `from`), parser `Self.Name` / `T.Name` branch merge, `std::move(first)`, lex_probe strtol +
  catching main. Rebase onto lane A's IS1 A3 brought one more: E0415 statement message string
  concat -> `+=`; next rebase (IS1 A4 / C3): E0416 message concat, conformance completion
  `Candidate` missing-field-initializers + concat. All 107 C++ sources tidy clean on the tip.
- G3 red on the tip (not tidy, other lanes): ir-sink-equivalence sanitize_address on generic
  drop glue -> debt row `h2-6c G3`, push blocker.
### H2.6d (branch `h2-6d-g3`, D689; push blocker)
- G3 red `h2-6c G3`: `lower_to_llvm` added `sanitize_address` to every defined function of the
  built module after lowering; TextSink never printed it -> sink check E9000 on every sanitizer
  build (first sorted entity = generic drop glue `@"crux_drop$...`). Fix D689: new
  `Attribute::SanitizeAddress`, `ModuleBuilder::every_function` set by Backend, merged in
  `FunctionBuilder::define` (all glue + instances + crux.fault) and passed to
  `Sink::entry_point` / `fuzz_entry_point`. Only per-function attr site found (grep
  `LLVMAddAttributeAtIndex`). Test `test_sanitize_address_sinks_agree_on_glue` (Holder<T> of
  owners + Pair aggregate): E9000 on old, green on new.
- NOLINT nit: Conformance + Program -> inline `NOLINTNEXTLINE(check): reason`.
- G3 run 1 on tip: 1 other red, ir-sink-equivalence test_layout_queries_vs_clang (st<T>, D668):
  built `getelementptr (i8, ptr null, i64 4096)` vs parsed text folded (DataLayout) to
  `inttoptr (i64 4096 to ptr)`. Sink check now spells the null byte GEP as the inttoptr
  (`fold_null_byte_gep`, sink_check.cpp). G8 + G3 rerun on the final tip still owed.

### H2.3b leftovers (branch `h2-3b-leftovers`, D690-D691)
- Sink check: `fold_null_byte_gep` now takes `[inbounds] (T, ptr null, i64 N)` for T = iN
  (power-of-two bytes) / half / float / double -> `inttoptr (i64 N*size)`; ptr / aggregate
  elements stay unfolded (target sizes). Unit `null_pointer_offsets` (tests/llvm_sink.cpp):
  byte, negative, wide, wide inbounds, byte inbounds through both sinks; wide failed on old.
- Cross-module late consts (D690): `Constant::late` (crux.hpp) set where D671 defers a const;
  `Checker::names_imported_late_constant` (module_member -> find_constant -> late) feeds
  `holds_layout_query`. Test `test_layout_query_constants_across_modules` (chain across 2
  modules, static_assert, body array length, O0 + O2; private late const E0111); cycle case
  E0100 added to `test_layout_queries_in_constants`. Failed on old: E0901.
- Plain for tuple / Simd / f16 / bf16 / distinct: types not in the language yet -> rule
  recorded (D691), ROADMAP L2 / H7.2 / H7.3 rows point at it; no code.
### Rhift H2-4 / H2-5 close (branch `g1-rows-b`, D894, D895)
- Audit: raw views (H2.2c), P0008 null / align / length checks (H2.4b, `test_unsafe_checks_overflow`, `test_unsafe_checks`),
  anchor scoping (D574 / D660, `test_raw_views`) and D572 foreign provenance all existed; the missing piece was
  the C twin (D578).
- ctest `c-foreign-twins` (`tests/interop_twins/test_c_foreign.py`): vkMapMemory-shaped map (pointer via
  `(void*?)*`, length from byte size) -> `SliceMut<u32>`, read C's values, write back, C reads them; a C write
  behind the view (opaque call) is seen at O2 (no cached load); vkGetInstanceProcAddr-shaped generic pointer
  -> `transmute<Binary>` -> call; real `GetProcAddress(GetModuleHandleW("kernel32.dll"))` / `dlsym(RTLD_DEFAULT)`
  for the pid fn vs C's own call. O0 + O2, Windows host + Linux leg by hand in WSL (mirror build): all pass.
