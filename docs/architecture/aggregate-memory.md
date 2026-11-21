# Aggregate values in memory (R1b)

Planner report 2026-11-16, saved by lead. Steps <= 8; overflow -> later phase.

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

## Approach

### Representation (one uniform rule, by type)

- Scalar (SSA): `bits()` types, `&T`/`&mut T`/`own T` (ptr), `Slice<T>` `{ptr,i64}`, overflow pairs `{iN,i1}`.
- Memory: named struct, enum, `Result`, optional, sized array. Unsized `T[]` never a value.
- No size threshold inside bodies: SROA/mem2reg recover small allocas at -O2 (verify, step 7). Thresholds live only in
  the ABI layer (below).

### Lowering API (replaces "expression() returns SSA string"; clang Scalar/Agg/LValue split)

- `std::string scalar(const Expr&)`: scalar types only. A memory type throws `logic_error` (catches missed sites).
- `void into(const Expr&, const std::string& dest)`: memory types. Writes value into `dest`. dest MUST be fresh.
- `std::string address(const Expr&)`: places (existing contract, unchanged).
- `std::string view(const Expr&)`: pointer readable now. Place -> its address, no copy. Rvalue -> materialised into its
  owned-temp slot (`%otN`) or a scratch `%aggN`.
- Representation is static per type -> no tagged Value union in the compiler.
- Helpers: `copy(dst, src, T)` -> `llvm.memcpy.p0.p0.i64` with size `ptrtoint (ptr getelementptr (T, ptr null, i32 1) to
  i64)` (already used by New; clang 23 folds it). `zero(dst, T)` -> `llvm.memset`. Field/element/tag access = GEP +
  scalar load/store.
- Alignment: typed allocas; LLVM picks align. memcpy carries no align attrs (InferAlignment recovers at -O2). Frontend
  hardcodes no align numbers.

### Frame (entry-block allocas, no pre-pass)

- Body is emitted to a side buffer. `Frame::slot(T, name)` appends `alloca` (+ `store i1 false` flag init) to the
  prologue buffer. Function text = header + `entry:` + prologue + body.
- Removes the fragile prediction pass `expression_allocas`/`allocas`.
- Every alloca stays in the entry block -> static, probed by prologue (`__chkstk` / `"probe-stack"="inline-asm"`),
  promotable by SROA.
- Names kept: `%s<sym>`, `%live<sym>`, `%otN`, `%deferN.*`, `%matchN` (non-borrowed only; a test asserts borrowed
  matching has none). New: `%aggN` (scratch), `%retslot`.
- Gotcha: `cleanup_deferred` needs the call's owned temp; create it on demand there (that call never passes through
  `expression()`).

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

### Internal ABI (`define internal` only; `main` + runtime decls fixed)

- `classify(T)`:
  - Scalar -> unchanged.
  - Memory with no array inside and natural size <= 16 B -> **Direct** (first-class SSA at the boundary only: callee
    stores `%argI` to slot, `ret` loads `%retslot`).
  - Else **Indirect**:
    - param = `ptr noalias` to the caller's fresh copy. Callee uses it as `%s<sym>` directly (no copy), owns it, drops
      it if cleanup.
    - return = first param `ptr noalias sret(T) %ret` (= `%retslot`).
- Why Direct: probe of noinline `{i32,{i32},{i32}}` return at -O2 -> direct form shrinks to one `mov`; sret costs 2
  stores + reload. Every fallible fn returns Result.
- Why not `byval`: copy hidden in outgoing-arg area; explicit caller copy keeps evaluation order visible (clang Win64,
  Rust do same).
- `noalias` proven by construction (fresh slot); IMPLEMENTATION.md decision 3 ("no unproved alias promises") gets this
  proof. `readonly captures(none)` only for immutable, non-`var`, non-cleanup params, step 7 after A/B. Never
  `noundef` on Direct aggregates (inactive payload undef).
- M3a C ABI = sibling layer (`c_abi.cpp`) adapting memory values at extern boundaries. Bodies ABI-agnostic.

### Migration (each step green)

- Family flip via `repr()`: arrays + structs, then optionals + enums + results.
- Shims while mixed: `to_ssa(ptr,T)` = load, `to_mem(ssa,T,dst)` = store, at unflipped constructors/projections and
  call boundaries until the ABI step.
- The 4096 cap stays until shims are gone -> shims never see big values.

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

## File map

- `src/lowering/` (new; replaces `src/llvm_backend.cpp`; `llvm_ir()` signature in crux.hpp unchanged):
  - `backend.hpp`: Backend class decl, internal only.
  - `ir.{hpp,cpp}`: Frame, naming, line/instruction/begin/jump, guard, copy/zero/size helpers, intrinsic registry.
  - `types.cpp`: `ty()`, `repr()`, `abi_size()`, named type decls, constant globals.
  - `abi.cpp`: `classify`, signature/call/prologue/return-slot emission.
  - `expressions.cpp`: scalar/into/view/address, match, try.
  - `statements.cpp`: statements, scopes, defer.
  - `module.cpp`: `run()`, drop synthesis, `llvm_ir()`.
- `CMakeLists.txt` source list. Gotcha: pre-push check (`scripts/check_cpp.py`) rejects untracked source files ->
  `git add` before running it.
- `src/checker.cpp`: `storage_layout`, caps, diagnostic texts.
- `src/main.cpp`: Windows stack flag.
- `tests/test_compiler.py`: new tests below; update R1 limit rejections.
- `scripts/benchmark_compile.py` (new), `scripts/ir_snapshot.py` (new), `scripts/benchmark_runtime.py` (kernels).
- Docs: IMPLEMENTATION.md (decision 3 proof; outdated insertvalue paragraph; limits), PERFORMANCE.md, arrays-slices.md
  notes, ROADMAP. Data: `benchmarks/performance/<date>/compile-*.json`.

## Steps (sequential; 1 || 2 possible in separate worktrees)

1. [S] Harness + baseline. ~350 lines py, low risk.
   - `benchmark_compile.py`: shapes copy-chain (binding / assign / param / return), optional, enum-match, result-try,
     zero literal, const literal. Values = struct of `u64[k]` fields. Sizes 1, 4, 16, 64, 256, 1024 KiB; O0 / O2;
     3 samples; timeout 300 s. Records `--timings` llvm_ir / object_generation, exit kind (ok / E0002 / crash /
     timeout), IR bytes, run result. Max frame: clang `-S` on cached `module.ll`, parse `.seh_stackalloc` (Windows) or
     `-fstack-size-section` + `llvm-readobj --stack-sizes` (Linux).
   - `ir_snapshot.py`: build every `case_*` fixture left by a suite run, copy `module.ll` via cache metadata, diff mode
     with `--normalize-prologue`.
   - Runtime kernels: noinline struct-by-value step fn, Result+try loop, optional `??` loop, enum match loop, array
     param u8[64] by value, each with C reference.
   - Baseline = R1 HEAD Release; for > 4 KiB a scratch worktree with `array_value_limit = 1<<20` (never committed).
   - Check: scripts run clean; baseline JSON saved, reproduces lead numbers +-noise (64 KiB = crash recorded).
2. [O] Split + Frame. ~1300 moved, ~150 new; low-medium risk.
   - Commit A: split only. Check: `ir_snapshot` byte-identical over suite corpus.
   - Commit B: Frame replaces alloca pre-pass. Check: suite green Win Debug; normalized diff = prologue order/names only.
3. [O] Memory repr for arrays + structs (Initializer, ArrayLiteral global/memset, Member, Index, Name, Deref,
   Temporary, Move, New, Binding, Assign, Return, defer capture, owned temps). Boundaries via shims. ~350 lines,
   medium risk. Check: full suite Win Debug; new `test_aggregate_copy_semantics` O0 + O2 (copy independence,
   `f(s, &mut s)`, swap-assign, defer arg mutated after capture (`defer bump(&mut x); return x;` is
   checker-guarded: E0202, the deferred loan conflicts with the return's read), New alloc order via
   `resources()`); IR grep: no insertvalue/extractvalue/phi on struct/array types.
4. [O] Optionals + enums + results (Present, Null, OptionalTest, `??`, IfLet, Variant, match slots/bindings/arm
   results, Try payloads). ~350 lines, medium-high risk. Check: suite (`resources()` tests assert exact drop/free
   order); copy-semantics test extended: IfLet on place with temporaries, `??` fallback, match value arms, try in 2nd
   arg after owned 1st arg.
5. [O] ABI flip: classify, Direct/Indirect params, sret, `%retslot`, call / defer / try / return; delete shims.
   ~250 lines, medium-high risk. Check: suite O0 + O2; new `test_aggregate_ir_gate` parses `module.ll`: zero aggregate
   insertvalue/extractvalue/phi (slice + overflow pairs excepted); aggregate load/store only for Direct types adjacent
   to call/ret; every Indirect param `ptr noalias`, every memory return sret or Direct.
6. [O] Limit lift. ~150 C++ + tests, medium risk; security review here.
   - `storage_layout` + 1 MiB caps + Windows 8 MiB stack.
   - `test_large_aggregate_values`: 64 KiB + 1 MiB through all shapes, O0 + O2, Win + Linux. Must FAIL on pre-R1b
     binary (E0002; patched limit -> crash); show and record.
   - Rejections: > 1 MiB local / param / field / optional / result -> E0002.
   - IR-size assertion: 1 MiB program's `module.ll` << value size.
7. [O] Perf. ~150 lines, medium risk (alias promises = UB if wrong).
   - A/B runtime kernels Direct limit 0 / 16 / 32.
   - `readonly captures(none)` on immutable params.
   - Lifetime markers + statement-scoped scratch reuse IF O0 frame on any shape > (live copies + 2) x value size.
   - Check: kernel medians <= baseline observed max (PERFORMANCE.md method); frames recorded.
8. [S] Phase end: Win + Linux Debug/Release full ctest; compile A/B table; conformance wall time A/B; docs, CMake
   VERSION bump, ROADMAP ticks, reviewer + verifier (backend milestone).

Test cadence per step: targeted tests + full Win Debug before commit; Release/Linux only where step says (O2 checks)
and at step 8.

## Verification

- Semantics: full suite unchanged + new copy/alias/order tests, O0 + O2, Win + Linux.
- Safety: existing P0001-P0006 tests both modes. New P0006 through an Indirect param array inside an optional struct at
  O2 (guard before GEP/load).
- Compile time: no crash/timeout <= 1 MiB; 1 MiB per shape < 5 s O0 and O2; t(1 MiB)/t(64 KiB) <= 4; <= 4 KiB no
  slower than baseline band.
- Runtime: kernels vs baseline + C reference. Frames: O2 <= baseline; O0 bounded as in step 7.

## Risks

- Copy-timing rule missed at a site -> silent value change. Rules table + tests per row; `scalar()` throws on memory
  types.
- Wrong noalias/readonly -> -O2 miscompile. Proofs in IMPLEMENTATION; readonly gated in step 7.
- -O0 frames larger than -O2 (no slot sharing) -> overflow only in Debug. Copy straight into destination, 8 MiB stack,
  step 7 scratch reuse.
- Small-aggregate regression if SROA misses -> Direct class + kernels.
- 8 MiB reserve affects every executable (virtual reserve only; threads R8 need own policy).
- WSL Linux Debug suite 2-3x slower -> keep big tests to a few builds.

## Bump plan

- No on-disk format change: IR internal; `interface_text` unchanged; cache key hashes compiler binary -> keep
  `crux-cache-2`.
- CMake `project(VERSION)` patch bump at step 8.
- No capability flag; limits documented in IMPLEMENTATION.md.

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

## Implementation notes

Shipped in 0.3.8 (Windows + Linux). Results: `docs/PERFORMANCE.md` "Aggregate
values in memory (R1b)", raw `benchmarks/performance/2026-11-17/`.

- Steps 1-2: harness (`benchmark_compile.py`, `ir_snapshot.py`, aggregate runtime kernels), R1 baselines in
  `benchmarks/performance/2026-11-16/`, `src/lowering/` split (byte-identical IR) and on-demand Frame slots.
- Step 3: arrays + structs in memory. `view()` (readable pointer, places never copied), `into()` (build straight into
  a destination), `construct()` (literal fields through GEPs). Constant array literals = one deduplicated private
  global + memcpy (replaces operand text sniffing); assign goes through a scratch slot (`p = P{a: p.b, b: p.a}`).
- Step 4: enums / optionals / results in memory. Null stores only the tag (inactive payload uninitialised, call 6);
  owned match scrutinee snapshotted into its match slot; value arms, `??` and try write the consumer's destination,
  so no aggregate phi remains (suite corpus: 5932 aggregate insertvalue/extractvalue/phi -> 0).
- Step 5: ABI flip as designed; load shim deleted, `expression()` rejects memory types.
- Step 6: limit lift (`storage_layout()`, exact natural layout, saturating; 1 MiB E0002 cap on every resolved value
  type; Windows `/STACK:8388608`). All-zero array literals (including nested) lower to `llvm.memset` instead of a
  constant global: the 1 MiB binding shape's `module.ll` went 921 KB -> under 64 KiB (asserted).
- Step 7: perf.
  - Direct limit 32 B, not 16 (call 1 changed by measurement). Kernel A/B at Direct limits 0 / 16 / 32: at 16 the
    32-byte `struct_step` state goes Indirect and runs ~6x slower (770 ms vs 120 ms baseline: sret copy
    store-forwarding stalls); at 32 the A/B build had struct_step at 121 ms (0.6% over the band) and the final binary
    has every kernel within the baseline band (struct_step 119.5-120.3 ms).
  - `readonly captures(none)` on Indirect params with immutable binding and no cleanup. Proof in IMPLEMENTATION.md
    decision 3; corpus scans (941 + 16595 IR files) found no store / memcpy-memset destination / sret through one.
  - Scratch reuse instead of lifetime markers: Indirect argument copies return to a per-function spare pool (by LLVM
    type) once the call returns; `scratch()` takes a spare first. -O0 has no stack colouring, so markers would not
    shrink -O0 frames; the pool does (64 KiB param shape 5x -> 2x value size).
  - Review fix: the step-7 pool held only argument copies, so discarded / viewed rvalues and each defer emission
    took a fresh slot per call site (14 sites of ~600 KB overflowed the stack; 4100 discards at 1 MiB = 4.29 GB
    frame). Every scratch slot is now recorded; a statement frees the slots it took when it ends, a scalar
    expression frees its own once computed, and each defer has one `%deferN.result` shared by every exit. Safe
    because nothing reads scratch after that point (bindings / assign / if-let / match arms copy out; borrowed
    rvalues are Temporary slots; no scalar result points into scratch); slots of an enclosing statement stay taken
    while its body runs.
  - Review fix 2: statement slots. Match scrutinees, `if let` / arm bindings, memory checker temporaries (rvalue
    receivers, rvalue array bases) and memory owned temporaries still took one slot per site (14 sites of ~600 KB
    overflowed). They now come from the same pool (`statement_slot`; symbols map to it through `place()`), freed
    only at statement end, never at scalar end (a scalar may point into a Temporary). Safe because each dies in its
    statement: if-let / arm binding scopes close inside it, the checker rejects a reference escaping them (E0204)
    or retained into a temporary (E0204 / E0902), scrutinees are copied out of or dropped in the arms, and
    temporaries / owned temporaries are consumed or dropped with the statement's pending temporaries, which every
    try / return / break / continue edge flushes first. `release_statement_slots` throws if a pending temporary or
    scope cleanup still names the slot. Kept per site, with reasons: block `let` / `var` locals (live to block
    end; sharing needs liveness, not lexical marks), parameters, `defer` captured arguments and its owned result
    (re-emitted at every exit, after the statements that took pool slots have ended), and scalar slots (<= 16 B:
    borrowed arm bindings, owner pointers such as an owner dereference's temporary, slices, drop flags).
    Regression guard for statement-end-only release: two live references into two receiver temporaries
    (`pick(mk(1).first(), mk(2).first())`) alias if Temporary slots are freed at scalar end (mutant run: wrong
    result), covered by `test_statement_slot_lifetimes`.
  - Measured -O0 bound: frame <= block locals + defer slots + sum over IR types of the most pooled slots of that
    type held at once by one statement and its enclosing statements, plus <= 16 B per scalar site. The pool never
    shrinks across types: sites of N distinct large types still take N slots (open, needs a size-class pool). 64 KiB shapes (unchanged by review fix 2):
    binding 5x = five locals, assign 4x = three locals + one scratch, optional 3x = two locals + one scratch, param
    2x = one local + one argument copy.
- Step 8: compile A/B table, conformance wall time, kernels and frames in PERFORMANCE.md; CMake 0.3.8.

Deviations:

- Cap lifted at step 6 as this doc orders (coordinator brief named step 8; step 8 here only measures).
- -O2 frames exceed the R1 baseline on some shapes (64 KiB: binding/param/return/literals 1x vs 0x, optional 2x vs
  1x). The baseline's SSA returns let LLVM delete dead copies outright; memory slots keep one. -O0 frames are all
  below baseline. Verification target "O2 <= baseline" not met; recorded rather than chased. -O2 frames follow the
  same per-function bound as -O0 (no lifetime markers, so no guaranteed colouring); on the 9 benchmark shapes they
  are <= 2x value size against the 8 MiB stack.
- Kernel `struct_step` +1.6% median vs R1 in paired runs (inside the baseline's observed max band).
- Linux Debug/Release ctest and Linux frames ran after the rebase onto the Q milestone (frames match Windows;
  the harness's Linux frame probe needed `-fstack-size-section`). Linux runtime kernels not run.
- Typed IR builder + clang-rejected-IR ICE (audit #6, ROADMAP R1b item 3) not done in this phase.
- `benchmark_compile.py` subtracts 24 bytes (not 16) of header from the data array, so a given size label is 8 bytes
  smaller than in the 2026-11-16 baselines; negligible against 16 KiB+.
