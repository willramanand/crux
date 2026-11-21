# Aggregate values in memory (R1b)

Condensed at D4 (docs-consolidation.md): R1b done. Full original text (lowering API, frame, internal ABI,
migration, file map, steps, verification, risks, per-step implementation notes):
`docs/archive/design/aggregate-memory.md`. Step numbers cited by code / tests (e.g. "step 3") refer to that copy.

## Problem

`src/llvm_backend.cpp` keeps structs, enums `{i32, {v0}, {v1}…}`, results, optionals `{i1,T}` and arrays `[N x T]` as SSA
aggregates. That means whole-aggregate `load`/`store`, `insertvalue`/`extractvalue` (Variant 480-503, Initializer 585-605,
Present 569-577, Try 458-476), aggregate `phi` (`??` 675, match 819-827), by-value params (1155, 1172-1174) and returns
(1008, 471). LLVM splits these per element -> superlinear cost. By-value copy of a struct with u8[N] (clang 23.1.1,
Windows): 4 KiB 1.7 s, 8 KiB 5 s, 16 KiB 18 s, 32 KiB 83 s. 64 KiB crashes clang (-O0 isel segfault, -O2 OOM). R1
therefore caps array-bearing values at 4096 B (`array_value_limit`, `validate_array_storage`; E0002).

Measured probe (hand IR, same clang): `%S = {i32,[1048576 x i8]}` with memcpy copies + sret call compiles in 82 ms -O0 /
69 ms -O2 -> memory form is cheap. New limit = stack frames:
- clang does no stack slot sharing at -O0 -> every temp is its own slot.
- Windows main stack = 1 MiB default (link in main.cpp sets no /STACK).

Goal: values live in memory, no semantic change, P0001-P0006 guards still precede UB, no -O2 runtime regression,
cleanup/drop/defer/match/try/optional/owned behaviour identical, limit -> 1 MiB exact bytes.

## Decisions

### Representation (one uniform rule, by type)

- Scalar (SSA): `bits()` types, `&T`/`&mut T`/`own T` (ptr), `Slice<T>` `{ptr,i64}`, overflow pairs `{iN,i1}`.
- Memory: named struct, enum, `Result`, optional, sized array. Unsized `T[]` never a value.
- No size threshold inside bodies: SROA/mem2reg recover small allocas at -O2 (verify, step 7). Thresholds live only in
  the ABI layer (below).

### Copy-timing rules (the "no semantic change" core)

- A *Snapshot* is a private copy taken where today's code does its SSA `load`/`expression()`. `view(place)` without
  copy is legal only when every read finishes before any other user code or cleanup runs.
- *Fresh* dest = not reachable by the expression's evaluation nor by user code until the consumer sets the live flag.
  Fresh: scratch, owned temp, Temporary slot, match slot, defer arg slot, Binding's own slot, return slot, Indirect
  arg slot. Never: an Assign target or any live place.
- Live flags are still set only by consumers after full construction. Owned temps stay authoritative until `consume()`.
  Bitwise duplicates are harmless: ownership = flags.

| site | rule |
|---|---|
| Binding | `into(expr, slot)` direct |
| Assign | `address(place)` first -> `into(rhs, %agg)` -> drop old -> `copy(target, %agg)`. Covers `x = S{a: x.b, b: x.a}` |
| call args | in arg order, `into(arg, fresh arg slot)` (snapshot; later args may mutate, `f(s, &mut s)`); Direct class: `load` at arg position |
| call result | Indirect: sret = consumer's fresh dest; Direct: `store` call value to dest |
| Return | `into(expr, %retslot)` -> consume -> flush -> `cleanup_from(0)` -> ret. Defers see post-capture state, as today |
| Try | error edge: store tag 1 + copy error payload into `%retslot` BEFORE flush/cleanup; success: copy payload -> dest |
| IfLet | tag load -> copy payload to binding slot BEFORE `flush_temporaries` (unconditional, = today's SSA capture); live flag only on yes edge |
| `??` | `view(a)`; yes edge copies payload immediately; fallback `into(b, dest)` on no edge; no phi |
| match | non-borrowed: `into(scrutinee, %matchN)` (snapshot); bindings copy from GEP of `%matchN`; value arms `into(arm, dest)`, no phi |
| Defer | `into(arg, %deferN.argI)` at defer time; cleanup passes slot pointers |
| New | `into(payload, %agg)` -> `crux_allocate` -> copy. Keeps alloc order vs nested `new` (`resources()` asserts ids/frees) |
| Member of rvalue | `view(base)` -> GEP -> load/copy |
| Initializer / Variant / Present / ArrayLiteral | fields written into GEP(dest) in written order; `consume` after all fields (unchanged) |
| Null / empty init / all-zero literal | tag store / nothing / `memset`. Inactive enum payload bytes uninitialised (drops and matches switch on tag first) |
| constant ArrayLiteral | `private unnamed_addr constant` global + memcpy |
| repeat literal `[v; N]` (R1c) | `into(v, dest[0])` then loop or memset; IR O(1) in N |

IR size stays O(source), never O(array length): no per-element unrolled copies or zeroing.

### Limits + stack (security-review point: resource bounds on untrusted source)

- One exact `storage_layout(T) -> {size, align}` (natural layout; all profiles 64-bit).
  - Used by the checker layout lambda and `validate_array_storage`.
  - Cap: 1 MiB real bytes for every value type: locals, params, results, fields, optionals.
  - Old estimates (8 B per scalar, +8 optional, 8 tag, >= 8 empty) are >= exact -> every accepted program stays
    accepted (monotone). Today a struct holding `u8[131073]` is rejected as "exceeds 1 MiB" (128 KiB real).
  - Without this, lifting 4096 leaves locals bounded only by 2^31 elements -> 2 GiB alloca.
- Windows link `-Wl,/STACK:8388608` = Linux/macOS default 8 MiB main stack. Overflow stays a probed OS fault, never a
  silent skip past the guard page.
- No per-function frame-budget diagnostic in R1b.

## Calls (lead accepted planner defaults)

1. Uniform memory in bodies; thresholds only in ABI (Direct <= 16 B, array-free).
2. Explicit caller copy + noalias pointer, not byval; sret first param.
3. Exact layout, 1 MiB cap for all values; layout lambda switched (monotone).
4. Windows `/STACK` 8 MiB; no frame-budget diagnostic.
5. IfLet copies payload before flush unconditionally.
6. Inactive enum payloads uninitialised.
7. Enum layout stays non-overlaid; overlaid union payload = later phase (halves Result copies/frames).
8. File split into `src/lowering/`.

## Spec questions

- Stack exhaustion: resolved -> `P0007` panic later (R6 handler); limits = impl limits. Original note: OS fault
  (Windows 0xC00000FD, Linux SIGSEGV) without location. Already true for recursion. -> asked user 2026-11-16.
- Repeat initializer: resolved (`[value; N]`, `docs/archive/spec/Crux_Arrays_Text_Amendment.md`, R1c).

## Existing findings (latent)

- Drop synthesis has no Array branch -> falls into `structures->at` (out_of_range). Blocked today by E0901. Needed when
  owning arrays land.
- Slice/index/length hardcode `i64` instead of `ty(usize)`. Breaks only on future 32-bit target.
- ArrayLiteral constant test sniffs text (`values.back().front() != '%'`); `front()` on empty string UB if an element
  ever lowers to nothing. Replace with constant-ness flag in step 3.
- `guard()` emits one message global per check -> IR bloat O(#checks); dedupe by category.
