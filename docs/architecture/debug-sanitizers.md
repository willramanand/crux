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
    `crux-runtime-6` (lead edits at step 7). Done at 7 as 0.3.20 + `crux-runtime-5`, int128.md 0.3.21 +
    `crux-runtime-6` (D530).
- D287 (1): module flags via `LLVMAddModuleFlag`: C enum has no `Max` behavior (clang uses Max=7 for "Dwarf
    Version") -> all four flags `LLVMModuleFlagBehaviorWarning`. cruxc never IR-links modules (one object per CGU),
    so merge behavior never runs; codegen reads values only. Alt: none needed.
- D288 (4): ELF type units = `-generate-type-units` cl::opt (DwarfDebug.cpp:79, in libLLVM) set once through
    D81's `LLVMParseCommandLineOptions`; off by default, H1.4 measures on/off on Linux full one-body + cold, flips on
    only if faster. Split DWARF stays walled (D80: `SplitDwarfFile` is TargetOptions only, no cl::opt in the lib).
- D289 (2): DWARF variant parts: H1.2 first tries text-IR route (enum DI node written as IR text, parsed with bound
    `LLVMParseIRInContext2` into a scratch module in the CGU's context, pulled out via named metadata
    `LLVMGetNamedMetadataOperands` + `LLVMValueAsMetadata`; uniqued DI nodes shared with DIBuilder's). Works +
    lldb / gdb show active variant -> DWARF uses it (spec rule 3); fails or > 30 min -> D74 struct+union, named
    cause in notes. CodeView = union + tag either way (spec).
- D290 (1): gdb (WSL) + cdb (Win) absent today, agents cannot install (WSL sudo needs password; SDK installer =
    user). D77 kept: user installs (`sudo apt install gdb`; Windows SDK "Debugging Tools for Windows"). Until then
    gdb / cdb cases carry CTest label `debugger-ext`, run in G3 (not fast G2), FAIL with install hint, never skip;
    lldb cases (present both hosts) gate H1.1 in G2.
- D291 (1): Linux supply = apt LLVM 23.1.6 (libLLVM.so.23.1), headers vendored from 23.1.1 @6dfe1677; same-major
    C ABI (loader accepts major 23). Every H1 entry below exported by both libs (checked). Alt: pin apt 23.1.1.
- D292 (1, H1.0 review carry; amends D290): gdb / cdb cases (ctest label `debugger-ext`) never sit in G3 / G4
    (both pass `-LE debugger-ext`) so a missing debugger cannot keep them red and hide other regressions; own
    gate `gates.ps1 -Gates G11` = `ctest -L debugger-ext`, FAILS (install hint) when the debugger is missing.
    lldb cases (present both hosts) are `fast` -> G2. G11 = Windows build dir only (cdb); the Linux gdb case is
    registered in the Linux build but no gate runs it yet (debt). Alt: run G11 inside WSL too.
- D293 (1): `LLVMDIBuilderCreateSubroutineType` bound in H1.1 (audit: H1.2): a DISubprogram needs a type
    (CodeView reads it). H1.1 uses one empty `void ()` type per CU; H1.2 gives real signatures.
- D294 (1): `--debug=none|lines|full` + `--remap-path-prefix=FROM=TO` are cruxc flags now, kept out of `help`
    until H1.3 (internal; `crux` does not forward them yet). `full` = `lines` + Full emission kind until H1.2.
    D76 in part: CGU key (`crux-cgu-2`, debug + remap fields) + link identity (`crux-link-2`, debug) done;
    the input-manifest no-op is bypassed for debug / remap builds (frontend always runs) until H1.3 adds the
    fields to the no-op context; `crux-cache-5` slot bump not needed (keys separate levels). Remap applies to
    debug info and to the `@.source` panic path (like rustc). Matching (H1.2a): GCC / Clang semantics, the
    last matching flag wins; a prefix matches on a path-component boundary only; Windows host: `/` == `\`
    and ASCII case-insensitive compare (tests/debug_unit.cpp).
- D295 (2a): Windows lldb over CodeView prints `i8` / `u8` as characters (`'\xfb'`; CodeView lowers 1-byte
    ints to char kinds) and shows a scalar alias local as its target (`(int) length`, no `Meters` UDT
    emitted): the test reads those with `--format d|u` / expects the target type on Windows; DWARF keeps
    the typedef name. H1.3 natvis / formatters own number display. Alt: a CodeView-only `int8_t`-style name.
- D296 (2b): Crux enum storage is `{i32 tag, variant0 payload, variant1 payload, ...}` with no overlap
    (checker layout appends each variant), so D74's "union of variant structs" would misplace payloads:
    enums are a struct `{tag, <Variant>: {fields}}` at real offsets (fieldless variants: no member; all
    fieldless = plain enumeration); optionals / results the same shape with shared `OptionalTag` /
    `ResultTag` enumerations. Debuggers print every payload (inactive = stale bytes) + the tag names the
    active one; formatters (H1.3) hide inactive ones. Alt: union form once storage overlaps payloads.
- D297 (2c): Crux has no `fn(...)` pointer / fn value types yet (spec §11 Closures and callable types, not implemented), so H1.2c's
    real subroutine types go on subprograms only (debug = full; `lines` keeps the empty `void ()` like
    clang `-gline-tables-only`). A debugger's `&f` already reads as a typed fn pointer
    (`i64 (*)(Slice<i32>, i64)`). When the language adds fn types: a `Pointer` to the same
    `DebugSignature` subroutine. Views are `{ptr: *T, len: usize}` structs named `Slice<T>` /
    `SliceMut<T>` (as stored); H1.3 formatters show them as element lists. Alt: DWARF `DW_TAG_array_type`
    with a `DW_AT_count` expression over `len` (Fortran-style; lldb / CodeView support is thin).
- D298 (3a): D79 default flip (dev = `full`) deferred to H1.4: 3a keeps both profile defaults `none` until
    the budgets (SH17) are measured, so every existing `crux build` / test / perf row stays debug off.
    Precedence: `--debug[=level]` flag > root package `[profile.dev|release] debug` > `none`; bare
    `--debug` = `full`; dependency packages' profiles are validated but ignored (Cargo rule). Alt: flip now.
- D299 (3a): the CGU cache slot is not keyed by level (one slot per output): a revisited level reuses
    its objects from the content store, but its CGU manifest (+ input manifest) is replaced on each level
    change, so toggling relinks every time. A PDB is checked by existence only (no digest in the exe record
    yet): deleted -> relink, objects reused. Alt: per-level slots (`crux-cache-6`) + PDB digest (H1.3b / H1.4).
- D500 (3b): natvis wildcards match template arguments only, and payload enums have plain names
    (`enums::Shape`), so cruxc writes the natvis per link: the embedded `runtime/debug/crux.natvis`
    (Slice / SliceMut / Optional / Result wildcards) + one `<Type>` per checked payload enum (D296
    member names, `tag == i` -> active variant; C-like enums + result shapes skipped) into staging,
    `/NATVIS:` on the link. PDB only: objects + exe code unchanged. Alt: rustc-style `enum2$<E>`
    CodeView names + `variant<i>` members (one static file, but renames what lldb shows).
- D501 (3b): optionals are named `Optional<T>` in debug info (DWARF + CodeView; was `i32?`): one
    natvis wildcard + the lldb / gdb name regexes match every optional, like `Result<T, E>`. Alt:
    keep `T?` and list each optional type per link.
- D502 (3b): `own T` stays a plain pointer (no DI marks it apart from `*T`), so no formatter
    dereferences it: VS / natvis expand pointers natively, lldb / gdb read `p->field` / `*p`.
    Alt: a named wrapper type `Own<T>` in debug info + deref formatters.
- D503 (4 carry): CodeView instruction locations carry no column (clang-cl `-gno-column-info`
    default): a column change made a second line record for one line, and cdb `bp file:line` read
    it as "Ambiguous symbol". DWARF keeps columns. Alt: keep columns, merge same-line records.
- D504 (4 carry): on CodeView an aggregate parameter whose size is not 1 / 2 / 4 / 8 bytes is
    described as a local (not a param) at its frame slot: cdb applies the MSVC by-reference rule to
    such params and dereferences the copy as a pointer. Alt: pass by pointer like MSVC + deref expr.
- D505 (4 carry): `cruxc check --debug=lines|full` is E0005 (check emits no code); crux never
    forwards a manifest debug level to check. Alt: accept and ignore it.
- D506 (4): after the D298 flip, measuring scripts pin `--debug=none`: perf_gate.py counters,
    incremental_fuzz.py exe digests, benchmark_builds.py rows (only for a crux whose help lists
    `--debug[=`, so pre-H1.3a baselines run unchanged; a `--crux-arg=--debug=..` wins). Debug rows
    = `benchmark_builds.py --debug none,full`. Alt: re-record counters + baselines at full.
- D507 (4): Windows full rebuilds are not byte-identical (named cause, SH17 miss): lld writes the
    link command line + PDB path into the PDB (S_ENVBLOCK), and cruxc's staged exe / PDB names are
    unique per process (`.<stem>.crux-staged-<pid>-<n>`), so the PDB differs, and with `/Brepro`
    the exe's PDB GUID + timestamps (20 bytes) follow it. ELF (Linux) is identical (H1.3a test).
    Fix (debt): deterministic staged names under the output lock. Alt: post-link patch the PDB.
    Done (win-repro-link): staged = `.<out-name>.crux-staged-link<ext>` (+ `.pdb`); a leftover regular
    file there is removed (lock = no other cruxc writer); a dir / link / unremovable entry -> old
    `<pid>-<n>` name. Guard: test_windows_debug_build_is_reproducible (exe + PDB sha256, RSDS GUID).
- D508 (5a): H1.5 lands in slices (Notes `### H1.5 slices`); until its slice lands, a parsed but
    unbuilt set is E0816 naming the slice: Linux address (5b), `fuzzer` / `address,fuzzer` (5d;
    since 5d a fuzzer set builds where captured, D516; Windows plain `fuzzer` stays E0816).
    `thread` stays E0816 (no TSan for Crux programs in H1). Alt: hide the flag until 5e.
- D509 (5a): `--sanitize=address` is a cruxc build option (`check` E0005, like `--debug`); its set
    name enters CGU keys, the slot, link identity and the no-op context, each appended only when
    set (off = keys / slots / manifests as before, no format bump). Runtime = 4 ASan variants
    (O0 / O2 x trace) compiled `-fsanitize=address`. Alt: always-present field + `crux-input-4`.
- D510 (5a): the ASan DLL is copied beside the output from the dir the ASan link line names
    (configure-time capture, absolute), on every build incl. no-op hits when missing or different;
    never searched on PATH. The exe loads it from its own dir (first in the loader's search
    order), so a DLL planted in a PATH dir is never loaded. Alt: static thunk + `/DELAYLOAD`.
- D511 (5a): D84 fault hook lives in `crux_allocate` (ASan variants only): with
    `CRUX_INTERNAL_RUNTIME_FAULT=heap-overflow` it reads one byte past the new block, so ASan
    reports `heap-buffer-overflow` with the Crux allocation site as caller frame (`--debug=lines`+).
    5b: also in the `--trace-resources` allocate path (shared `crux_asan_fault`).
- D512 (5b): Linux `--sanitize=address` links the static ASan runtime: the extras are the
    driver's `-fsanitize=address` line minus the plain line, in driver order (`--whole-archive`
    asan_static + asan archives, `--dynamic-list=<asan .syms>`, `-lpthread -lrt -lm -ldl
    -lresolv`), all absolute; nothing copied beside the exe. Configure drops the set (E0816) when
    the asan archive is missing. Tests symbolize with the toolchain's `llvm-symbolizer`
    (`ASAN_SYMBOLIZER_PATH`); a user without one on PATH gets unsymbolized frames. Alt: shared
    `libclang_rt.asan-x86_64.so` + rpath.
- D513 (5b): `--sanitize=address --emit-llvm` keeps the LLVM-API module's printed IR (it holds
    the `sanitize_address` attrs the asan pass reads; names discarded), not the TextSink text;
    sanitize off keeps TextSink output byte-identical (G5). Alt: TextSink prints the attr too.
- D514 (5c, security): off Windows the ASan runtime variants define `__asan_default_options` =
    `external_symbolizer_path="<abs>"`, the llvm-symbolizer CMake found at configure time
    (`generated/runtime/crux_asan_options.h`, force-included); a user's `ASAN_SYMBOLIZER_PATH`
    still wins (an empty one counts as unset: the baked path stays, 5d), `ASAN_OPTIONS` parses
    last. The ASan runtime executes this path, so only an
    absolute configured path is baked (never a PATH name); `*-NOTFOUND`, relative or quote /
    backslash paths bake nothing (runtime default search). Windows: dbghelp, nothing baked.
    Alt: `crux run` sets `ASAN_SYMBOLIZER_PATH` (misses direct runs).
- D515 (5c): crux `--sanitize=<set>` (build / run / test) and `[profile.dev|release] sanitize`
    take cruxc's set names plus `none` (off); flag wins, else profile, else off. Bad spellings
    are PKG0001 in crux (fixed message, value never echoed); unbuilt sets reach cruxc (E0816).
    Off forwards nothing; `crux check` never forwards a profile set. Capabilities (crux +
    cruxc) `sanitizers` = sets buildable for the target (`["address"]` on Win / Linux hosts).
    Alt: a profile table per set.
- D516 (5d): cruxc `--fuzz-target=FN` names a root-module `fn FN(data: Slice<u8>)` returning
    void; lowering emits `LLVMFuzzerTestOneInput(ptr, i64)` packing the slice view (D83) in place
    of the `main` shim (libFuzzer owns `main`). A fuzzer set without a target, a target without
    one, or a missing / wrong-shaped target is E0005. The target joins the sanitize key
    (`<set> target=<fn>`: CGU keys, slot, link identity, no-op context). Windows builds
    `address,fuzzer` only: COFF `__start___sancov_*` bounds live in the asan / ubsan thunks, so
    plain `fuzzer` fails to link (clang's own driver too) -> E0816, not in capabilities. Linux:
    `fuzzer` + `address,fuzzer`. Alt: define the COFF section bounds in the Crux runtime.
- D517 (5d): the C API target machine leaves UseInitArray off, so on ELF `llvm.global_ctors`
    lowered to `.ctors.65533`, never run by glibc (sancov + asan module ctors were dead since 5b).
    After the sanitizer passes (Linux, any set) each ctor becomes an internal pointer in
    `.init_array[.<prio>]` (in the comdat of the entry's key, like UseInitArray: the sancov /
    asan ctors sit in a same-named `comdat any` per object, so a slot outside it dangles into
    a discarded section from the second CGU on; pinned in `llvm.compiler.used`) and the list is deleted. Sanitize off: untouched (G5). Alt: a C++
    shim setting `TargetOptions::UseInitArray` (no C API setter).
- D518 (5e): `crux fuzz MODULE::FN [--sanitize=fuzzer|address,fuzzer] [-- libFuzzer args]`
    builds `.crux/build/fuzz-dev|fuzz-release/MODULE.FN` (cruxc `--fuzz-target=MODULE::FN`;
    MODULE = the root module's declared name, another module E0005) and runs it with
    `-artifact_prefix=target/fuzz/MODULE.FN/artifacts/`, the user args, then the corpus
    `target/fuzz/MODULE.FN/corpus` (`::` -> `.`: no `:` in Windows names; findings apart from
    the corpus). Set = flag, else a fuzzer profile set, else `address,fuzzer`. build / run /
    test refuse a fuzzer set (flag or profile) with PKG0001 naming `crux fuzz`; fuzz refuses a
    non-fuzzer set. Exit = libFuzzer's (finding non-zero). Text mode: the fuzzer inherits
    crux's stdout / stderr (live progress, Ctrl-C keeps output); `--format json` captures it,
    keeping the last 4 MiB per stream (the crash report is at the end). Alt: corpus straight in
    `target/fuzz/<target>`, crash files beside it. Alt (directory name): `::` -> `.` is
    ambiguous once module names can contain `.` (`a.b::c` vs `a::b.c`); revisit with
    non-root targets (escape `.`, or nest one directory per path segment).
- D519 (6a): trace format after the panic line: `crux-trace build-id=<hex>` then
    `crux-frame <n> 0x<hex>` = image-relative return address (PE RVA via `__ImageBase`; ELF
    pc - `dlpi_addr`), frames outside the exe image dropped, <= 64 frames, skip crux_trace +
    crux_panic. `crux symbolize` looks up address - 1 (`--relative-address` on PE). Alt: absolute
    pcs + load base line.
- D520 (6a): `crux run|test` symbolize program stderr only when it holds a `crux-frame` line;
    failure (no symbolizer, symbolizer error) keeps raw frames + appends `crux: warning: ...`.
    Output line `  #<n> <function> at <file:line:col>`, one per inlined frame. `crux symbolize
    <exe> [<log>]` (stdin default) prints the rewritten log, exit 0 / 1 error / 2 usage.
- D521 (6a): ELF link appends `--build-id=sha1` unless the captured driver line has
    `--build-id`; PE build id = RSDS GUID + age as stored (PDB) else TimeDateStamp + SizeOfImage.
- D522 (6a): text `crux fuzz` installs a no-op Ctrl-C / SIGINT handler while the fuzzer runs
    (handler, not ignore: an ignored SIGINT / NULL console handler is inherited by the child),
    waits, returns the child's code.
- D523 (6b): PE link adds `/PDBSOURCEPATH:.` (lld would make the remapped relative DIFile paths
    absolute against the link cwd, naming a nonexistent file); `crux symbolize` passes
    `--relativenames` (DWARF). Symbolized location = the panic line's remapped path. No IR change
    (link flag only; `crux-link-3` link identity). Alt: real package dir in DIFile (breaks remap).
- D524 (6b): symbolize bounds (`symbolize_limits`, src/project.hpp): 256 frames (rest raw +
    warning), 4096-byte frame / header line, 64 inlined entries per frame, 1 MiB symbolizer
    stdout (over -> raw + warning), 30 s symbolizer wall time (`process(args, timeout_ms)`: kill +
    warning), 64 MiB `crux symbolize` log (exit 1), 1 GiB image read (over -> raw + warning).
- D525 (6b): build-id check: trace header id != exe id (PE RSDS / stamp, ELF NT_GNU_BUILD_ID,
    parsed bounds-checked from the file) -> raw + warning; empty id (macOS fallback header, unknown
    format) skips the check. Non-Linux non-Windows hosts print `crux-trace build-id=` + no frames.
    Frame output: numbering restarts at each `crux-frame 0`; line-0 / `??` file frames dropped;
    frames after the Crux `main` dropped (CRT / libc); every non-frame byte copied as is (CRLF).
- D526 (6c): a trace counts as symbolized only when one frame has a file:line; names-only answers
    (unstripped --release ELF: `<fn>` + `??:0:0`) leave the log raw + the D520 no-debug-info
    warning. Alt: print `#n <fn> at ??` (names without lines; mixes with the glue-frame drop).
- D527 (6c, D86): no `uwtable`. Linux measurement: every Crux function has an FDE at O0 and O2;
    nested panic = 5 raw frames O0 / 2 O2 (inlined), 3 named frames with debug info. No G5 re-freeze.
- D528 (6c): test-only `CRUX_INTERNAL_SYMBOLIZER` (fake symbolizer path) +
    `CRUX_INTERNAL_SYMBOLIZER_TIMEOUT_MS` (can only lower the 30 s bound) for the bound tests.
- D529 (7): the timeout override is clamped to >= 1 ms (process() reads 0 as "no timeout", so `0`
    removed the bound); timeouts under 1 s print in ms ("after 500 ms", not "after 0 s").
    Alt: reject 0 (keep 30 s).
- D530 (7): H1 ships as 0.3.20, not the planned 0.3.15 (R3b / R4a / R3c / R3d phase ends took
    0.3.15-0.3.19 first); `crux-runtime-4` -> 5 here (step 5's planned bump, never made);
    `crux-cache-5` kept (step 1 note: keys separate levels); int128.md -> 0.3.21 + `crux-runtime-6`.
    Capabilities gain `debug_info` (cruxc + crux) and the crux `symbolize` command (step 3 / 6 items
    never added). Alt: none (versions only grow).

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
- Slices (lead): **2a** scalars, structs, aliases, refs (`&` / `&mut`), params + locals (declare records at the
  frame slot / indirect param pointer, scopes from H1.1) — done. **2b** enums / optionals / results (variant
  parts, D289 route first, else D74 struct+union), recursive types via replaceable composites, `if let` / arm
  bindings + statement locals. **2c** arrays, views (`Slice<T>` / `SliceMut<T>` = ptr + len struct), `own T`
  (pointer), real subroutine types (D293).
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
Shipped (D530): 0.3.19 -> 0.3.20, `crux-cgu-2`, `crux-link-3`, `crux-input-3`, `crux-runtime-5`, `crux-cache-5`
kept; capabilities `debug_info`, `sanitizers`, commands `fuzz` + `symbolize`. Plan as written:
0.3.14 -> 0.3.15 at 7. Step 1: `crux-cache-5`->6, `crux-cgu-1`->2, `crux-link-1`->2. Step 5: `crux-runtime-4`->5
(variant set). Capabilities: + `debug_info` (3), + `sanitizers`, commands + `fuzz`, `symbolize` (5-6). Diagnostics +
E0816. Timings / metadata.json additive fields, schemas kept. G5 refs: none for debug; re-freeze only if D86 adds
`uwtable`. expected.json: + debug-full row at 4.

## Builders + order
Opus `builder`: 1, 2, 3, 5, 6, 7; Sonnet: 4. Reviewer high: 1, 2, 5, 6, 7; medium: 3, 4. One lane 1 -> 7.

## Notes (filled per step)
- 1 (`h1-1-lines`): Sink hooks `debug_file` / `debug_function` / `location` / `scope_open|close` (D75;
  `debug_variable` = H1.2), called only when debug != none (G5 32/32 identical at none). LlvmSink: one DIBuilder
  + CU per CGU (first file names it), file per unit (dir + basename after remap), subprogram per Crux fn
  (name + link name), lexical block per `{}`; builder current location carries `!dbg` to every instruction:
  statements + expressions (RAII restore after operands), `guard` = check branch + `crux_panic` call at the
  failing site, block cleanup / defer at the closing brace, param stores + frame slots at the fn line. Drop
  helpers + `main` shim: no subprogram (debugger steps over). Windows link adds `/DEBUG:GHASH /PDB:<out>.pdb
  /PDBALTPATH:%_PDB%` (H1.3 records the PDB). Sink check strips DI + skips `!` lines. PE layout (D78): exe
  `.text` differs none vs lines (213 bytes, rip-relative displacements into `.rdata`, which grows by the debug
  directory) -> object-level only on Windows: CGU objects' `llvm-objdump -d` equal O0 + O2
  (`tests/test_debugger.py code`). Tests: `debug-info-{code,remap,corpus,lldb}` (fast), `debug-info-cdb|gdb`
  (debugger-ext, G11). Windows lldb needs a `python3.dll` (test puts an installed Python on PATH).
- 2a (`h1-2a-vars`): review carry first: `remap_path` last match wins + component boundary + Windows
  separators / case (D294 text, tests/debug_unit.cpp); Windows PDB linked beside the staged exe, named
  `<out>.pdb` in the exe (`/PDBALTPATH:<name>`), published just before it, retired by a debug-off build
  (`debug-info-pdb`); debug / remap builds write no input manifest (a debug-off build reused the debug exe
  through the no-op); drop helpers + `main` shim get artificial line-0 subprograms; the sink check also
  verifies after the pass pipeline. Types: lowering builds sink-neutral `DebugType` (sink.hpp; cached per CGU
  by `display_type` identity, alias = `alias <spelling> = <target>`), `debug_types.cpp`; struct member offsets
  = natural layout from `storage_layout`; LlvmSink caches DI nodes by key (structs carry it as unique id).
  Variables at `full` only: params (arg no) + `let` / `var` bindings, declare record at the end of the current
  block. `&T` / `&mut T`: DW_TAG_reference_type on DWARF; on CodeView a 64-bit `PointerType` named `&T`
  (the C API's `CreateReferenceType` has no size -> LF_POINTER ptr32, wrong for VS / cdb / WinDbg; lldb shows
  `T *` there). A reference back into a struct still being described = opaque named struct (2b). Not described yet
  = opaque named struct of the right size. Tests: `debug-info-lldb-vars` (fast), `code` now none / lines /
  full over lines.cx + vars.cx O0 + O2 (objects equal), `corpus` at full.
- 2b (`h1-2b-enums`): carry first: clang-tidy over the H1.2a C++ (run with `CRUX_HOST_INCLUDE` as
  check_cpp.py does): remap compare tested signed `char < 0x80` (fixed: unsigned bytes), concat temp.
  Types (D296): C-like enum = enumeration (`u32` underlying); payload enum = struct `{tag: <E>::tag,
  <Variant>: {fields}}` with each payload at its real offset (storage appends variants, no overlap);
  `T?` = `{tag: OptionalTag none|some (u8), value}`; `Result<T, E>` = `{tag: ResultTag ok|err (u32), ok,
  err}` (`ok` dropped for void); `own T` = sized pointer. Recursion: lowering tracks open structs / enums
  (`debug_types_open` -> entry), a `&T` / `own T` into one is a `Forward` (key + definition); LlvmSink
  forward-declares it with `CreateReplaceableCompositeType` while that composite builds and RAUWs it after;
  a Forward met outside its definition describes the definition. Enumeration underlying = DW_ATE_unsigned
  (`unsigned_char` 32-bit broke CodeView: lldb dropped every enum-typed member). `if let` + arm bindings
  get declare records (enclosing scope). Windows lldb (CodeView) shows: `color = green`; `shape = {tag =
  rect, circle = (radius = 0), rect = (width = 3, height = 9000000000)}` (inactive payloads print stale
  bytes); `some = (tag = some, value = 11)`; `good = (tag = ok, ok = 7, err = invalid)`;
  `list->next.value->value = 2`. D289 text-IR variant parts not tried (time box) -> DWARF uses D296 too
  (debt). Tests: `debug-info-lldb-enums` (fast), `code` adds enums.cx, `corpus` at full O0 + O2. G5
  38/38 identical (frozen examples + debugger fixtures, base = main).
- 2c (`h1-2c-arrays`): carry first: `tests/debug_unit.cpp` main catches (G8 exception-escape). Types:
  `T[N]` = `DebugType::Array` (element + count) -> `CreateArrayType` with one `GetOrCreateSubrange(0, N)`
  (nested arrays nest); a view = struct `{ptr: *T (key "crux.view.ptr T"), len: usize}`; the unsized
  `T[]` referent stays Opaque. `Sink::debug_function` takes a `DebugSignature` (return, null = void, then
  params), filled at full only -> one `CreateSubroutineType` per fn (D293 done, D297). Windows lldb
  (CodeView) shows: `(int[4]) numbers = ([0] = 11, ...)`, `(arrays::Pair[2])` / `(long long[3][2])`
  element lists, `(Slice<i32>) view = {ptr = 0x..., len = 2}`, `view.ptr[1] = 30`, `p &total` ->
  `(long long (*)(Slice<i32>, long long))`, `&reset` -> `(void (*)(arrays::Pair *))` (`&main` is
  ambiguous with the C shim). Tests: `debug-info-lldb-arrays` (fast), `code` adds arrays.cx, `corpus`
  at full O0 + O2. G5 40/40 identical (frozen examples + debugger fixtures, base = carry commit).
- 3a (`h1-3a-config`): Linux carry first: WSL ext4 lldb-23 run of `debug-info-*` (all values right);
  three Windows-shaped expectations fixed: DWARF `&T` read with `.` (`view.corner.x`), lldb maps DWARF
  base types to clang builtins (`int[4]`, `long`), `p &total` cannot evaluate in a PIE (`$` link name)
  -> `image lookup -v -n total` FuncType `"long (struct Slice<i32>, long)"`. H1.2 closed. Config:
  `Package::debug_dev|debug_release` (project.cpp bounded enum, PKG0001: unknown profile / key / value,
  value never echoed); `crux --debug[=level]` (PKG0001 bad value, build/run/test only) forwards
  `--debug=<level>` only when != none. No-op: `NoopRequest::debug|remap` context fields (`crux-input-3`),
  D294 bypass removed (debug builds write + hit their input manifest); `debug_pdb_missing` (noop.hpp)
  -> no-op miss + exe-record miss = relink. cruxc help lists `--debug` / `--remap-path-prefix`. Windows
  debug exes are not byte-reproducible across relinks (PDB records the staged exe name; ELF is) -> H1.4.
  Tests: `test_project.py` `test_debug_levels_rebuild_and_reuse` (none -> lines -> full -> none, same
  level = hit, PDB beside exe / retired / deleted -> relink), `test_debug_manifest_profile` (8 bad
  manifests, 3 bad flags, flag wins); Win + Linux.
- 3b (`h1-3b-formatters`): carry first: dead `check` guard on the `--debug` forward removed, every
  bad manifest value (number, case, NUL, unknown) asserted PKG0001 + never echoed, tidy over H1.3a C++
  clean. Formatters (`runtime/debug/`, installed `share/crux/debug/`): `crux.natvis` embedded via
  `scripts/embed_text.cmake` -> `embedded_natvis()`; `natvis_for(program, fixed)` (src/natvis.cpp)
  adds payload enums at `<!-- crux:enums -->`; Windows debug link writes `staging/crux.natvis` +
  `/NATVIS:` (PDB stream `/src/files/<staging>/crux.natvis`). `crux_lldb.py`: regex synthetic +
  summary (`-e`) for `^Slice(Mut)?<`, `^Optional<`, `^Result<`; payload enums by recognizer
  function (first member `tag` of `<E>::tag`); `type format` d / u on `signed char` / `unsigned char`.
  Windows lldb shows `shape = rect { width = 3 height = 9000000000 }`, `some = some(11) { value = 11 }`,
  `none = none`, `good = ok(7) { ok = 7 }`, `view = len=2 { [0] = 20 [1] = 30 }`, `small = -5`.
  `crux_gdb.py`: lookup printers for the same kinds (unrun: gdb absent). Tests:
  `debug-info-lldb-formatters`, `debug-info-natvis` (fast; shipped + PDB-exported natvis
  well-formed, allowed elements, enum entries); gdb / cdb formatter cases in debugger-ext (G11).
- 4 carries (`h1-4-budgets`): first real cdb + gdb runs. cdb: one line record per line (D503),
  aggregate params as locals (D504), natvis `err({err,en})` (enumerator name only). gdb: ByteInt
  covers DWARF `char` (i8 on Linux, as 7b7cef2 for lldb). crux check never forwards a manifest
  debug level (D505). Nested optional DI name recurses: `Optional<Optional<i32>>`
  (`debug-info-names`, tests/debugger/nested.cx). Budgets (A/B table) = slice 2.
- 4 slice 2 (`h1-4b-budgets`): `benchmark_builds.py --debug BASE,CANDIDATE`; Win 100k CPU A/B full vs none:
  O0 one-body 1.08x, cold 1.04x, link 1.08x; O2 one-body / cold 1.24x (PERFORMANCE.md "H1"). D298 flipped
  (dev full, release none), D506 scripts pin none, D507 Win full rebuild not byte-identical (named cause).
  Review carries: `cruxc check --debug=lines|full` E0005 test; natvis `{err,en}` kept (cdb ignores `,en`
  on int / struct payloads: G11 `results.cx`); D504 param display = debt (needs by-pointer ABI).
- 5: captured link lines. 6: CFI measurement (D86), audit link.

### H1.5 slices
Each < 1 h, own check; D508 E0816 for sets whose slice has not landed.
- 5a (Win address): review carries (bench `--debug` vs pre-H1.3a baseline; D298 release half);
  cruxc `--sanitize=` parse (unknown E0005; thread / unbuilt set E0816, D508); set name in CGU key,
  slot, link identity, no-op context (D509); `sanitize_address` on every Crux fn + `asan` pass
  after `default<Ox>` (D81); ASan link line captured on Windows (D82); ASan runtime variants;
  DLL copy beside exe (D510); D84 heap-overflow fault (D511). Check: report names Crux file:line;
  planted PATH DLL never loaded; key / slot differ per set; sanitize off = G5 identical.
- 5b (Linux address): ASan capture on Linux, link; check D84 on WSL ext4 fresh build dir.
  Done (`h1-5b-sanitize`, D512-D513): Linux capture = driver line minus plain line; 5a carries:
  test asserts Crux CGU objects call `__asan_report_load4` (fails with the asan pass off; the
  ASan runtime alone put `__asan_report` in the exe), fault hook in the trace branch
  (`--trace-resources` test), `--emit-llvm` IR keeps `sanitize_address`.
- 5c (crux): `crux build|run|test --sanitize=`, manifest `[profile.*] sanitize`, forwarding,
  capabilities `sanitizers`; check: project build reports heap-overflow, no-op per set.
  Done (`h1-5c-sanitize`, D514-D515): `test_project.py` `test_sanitize_project` (Win + Linux:
  plain / address / none hit + miss per set, profile + flag wins, `crux run` + `crux test` D84
  report names `main.cx:8` / `alloc.cx:8`, PKG0001 values, check never forwards). 5b carry:
  symbolizer baked (D514); `test_sanitizers.py` runs programs without `ASAN_SYMBOLIZER_PATH`,
  `ASAN_OPTIONS` or PATH, asserts the baked path (fails on 5b runtime), `*-NOTFOUND` = none.
  Finding: on WSL Ubuntu the LLVM 23 runtime already finds `/usr/bin/llvm-symbolizer-23` with
  no PATH ("found at"), so the 5b report named file:line for a stock user too; the bake covers
  toolchains outside the runtime's default search (e.g. `/opt/llvm`).
- 5d (fuzzer passes): `sancov-module` cl::opts once per process (D81), fuzzer + address,fuzzer
  capture lines (D82), D83 `LLVMFuzzerTestOneInput` shim; check: shim linked, libFuzzer runs N.
  Done (`h1-5d-fuzzer`, D516-D517): `--fuzz-target`, `tests/test_fuzzer.py` (Win address,fuzzer;
  Linux fuzzer + address,fuzzer: shim + sancov in CGU objects, miss / hit / key per target,
  2000 runs with inline 8-bit counters, planted `FUZ` -> P0001 `fuzz.cx:9`, E0005 cases).
  5c carries: one spelling list (`sanitizer_names`, messages generated), capabilities test vs
  configured build (`CRUX_TEST_SANITIZERS`), empty `ASAN_SYMBOLIZER_PATH` = unset. Finding:
  Linux ELF ctors were never run (D517); fixing it also arms asan global registration.
- 5e (`crux fuzz`): `crux fuzz <module>::<fn> [-- args]`, corpus `target/fuzz/<target>`; check:
  planted P0001 found < 60 s (Win + Linux).
  Done (`h1-5d-fuzzer`, D518): `crux fuzz`, build / run / test refuse fuzzer sets, cruxc takes
  `MODULE::FN`; `test_project.py test_fuzz_project` (planted P0001 `main.cx:9` + crash file
  within `-max_total_time=60`, PKG0001 / E0005 cases). 5d review fix: `.init_array` slots keep
  the ctor comdat + `llvm.compiler.used` (two-module Linux address / fuzzer link failed).
- 5f (close): docs TOOLCHAIN / IMPLEMENTATION, G4 + G5 with sanitize off, debt sweep.
  Done (`h1-5f-close`): 5e carry: text `crux fuzz` inherits stdio (live libFuzzer output, test
  fails on 5e: first `INFO:` arrived at exit), json keeps the output tail; D518 alt for the
  `::` -> `.` dir name. TOOLCHAIN "Sanitizers" paragraph + `crux fuzz` row, IMPLEMENTATION
  scope line. Checks: G5 vs the 5e compiler identical; Linux fresh WSL ext4 build: sanitize /
  debug ctest 14/14, `test_fuzz_project` + `test_sanitize_project`. G4 full Linux suite stays
  H1.7 phase end (fast mode). Debt: symbolizer row ticked (D514), 3 rows added.

### H1.6 slices
Each < 1 h.
- 6a: 5f nits (capture tail starts at line / UTF-8 boundary; `crux fuzz` waits for the fuzzer on
  Ctrl-C, D522); panic.c `crux-trace build-id=<hex>` + raw frames (D86, D519); `crux symbolize
  <exe> [<log>]` (D85); `crux run|test` symbolize captured stderr (D520); ELF `--build-id`
  (D521); check: nested panic symbolized Win + Linux (`test_panic_trace_symbolized`).
- 6b: audit `docs/audits/<date>-h1-security.md` + bounds (frames, line length, output, symbolizer
  timeout, stdin / log size, build-id mismatch -> raw + warning), each shown failing with the
  check disabled; `tests/fuzz/h1/` replay; 10 min Linux libFuzzer on the log parser.
- 6c (done): Linux leg: 6b review BUG (name-only frames deleted the trace, D526), Linux symbolized
  test, D86 CFI measurement (D527), fake-symbolizer bound tests (D528), every bound shown failing
  with its check off, 10 min libFuzzer, audit `docs/audits/2026-11-21-h1-security.md`.

### H1.7 phase end
- 6c review carry: D529 (override clamp + ms text; both shown failing on old code on the Linux
  mirror: 0 override -> 30 s subprocess timeout, text -> "after 0 s"); audit rows 8 + 10 wording.
- D530 versions + capabilities; TOOLCHAIN (debug defaults, debuggers, panic traces, `crux symbolize`
  row), IMPLEMENTATION (debug levels, E0816), ROADMAP tick + sign-off checklist + R6 D84 line.
- FAST MODE gates: Win G1 G8 G2 G7 G3, Linux G1 G2 G11 on the tip. Not run (-> HX, hardening-debt.md
  H1.7 lines): G4 full Linux ctest, G10 TSan, G9 vs 0.3.14, G5 / G6, Release suite O0 + O2 with
  `full` default, long fuzz runs.

## Feasibility audit (H1.0)
Verified 2026-11-21 against real files, not docs: headers `C:\repos\llvm-cairn-23\llvm\include\llvm-c` (HEAD
6dfe1677 = vendored pin); exports `C:\Program Files\LLVM\bin\LLVM-C.dll` (23.1.1, `llvm-readobj --coff-exports`,
1238 names) + WSL `/usr/lib/llvm-23/lib/libLLVM.so.23.1` (23.1.6, `nm -D`, 1324 `LLVM*`). Smokes: `t.c` heap
overflow + fuzz target built with clang + lld, both hosts. Result: every need has a call / flag / file; walls
only D74 (variant parts, workaround D289) + D80 (split DWARF, budget only); no gap open.

### `.def` entries (H1.1 appends; not appended in H1.0)
`llvm_api.def` is not a name list: each `CRUX_LLVM_FN(n)` becomes a `decltype(&::n)` member resolved at load
(llvm_api.hpp:25, llvm_api.cpp:103) -> appending needs `llvm-c/DebugInfo.h` + `llvm-c/Support.h` vendored first
(add to `ROOTS` scripts/vendor_llvm_headers.py:25; closure = ExternC.h, Types.h, Visibility.h, DataTypes.h, all
already vendored, no C++ header). So H1.1 commit 1 = vendor + append, in this order, under `// H1.1 debug info`:
- Builder: `LLVMDebugMetadataVersion`, `LLVMCreateDIBuilder`, `LLVMDisposeDIBuilder`, `LLVMDIBuilderFinalize`,
  `LLVMDIBuilderFinalizeSubprogram`.
- Scopes: `LLVMDIBuilderCreateCompileUnit` (Lang `LLVMDWARFSourceLanguageC11` until a Crux DW_LANG exists, Kind
  `LLVMDWARFEmissionFull` / `LLVMDWARFEmissionLineTablesOnly`, DWOId 0, SplitName ""), `LLVMDIBuilderCreateFile`,
  `LLVMDIBuilderCreateFunction`, `LLVMDIBuilderCreateLexicalBlock`, `LLVMDIBuilderCreateNameSpace` (modules),
  `LLVMSetSubprogram`, `LLVMGetSubprogram`.
- Locations: `LLVMDIBuilderCreateDebugLocation`, `LLVMSetCurrentDebugLocation2` + `LLVMGetCurrentDebugLocation2`
  (Core.h), `LLVMInstructionSetDebugLoc`.
- Module flags: `LLVMAddModuleFlag`, `LLVMValueAsMetadata` (bound `LLVMConstInt` for the i32), D287.
- Sink check: `LLVMStripModuleDebugInfo`.
- H1.2 adds: `LLVMDIBuilderCreateBasicType`, `CreateStructType`, `CreateMemberType`, `CreateUnionType`,
  `CreateArrayType`, `GetOrCreateSubrange`, `CreateVectorType` (Simd), `CreatePointerType`, `CreateReferenceType`,
  `CreateQualifiedType` (`distinct`), `CreateTypedef`, `CreateEnumerationType`, `CreateEnumerator`,
  `CreateEnumeratorOfArbitraryPrecision` (i128 tags), `CreateSubroutineType`, `CreateUnspecifiedType`,
  `CreateReplaceableCompositeType`, `LLVMMetadataReplaceAllUsesWith`, `GetOrCreateArray`, `GetOrCreateTypeArray`,
  `CreateAutoVariable`, `CreateParameterVariable`, `CreateExpression`, `InsertDeclareRecordAtEnd`,
  `InsertDbgValueRecordAtEnd` (all `LLVMDIBuilder` prefix); D289 route: `LLVMGetNamedMetadataNumOperands`,
  `LLVMGetNamedMetadataOperands`. H1.5 adds: `LLVMParseCommandLineOptions` (Support.h).
- All above: in header at pin + exported Win + Linux (scratch header + export grep, 0 misses). Absent everywhere:
  `LLVMDIBuilderCreateVariantPart`, `CreateVariantMemberType` (-> D74 / D289).

### Module flags (clang 23 `-emit-llvm` output, copied)
- Win: `!{i32 2, !"CodeView", i32 1}`, `!{i32 2, !"CodeViewGHash", i32 1}`, `!{i32 2, !"Debug Info Version", i32 3}`.
- Linux: `!{i32 7, !"Dwarf Version", i32 5}`, `!{i32 2, !"Debug Info Version", i32 3}`. C API: Warning (= 2) for
  all, no Max (D287).
- DWARF 5 proven: clang `-gdwarf-5` + ld.lld -> `llvm-dwarfdump` CU `version = 0x0005`.

### Link
- lld-link `/DEBUG:GHASH /PDB:t.pdb /PDBALTPATH:%_PDB% /Brepro` (with `-gcodeview-ghash` objects): ok; debug
  directory `Type: CodeView`, `PDBFileName: t.pdb`. `/NATVIS:t.natvis`: ok, PDB stream `/src/files/t.natvis`.
- ld.lld `--build-id=sha1`: ok (`readelf -n` Build ID). Append to captured line per level (D82 pattern).

### Sanitizer runtimes + passes
- Win `C:\Program Files\LLVM\lib\clang\23\lib\windows\`: `clang_rt.asan_dynamic-x86_64.{dll,lib}`,
  `asan_dynamic_runtime_thunk`, `asan_static_runtime_thunk`, `fuzzer`, `fuzzer_no_main`, `fuzzer_interceptors`
  (`-x86_64.lib`). DLL lives here, not `bin\` -> D82 copy source = this dir. Smoke: ASan report `#0 over t.c:7`;
  libFuzzer `-fsanitize=fuzzer,address` finds planted abort < 60 s (crash file written).
- Linux `/usr/lib/llvm-23/lib/clang/23/lib/linux/`: `libclang_rt.asan-x86_64.{a,so}`, `asan_cxx`, `asan_static`,
  `asan-preinit`, `fuzzer`, `fuzzer_no_main`, `fuzzer_interceptors` (`-x86_64.a`). Smoke: ASan `#0 over t.c:7:8`;
  libFuzzer finds planted abort.
- Passes at pin: `asan` MODULE_PASS_WITH_PARAMS (PassRegistry.def:201, params `kernel;use-after-scope`),
  `sancov-module` (:170, `SanitizerCoveragePass()` -> `OverrideFromCL` SanitizerCoverage.cpp:209). cl::opts for
  clang's fuzzer set (D81): `-sanitizer-coverage-level=3`, `-sanitizer-coverage-inline-8bit-counters`,
  `-sanitizer-coverage-pc-table`, `-sanitizer-coverage-trace-compares` (SanitizerCoverage.cpp:97-139). Fn attr
  `sanitize_address` via bound `LLVMGetEnumAttributeKindForName` + `LLVMCreateEnumAttribute`.

### Debuggers
- lldb: Win `bin\lldb.exe` + `lldb-dap.exe` (DAP for R3d step 8), WSL `/usr/bin/lldb-23`. llvm-symbolizer both
  (`bin\llvm-symbolizer.exe`, `llvm-symbolizer-23`); `llvm-pdbutil` Win for PDB tests.
- gdb (WSL) + cdb (Win): absent -> D290 (user installs; tests fail loudly in G3 until then).

### Debug-off baselines
- No new numbers recorded: H1.4 A/B is none vs full of the same binary, same run, so the `none` column is the
  baseline. Reference (0.3.13, PERFORMANCE.md "P1c phase end"): Win 100k O0 one-body 761 ms, cold 976 ms.
- H1.4 command (Release, under host lease, paired interleaved):
  `python -I scripts/host_lease.py <lease> acquire h1-4 60 "H1.4 debug A/B"` then
  `python scripts/benchmark_builds.py --crux build-release/crux.exe --baseline-crux build-release/crux.exe
  --crux-arg=--debug=full --baseline-crux-arg=--debug=none --tools crux --sizes 100k --opts O0,O2
  --scenarios one-body,cold,link-only --samples 5 --label h1-debug --work C:\repos\tmp\h14`; Linux same on WSL
  ext4 clone (+ D288 type-units on/off). Needs H1.1 `--debug` forwarded by `crux build`.
