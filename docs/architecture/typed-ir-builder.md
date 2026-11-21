# Typed IR builder + clang-rejected-IR ICE (R1b step 9, audit #6)

Condensed at D4 (docs-consolidation.md): done (R1b step 9, P1b 9a). Full original text (type representation, builder
API, file map, steps, verification, risks, bump plan, R1c phase-2 API, implementation notes):
`docs/archive/design/typed-ir-builder.md`. The ICE path line refs below cite the pre-P1b driver; locate by symbol.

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

## Decisions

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
