# Typed IR builder + clang-rejected-IR ICE (R1b step 9, audit #6)

Design 2026-11-17. Seams cite main @b79172a. No project CLAUDE.md: doc rules inferred from
`aggregate-memory.md` / `r1c-array-view.md` (steps <= 8 per phase, sections below). Two phases: 9a (steps 1-5), 9b (6-9).

## Problem

- `src/lowering/` emits IR as untyped strings: ~150 sites through `line()` / `instruction()` (`backend.hpp:70-93`,
  `ir.cpp:69-93`), types as text from `ty()` (`types.cpp:4-29`). Operand type is never checked against its use.
  Example: call operands are `"ty value"` strings, and `call_value` parses its own output back (`abi.cpp:103`,
  `substr(4)`).
- Malformed IR surfaces only when clang rejects `module.ll`: `main.cpp:656-658` -> `E9001 "LLVM object generation
  failed; see toolchain diagnostics"`. To the user it looks like a broken toolchain. The IR sits in `cache/staging`,
  and `ScratchDirectory` deletes that on unwind (`main.cpp:553-555`, `:206-222`), so no evidence is kept.
- Probe (clang 23.1.1, scratch IR): `-x ir` input is always verified. Bad operand type -> `f.ll:3:16: error: '%a'
  defined with type 'i64' but expected 'i32'`; dominance -> `error: invalid LLVM IR input: Instruction does not
  dominate all uses!`; parse -> `f.ll:3:8: error: expected instruction opcode`. All exit 1.
  `-x ir -S -emit-llvm -o F` = parse + verify only (good IR 0, bad 1). `-fsyntax-only` is unusable for IR (exit 1
  even on good IR).

Goal: (a) typed builder: values carry an IR type, and instructions are built through typed helpers that check
operands. A mismatch = internal error at emission (E9000), in Release too. (b) IR rejected by clang = ICE E9000 +
bounded IR dump at a printed path. IR text byte-identical across the whole refactor.

## Approach

### Type representation (`src/lowering/builder.hpp`)

- `IrType` = `const IrTypeNode*`, interned per Backend in `IrTypes`, keyed by exact spelling. `==` = pointer
  identity (cheap, so checks stay on in Release). Kinds: Void, Int(bits), Float, Double, Ptr, Struct (literal or
  named; fields), Array(n, elem). The node caches its spelling.
- `ir_type(const Type&)` mirrors `ty()` exactly: Result `{ i32, {T}, {E} }`, optional `{ i1, T }`, slice
  `{ ptr, i64 }`, `[N x T]`, `%crux_user_X`. `ty(t)` becomes `ir_type(t).text()` (one extra hash per call).
  - Named struct bodies are registered in `declare_types` (`types.cpp:51-72`), so `field()` knows the field types.
  - Field access on a named struct with no body -> ICE.
- `Value {IrType type; std::string text;}`: SSA value or constant operand.
- `Addr {std::string ptr; IrType pointee; std::string root;}`: a `ptr` with a compiler-side pointee type.
  - Opaque `ptr` means clang checks nothing about pointees. Without `pointee`, typed load/store/gep/memcpy would
    assert almost nothing (clang's CodeGen `Address` does the same).
  - `root` = the alloca / param / global it derives from; GEPs propagate it.
- `Label` = string.

### Builder API (`FunctionBuilder` per function, `ModuleBuilder` per module)

- Memory: `load(Addr)` -> `Value` of the pointee type. `store(Value, Addr)` asserts value type == pointee.
  `memcpy(Addr dst, Addr src)` asserts the pointees match (size = `size_of(pointee)`). `memset0(Addr)`.
  `stack_slot(name, IrType)` (not `alloca`: glibc defines that as a macro) / `flag(name)` replace `Frame::slot` / `flag` (`ir.hpp:14-28`; line text unchanged).
- Addressing:
  - `field(Addr, i, optional inner)`: `gep T, ptr, i32 0, i32 i[, i32 j]`; asserts struct kind + range.
  - `element(Addr arr, Value i64, inbounds)`: `[N x T]` -> T.
  - `offset(Addr elem, Value i64)`: unsized element pointer.
- Scalar ops:
  - `icmp(Pred, a, b)` / `fcmp(FPred, a, b)`: same int-or-ptr / float type -> i1.
  - `binary(Op, a, b)`: same type, op legal for the kind.
  - `unary` (`xor -1`, `fneg`).
  - `cast(CastOp, v, IrType)`: sext/zext widen int, trunc narrows, fp ops on fp kinds, etc.
  - `extract(agg, i)` / `insert(agg, v, i)`: literal struct, index in range.
  - `overflow(op, a, b)` -> `{value, i1}` (declares the intrinsic on first use, same text/order as
    `expressions.cpp:147-151`).
- Control:
  - `br(Label)` / `br(Value i1, Label, Label)` / `switch_(Value i32, Label, cases)` / `ret()` / `ret(Value)`
    (asserts the function result type) / `unreachable()`.
  - `phi(IrType, {(Value, Label)})`: asserts each incoming type.
  - `label()`, `begin()`, `jump()`, `current()`, `ended()`: state moves from Backend.
  - `guard(Value i1, category, span)` replaces `ir.cpp:94-107`.
  - `counter_loop(Value n, body(Value i))`: i64 counter in a Frame slot. New, for R1c; no existing caller.
- Calls: `Callee {name, IrType ret, params, sret}`.
  - One signature table, filled before any body from `passing()` (`abi.cpp:7-14`). Used by both `begin_function`
    (`abi.cpp:15-71`) and `invoke` (`abi.cpp:115-132`).
  - Runtime decls (`module.cpp:128-131`) and intrinsics registered too.
  - `call(Callee, std::vector<Value>, Addr sret = {})` asserts arity, each arg type, and sret pointee == result.
    Operands become `std::vector<Value>`, which removes the `substr(4)` sniff.
- Module: `global(name, IrType, init_text)` -> `Addr`. Function header attribute text stays a string.
- Mismatch -> `std::logic_error("internal error: IR type mismatch: <op>: expected <T>, got <U> in @<fn>")`. Caught
  at `main.cpp:753-757` -> E9000. The IR never reaches clang.

### Escape hatches (named, counted by ctest `lowering-escapes`)

- `Addr::assume(IrType)`, only where the pointee is erased by design:
  - slice data pointer (`expressions.cpp:58`)
  - `crux_allocate` result (`:404`)
  - reference / owner dereference (`:11`)
  - borrowed match bindings (`:657`)
- `constant(IrType, text)` (planned; at the end only unit tests use it, float bits use `floating_constant`):
  `floating_bits`, `zeroinitializer`, constant-array text (`:245-276`), `size_of`
  expressions (`ir.cpp:108-110`).
- Function attribute strings (`abi.cpp:31-49`).
- `scripts/check_lowering_escapes.py` fails when a file's count exceeds the recorded maximum (tightened at step 9).

### Byte-identity rules (what the snapshot gate guards)

- Temp/label numbering = call order. The builder allocates `%vN` before printing, like `instruction()` (`ir.cpp:89-93`).
- **At most one emitting sub-expression per builder call.** C++ argument evaluation order is unspecified.
  Windows clang++ (MS ABI) and Linux clang++ may differ, which would shift numbering or even evaluation order. Bind
  emitting calls to locals first. This is a reviewer checklist item, and Linux snapshot gates at the end of 9a + 9b
  back it up.
- Constants keep each site's formatting: `number(Wide)` vs `std::to_string`, and `i32` vs `i64` index types as
  today.
- Globals (`@.msgN`, `@.array.N`, `@.resource_type.N`) and intrinsic declarations are emitted at the same moment.
  The signature pre-pass prints nothing and calls no `type_label` / `drop_name`.
- Spare pools stay keyed by type text (`ir.cpp:146-172`). The size-class pool stays an open item.

### ICE path (driver, `main.cpp:642-659`)

- Success path unchanged: the `-c` run keeps inherited stderr and gets no extra process, so no perf cost.
- On nonzero `-c`:
  1. Re-run `clang -x ir -S -emit-llvm <staged_ir> -o <null device>` (`NUL` / `/dev/null`) through
     `capture_process` (limit 64 KiB): the re-run writes nothing, so an unwritable output cannot turn valid IR
     into an error exit. The classification uses the exit status, so it doesn't depend on LLVM's message format;
     a crash banner or "unable to open output file" gives no verdict.
  2. Publish the dump (below) BEFORE `fail()`, because staging is removed on unwind.
  3. Verify fails -> `E9000 "internal compiler error: LLVM rejected the generated IR: <excerpt>; IR saved to
     <dump>; please report"`. Excerpt = first line of captured stderr containing `error:`, staged path replaced
     by the dump file name (`failed-module.ll`, not its full path), <= 512 bytes, bytes outside printable ASCII -> `?`.
  4. Verify passes (clang crash on valid IR / OOM / disk) -> keep E9001, message gains `; IR saved to <dump>`.
- Dump = `<cache slot>/failed-module.ll` (`cache` = `main.cpp:545-548`).
  - One fixed name per slot. Written under the output lock already held (`:542-544`), so no concurrent writer.
    Never `module.ll`, which `metadata.json` / ir_snapshot resolve as the real artifact.
  - `publish_file(staged_ir, dump)` (rename), any size. The 32 MiB truncation was dropped in fast-builds step 1c:
    the module is ours and already on disk, a rename costs nothing, and truncating lost the failing tail.
  - Removed on the next successful build of that slot.
- Fault hook, env `CRUX_INTERNAL_IR_FAULT`. Read in the driver and always compiled (call 3). Kinds:
  - `ir-text`: appends a top-level parse error to the IR text after `llvm_ir()`.
  - `ir-verify`: appends `define internal void @crux.fault()` with a use-before-def.
  - `ir-type`: passed in as `LoweringOptions` to `llvm_ir` (`crux.hpp:563`, default none). The Backend emits one
    mistyped `store` through the builder.
  - `ir-width`: passed in as `LoweringOptions::width_fault`. Integer constants are produced as i64 whatever their
    type, so `expression()` must report the width mismatch (E9000) where the value is produced.
  - Any kind set -> artifact validation skipped (forced miss), so a cached success can never hide it.

## File map

- `src/lowering/builder.{hpp,cpp}` (new): IrTypes, Value/Addr, FunctionBuilder, ModuleBuilder, Callee table.
  - Add to `CMakeLists.txt:89`. Identity glob `:58-62` covers it.
  - `git add` before `check_cpp.py` (untracked-source gotcha).
- `src/lowering/backend.hpp`: Backend owns builders. Raw `line` / `instruction` / `temp` / `frame` forward until
  step 9, then removed.
- `src/lowering/{ir,types,module,abi,statements,expressions}.cpp`: migrated per step.
- `src/lowering/ir.hpp`: Frame folds into FunctionBuilder.
- `src/crux.hpp`: `LoweringOptions` on `llvm_ir`; `ir_failure` helpers (classify excerpt, bounded dump) declared.
- `src/ir_failure.cpp` (new, in `crux_frontend`): excerpt + dump, unit-testable.
- `src/main.cpp`: verify re-run, dump, hook, forced miss.
- `tests/ir_builder.cpp` -> ctest `ir-builder`. `tests/ir_failure.cpp` -> ctest `ir-failure`. Both label `fast`.
- `tests/test_compiler.py`: `test_rejected_ir_is_internal_error`, `test_builder_type_mismatch_is_internal_error`,
  coverage-gap fixtures `test_lowering_coverage_*`.
- `scripts/ir_snapshot.py`: `verify` (llvm-as over a snapshot), `diff --normalize-host` (corpus root + triple).
  `scripts/check_lowering_escapes.py` (new). `scripts/benchmark_compile.py`: shape `lowering_mix`.
- Docs: IMPLEMENTATION.md (E9000/E9001 meaning; decision on typed builder), PERFORMANCE.md (A/B), this doc's
  notes, ROADMAP R1b item 3, `aggregate-memory.md` open-item cross-ref.

## Steps

Cadence (memory `test-tiers`): targeted tests per edit; full Win Debug ctest before each commit; Release + Linux at
each phase end. Every migration commit (one file or instruction family) must pass ALL of:
- `ir_snapshot.py diff BASE NEW` = 0 (plain + trace modes, build statuses equal, so a false-positive assert counts
  as a diff);
- `ir-builder` ctest;
- the targeted tests named in its step.
Snapshots use private compiler copies, never `build/cruxc.exe`.

Phase 9a:

1. [O] Baseline + coverage + harness.
   - Linux coverage build of baseline main (clang++-23 `-fprofile-instr-generate -fcoverage-mapping`, scratch build
     dir, no repo change) over the suite. `llvm-cov` lists unexecuted `line(` / `instruction(` sites in
     `src/lowering/`.
   - Add `test_lowering_coverage_*` fixtures for reachable ones. Unreachable ones are listed in the notes for
     line-by-line review.
   - Then freeze the corpus from that suite run. Baseline snapshots: Win (private Debug copy) + Linux.
   - `ir_snapshot.py verify` runs `/usr/lib/llvm-23/bin/llvm-as` over every Linux .ll.
   - `diff --normalize-host` Win vs Linux baseline exposes existing argument-order hazards (record them; fix in
     their file's step).
   - Add the `lowering_mix` shape: K generated functions mixing struct params / returns / match / try / arithmetic,
     sized so the `llvm_ir` stage >= 50 ms.
   - Baseline Release A/B data: 9 shapes @64 KiB + `lowering_mix`, O0 + O2, 7 samples.
   - Check: self-diff of two baseline runs = 0; verify clean (else latent bugs recorded + ROADMAP item); host diff
     recorded; bench JSON in `benchmarks/performance/<date>/`.
2. [O] ICE path + dump + hook kinds `ir-text`, `ir-verify`. **Security review here.**
   - `test_rejected_ir_is_internal_error` (fresh cache root, both kinds). It asserts:
     - E9000; message starts "internal compiler error"; excerpt <= 512 B;
     - dump path printed, is under the cache root, exists, and contains the fault line;
     - a second failing run leaves exactly one `failed-module.ll`;
     - a following clean build removes it.
   - `ir-failure` unit test: cap with a small injected limit -> truncated + marker; excerpt sanitising; no dump
     outside the slot.
   - Fail-on-old: on the pre-step binary the hook is ignored -> the build succeeds -> the test fails. Show it.
     Also show the intermediate (hook only, no ICE): E9001, no dump.
   - Check: these + snapshot 0 (hook unset).
3. [O] Builder core.
   - `builder.{hpp,cpp}`, IrTypes, `ir_type`, the full API above incl. `counter_loop`, Callee table type.
   - Backend state (`current`, `ended`, temps, labels, Frame) moves in. The old helpers forward into the builder.
   - `ir-type` hook kind + `LoweringOptions`.
   - Unit `ir-builder`, table-driven:
     - each op prints the exact string today's code prints (goldens copied from the cited sites);
     - each mismatch class throws (store width, icmp mixed, phi incoming, call arity / arg / sret, gep range,
       field on bodyless named struct, ret type, br non-i1, cast direction).
   - `test_builder_type_mismatch_is_internal_error`: E9000 + "IR type mismatch", no dump (IR never left).
     Fails on the old binary.
   - Check: snapshot 0, unit tests.
4. [O] Migrate `ir.cpp` (copy / zero / transfer / member / guard / pools), `types.cpp` (`ty` via `ir_type`, bodies
   registered), `module.cpp` (`emit_drop` `:4-84`, run header `:126-132`, globals). One commit per file.
   Targeted: `test_destructor_field_order_and_helpers`, `test_owned_aggregate_cleanup`, `test_enum_owned_matching_
   cleanup`, `test_aggregate_ir_gate`, `test_large_constant_array_literal_compiles_quickly`. Snapshot 0.
5. [O] Migrate `abi.cpp`.
   - Signature pre-pass in `run()` (`module.cpp:88-90`); `begin_function`; typed `operands` / `invoke` /
     `call_value` (drop `:103` sniff); `finish_return`; `emit_entry_point` (`:143-155`).
   - Targeted: `test_aggregate_copy_semantics`, `test_aggregate_scratch_reuse`, `test_large_aggregate_values`,
     `test_result_values_and_try`.
   - Phase-9a gate: Win Debug full, Linux snapshot diff 0, `verify` clean.

Phase 9b:

6. [O] Migrate `statements.cpp` (`:10-66` drops / defer, `:93-133` slots, `:176-213` binding / assign, `:255-268`
   returns, `:282-330` if / while).
   - `ResourceSlot` / `DeferredSlot` / `MatchSlot` hold `Addr`.
   - `release_statement_slots` (`ir.cpp:173-190`) also compares `root`. This closes the R1b verifier nit "guard
     ignores field ptrs derived from slot".
   - Targeted: `test_defer_*`, `test_statement_slot_lifetimes`, `test_owned_reassignment_and_loops`,
     `test_enum_statement_control_flow`. Mutant (not committed): drop a field pointer of a pooled slot past the
     statement -> root guard throws. Snapshot 0.
7. [O] Migrate `expressions.cpp` scalar half: `cast` `:63-121`, `arithmetic` `:123-197`, unary / logic / phi
   `:455-500`, `expression` `:367-385`.
   - Targeted: `test_floating_cast_traps`, `test_optional_short_circuit_and_safety`, `test_value_structs`,
     overflow / shift / division panic tests. Snapshot 0.
8. [O] Migrate `expressions.cpp` memory half: `address` `:7-50`, `array_storage` `:52-62`, `view` / `field` / `into`
   `:209-243`, `construct` `:277-366`, New / Borrow `:398-421`, `coalesce` `:505-537`, `attempt` `:539-566`,
   `match_slot` / `matching` `:567-724`.
   - Targeted: `test_fixed_arrays_and_slices_execute`, `test_borrowed_enum_matching_*`, `test_result_aggregate_*`,
     `test_optional_values`, `test_aggregate_branch_values`. Snapshot 0.
9. [S] Seal + phase end.
   - Delete Backend raw forwards. `FunctionBuilder` raw emit becomes private, so R1c code cannot call it (compile
     error). `lowering-escapes` ctest with final counts.
   - Gates: Win + Linux Debug/Release full ctest; Linux snapshot 0 + `verify`; `check-cpp`.
   - Perf A/B vs step-1 baseline (interleaved, private copies).
   - Docs + IMPLEMENTATION E9000/E9001 text; CMake 0.3.9; ROADMAP R1b item 3 ticked.
   - Reviewer (high: codegen + persistence); verifier only if review fixes touch `main.cpp` dump / ICE code.

## Verification

- Byte identity: frozen corpus (step 1, incl. coverage fixtures) diffed after every commit, Win. Linux at the end
  of 9a and 9b. Build statuses included. R1c step 10 changes IR on purpose -> re-freeze there.
- Uncovered sites: the step-1 list is read line by line by the reviewer of the step that migrates them.
- Builder checks: unit goldens + mismatch table; e2e `ir-type` -> E9000.
- ICE: `ir-text` + `ir-verify` e2e, fail-on-old shown; dump bounds and single-file rule tested.
- Perf: compile wall time (`benchmark_compile.py`, Release, 7 samples, interleaved) and the `llvm_ir` stage median
  on `lowering_mix` must each be <= baseline + 5%; conformance wall time 2 alternating rounds (informational).
  Whole-invocation time is dominated by clang + link, so the `llvm_ir` stage is the real gate. Over budget ->
  profile first (likely `ir_type` hashing -> memo by spelling buffer reuse), then fix.
- Verifier gate: `llvm-as` over the final Linux snapshot = 0 errors.

## Risks

- Snapshot misses unexercised paths -> coverage list + gap fixtures (step 1) + reviewer read.
- Argument-order numbering drift Win vs Linux -> one-emitting-arg rule + Linux gates + host diff.
- False-positive assert on legal punning (e.g. try copying an error payload between Result types) -> suite
  status diff catches it; fix with typed path or `assume` (counted).
- Spelling-interned types: the same structure with two spellings (`{T}` vs `{ T }`) would compare unequal. Today
  only payload structs use the brace-tight form; unit test asserts `ir_type(t).text() == old ty(t)` across corpus
  types (Debug cross-check during 9a, removed at step 9).
- Perf: an extra hash per `ty()`; Value / Addr copies. Gate above.
- Verify re-run misclassifies an environment failure as E9001 + dump (the safe side), never an ICE without bad IR.
- Rebase friction with R1c-2 in `expressions.cpp` -> R1c-2 starts after step 9 (call 5).

## Bump plan

- No persisted format change: cache key `crux-cache-3` hashes compiler identity (no bump). `failed-module.ll` is
  not an artifact and is not in the key or `artifacts` record.
- Diagnostic codes: E9000 matches schema `^[EWP][0-9]{4}$`. Only message text changes; envelope 1.0 unchanged.
- No capability change. CMake 0.3.8 -> 0.3.9 at step 9 (R1c then 0.3.10).

## Security review point

Step 2 (persistence + parsing tool output):
- dump kept whole, published by rename (the 32 MiB cap was removed in fast-builds step 1c);
- one fixed name per slot under the held output lock, rename publish, never outside the cache slot;
- clang stderr capture limit 64 KiB; excerpt <= 512 B, printable ASCII only;
- the hook can only make a build fail, and forces a cache miss.
Each mitigation has a test (step 2 list).

## API for R1c phase 2 (written typed from the start; starts after step 9)

- Step 8 `[v; N]`: `into(v, element(dest, i64 0))` once, then `counter_loop(N - 1, i -> memcpy(element(dest, i+1),
  element(dest, 0)))`. All-zero -> `memset0(dest)`. A counter slot, not a header phi: streaming text cannot emit a
  phi before its back-edge value exists.
- Step 9 subslice / SliceMut: `extract(view, 0).assume(elem)` + `extract(view, 1)`, then `icmp(ugt, start, end)`,
  `icmp(ugt, end, len)`, `binary(or)`, `guard(.., "P0006")`, `binary(sub)`, `offset(data, start)`,
  `insert(insert(poison({ptr,i64}), ptr, 0), len, 1)`. The repr is shared with Slice.
- Step 10: guard dedupe inside `guard()` + `ModuleBuilder::global` per category; float casts via `cast` + `fcmp`.
- No raw text API exists after step 9 (compile error).

## Calls (planner defaults; user may overrule)

1. Track pointee types in `Addr` (plus counted `assume`), not only SSA operand types.
2. Checks always on (Release too): an ICE in shipped builds is the point.
3. Fault hook compiled into all builds, env-gated, forces a cache miss, so Release / Linux ctest exercise the
   shipped ICE path. Alt: Debug-only (`NDEBUG`) + ctest `ENVIRONMENT` skip flag.
4. ICE code = E9000 + "internal compiler error" prefix. Alt: new E9003 (additive, schema-valid).
5. Builder phase completes before R1c-2 (keeps the snapshot invariant). Alt: R1c-2 after 9a, re-freeze baseline.
6. Classify by verify re-run exit status, not stderr patterns. Valid-IR clang failure stays E9001 + dump.
7. Dump kept whole (32 MiB cap removed in fast-builds step 1c); fixed name `failed-module.ll` per cache slot; removed on success.
8. Design-doc rules inferred (no project CLAUDE.md); 9 steps split 5 + 4.

## Implementation notes

Done 2026-11-17 (0.3.9). Every lowering file emits through `FunctionBuilder` / `ModuleBuilder`; the raw helpers
(`line`, `instruction`, `temp`, `frame_*`) and the module text streams are private, so new untyped emission is a
compile error (probe: `fn.line(...)` / `module.code <<` compile on 9a, fail on the sealed head with "private member").

- Final escapes (`lowering-escapes`, maxima = counts): `assume` 5 (expressions: dereference, slice data,
  `crux_allocate` result, borrowed match scrutinee; module: Owner payload in its drop helper), `constant` 0
  (floating bits go through the kind-checked `floating_constant`), raw 0, `value` 4 (hand-built `Value`s whose
  type is asserted: abi `%argN` spill; expressions and module type label globals), bridge removed.
- Typed producers (review fix): `expression`, `expression_value`, `cast`, `arithmetic`, `invoke`, `call_value`,
  `matching`, `coalesce`, `attempt` return the `Value` their producing instruction made, so no caller re-wraps text
  as `Value{ir(e.type), text}` (each re-wrap was an uncounted assume). `expression()` checks the producer's type
  against `ir(e.type)` (void: no value). Guard: `CRUX_INTERNAL_IR_FAULT=ir-width` (integer constants produced at
  i64) -> E9000 "expression: expected i32, got i64"; the same mutant on the string API builds and runs.
- A null `IrType` (default `Addr` / `Value`) throws "use of a null IR type" from both `text()` and `operator->`.
- Deviations from the plan:
  - `FunctionBuilder::define(linkage, callee, parameters, attributes)` and `ModuleBuilder::entry_point(main)`
    (not in the API list): function headers and the `main` wrapper were the last raw text. Headers now come from the
    registered signature, so a definition cannot disagree with its calls. Function attribute strings stay plain
    strings (escape list above), not counted.
  - `alloca` is `stack_slot`: glibc defines `alloca` as a function-like macro.
  - Guard line / column are `size_t` (Linux `-Wshorten-64-to-32`).
  - `Backend::label` / `begin` / `jump` / `close_function` remain as one-line forwards (typed control flow).
- Root guard: `release_statement_slots` compares `Addr::root`, not text. Fail-on-old shown with a mutant that
  registers an unbound owned field's drop in the outer scope: root guard -> E9000 "statement slot released with a
  pending drop"; old text compare -> LLVM "Instruction does not dominate all uses" (E9000 via the ICE path).
- Lowering arms no corpus program reaches (kept, typed, unverified by the snapshot): the `module.cpp` unreachable
  terminator of a non-returning body, `new` with a scalar payload, `consume` of a Temporary, the throw lines
  (`internal error: ...`), the `--trace-resources` + Result branch.
- Gates (head): snapshot 2018/2018 Win, 2016/2016 Linux byte-identical vs step-1 base; `llvm-as` 0 rejected;
  ctest 18/18 Win Debug + Release, Linux Debug + Release; `check_cpp` (format + tidy) clean.
- Perf (Win Release, interleaved base/9b x2, 7 samples, 64 KiB): `lowering_mix` `llvm_ir` median 436 / 436 ms
  base vs 441 / 438 ms sealed (+0.6-1.1%, gate 5%); wall 1.21-1.23 s both; all 10 shapes within noise
  (`benchmarks/performance/2026-11-17/windows-compile-ir-builder-{base,9b}.json`).

### Fast-builds P1b 9a: no text reads outside builder.cpp

Done 2026-11-18. `value` escapes 4 -> 0 (maxima in `check_lowering_escapes.py` now `assume` only); the planned
`constant(IrType, text)` is gone (tests use `floating_constant`).
- `type_label` returns the label global's `Addr`; callers use `Addr::value(types)`.
- `FunctionBuilder::argument(name)`: incoming parameter typed by the signature `define()` recorded (bool = `i8`).
- `Backend::result_indirect` (set where `%ret` is made) replaces the `ptr == "%ret"` compare; `Arg::slot` names an
  Indirect argument's caller copy for `call_value`'s scratch release.
- Scratch pools key on `IrType` (`IrType::operator<`), not spelling.
- `Addr` / `Value` `explicit operator bool` replace `.ptr.empty()` / `.text.empty()`; `known_bool(Value)` replaces the
  `"true"` / `"1"` text tests in `widen_bool`.
- Still strings until 9c (`Ref`): `Addr::ptr` / `root` (slot names, root compare in `release_statement_slots`).
