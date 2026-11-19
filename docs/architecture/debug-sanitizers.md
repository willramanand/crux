# H1 plan: debug info + sanitizers

Builder-ready plan for ROADMAP.md:107-130 (H1). Spec = amendment §4 (:292-332, rules 1-9) + §10 (:661-690); SH17-SH19
(:711-713) approved, followed. Starts after P1c (0.3.13) + borrow stopgap (0.3.14). This doc = H1.0 (design +
feasibility audit). Doc wins on steps, seams, tests, calls D74-D86. One builder per step. Seams cite main @da55c69;
locate by symbol if moved.

## Problem
- No debug info: Sink (src/lowering/sink.hpp:21-92) has no location / scope / variable hook; LlvmSink
  (src/codegen/llvm_sink.hpp:18, builder :124) never sets `!dbg`; emit_object (src/codegen/emit.cpp:50-115) adds no
  module flags. Already there: panic sites carry file / line / col (lowering/builder.hpp:459-461 `guard`); byte ->
  line / col (`Source::position` source.cpp:30, `line_starts` crux.hpp:58); cleanup + defer one seam
  (lowering/statements.cpp:25-36).
- Link = one captured clang `-###` line (scripts/link_command.cmake:22 Win `/OPT:REF /STACK /Brepro`, :34 Linux
  `--gc-sections`) spliced by `link_command` (src/codegen/link.cpp:112-143): no `/DEBUG`, PDB, sanitizer libs,
  build id.
- Keys know O-level, trace, emit_llvm only: `CguKeyContext` (src/build_cache.hpp:47-55, hashed build_cache.cpp:148-155),
  `cache_slot` (src/noop.cpp:130-134), no-op context (noop.cpp:162-169), `link_identity` (src/main.cpp:442-443).
  Executable record (build_cache.hpp:81-83) + no-op products know one product (exe) -> a PDB would go stale.
- No sanitizer path: pipeline fixed `default<O0|O2>` (emit.cpp:96); runtime variants O0 / O2 x trace
  (CMakeLists.txt:146-163); `crux` has no `fuzz` / `symbolize` (src/project_main.cpp:331); panics print one site,
  no frames, no build id (runtime/panic.c:18).
- No `export C` fns / raw pointers yet (parser.cpp:361, :389 E0901; H2 / R6) -> spec's fuzz-target form and the
  "C twin" ASan test cannot be written in H1 (D83, D84).
- Hosts: lldb both (`lldb.exe` in LLVM 23 bin, WSL `lldb-23`); cdb absent (Win), gdb absent (WSL); llvm-symbolizer
  both. ASan + libFuzzer libs present: Win `lib/clang/23/lib/windows` (asan_dynamic + thunks, fuzzer,
  fuzzer_no_main), Linux `lib/linux` (asan, asan_cxx, fuzzer, fuzzer_no_main).

## Feasibility audit (walls rule; LLVM-C 23 @6dfe1677; Win exports checked in LLVM-C.dll)
- Scopes: `LLVMCreateDIBuilder`, `DIBuilderCreateCompileUnit` (`LLVMDWARFEmissionFull` / `LineTablesOnly`),
  `CreateFile`, `CreateFunction`, `CreateLexicalBlock`, `SetSubprogram`, `FinalizeSubprogram`, `Finalize`. ok
- Locations: `DIBuilderCreateDebugLocation`, `SetCurrentDebugLocation2`, `InstructionSetDebugLoc`. ok
- Types: `CreateBasicType`, `StructType`, `MemberType`, `UnionType`, `ArrayType` + `GetOrCreateSubrange`,
  `PointerType`, `ReferenceType`, `Typedef`, `EnumerationType` + `Enumerator`, `SubroutineType`,
  `ReplaceableCompositeType` + `MetadataReplaceAllUsesWith` (recursive types), `GetOrCreateArray`. ok
- Variables: `CreateAutoVariable`, `CreateParameterVariable`, `CreateExpression`, `InsertDeclareRecordAtEnd`,
  `InsertDbgValueRecordAtEnd`. ok
- Module flags: `LLVMAddModuleFlag` (Core.h:1009): "Debug Info Version" (`LLVMDebugMetadataVersion`), "CodeView" 1
  or "Dwarf Version" 5, "CodeViewGHash" 1. ok
- DWARF variant part (enums): no `CreateVariantPart`, variant member, discriminator. WALL -> D74.
- Split DWARF / type units: no .dwo output from `TargetMachineEmitToMemoryBuffer`, no types-section setter.
  WALL -> D80 (budget risk on ELF only).
- ASan: fn attr `sanitize_address` (bound `CreateEnumAttribute`) + pass `asan` (PassRegistry.def:202). ok
- SanCov: `sancov-module` (PassRegistry.def:170) reads cl::opts only -> `LLVMParseCommandLineOptions` (Support.h:46),
  process-global -> D81. ok
- Sink check: `LLVMStripModuleDebugInfo`. Link: lld-link `/DEBUG:GHASH /PDB /PDBALTPATH:%_PDB% /NATVIS`, ld.lld
  `--build-id`. ok
- Vendor: + `llvm-c/DebugInfo.h`, `llvm-c/Support.h` (scripts/vendor_llvm_headers.py:25 ROOTS); ~45 lines appended
  after src/codegen/llvm_api.def:132 (append-only). Gaps open: none beyond D74 / D80 (both decided).

## Approach
DI built only in LlvmSink via DIBuilder, fed by new Sink hooks (D75); off = zero calls, IR byte-identical. Every
option that shapes objects enters CGU key, slot, no-op context and link identity in step 1 (D76). Link options
appended per level / sanitizer set; sanitizer library lists captured from clang like today (D82). Traces = raw
frames + build id, symbolized out of process by delegating to llvm-symbolizer (D85).

## Calls (planner defaults; user may overrule)
- D74 (2): enums = struct {tag: enumeration; payload: union of variant structs} on DWARF and CodeView (spec's
    CodeView form); LLDB / GDB / natvis formatters show active variant only. Alt: LLVM-C patch on pinned checkout +
    private LLVM build (drops stock-LLVM supply) for true variant parts.
- D75 (1): Sink gains debug hooks (`debug_file`, `debug_function`, `location(line, col)`, `scope_open/close`,
    `debug_variable`), default no-op; TextSink ignores them. Sink check strips DI from a clone before compare;
    `--emit-llvm` with debug != none writes the LLVM-printed module. Alt: TextSink prints metadata byte-equal to LLVM.
- D76 (1): debug level, sanitizer set, remap list, comp dir -> `CguKeyContext`, `cache_slot`, no-op context,
    `link_identity`, all in step 1 (sanitize = "none" until 5): `crux-cgu-1`->2, `crux-link-1`->2,
    `crux-cache-5`->6 once. PDB digest joins exe record + no-op products in step 3.
- D77 (1): lldb required both hosts; gdb (apt) + cdb (Debugging Tools for Windows) = prerequisites, user installs
    before step 1; CMake `find_program`; missing -> those tests FAIL with install hint, never skip.
- D78 (1): `.text` gate = every executable section of every CGU object byte-equal none vs full, O0 + O2, Win +
    Linux (`scripts/compare_code.py` over `llvm-readobj --section-data`); exe-level too where step 1 measures PE
    layout unshifted, else Linux only + named cause in notes.
- D79 (3): cruxc + crux dev default flips to `full` at step 3 (SH17), not earlier. ir_snapshot.py, perf gate,
    benchmark_builds pass `--debug=none` from step 1 -> G5 / G7 refs never re-recorded for debug.
- D80 (4): ELF = plain DWARF 5 (no split DWARF / type units: walls above); Win = GHASH module flag + `/DEBUG:GHASH`.
    ELF budget miss -> named cause + roadmap follow-up (LLVM-C addition).
- D81 (5): ASan = `sanitize_address` on every Crux fn + pipeline `default<Ox>,asan`; fuzzer = `sancov-module` with
    clang's `-fsanitize=fuzzer` cl::opts set once per process before first pass run (cruxc = one build/process).
- D82 (5): link_command.cmake captures 3 more `-###` lines (address, fuzzer, address+fuzzer); runtime gains
    `panic-*_ASAN` variants (panic.c `-fsanitize=address`), fuzzer uses plain runtime; runtime stays without `-g`.
    Win: `clang_rt.asan_dynamic-x86_64.dll` copied beside exe from configured LLVM dir, never PATH search.
- D83 (5): fuzz target = Crux `fn <name>(data: Slice<u8>)`, `crux fuzz <module>::<fn>`; lowering synthesizes
    `LLVMFuzzerTestOneInput(ptr, len)` -> view -> call -> 0; panic = finding. Spec `export C` form lands with H2 + R6.
- D84 (5): ASan check without extern: runtime fault `CRUX_INTERNAL_RUNTIME_FAULT=heap-overflow` (ASan variant
    only) reported with Crux caller file:line; "C twin" test -> ROADMAP R6 extern-C line. Alt: test-only extern hook.
- D85 (6): symbolization delegated to llvm-symbolizer from configured LLVM bin (`CRUX_LLVM_BIN` CMakeLists.txt:31):
    argv spawn, <= 256 frames, line <= 4 KiB, output <= 1 MiB, 10 s timeout. Alt: own bounded + fuzzed parser.
- D86 (6): frames via `RtlCaptureStackBackTrace` (Win, no dbghelp) / `_Unwind_Backtrace` (Linux); `uwtable` on Crux
    fns only if step 6 measures missing CFI (G5 re-freeze then). Build id: ELF `--build-id=sha1`; PE RSDS GUID + age
    (PDB) else TimeDateStamp + SizeOfImage (`/Brepro`). Version: H1 = 0.3.15 -> int128.md shifts to 0.3.16 +
    `crux-runtime-6` (lead edits at step 7).

## File map
- New: `src/codegen/debug_info.{hpp,cpp}` (DIBuilder wrapper, type cache per CGU), `runtime/debug/crux.natvis`,
  `runtime/debug/{crux_lldb.py,crux_gdb.py}`, `scripts/compare_code.py`, `tests/test_debugger.py`,
  `tests/debugger/*.cx` + per-debugger scripts, `tests/fuzz/h1/`, `docs/audits/<date>-h1-security.md`.
- Changed: src/lowering/{sink.hpp, module.cpp, statements.cpp, expressions.cpp, builder.{hpp,cpp}},
  src/codegen/{llvm_api.def, llvm_sink.{hpp,cpp}, emit.{hpp,cpp}, link.{hpp,cpp}, sink_check.cpp}, src/{main.cpp
  :300-345 flags, :89 capabilities, :397 runtime, :442 link id, :632 keys, :857 emit, :951 link;
  build_cache.{hpp,cpp}; noop.{hpp,cpp}; project.cpp:128 `[profile.*]`; project_main.cpp:284 flags, :468-507
  forward + run / test / fuzz / symbolize; runtime_embed.*; crux.hpp:850 LoweringOptions}, runtime/panic.c,
  CMakeLists.txt, scripts/{link_command.cmake, embed_runtime.cmake, vendor_llvm_headers.py, ir_snapshot.py,
  benchmark_builds.py, perf_gate.py}, tests/{test_compiler.py, test_project.py, llvm_smoke.cpp}, docs/{IMPLEMENTATION,
  TOOLCHAIN, PERFORMANCE}.md, ROADMAP.md:107 (doc path -> this file), STATE.md.

## Gates + verification
G1-G10 per scripts/gates.ps1 (G9 = paired Release A/B under host_lease.py, outside gates.ps1). Every step G1 G8 G2
G7; tip G3. Steps 1-3, 5-6 + G4 (codegen / link / runtime). Steps 1, 2, 5 + G5 (`--debug=none`, also with
`-GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1`) + G6 (escape counts never raised). Step 4 G9. Step 7 all. Tests O0 + O2,
Win + Linux. RED = new guard shown failing on old code (touch + rebuild). Plan gap -> stop + report.

## Steps
### 1 [O] Line tables + scopes (H1.1)
- Vendor headers + `.def` appends; `--debug=none|lines|full` (cruxc + crux forward; bad value E0005), `
  --remap-path-prefix=<from>=<to>` (repeatable, E0005 on missing `=`); D76 key fields + bumps.
- Sink hooks (D75); debug_info.cpp: CU per CGU, file per module (module-relative name, comp dir = module root after
  remap), subprogram per fn, lexical block per scope; `!dbg` on every instruction: checks -> checked op, cleanup /
  defer -> scope end, `crux_panic` call -> failing site. Module flags per target.
- Check: G5 unchanged at none; `compare_code.py` none vs full (D78); `test_debugger.py` lldb + gdb (Linux), lldb +
  cdb (Win): break file:line, step, `bt` shows Crux frames + panic site; remap: build in 2 dirs -> objects equal.
  RED: key without debug field -> `lines` build reuses `none` objects (test_compiler cache test fails).
### 2 [O] Types + variables (H1.2)
- DI types: scalars, structs, enums (D74), optionals, results, arrays, views, `own T`, refs, aliases (typedef);
  recursive via replaceable composite. Params + locals: declare record on frame allocas, value record otherwise.
- Check: per kind, scripted print = expected text, Win + Linux, O0; O2 locals "optimized out" allowed, never wrong;
  `compare_code.py` still equal; LLVM verifier clean under `CRUX_INTERNAL_SINK_CHECK=1`.
### 3 [O] Output + config + formatters (H1.3)
- Win: `/DEBUG:GHASH /PDB:<exe>.pdb /PDBALTPATH:%_PDB% /NATVIS:<crux.natvis>`; PDB staged + renamed with exe; PDB
  digest in exe record + no-op products. Manifest `[profile.dev]` / `[profile.release]` `debug` (PKG0001 bad value);
  flag wins; D79 flip. Capabilities `debug_info`. Formatters: natvis embedded; lldb / gdb scripts installed beside
  toolchain, loaded per TOOLCHAIN.md.
- Check: cache tests (level change rebuilds; same level reuses; PDB deleted -> relink only; RED: PDB outside exe
  record -> stale no-op hit); formatter tests (lldb, gdb, cdb print optional / result / enum / view / `own T`).
### 4 [S] Budgets (H1.4, SH17)
- `benchmark_builds.py --debug none,full` rows: cold, one-body, link, 100k, O0; perf gate + debug-full row.
- Check: paired A/B in PERFORMANCE.md "H1": full one-body <= 1.3x none, cold <= 1.5x; byte-identical rebuild with
  full (Win + Linux); miss -> named cause (D80).
### 5 [O] Sanitizers (H1.5)
- `--sanitize=address|fuzzer|address,fuzzer` (unknown E0005; `thread` / unsupported target E0816); D81 passes, D82
  link + runtime + DLL copy, D83 target shim, `crux fuzz <target> [-- libfuzzer args]` (builds, runs, corpus dir
  `target/fuzz/<target>`). Capabilities `sanitizers`.
- Check: D84 heap-overflow report names Crux file:line (Win + Linux); fuzzer finds planted P0001 in a Crux fn within
  60 s; RED: DLL from PATH (planted fake DLL in a PATH dir) never loaded; key / slot differ per sanitizer set.
### 6 [O] Traces + symbolize + security review (H1.6)
- panic.c prints `crux-trace build-id=<hex>` + raw frames (D86); `crux run|test` symbolize captured stderr;
  `crux symbolize <exe> [<log>]` (D85).
- Audit `docs/audits/<date>-h1-security.md` (§10: symbolizer input, sanitizer DLL search; + remap / natvis paths):
  bounds on frames, line length, output, timeout; build-id mismatch -> raw frames + warning; each row tested + shown
  failing with check disabled.
- Check: nested panic -> symbolized frames Win + Linux; malformed / oversized logs + truncated exe -> bounded
  output, no hang (fuzz replay `tests/fuzz/h1/`, 10 min Linux libFuzzer on log parser).
### 7 [O] Phase end (H1.7)
- G1-G10 Win + Linux, Release suite O0 + O2 with `full` default; G9 vs 0.3.14; CMakeLists:2 -> 0.3.15; IMPLEMENTATION
  (E0816, debug levels), TOOLCHAIN (debuggers, formatters, sanitizers), ROADMAP ticks + R6 line (D84), int128.md
  versions (D86), STATE.md. Reviewer high.
- Sign-off: user steps through an `examples/` program in VS / VS Code (Win) and lldb (Linux): locals + slices shown.

## Format-bump plan
0.3.14 -> 0.3.15 at 7. Step 1: `crux-cache-5`->6, `crux-cgu-1`->2, `crux-link-1`->2. Step 5: `crux-runtime-4`->5
(variant set). Capabilities: + `debug_info` (3), + `sanitizers`, commands + `fuzz`, `symbolize` (5-6). Diagnostics +
E0816. Timings / metadata.json additive fields, schemas kept. G5 refs: none for debug; re-freeze only if D86 adds
`uwtable`. expected.json: + debug-full row at 4.

## Builders + order
Opus `builder`: 1, 2, 3, 5, 6, 7; Sonnet: 4. Reviewer high: 1, 2, 5, 6, 7; medium: 3, 4. One lane 1 -> 7.

## Notes (filled per step)
- 1: PE layout result (D78). 4: A/B table. 5: captured link lines. 6: CFI measurement (D86), audit link.
