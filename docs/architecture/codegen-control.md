# H6 Codegen control

Status: design (planner, 2026-11-23); H6.0 feasibility audit done (h9-6, Implementation notes: every feature
reachable through LLVM-C 23.1.1, D-C347-D-C351); H6.1 done (h6-1, D-C364-D-C367; vectorcall HFA / HVA = H6.1b); H6.1b done (h6-1b, D-C368); next H6.2. Spec: `docs/Crux_Language_Spec.md` §15
"Codegen control" (= amendment §2, SH8-SH11), §19 E0608 / E0611 / E0803 / E0816 / E0821-E0825 / PKG0011. Roadmap
`ROADMAP.md` `## H6` ("before R6 C interop" stale: R6a already running). Consumers: H9.3d COM thunks
(`docs/architecture/native-interop.md:113-117` need body form), Rhift H6-1 hidden visibility
(`C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md` §7 `### H6`), H8 boot (naked `_start`, `interrupt`,
`.text.boot`, linker script), H7 (`vectorcall` vectors).

## Problem
- Only `C`: types `src/parser.cpp:1452-1467`, decls `:2817-2826` (E0608); `extern C fn` body refused `:2967-2972`
  (E0603). ABI = one bool in fn types (`src/crux.hpp:565-567`) + `Function::CAbi` (`src/crux.hpp:1109`).
- C passing rule chosen by target, not convention (`src/target.cpp:90-108`, `src/lowering/c_abi.cpp:73`).
- Link directives: only `link::dllimport`, `link::name` (`src/annotations.cpp:73-85`). No asm, naked, interrupt,
  linker script, link args. bind_c skips non-C conventions (`src/bind_c/bind_c.cpp:771-776`, `:976`).
- LLVM = stock LLVM-C.dll, C API only (`CMakeLists.txt:52`, `src/codegen/llvm_api.cpp:23-34`): no C++ hooks.

## Approach
### ABI names (H6.1)
- `enum class Abi : uint8_t { Crux, C, SysV64, Win64, EfiApi, VectorCall, Interrupt }` + kind {Extern, Export, Local}
  replace `CAbi`; fn types carry `Abi` (identity + printed form -> interface hash picks it up).
- Support table in `src/target.cpp`: x86-64 C / sysv64 / win64 / efiapi (= win64) / interrupt; vectorcall Windows
  x64 only; aarch64 C / efiapi (= C). `stdcall` / `fastcall` / `thiscall` -> E0608 + note "on x86-64 this is C".
- Lowering: `c_aggregate_rule`, `c_extends_small_integers`, `c_bool_zeroext` take `(target, abi)`; `c_pass` picks
  rule by ABI. LLVM conv `x86_64_sysvcc` (78) / `win64cc` (79) / `x86_vectorcallcc` emitted only when != target
  default (clang shape), both sinks + `LLVMSetFunctionCallConv` / `LLVMSetInstructionCallConv` rows in
  `src/codegen/llvm_api.def`.
- vectorcall: scalars + HFA / HVA of f32 / f64 (<= 4 same-type members) in XMM by position (MS rules); vector
  members with H7.3 `Simd` (D-H6.2).
- Body form `extern <abi> fn f(..) { .. }`: local, mangled, internal, safe to call, address -> `extern <abi> fn`
  pointer; allowed in generics (per-instance thunk, H9.3d). E0603 now only for `extern C let / var` misuse.
- bind_c: `ms_abi` / `sysv_abi` -> `extern win64` / `extern sysv64` instead of skip; x64 `__stdcall` -> `C`.

### Link directives (H6.2)
- Rows `link::section(text)`, `link::weak`, `link::visibility(hidden|default|protected)`, `link::used` on functions
  (extern / export / local), `extern C let / var`, H4.3 statics. Validation per `object_format`
  (`src/codegen/emit.hpp:28-29`): COFF `name$suffix`, Mach-O `segment,section` (format field sizes), `protected` ELF
  only -> E0825; `@link::name` final-name collision -> E0611 (existing check `src/checker.cpp:12228`).
- `@link::section` kept verbatim: `function_sections` already skips set sections (`src/codegen/emit.cpp:70-73`);
  `--gc-sections` may drop it unless referenced or `@link::used` (D-H6.3).
- `@link::used` -> `llvm.used` (linker retention), not the `llvm.compiler.used` list `emit.cpp:140-150` (D-H6.6).
- Weak def = `export` + weak -> `weak` linkage. Weak import = `extern <abi> fn` + weak -> `extern_weak`; name typed
  `(extern <abi> fn(..))?` (null niche exists, R6a.7), call needs unwrap. COFF: weak external with null default;
  Mach-O `weak_import` (audit confirms lld behavior, D-H6.9).
- Source vs bind config conflict -> E0803; bind_c manifest schema (`src/bind_c/manifest.cpp:133-139`) +1.

### Inline asm (H6.3a statement, H6.3b module + error mapping)
- `asm(templates.., operands.., options(..))`: statement inside `unsafe` (E0821 outside); module item with
  `sym` / `const` only. Operands `in` / `out` / `inout` / `lateout` / `sym` / `const` / `clobber_abi("C")`,
  named or positional; classes per arch (spec list) or explicit register.
- Checker (E0822, check time): placeholder `{n}` / `{name}` resolution, unused operand, type vs class table,
  option combos (`pure` needs outputs + `nomem` / `readonly`; `noreturn` no outputs; `att_syntax` x86 only).
  Borrow: `out` / `inout` / `lateout` = writes to mutable places (`out` may initialize a deferred local).
- Lowering: `{n}` -> `${n}`, `$` -> `$$`; constraints `r` / `=&r` (`out` early-clobber) / `=r` (`lateout`) / tied
  `inout`; memory clobber unless `nomem` / `readonly`; `~{dirflag},~{fpsr},~{flags}` unless `preserves_flags`;
  `clobber_abi` = caller-saved set per target (D-H6.10). x86 Intel dialect default. `LLVMGetInlineAsm`,
  `LLVMAppendModuleInlineAsm` new rows; text sink prints `asm sideeffect inteldialect`.
- Error mapping (C API only): `!srcloc` cookie = asm site id (printed by ISel errors as "at line N"); each template
  line ends with comment marker `crux-asm:<id>:<line>` (`#` x86 / riscv, `//` aarch64) so assembler errors, whose
  description includes the bad line, map back; `LLVMContextSetDiagnosticHandler` parses both -> E0822 at the asm
  span + template line, never an ICE. Fallback: on error, recompile each asm of the failing CGU alone (D-H6.4).
- aarch64 object check: emit registers X86 only (`src/codegen/emit.hpp:33-41`) -> add AArch64 init (codegen only).

### naked + interrupt (H6.4)
- `@codegen::naked`: body = exactly one `asm(.., options(noreturn))`, params not named in Crux (E0823); LLVM
  `naked` + `noinline`.
- `interrupt`: definitions only; x86-64 `(frame: &InterruptFrame)` or `(+ code: u64)` -> `x86_intrcc`, frame
  `byval`; `InterruptFrame` hand-written in new stdlib/std/arch/x86_64.cx (H7.5 generator keeps it, D-H6.8).
  Body general-regs-only via per-fn `target-features` (H5.2 slot); float / vector in body, or a call from Crux -> E0824.
  Calls inside the body on hard-float targets -> E0824 (callee may clobber vector regs the handler can't save;
  allowed once H8.1 `float = "soft"`, D-H6.5). aarch64 -> E0608; riscv64 `interrupt` attr in H8.5.

### Linker inputs (H6.5)
- Root manifest `[target.<profile>] linker_script = "path"` (contained in root, `src/project.cpp:102-114`),
  `link_args = [..]` (count / length bounded, no NUL); dependency declaring either -> PKG0011 hard error (D-H6.7).
  cruxc `--linker-script=` / `--link-arg=` (trusted CLI). Script on COFF / Mach-O -> E0816.
- `src/codegen/link.cpp`: `-T <abs>` for ld.lld, args after objects through existing response file (`:84-110`).
  Link identity `crux-link-3` -> `crux-link-4` (`src/main.cpp:810`) + script content digest + args -> edit relinks;
  no-op key gains same.

## File map
| Path | Change |
|---|---|
| `src/crux.hpp` | `Abi`, fn-type ABI, asm stmt / item, directive fields |
| `src/parser.cpp` | ABI names, body form, asm grammar, naked |
| `src/annotations.cpp` | link section / weak / visibility / used, `codegen::naked` |
| `src/checker.cpp`, `src/borrowing.cpp` | ABI rules, E0821-E0825, asm operands as reads / writes |
| `src/target.cpp`, `src/target.hpp` | ABI support table, rule by ABI |
| `src/lowering/c_abi.cpp`, `src/lowering/module.cpp`, `src/lowering/statements.cpp` | ABI passing, asm, linkage |
| `src/lowering/sink.hpp`, `src/lowering/text_sink.cpp`, `src/codegen/llvm_sink.cpp` | conv, section, asm, attrs |
| `src/codegen/llvm_api.def`, `src/codegen/emit.cpp` | new C API rows, diag handler, AArch64 init |
| `src/codegen/link.cpp`, `src/main.cpp`, `src/noop.cpp` | script / args, link identity |
| `src/project.cpp`, `src/project_main.cpp` | `[target.*]` keys, PKG0011 |
| `src/bind_c/bind_c.cpp`, `src/bind_c/manifest.cpp` | conventions, directives, schema +1 |
| `tests/interop_twins`, `tests/test_compiler.py`, `tests/test_project.py` | twins, readobj, errors |
| `docs/manual/17-c-interop.md`, `docs/TOOLCHAIN.md` | ABI names; new manual chapter "Codegen control" |

## Steps (ROADMAP ids kept; H6.3 split a / b)
- H6.0 [x] [O] Save this doc + feasibility audit: spike (scratch dir) per LLVM-C call: conv on fn + call, section, weak /
  extern_weak ELF + COFF + lld, visibility, `LLVMGetInlineAsm` dialects, `naked`, `!srcloc` + handler text for ISel
  and assembler errors, lld `-T`. Check: audit table (LLVM version, outcome) in Implementation notes; spike deleted.
- H6.1 [x] [O] ABI names, body form, rule-by-ABI, bind_c conventions. Needs R4c generics for generic thunks (else
  generic case moves to H9.3d). Check: twins both ways per ABI incl. win64 on Linux + sysv64 on Windows, struct
  cases of `tests/interop_twins/test_c_structs.py` per ABI, vectorcall HFA twin (Win); E0608 rows; C-vs-win64 fn
  pointer mismatch rejected; bind_c binds an `ms_abi` header. (h6-1: all but the HFA twin -> H6.1b; generic
  body form -> H9.3d, D-C366)
- H6.1b [x] [O] vectorcall records: HFA / HVA (<= 4 same f32 / f64 members) `inreg` in unused XMM after the scalar
  pass, by reference when none left, non-HFA records = win64 rule; HFA results in XMM0-3; i128. Check: vectorcall
  HFA twin both ways (Win), E0609 rows removed. (h6-1b: `### H6.1b vectorcall records`, D-C368)
- H6.1c [x] fn refs with explicit type args as values (H9.3d prerequisite, D-C366 / D-C369). Design:
  - Parse: a `<..>` type-argument scan after a name also closes before `;` `,` `)` `]` (`let g = f<u32>;`,
    `apply(f<i32>, 9)`); no comparison ends there, so `a < b` stays less-than.
  - Check: a Name that names a generic fn with written args (`f<A>`, `Type<A>.m`) runs `generic_call` with no
    arguments: explicit args bind (arity E0102, bounds E0414, uninferred E0102 as for a call), the instance
    (`InstanceCall`) and its mangled link name are recorded, a generic body's `f<T>` substitutes in its clone.
    Type = the substituted `fn(..)` pointer (`function_pointer_of` with the bindings). No args = E0901 as before.
  - Lowering / instances: unchanged (any expression with `instance_call` is a root; `fn_pointer_slot` Name takes
    the instance's address). Check: test_compiler `test_generic_fn_reference_with_type_args_run` (O0 + O2).
- H6.2 [O] Link directives + weak import. Static rows need H4.3. Check: `llvm-readobj --sections --symbols` ELF +
  COFF (section, WEAK, visibility; skip with reason if tool absent); weak-absent import takes null path (run Win +
  Linux); E0825 per format; E0611; E0803 source vs bind config.
- H6.3a [O] Statement asm x86-64: grammar, checker, constraints, options, clobber_abi, both sinks. Check: rdtsc /
  cpuid run; lateout vs out register sharing IR; E0821; E0822 per class (placeholder, unused, class / type, options).
- H6.3b [O] Module-level asm, `sym` / `const`, error mapping, aarch64. Check: bad mnemonic + register-allocation
  failure -> E0822 at the right template line (no ICE); module asm `sym` link; aarch64 IR + object via readobj.
- H6.4 [O] `@codegen::naked`, `interrupt`. Check: naked trampoline jumping to a Crux fn runs on host; `x86_intrcc` IR +
  objdump `iretq` (linux-x64 object); E0823 / E0824 incl. call-in-body rule; QEMU run in H8.
- H6.5 [O] `linker_script` + root-only `link_args`. Needs H5.2. Check: section at scripted address (`llvm-readelf
  -S`, Linux); script edit -> relink (cache test); dependency attempt -> PKG0011; script on windows-x64 -> E0816;
  arg reaches response file.
- H6.6 [O] Phase end: security review (linker inputs, bind config), reviewer high, formatter / grammars / LSP,
  manual chapter, `phase_bench.py`, gates. Check: test per mitigation; full Debug Win + Linux.

## Verification plan
- Every ABI / directive claim = C twin or object inspection, never IR text alone; both sinks equal (sink check).
- Cross-format via codegen-only emit (COFF on Linux host, ELF on Windows host); run tests on Win + Linux x64 only.
- Negative tests per error code; assembler-error mapping tested with deliberately bad templates per arch.
- Bumps (H6): `crux-link-3` -> 4; interface hash gains ABI names + `@link::name/weak/visibility` (dependents' calls
  change); bind_c manifest schema +1; `capabilities` annotation + ABI lists; TOOLCHAIN.md tools (`llvm-readobj`).
  No CGU domain bump (source bytes + compiler build id already key directives).
- Security review point: H6.6 (root-only linker inputs, contained script path, arg bounds; asm / naked =
  unsafe-only trusted code).

## Scheduling (lane C after H5; R8 parallel, no overlap)
- H6.1 early: H9.3d COM thunks (G1 gate) need body form -> pull H6.1 ahead of H9.3d if H5 runs late.
- H6.2 statics + H6.3 `sym` statics need H4.3; H6.4 per-fn features + H6.5 keys need H5.2; H8.0-H8.6 need H6.2-H6.5.
- Conflicts: `parser.cpp` (H5.4 blocks), `emit.cpp` (H5.2 / H8.1), `c_abi.cpp` (H9.1 varargs): serialize per file.

## Decisions (defaults taken; [L] = language-shaping, user review)
- D-H6.1 Call-conv attr emitted only when != target default (clang shape, stable IR for C-default code).
- D-H6.2 vectorcall now: scalars + float HFA / HVA; vector members with H7.3.
- D-H6.3 [L] `@link::section` verbatim; gc may drop unreferenced sections unless `@link::used`.
- D-H6.4 asm error mapping: `!srcloc` cookie + per-line marker comments over LLVM-C text; isolate-recompile fallback.
- D-H6.5 [L] `interrupt` body calls -> E0824 on hard-float targets until H8.1 soft float.
- D-H6.6 `@link::used` = `llvm.used` (object + linker retention).
- D-H6.7 Dependency declaring `linker_script` / `link_args` = hard PKG0011, never silently ignored.
- D-H6.8 `InterruptFrame` hand-written in `std::arch::x86_64`, generator (H7.5) preserves it.
- D-H6.9 Weak import COFF = weak external with null default; Mach-O `weak_import`; audit may revise.
- D-H6.10 `out` = early-clobber, `lateout` may share an input register (Rust semantics).
- D-C347 (H6.0) Asm / codegen errors are detected by the diagnostic handler, not the emit result:
  `LLVMTargetMachineEmitToFile` returned success (rc 0) for every bad-asm case. cruxc counts `LLVMDSError`
  diagnostics per CGU and fails the build on any; `LLVMDSRemark` / `Note` (per-function instruction-count remarks
  arrive once a handler is set) are dropped.
- D-C348 (H6.0) Assembler-error line numbers are not template lines (Intel templates gain a dialect prologue line:
  template line 2 reported as `<inline asm>:3:1`; aarch64 matches). Mapping uses only the `crux-asm:<id>:<line>`
  marker in the echoed source line (D-H6.4 confirmed); ISel errors use the `at line <cookie>` suffix. Register
  allocation repeats the error without a cookie: the follow-ups attach to the last cookie'd error of that function.
- D-C349 (H6.0) `interrupt` bodies use `target-features` `-x87,-mmx,-sse,-sse2,-avx,-avx512f` (LLVM X86 has no
  `general-regs-only` feature; `+general-regs-only` is ignored with a warning). Revises the H6.4 "per-fn
  general-regs-only" wording.
- D-C350 (H6.0) vectorcall: LLVM decorates the symbol itself (`callee@@16`); `@link::name` collision checks
  (E0611) and bind_c imports use the decorated name, which matches MSVC headers.
- D-C351 (H6.0) `link::visibility(hidden)` on COFF is accepted as a no-op (COFF has no visibility; hidden = not
  exported = COFF default); Mach-O hidden = private extern; `protected` stays E0825 off ELF.
- D-C364 (H6.1; lifted by H6.1b) vectorcall records and `i128` by value -> E0609 until H6.1b (HFA / HVA register pass); scalars
  (ints, floats, pointers) work now. Silent win64 passing would be wrong for HFAs, so refuse, never approximate.
- D-C365 [L] (H6.1) Pointer ABI identity is the written name: `extern C fn(..)` != `extern win64 fn(..)` even on
  windows-x64 where both are one convention (portable code stays portable; `efiapi` likewise distinct).
- D-C366 (H6.1) Generic body form (`extern <abi> fn f<T>`, methods of generic types) -> E0901 until H9.3d: a fn
  reference with explicit type args (`f<u32>`, `Box<T>.cb`) is itself E0901 today, so a thunk has no way to be named.
  Lifted (h6-1b, H9.3d slice 1): one internal per-instance fn with its convention, named by `f<T>` (D-C369).
- D-C369 (H6.1c) `f<A>` as a value: the type-argument scan closes before `;` `,` `)` `]` too (no turbofish);
  explicit args must bind every parameter (no inference from an expected `fn(..)` type yet).
- D-C367 (H6.1) Kept `Function::CAbi { None, Extern, Export, Local }` + separate `Abi` (doc said one merged enum):
  `Local` = body form (mangled `crux_fn_`, internal); `abi_call_conv` returns 0 for the target default (D-H6.1).

- D-C368 (H6.1b) A vectorcall fn's symbol is spelled by Crux as clang does, `\01name@@N` with N = the
  source parameter sizes each rounded up to 8 (`Callee::symbol`): LLVM's own decoration (D-C350) counts IR
  parameters, so a record passed by reference would decorate as 8 bytes and miss the MSVC / clang symbol.
- D-C376 (RF1.i, Rhift F-005 / F-012) The whole-program (O2) CGU lowers on demand: roots = `export C fn`s
  (+ tests under `--test`); main, every call, vtable slot, fn pointer, drop glue and thunk reach the rest
  through `ModuleBuilder::callee` (a miss on a pending fn declares + queues it; `Backend::run` drains to a
  fixed point). Same program after LLVM's own O2 DCE (those fns were internal), less IR to build / verify /
  optimize. O0 per-unit CGUs unchanged (other CGUs may call anything `hidden`).

## Implementation notes
### H6.0 feasibility audit (h9-6; LLVM 23.1.1 LLVM-C.dll, C API only, spike in a scratch dir, deleted)
Spike = C program over the vendored llvm-c headers, linked to LLVM-C.lib; objects checked with llvm-objdump /
llvm-readobj, links with ld.lld / lld-link.

| Feature | LLVM-C calls | Outcome |
|---|---|---|
| sysv64 on windows-x64 | `LLVMSetFunctionCallConv` / `LLVMSetInstructionCallConv` 78 | callee reads `edi` / `esi`; caller saves `xmm6`-`xmm15` around the call |
| win64 on linux-x64 | same, 79 | args in `ecx` / `edx`, 0x28 shadow space |
| vectorcall (Win) | same, 80 | args `ecx` / `edx`; symbol decorated `callee@@16` (D-C350) |
| interrupt | conv 83 + `LLVMCreateTypeAttribute(byval)` + per-fn `target-features` | linux-x64 object = `iretq`; feature list per D-C349 |
| section | `LLVMSetSection` | ELF `.text.boot`, COFF `.text$boot`, Mach-O `__TEXT,__boot` all emitted |
| weak def | `LLVMSetLinkage(WeakAny)` | ELF `Weak`; COFF WeakExternal -> `.weak.X.default` alias; Mach-O `WeakDef` |
| weak import | `LLVMSetLinkage(ExternalWeak)` | ELF weak undef = 0 after ld.lld; COFF WeakExternal with absolute-0 default: lld-link exe ran the null path; Mach-O `WeakRef` (D-H6.9 confirmed) |
| visibility | `LLVMSetVisibility` | ELF `STV_HIDDEN` / `STV_PROTECTED`; COFF ignores (D-C351) |
| `@link::used` | `llvm.used` appending global, section `llvm.metadata` | ELF `SHF_GNU_RETAIN`, survives `ld.lld --gc-sections`; Mach-O `NoDeadStrip` |
| module asm | `LLVMAppendModuleInlineAsm` (`.intel_syntax noprefix` .. `.att_syntax`) | symbol defined, `jmp` to a Crux fn resolves |
| statement asm | `LLVMGetInlineAsm(.., LLVMInlineAsmDialectIntel, ..)` | `=&r` got a register distinct from the input, `=r` lateout shared freely; Intel operands `${n}` |
| naked | enum attr `naked` + `noinline`, body asm + `unreachable` | no prologue: `mov eax, 42; ret` only |
| `!srcloc` | `LLVMGetMDKindIDInContext("srcloc")` + `LLVMSetMetadata` | ISel: `... than available at line 11`, `could not allocate output register for constraint '{xmm99}' at line 13` |
| asm errors | `LLVMContextSetDiagnosticHandler` + `LLVMGetDiagInfoDescription` / `Severity` | x86 + aarch64 bad mnemonic: error text echoes the template line with its marker; no crash, no abort; emit rc 0 (D-C347, D-C348) |
| linker script | ld.lld `-T` | `.text.boot` at 0x100000 (`KEEP`), `ENTRY(boot)` |

New `llvm_api.def` rows for H6.1-H6.4: `LLVMSetFunctionCallConv`, `LLVMSetInstructionCallConv`,
`LLVMGetInlineAsm`, `LLVMAppendModuleInlineAsm`, `LLVMGetMDKindIDInContext`, `LLVMSetMetadata`,
`LLVMMDNodeInContext2`, `LLVMValueAsMetadata`, `LLVMMetadataAsValue`, `LLVMContextSetDiagnosticHandler`,
`LLVMGetDiagInfoDescription`, `LLVMGetDiagInfoSeverity` (`LLVMCreateTypeAttribute` is bound already), and the
`LLVMInitialize{X86,AArch64,RISCV}AsmParser` inits: inline asm needs each target's asm parser, which cruxc does not
bind today (the "add AArch64 init" line under Inline asm is stale: H7.0b added AArch64 / RISC-V codegen inits,
the asm parsers are the missing part).

### H6.1 ABI names (h6-1)
- Grammar: `abi_word` (`src/parser.cpp`) for decls, `export`, pointer types and the annotation / type-scan
  lookahead; `extern <abi> let / var` -> E0610; body form sets `CAbi::Local`, `unsafe` only when written.
- Types: pointer identity = spelled name `extern <abi> fn(..)` (`Type::fn_abi()` parses it back); interface hash
  adds `abi=<kind><name>`. Support check `abi_supported` (`src/checker.cpp`) per signature + per pointer type:
  E0608 (target lacks it, `src/target.cpp` `abi_unsupported`) / E0609 (D-C364).
- Lowering: `c_pass(.., rule)` with `c_aggregate_rule(target, abi)` + `c_extends_small_integers(target, abi)`;
  `Callee::call_conv` -> text sink `x86_64_sysvcc` / `win64cc` / `x86_vectorcallcc`, LLVM sink
  `LLVMSetFunctionCallConv` / `LLVMSetInstructionCallConv` (rows in `llvm_api.def`); sink check equal.
- bind_c: `c_convention` asks the canonical type of the *written* (attributed) function type: `unwrap()` keeps
  the modified type, which drops `sysv_abi` in `int (__attribute__((sysv_abi)) *)(int)` (bug found by the twin).
  Manifest `conv` = lowercase ABI name; preserve_most etc. still skipped ("no Crux ABI name").
- Tests: ctest `c-abi-twins` (`tests/interop_twins/test_c_abis.py`: win64 / sysv64 / efiapi every x64 host,
  vectorcall scalars on Windows; scalars, small-int extension, `c_bool`, 5 record shapes both ways, body-form
  callback into C, C pointer back; O0 + sink check, O2), `bind-c` fixture `shapes_foreign_abi` + callback run,
  test_compiler `test_abi_names` (E0102 / E0603 / E0608 x8 / E0609 / E0610 / E0830 / E0871 / E0901).

### H6.1b vectorcall records (h6-1b)
- Lowering (`src/lowering/c_abi.cpp` `vectorcall_params`, clang `WinX86_64ABIInfo::computeInfo`): pass 1 gives
  each scalar float among the first six parameters an XMM register and each HFA / HVA a pointer; pass 2, in
  parameter order (sixth-and-later included), moves an HFA / HVA into the free XMM registers (`inreg`, literal
  `{ base.. }`) while enough are left. HFA results = literal `{ base.. }` (XMM0-3). Non-HFA records, `i128` = win64.
- `homogeneous(type, x86)` = the AAPCS64 walk factored out; x86 bases: floats, 128 / 256 / 512-bit Simd.
- Symbol: `Callee::symbol` (`symbol_of`) = `\01name@@N` (D-C368); registry key stays the link name.
- Tests: ctest `c-abi-twins` vectorcall leg runs every record shape plus an HFA block (4 x f32, 3 x f64 in / out,
  second HFA by reference, HFA after five doubles by reference with a later one-member HFA in XMM, HFA past the
  sixth parameter, `i128` in / out), O0 + sink check and O2; `test_abi_names` checks records / i128 accepted.

### RF1.i reached-only O2 lowering (rf1-c)
- Measured first: Rhift triangle (`d3d12.cx` 48.5k lines, 3328 COM wrappers + Vulkan `win32.cx`), scratch copy,
  `crux build --release --timings`, Windows, host CPU idle (<= 8 %), fresh `.crux` per run, 5 interleaved pairs.
  The 60-90 s of the Rhift note did not reproduce on this compiler: ~14.5 s wall.
- Baseline (rf1-c before the change): functions_lowered 4227, ir_instructions 203064; ms (min-run):
  llvm_ir 1938, cgu_codegen 3396, object_generation 1396, resolve_and_typecheck 4089, reference_loans 2556,
  load_modules 2720; wall median 14.55 s, min 14.19 s.
- D-C376: functions_lowered 836, ir_instructions 60365; llvm_ir ~550 (-72 %), cgu_codegen ~1950 (-43 %),
  object_generation ~1400 (LLVM already dropped them); wall median 13.07 s, min 12.72 s (-10 %). D3D12 and
  Vulkan offscreen goldens PASS with the new binary.
- Left: the front end dominates now (typecheck ~4.1 s + reference loans ~2.6 s + module load ~2.7 s, all for
  every binding body whether used or not) -> next lever = cached per-module check results for unchanged
  binding modules (debt row), not more lowering work.
- Test: `test_release_lowers_reached_functions_only` (40 unused fns not lowered at O2; vtable / fn pointer /
  drop / transitive reach run; fails on old code: debug 49 == release 49).
