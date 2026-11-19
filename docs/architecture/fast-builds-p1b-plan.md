# Fast builds P1b plan: steps 8-11 (in-process LLVM)

Builder-ready breakdown of `fast-builds.md` steps 8-11. Parent doc wins on goals; this doc wins on sub-steps,
seams, tests, calls D19-D24. Phase P1b = steps 7-11 (no split). brief.md: one builder per sub-step (= one commit).
Line numbers outside `builder.hpp` are from 13b7069 and may be off by up to 5: locate by symbol.

## Problem
- Driver writes module.ll and spawns `clang -x ir -c` (main.cpp:640-645): text printing (~80% of `llvm_ir`, D18)
  + one process (~80-100 ms, doc:46-47).
- ICE path built on clang: verify re-run (main.cpp:646-690), `llvm_rejected_ir` (ir_failure.cpp:64-86), test
  `verdict()` (tests/ir_failure.cpp:27-57).
- `LLVMCreateBuilderInContext` = `new IRBuilder<>` with ConstantFolder (llvm Core.cpp:3428; IRBuilder.h:1424-1426,
  2487-2489); C API has no NoFolder. Frozen corpus: 784 const-const `icmp uge` + others (242/2362 files) ->
  LlvmSink output != parsed text byte for byte.

## Approach
8 load LLVM via function table, vendor headers, `emit_object`. 9 builder handles (`Value`/`Addr` carry `Ref`),
`Sink` interface, `TextSink` = today's printer, byte-identical. 10 `LlvmSink` + equivalence gate. 11 driver switch
+ ICE rework + handlers + audit + phase end.

## Calls (planner defaults; user may overrule)
19. D19 (8): LLVM C API via function table. `src/codegen/llvm_api.def` X-macro `CRUX_LLVM_FN(name)` ->
    `decltype(&::name) name`; target inits `CRUX_LLVM_INIT(name)` typed `void (*)()` (vendored Targets.def is
    X86-only). Load absolute configured `CRUX_LLVM_LIBRARY`: Win `LoadLibraryExW(path, nullptr,
    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)`, Linux `dlopen(RTLD_NOW | RTLD_LOCAL)`. No
    `LLVM-C.lib`, no `/DELAYLOAD`. Why: one path Win + Linux; no PATH/cwd DLL search (hijack, wrong version);
    version checked at load; no link-time LLVM dependency. Alt: doc:162 `/DELAYLOAD` + import lib.
20. D20 (8): vendor headers into `third_party/llvm/include` from pinned checkout `C:\repos\llvm-cairn-23`
    @6dfe1677, `MANIFEST` (sha256 per file + source commit) + LICENSE.TXT. Only include closure of needed llvm-c
    roots. Never call `LLVMInitializeAll*` / `*Native*`. Why: Win install ships only `llvm-c/Remarks.h` + `lto.h`;
    Linux 23.1.6 headers skew from 23.1.1; builds should not need the checkout. Alt: doc:157-160.
    Vendored `llvm-config.h` comes from an i686-windows build tree: never use `LLVM_HOST_TRIPLE`, `LLVM_ON_UNIX`
    or `LLVM_NATIVE_*` from it; triples come from `target.hpp` / `LLVMGetDefaultTargetTriple` at run time.
21. D21 (11a): module.ll no longer written by default (step 15 item pulled forward). `--emit-llvm` writes TextSink
    module.ll at same cache path (main.cpp:581-592), key joins `"\nemit_llvm=1"`. Why: default TextSink pass keeps
    the cost step 11 removes. Alt: 2nd TextSink lowering every build.
22. D22 (10): equivalence check. Text side: parse TextSink text in own context, names kept (LLParser refuses
    discard-names contexts, LLParser.cpp:81-84). LlvmSink side: names kept in check mode (production discards local
    names via `LLVMContextSetDiscardValueNames`). `LLVMRunPasses(m, "instsimplify", nullptr, o)` on both (null TM
    ok, PassBuilderBindings.cpp:58, 101-104). Print both, normalise: drop `; ModuleID`, `source_filename`, blank +
    comment lines; inline `attributes #N` bodies at use; split into entities (whole `define` block or line), sort,
    compare. Alt: exact doc:166 compare (fails on folding).
23. D23 (11): A/B formula `ir + obj (new) <= ir_b + obj_b - T*ir_b - P`: `ir_b`/`obj_b` paired medians of base
    (main before 8a) on `lowering_mix`, same run; T = 0.80 (D18; Windows T measured in 11d or 0.80 stated);
    P = median spawn+exit of `clang -x ir -c` on empty module, paired. Likely miss (LlvmSink build cost != 0):
    record measured values as a call (D16/D18 precedent); never loosen without user (doc:128).
24. D24 (11b): fatal + crash in process. Fatal: `LLVMInstallFatalErrorHandler` writes E9001 envelope, LLVM exits 1
    (ErrorHandling.cpp:117, 132-137). Crash, only around lowering + codegen: Win `SetUnhandledExceptionFilter`;
    POSIX `sigaction` SEGV/BUS/ILL/FPE/ABRT on `sigaltstack`; `write` preformatted E9001 envelope, `_exit(70)`;
    restore previous handlers after. Alt: codegen in child process, or no handler.
25. D25 (8c, lead): `emit_object` omits `.llvm_addrsig` (cc1 `-faddrsig` has no C API setter). Inert: no addrsig
    table = every symbol address-significant, which is conservative (never a miscompile). lld full ICF still folds
    code; it only skips read-only data COMDATs, and cruxc emits no COMDAT data (LLVM's `__real@`/`__xmm@` constants
    dedup by name). If cruxc ever emits COMDAT data: linked-exe size A/B (clang path vs `emit_object`) in step 11. Parity gate = `objdump -d` diff 0 + section list equal except `.llvm_addrsig`.
    Revisit if safe-ICF is ever enabled. Alt: C++ shim setting `TargetOptions::EmitAddrsig` (breaks D19 C-only).
26. D26 (10a-1, lead): narrow rule: a Direct result whose struct has a nested field returns `IrTypes::flat` =
    literal struct of its scalar leaves (`{ i32, {i32}, {i32} }` -> `{ i32, i32, i32 }`); all-scalar structs keep
    their own type. Callee copies `%retslot` leaf by leaf into `%retflat` and returns one load of it; caller
    `store_leaves` takes leaf i = field i. Why: every extract / insert one index deep -> LlvmSink needs no
    multi-index `extractvalue` path; text and LLVM sinks build the same IR. Measured vs snap-main-8c: FastISel O0
    misses 2754 -> 2754 (equal), multi-index extract/insert 1078 -> 0, G5 scoped 402 files changed / 0 out of
    scope (`snap-10a-d26` = new G5 ref), allocas stay at entry. Cost: G7 ir_instructions +340 (+0.33%, cold +
    one-body), bytes_hashed -29090 Win (5127084 -> 5097994) / Linux (5136833 -> 5107743); `half` signature pin
    re-baselined. Swap cost (per nested-result return): one `%retflat` alloca + load / store per leaf + one load;
    O2 folds it (`objdump -d` old vs new diff 0, 10a-1 notes). Undo = re-freeze G5 + re-record G7. Rejected:
    option A -> +1 FastISel miss per fn + BOUNDARY_EXTRACT; insertvalue pack of the flat result -> needs a gate
    exemption, G7 moves anyway.
29. D29 (11a, builder): cache key names the LLVM library by path + size + mtime + configured `CRUX_LLVM_VERSION`,
    not `LLVMGetVersion` (plan 11a "Key"). Why: the key is computed before the hit check, so calling into the
    library would map it on every no-op build (D19; `test_noop_build_does_not_load_llvm`). Path + size + mtime
    pin the binary; a library of another major fails `check_llvm_version` on first use (E9000). Alt: key the
    version from a sidecar read without loading (none ships).
30. D30 (11b, builder): fatal handler ends the process itself (status 1, `TerminateProcess` / `_exit`) instead of
    returning to LLVM (D24 "LLVM exits 1"): `report_fatal_error` with GenCrashDiag (default; "Cannot select")
    calls `abort()` after a returning handler -> Win 0xC0000409 / POSIX SIGABRT. Crash -> status 70, message
    "internal compiler error: compiler crashed during code generation; please report". Both E9001, checks
    `code_generation: failed`. Alt: return + let SIGABRT reach the crash handler (POSIX only; Win abort bypasses).
31. D31 (11c, builder): Windows `abort()` inside LLVM-C.dll stays uncontained (accepted). The DLL links its own
    static CRT, so its SIGABRT table is out of cruxc's reach and its abort fast-fails (0xC0000409, no E9001).
    Release LLVM: assertions off, fatal errors reach our handler (D30); left = LLVM out-of-memory
    (`report_bad_alloc_error`, no C-API hook). cruxc's own CRT `abort()` paths are contained (SIGABRT handler + abort
    behavior cleared in the guard); UCRT invalid-parameter fast-fail + Debug `_CrtDbgReport` dialogs are not (accepted). Alt: codegen in a child process (loses 11a's in-process win), or an LLVM
    build with the shared CRT (/MD; vendored toolchain, P1e+).
32. D32 (11d, builder): `test_type_aliases` alias-uses bound kept (`both < 3 * apart + 1`, `both < 5`), each figure
    now best of 3 interleaved rounds. Linux Debug quiet: both 1.6 s vs apart 0.33 s (ratio ~4.9, same on 0.3.11),
    so it passes only through the +1 s constant: sustained uniform CPU inflation > ~1.6x still fails (2 / 6 runs
    under a constant 40-thread burn; bursty load: 0 / 6). Why: bound unchanged = no silent loosening. Alt (user):
    scale-invariant `both < 8 * apart` (D x U would be ~3000x), or look at the 1.3 s D-with-U interaction cost.

## File map
- New: `src/codegen/{llvm_api.def,llvm_api.hpp,llvm_api.cpp,emit.hpp,emit.cpp,link.hpp,link.cpp,llvm_sink.hpp,
  llvm_sink.cpp,sink_check.hpp,sink_check.cpp,crash.hpp,crash.cpp}`, `src/lowering/sink.hpp` (+ `text_sink.cpp`),
  `third_party/llvm/**`, `scripts/vendor_llvm_headers.py`, `tests/{llvm_smoke.cpp,llvm_sink.cpp}`.
- Changed: CMakeLists.txt (:2, :62-69 identity glob, :143-157, :231-255, :340-341), src/config.hpp.in, src/main.cpp,
  src/ir_failure.cpp, src/crux.hpp:832-860, src/lowering/*.cpp, tests/ir_builder.cpp, tests/ir_failure.cpp,
  tests/test_compiler.py, scripts/{check_lowering_escapes.py,benchmark_compile.py:401,ir_snapshot.py:50},
  perf-gate expected.json.

## Gates (commands per brief.md)
- G1 Win Debug build. G2 fast ctest. G3 full Win Debug ctest on tip. G4 `scripts/build-linux.sh` + Linux Debug
  ctest (codegen / link / runtime touch). G5 snapshot diff 0: `python scripts/ir_snapshot.py snapshot <cruxc>
  C:\repos\tmp\p6-snap\corpus <out>` (plain + trace), `diff C:\repos\tmp\p6-snap\snap-10a-d26 <out>` (D26 flat results; snap-main-8c = pre-D26, snap-e stale); corpus missing ->
  `freeze <suite-run> <corpus>` then snapshot base binary as reference. G6 `python scripts/check_lowering_escapes.py`,
  counts never raised. G7 perf-gate ctest. G8 `scripts/check-cpp.ps1 -RequireCommitted` rc 0. G9 paired Release
  A/B under `scripts/host_lease.py` (11d only).
- Every sub-step: G1 G2 G7 G8; tip G3; plus per-step extras. Plan gap -> stop + report, never improvise.

## Step 8: LLVM supply
Doc check: ctest `llvm-smoke` builds module via C API -> object -> link -> exit 42, Win + Linux. No-op build does
not load the library.

### 8a [S] Vendor headers + manifest
- `scripts/vendor_llvm_headers.py copy SRC DEST`: roots `llvm-c/{Core,Target,TargetMachine,Analysis,IRReader,Error,
  ErrorHandling,Transforms/PassBuilder}.h`; transitive closure over `#include "llvm..."` / `<llvm...>`; sources
  `SRC/llvm/include` + `SRC/build/include` (llvm-config.h, abi-breaking.h, Targets.def, AsmPrinters.def,
  AsmParsers.def, Disassemblers.def); writes MANIFEST lines `sha256  path` + `source 6dfe1677`; copies
  SRC/llvm/LICENSE.TXT. `--check DIR`: rc 1 on hash mismatch, unlisted or missing file.
- CMake: ctest `llvm-vendor` (label fast) = `--check third_party/llvm`; install LICENSE.TXT beside license at :157
  as `LICENSE-LLVM.txt`; add `third_party/llvm/MANIFEST` to identity glob :62-69.
- Test: `llvm-vendor` rc 0; fail-on-old in commit body: one byte flipped in temp copy under `C:\repos\tmp\p1b-vendor`
  -> rc 1.
- Stop if: closure reaches a C++ header (`llvm/ADT`, `llvm/Support/*.h`), or checkout HEAD != 6dfe1677.

### 8b [S] Loader + CMake
- `llvm_api.hpp`: `struct LlvmApi { #define CRUX_LLVM_FN(n) decltype(&::n) n = nullptr; #define CRUX_LLVM_INIT(n)
  void (*n)() = nullptr; #include "codegen/llvm_api.def" };`
  - `std::string load_llvm_api(const std::filesystem::path& lib, LlvmApi& api);` ("" ok; else "cannot load LLVM
    library <p>: <os error>" / "LLVM library <p> lacks <sym>")
  - `std::string check_llvm_version(unsigned major, unsigned minor, unsigned patch);` ("" if major == 23, else
    "LLVM library is <v>, cruxc needs 23.x")
  - `const LlvmApi& llvm_api();` (load once from `CRUX_LLVM_LIBRARY`; failure -> throw `std::runtime_error`)
  - `bool llvm_loaded();` (Win `GetModuleHandleExW(UNCHANGED_REFCOUNT, filename)`; POSIX `dlopen(path,
    RTLD_NOLOAD | RTLD_LAZY)`)
- `.def` initial set: LLVMGetVersion, context / module / dispose, X86 Target{Info,,MC} + AsmPrinter inits. 8c, 10a,
  11 append to `.def` only.
- Config: config.hpp.in `#define CRUX_LLVM_LIBRARY "@CRUX_LLVM_LIBRARY@"` (keep inside the clang-format off guard
  pattern if the formatter touches it); Win `find_file(CRUX_LLVM_LIBRARY LLVM-C.dll HINTS <clang dir>)`; Linux
  `find_library(... NAMES LLVM-23 HINTS /usr/lib/llvm-23/lib)`; not found -> "" -> load error.
- `add_library(crux_codegen STATIC ...)`, `target_include_directories(SYSTEM PUBLIC third_party/llvm/include)`,
  `${CMAKE_DL_LIBS}`; cruxc links it (:149-150); `src/codegen/*` into identity glob.
- Test `tests/llvm_smoke.cpp` (ctest `llvm-smoke`; fast list :340-341 + stack list :245-246): `llvm_loaded()` false
  before load; load "" -> ok, LLVMGetVersion major 23, `llvm_loaded()` true; load `<bin>/missing/LLVM-C.dll` ->
  error contains "cannot load"; `check_llvm_version(22,1,0)` non-empty, `(23,1,6)` empty.
- Pattern: Win/POSIX split like `ProcessOutput process(`.
- Stop if: needed symbol missing from DLL / .so (report name).

### 8d [S] Timings `llvm_loaded` (before 8c)
- `json()` main.cpp:262-275 adds top-level `"llvm_loaded": llvm_loaded()`. Schema stays 0.2; counter set unchanged
  (perf_gate.py:57,91).
- Test test_compiler `test_noop_build_does_not_load_llvm` beside :2391: build twice with `--timings`; key present on
  both; 2nd `cache_hit` True and `llvm_loaded` False. Fail-on-old: KeyError. 11a adds: first build True.

### 8c [O] `emit_object` + `link` move
- emit.hpp: `struct EmitOptions { std::string triple; bool optimize; bool pic; };` `struct EmitResult { std::string
  object, error; };` `EmitResult emit_object(LLVMModuleRef, const EmitOptions&);`
- Body: init X86 (by triple arch) once; `LLVMGetTargetFromTriple` -> TM options (CPU / features / reloc from cc1
  capture; PIC on Linux, link_command.cmake:33-39 links PIE); `LLVMRunPasses(m, optimize ? "default<O2>" :
  "default<O0>", tm, opts)`; `LLVMTargetMachineEmitToMemoryBuffer(LLVMObjectFile)`.
- Move `link_command` main.cpp:138-160 by script to `src/codegen/link.{hpp,cpp}`, same signature.
- llvm-smoke part 2: `define i32 @main() { ret i32 42 }` via API at O0 + O2; object starts `\x7fELF` (Linux) /
  `\x64\x86` (Win COFF AMD64); link via `link_command` + `process`; run -> exit 42.
- Tool mode `llvm_smoke --emit IN.ll OUT.o O0|O2` for parity. Parity (commit body): `clang -### -target <triple> -O0
  -x ir -c m.ll` cc1 flags listed; `llvm-objdump -d --no-show-raw-insn` of `lowering_mix` module, emit_object vs
  `clang -c`, O0 + O2 -> diff 0.
- Stop if: cc1 codegen flag without C API setter (e.g. `-ffunction-sections`), or parity diff != 0.
- Done (notes): TM = `LLVMCreateTargetMachineWithOptions`, CPU `x86-64`, features "", reloc PIC both OSes (Win cc1
  also passes `-mrelocation-model pic`), opt None (O0) / Default (O2); O2 PassBuilder options LoopVectorization,
  SLPVectorization, LoopInterleaving, LoopUnrolling on (clang O2 PTO). Module triple + TM data layout set before
  `LLVMRunPasses`. Other cc1 flags (`-mframe-pointer`, `-funwind-tables`, `-tune-cpu`, `-fms-*`, `-pic-is-pie`,
  `-debugger-tuning`, `-fdwarf2-cfi-asm`) are C-frontend / asm / debug-info only: parity shows no codegen effect
  on IR input. Parity `lowering_mix` (Win + Linux, O0 + O2): disasm + relocations diff 0, sections equal except
  `.llvm_addrsig` (D25). Non-x86_64 triple -> "no LLVM target for <triple>".

## Step 9: builder handles + TextSink
Doc check: G5 diff 0 (plain + trace); `ir-builder` ctest; G6 not raised.

### 9a [S] Remove text reads outside builder.cpp
1. `type_label` (types.cpp:44-55) returns `Addr`; callers module.cpp:11,17, expressions.cpp:478 stop building
   `Value{ptr, text}`.
2. `Value FunctionBuilder::argument(const std::string& name) const` (typed by signature, like `parameter`
   builder.hpp:289) replaces abi.cpp:114,116,123,127 `Value{...,"%argN[.J]"}`.
3. `bool result_indirect` set where abi.cpp:99 creates `%ret` replaces abi.cpp:204 `ptr == "%ret"`; arg slot name at
   abi.cpp:184-191 becomes explicit `std::string slot` field on caller's record.
4. Scratch pools ir.cpp:93-104, backend.hpp:62,66 keyed by `IrType`, not type text.
5. `explicit operator bool() const` on Addr replaces every `.ptr.empty()`: ir.cpp:140; expressions.cpp:612,621,630,
   659,780,809; statements.cpp:72. Same for `value.text.empty()` (expressions.cpp:438).
6. `std::optional<bool> FunctionBuilder::known_bool(const Value&) const` replaces abi.cpp:54-60 text tests.
7. Delete dead `size_of` (backend.hpp:103-104, types.cpp:42) and `FunctionBuilder::constant` (builder.hpp:319).
8. check_lowering_escapes.py MAXIMUM :33-44 lowered to new counts; `value` must reach 0 everywhere.
- Check: G5 diff 0; escapes lowered; ir-builder green.
- Stop if: grep `'\.text\b|\.ptr\b|\.root\b'` outside builder.cpp/tests finds an unlisted site that cannot become a
  Ref compare.

### 9b [S] Structured global initializers
- `struct Init { enum class Kind { Integer, Floating, Zero, Bytes, Array } kind; std::string text; IrType element;
  std::vector<Init> elements; };`
- `std::string init_text(const IrTypes&, IrType, const Init&)` (TextSink spelling; also dedupe key at
  expressions.cpp:309-320). `ModuleBuilder::global(name, linkage, IrType, const Init&)`.
- `llvm_bytes` (ir.cpp:29-37) moves into builder: Bytes = raw bytes, builder escapes + appends `\00`.
- Callers: module.cpp:99-101, ir.cpp:68-70, expressions.cpp:247-286 (`constant_text` -> `Init`), types.cpp:94-100.
- Check: G5 diff 0; ir-builder: one global per Kind, exact text.
- Stop if: initializer form outside the 5 kinds (e.g. `ptr @x` element).
- Done (notes): `Init` + `init_text` + `escape_bytes` in builder.{hpp,cpp} (`Init::integer/floating/zero/bytes/array`
  factories); `init_text` checks Bytes (`[len+1 x i8]`) and Array (length, element) against the global's type, mismatch
  = IR type-mismatch error. `constant_text` -> `Backend::constant_init` (`zero_bits` = Zero, Integer "0", +0.0 bits);
  dedupe key `ty + ' ' + init_text`. Test `@.msg0` now `c"\61\00"` (input is raw bytes). G5 2362/2362 identical.

### 9c [S] `Ref` + `Sink` + `TextSink` (`src/lowering/sink.hpp`)
- `struct Ref { const void* p = nullptr; explicit operator bool() const { return p != nullptr; } bool
  operator==(const Ref&) const = default; };` Value = `{IrType type; Ref ref;}`; Addr = `{Ref ptr; IrType pointee;
  Ref root;}`. Strings that stay: slot / label / param names, linkage, attributes, digits, float-bits hex.
- `class Sink` (virtual dtor + pure virtuals):
  - module: `named_type(IrType, IrType)`, `global(name, linkage, IrType, const Init&) -> Ref`, `declare(const
    Callee&)`, `entry_point(const Callee&)`;
  - function: `define(linkage, Callee, params, attrs)`, `open(name, IrType)`, `close()`, `begin(label)`,
    `parameter(name) -> Ref`, `frame_alloca(slot, IrType) -> Ref`, `frame_store(Ref, IrType, Ref)`;
  - constants (`-> Ref`): `integer(IrType, digits)`, `floating(IrType, bits)`, `poison(IrType)`, `boolean(bool)`;
  - ops: one virtual per emitting primitive of builder.hpp:292-357, same name; `const Value&` -> `(IrType, Ref)`,
    `const Addr&` -> `Ref`, returns `Ref`. GEP family (`field` / `at` / `element` / `offset`) = one `gep(IrType
    source, Ref base, const std::vector<std::pair<IrType,Ref>>& indices, bool inbounds)`;
  - terminators `br`, `cond_br`, `switch_`, `ret`, `ret_void`, `unreachable`; `call(const Callee&, args, Ref sret)
    -> Ref`; `std::optional<bool> known_bool(Ref)`.
- FunctionBuilder keeps every check, type computation, label numbering and composite: `guard`, `counter_loop`,
  switch chain, `store_leaves` / `load_leaves`, `memcpy` / `memset0` / `overflow` as intrinsic calls.
- `slots` (builder.hpp:383) -> `std::map<std::string, Ref>`: same slot, same Ref.
- TextSink: Ref -> `const std::string*` into `std::deque<std::string>`; text code moves verbatim (builder.cpp:19-29,
  338-899); `std::string finish()` = module.cpp:139-148 assembly; test helpers `std::string text(Ref)`, `Ref
  named(std::string)`.
- tests/ir_builder.cpp: :128 and :256 use `sink.text(root)`; :213 and :328 use `sink.named("%p")`. layout_probe.cpp
  includes builder.hpp: G1.
- Check: G5 diff 0 (plain + trace); ir-builder; G6 equal to 9a.
- Stop if: a primitive emits > 1 instruction and is not a listed composite, or a snapshot diff cannot be fixed by a
  verbatim move.
- Done (notes): `Ref` defined in builder.hpp (Value / Addr need it there); `Sink` + `TextSink` in sink.hpp,
  TextSink in text_sink.cpp (escapes EXEMPT; MAXIMUM unchanged). `Sink::declare` is only the intrinsic declaration
  (`ModuleBuilder::intrinsic` on first use); the module's own and the runtime's signatures never reach the sink.
  `TextSink(IrTypes&, datalayout, triple)`: `finish()` assembles header, globals, the 4 runtime declares,
  declarations, code. Temporaries number inside the sink (`open` resets) so `restart_temps` is gone. TextSink interns
  named operands and constants by spelling (one spelling = one Ref, so `Ref ==` is the old string compare); instruction
  results get a fresh Ref. `check_init` (validate) + `init_text` (render) split so the sink never re-checks.
  Scratch / statement pools hold `Addr` (keyed by `IrType`), not slot names. `memcpy` / `memset0` / `overflow` are
  `call`s of the registered intrinsic; `Value` / `Addr` are trivially copyable, so `std::move` of them went (clang-tidy
  `performance-move-const-arg`), and `Backend::ResourceSlot` has a NOLINT for `bugprone-exception-escape` (its implicit
  copy assignment turned noexcept, `Type::operator=(Type)` copies by value). Extra test sites beyond the plan:
  `Addr{"@.msg0", ...}` guard sites (`sink.named`), `narrow` / `wide` argument asserts, `@a` / `@b` Values,
  Fixture holds a `TextSink`. G5 2362/2362 identical, plain + trace; ir-builder goldens untouched.

## Step 10: LlvmSink
Doc check: ctest `ir-sink-equivalence` (D22) over whole corpus, Win + Linux.

### 10a-1 [O] D26 flat Direct results (done)
- `IrTypes::flat`, `Backend::direct_result` (`%retflat` leaf copy), `store_leaves` takes the flat value; path
  `FunctionBuilder::extract` removed. `half` pin + G7 (Win + Linux) re-recorded in the same commit.
- Notes: `direct_result` / `store_leaves` compute each leaf value in its own statement before `at()` emits the
  target GEP (argument evaluation order is unspecified: `store(extract(..), at(..))` would order IR per compiler). O2 .text old vs new (clang -O2, nested-result fn with biggest
  body): `resources$walk` 2338 = 2338, `resources$flat` 74 = 74, `resources$work` 162 = 162 bytes; `objdump -d` diff 0. G5 vs
  snap-main-8c: 402 files differ, 536 nested-result fns, 390 changed callers, 0 out of scope; frozen as
  `p6-snap\snap-10a-d26`. Linux `bench-builds` failed once (c/cpp baseline restore exit 174, crux not involved),
  passed on rerun.

### 10a-2 [O] `LlvmSink` + `sink_check` (done)
- Read `docs/architecture/fast-builds-p1b-capi-audit.md` first (walls W1-W5, D27 literal-flag Refs, D28 structured
  attributes, plan fixes).
- `class LlvmSink final : public Sink { LlvmSink(const LlvmApi&, LLVMContextRef, std::string name, const Target&,
  bool keep_names); LLVMModuleRef take(); }`; `LLVMModuleRef lower_to_llvm(const Program&, const LoweringOptions&,
  LLVMContextRef, bool keep_names);` beside crux.hpp:841.
- Mapping: IrType -> `LLVMTypeRef` cached by id; named struct `LLVMStructCreateNamed` (no `%`) + `SetBody`; frame
  allocas at entry start in creation order; label -> BB created detached on first reference,
  `LLVMAppendExistingBasicBlock` at `begin`; `LLVMConstIntOfString(.,.,10)`; float bits -> bit_cast double ->
  `LLVMConstReal`; Init -> `ConstInt` / `ConstReal` / `ConstNull` / `ConstStringInContext2(DontNullTerminate)` /
  `ConstArray2`; linkage tokens via `SetLinkage` / `SetUnnamedAddress` / `SetGlobalConstant`; datalayout + triple
  from target.hpp:14,17; names via `LLVMSetValueName2`.
- Attributes: closed whitelist from grep of abi.cpp:33-96 + builder.cpp:19-29 + call sites (noalias, readonly,
  `captures(none)` = enum value 0, zeroext, sret(T) type attr, noreturn, inlinehint, noinline,
  `"probe-stack"="inline-asm"`); call-site attrs via `LLVMAddCallSiteAttribute`.
- `std::string sink_mismatch(const LlvmApi&, const std::string& text, LLVMModuleRef built)` = D22 (clone `built`;
  "" or "mismatch in <entity>: text '<l>' vs llvm '<l>'").
- tests/llvm_sink.cpp (ctest `llvm-sink`, fast): per op group TextSink vs LlvmSink: `sink_mismatch` == "" and
  `LLVMVerifyModule` ok; unit: entity order swapped -> ""; `#0`/`#1` swapped -> ""; `icmp uge i64 5, 3` vs folded ->
  ""; `add` vs `sub` in @f -> contains "@f".
- Stop if: attribute off whitelist, or diff class not removed by D22.
- Notes: `Backend` takes `IrTypes&` + `Sink&`; seam `lowering::lower()` (sink.hpp) so codegen never includes
  backend.hpp. `lower_to_llvm` declared in `codegen/llvm_sink.hpp`, not crux.hpp (crux.hpp sees no LLVM types).
  `keep_names == false` -> `LLVMContextSetDiscardValueNames` on the caller's context. 63 C API entries appended
  to `llvm_api.def` (Win `LLVM-C.dll` + Linux `libLLVM-23.so` checked). Walls run (scratch cruxc harness, corpus
  plain + trace): 1 class, 41 builds "branch to %entry, which never begins" (phi naming the first block) -> `open`
  registers `entry` as a label; rerun: all 2362 IR builds checked (1 verdict lost to concurrent log appends,
  rerun alone), 0 mismatch. W1b pinned in `llvm-sink` as a known mismatch
  (text side folds to `getelementptr inbounds nuw (i8, ptr @g, i64 4)`); corpus count 0. G5 2362/2362 identical.

### 10b [O] Driver hook + `ir-sink-equivalence` (done)
- `CRUX_INTERNAL_SINK_CHECK=1` -> driver also runs `lower_to_llvm(keep_names=true)` + `sink_mismatch` on TextSink
  text as stage `sink_check` (main.cpp:632-639); mismatch -> E9000 "internal compiler error: IR sinks disagree:
  <msg>; please report".
- ctest `ir-sink-equivalence` (label `sink`, full not fast): test_compiler.py with `ENVIRONMENT
  CRUX_INTERNAL_SINK_CHECK=1`. Also G5 with env var (trace), Win + Linux (G4). Hook stays as standing gate after 11.
- Stop if: mismatch needs a builder IR change (snapshot change = re-freeze).
- Notes: `check_sinks` (sink_check.hpp) owns a fresh context per check; runs on the text before
  `inject_ir_fault` (fault tests keep their diagnostics), as its own stage after `llvm_ir` (cache hit = no check).
  `known_sink_difference` names W1b ("known W1b (constant GEP on a global): ...") but the build still fails E9000.
  e2e `test_sink_check_stage_runs_only_when_asked` (stage only with value `1`). Walls run (corpus plain + trace,
  4038 builds, Win): 2362 IR builds = 2362 `sink_check` stages, 0 mismatch classes; statuses = snap-10a-d26 index. Linux (WSL): 2360 IR builds = 2360
  stages, 0 mismatch. G5 with the env var (Win): 2362/2362 identical. ir-sink-equivalence passes Win + Linux.
  10a-2 nits in the same branch: never-begun labels adopted by the function on the ICE path (LLVMDeleteBasicBlock
  unusable: erases from a parent a detached block lacks, branch would dangle); f64 constants via
  `LLVMConstFPFromBits`.

## Step 11: driver switch + ICE + handlers (security review here)
Doc check: suite O0 + O2; `ir-failure` + ICE e2e (fail-on-old shown); A/B per D23; phase end.

### 11a [O] Switch (done)
- Pipeline: `lower_to_llvm(keep_names=false)` -> `LLVMVerifyModule(ReturnStatus)` -> `emit_object` -> write object.
  Verify fail -> E9000 `ir_error_excerpt("error: " + msg, ...)`, TextSink re-lower -> dump (`failed_ir_path`,
  ir_failure.cpp:112-117).
- Faults: ir-text = TextSink text + `inject_ir_fault` -> `LLVMParseIRInContext2` (buffer name = staged path) ->
  E9000 with parser excerpt; ir-verify = new `LoweringOptions::verify_fault` -> module.cpp emits `@crux.fault` with
  unterminated entry block (`set_ended(true)`). Test 1325-1363 contract unchanged + ir-verify case expecting "does
  not have terminator".
- Counters: `ir_instructions` / `functions_lowered` counted in FunctionBuilder per emitted line / define, equal to
  `count_ir` (main.cpp:214-228) on suite, else stop; `processes_spawned` 2->1 (test_compiler.py:2406, 2596);
  `bytes_hashed` drops IR; re-record expected.json `--record --reason "P1b 11a in-process codegen"`.
- Key: LLVM library path + size + mtime + `LLVMGetVersion` replace clang (main.cpp:517-529) for codegen; linker
  identity :540-545 unchanged; `crux-cache-3` -> `crux-cache-4` (:549-552); `--emit-llvm` (D21) + capability
  `inprocess_llvm` (:71; update tests asserting the list).
- Old default module.ll callers add `--emit-llvm`: test_compiler.py :654, :3263, :3733-3740; benchmark_compile.py:401
  (optional ir_bytes); ir_snapshot.py:50. Clang-text tests :3968-3983, :4186-4198 stay as IR-shape tests only.
- Check: G3, G4, O2 suite; 8d test asserts cold `llvm_loaded` True.
- Notes: key per D29 (no `LLVMGetVersion`: hit must not load LLVM); missing library -> E9000 "reconfigure". Counts =
  `lowering::IrCounts` from `ModuleBuilder` (`FunctionBuilder::emit()` per sink op), returned by `lower()`;
  `CRUX_INTERNAL_SINK_CHECK=1` also compares them with `count_ir` on TextSink text. Object emit failure -> E9001.
  Walls (before fixes): Win full ctest 33/34 (perf-gate only: processes_spawned 2->1, bytes_hashed drops IR);
  Linux 31/33 (perf-gate same; conformance `test_type_aliases` CPU-ratio flake under -j4 + Win load, passes alone
  2/2). G5 (+ sink check): 2360/2360 IR byte-identical; case_54 plain + trace timeout (120 s cap, parallel, Debug +
  sink check), alone ok 95.7 s, IR hash identical. functions_lowered / ir_instructions unchanged on both platforms.
  O2 suite = conformance `--release` cases + corpus `--release` build + run parity vs base (Release cruxc): 2019
  fixtures, 1182 ran, status + exit + stdout equal except case_49 (deep nested types): base timeout 300 s, new ok.
  A/B (Release, Win, host lease, paired, base = d3f9fae): p10k (10 rounds) llvm_ir 1.18x, object_generation 0.48x,
  llvm_ir + object 0.59x; p100k (5 rounds) 1.12x / 0.53x / 0.62x; A/A 0.98-1.00. `llvm_ir` now builds the LLVM
  module through the C API + verifies (was text only; clang's parse sat in object_generation), so D18's `llvm_ir`
  <= 0.70x is not comparable stage for stage: front-to-object time 0.59-0.62x. No tuning here (measure only).

### 11b [O] Fatal + crash (D24) (done)
- `LLVMInstallFatalErrorHandler` -> E9001 "internal compiler error: LLVM failed: <reason>; please report", flush.
- `crash.{hpp,cpp}` `CrashGuard` RAII around lowering + emit; envelope preformatted before entry.
- Faults `llvm-fatal` (call `llvm.aarch64.irg` on x86 -> "Cannot select"), `llvm-crash` (Win
  `RaiseException(ACCESS_VIOLATION)` / POSIX `raise(SIGSEGV)`).
- e2e: each fault -> E9001, exit < 0x80000000, cache lock released (2nd build ok); fail-on-old: `llvm-crash` without
  guard -> host crash.
- Retire `llvm_rejected_ir` (ir_failure.cpp:64-86) + `verdict()` (tests/ir_failure.cpp:27-57).
- Stop if: `llvm.aarch64.irg` does not hit fatal, or stack checker owns signals.
- Notes (done): `src/crash.{hpp,cpp}` in crux_frontend; `LlvmFatalScope` (codegen/emit) binds
  `LLVMInstallFatalErrorHandler` / `LLVMResetFatalErrorHandler` (appended to `.def`). Envelope = `Source::report`
  (now takes out / err streams) rendered into a string with the E9001 diagnostic; fatal split at a marker into
  prefix + suffix, reason JSON-escaped (json) or non-printables -> '?' (human). Guard spans `llvm_ir` +
  `object_generation` (C++ exceptions unwind it); handlers write via `WriteFile(GetStdHandle)` / `write`, then
  `TerminateProcess` / `_exit` (no CRT / DLL teardown). POSIX: 64 KiB `sigaltstack` per guard, SA_ONSTACK, old
  actions + stack restored. Stack checker (stack.cpp) installs no handlers. irg: verifier accepts, FastISel ->
  SDAG "Cannot select: intrinsic %llvm.aarch64.irg". Exit policy: D30. RED: guard off -> `llvm-crash` exit
  0xC0000005, empty stdout. Test `test_llvm_fatal_and_crash_are_internal_errors` (json + human, 2nd build ok).

### 11c [O] Security audit `docs/audits/<date>-p1b-security.md` (done)
One test per mitigation: absolute-path load + version check; verify always before codegen (Release too); parse path
only under `CRUX_INTERNAL_IR_FAULT`; handlers write only preformatted buffer; dump fixed name, under output lock,
through `require_no_links`; `--emit-llvm` path refuses links. Fix doc:385-386 (32 MiB cap dropped in step 1c).
- Notes (done): `docs/audits/2026-11-18-p1b-security.md` (11 rows). Fixed: loader refuses non-absolute paths (Win
  bare `LLVM-C.dll` bound the loaded module); fatal handler allocation-free (`escape_fatal_reason`, fixed 256-byte
  buffer, JSON bytes > 0x7e -> `?`); Win guard SIGABRT handler + `_set_abort_behavior` off (old: Debug abort dialog
  hung the build); `active` = lock-free atomic. Fault `llvm-abort`. D31: LLVM-C.dll's own abort (static CRT)
  uncontained. Debt: Win stack overflow inside the guard untested (ROADMAP P1 hardening debt).

### 11d [S] Phase end (done)
CMakeLists:2 -> 0.3.12; G9 per D23 (`benchmark_builds` Win + Linux vs 0.3.11; perf-gate-timed); update PERFORMANCE /
TOOLCHAIN / ROADMAP + doc notes; doc:162 -> D19, step 15 text -> D21.
- Notes (done): G9 in `docs/PERFORMANCE.md` "P1b phase end": O0 edit / cold Win 0.69-0.73x, Linux 0.76-0.80x vs
  0.3.11; O2 0.89-0.94x; no-op 0.88-0.91x. D23 met on Windows (185.6 <= 256.8 ms; T = 0.80 stated, P = 28.2 ms
  measured). Timed perf gate vs 0.3.11 pass both hosts (CPU 0.70-0.90). Carried nits: `gates.ps1 -GateEnv
  G5:CRUX_INTERNAL_SINK_CHECK=1` (per-gate env) + Windows PowerShell 5 refused (rc 2); `benchmark_compile.py`
  `--emit-llvm` rebuild rc checked; `test_type_aliases` best of 3 (D32). TOOLCHAIN counters + provider text,
  IMPLEMENTATION decision 1 = in-process LLVM. Security sanity: 11d diff = scripts / tests / docs / version only,
  no new trust boundary (11c audit stands).

## Format-bump plan
0.3.11 -> 0.3.12 at 11d; cache key crux-cache-3 -> 4 at 11a; timings schema stays 0.2 (`llvm_loaded` additive);
capability + `inprocess_llvm`; expected.json re-recorded at 11a; no snapshot re-freeze; diagnostics schema unchanged.

## Builders + order
- Opus `builder`: 8c, 10a-1, 10a-2, 10b, 11a, 11b, 11c. Sonnet: 8a, 8b, 8d, 9a, 9b, 9c, 11d. Reviewer high for 8c, 10, 11.
- Order (one lane): 8a -> 8b -> 8d -> 8c -> 9a -> 9b -> 9c -> 10a-1 -> 10a-2 -> 10b -> 11a -> 11b -> 11c -> 11d.
