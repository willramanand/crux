# H6 Codegen control

Status: H6.0 design (planner, 2026-11-23); feasibility audit = step H6.0. Spec: `docs/Crux_Language_Spec.md` §15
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
- H6.0 [O] Save this doc + feasibility audit: spike (scratch dir) per LLVM-C call: conv on fn + call, section, weak /
  extern_weak ELF + COFF + lld, visibility, `LLVMGetInlineAsm` dialects, `naked`, `!srcloc` + handler text for ISel
  and assembler errors, lld `-T`. Check: audit table (LLVM version, outcome) in Implementation notes; spike deleted.
- H6.1 [O] ABI names, body form, rule-by-ABI, bind_c conventions. Needs R4c generics for generic thunks (else
  generic case moves to H9.3d). Check: twins both ways per ABI incl. win64 on Linux + sysv64 on Windows, struct
  cases of `tests/interop_twins/test_c_structs.py` per ABI, vectorcall HFA twin (Win); E0608 rows; C-vs-win64 fn
  pointer mismatch rejected; bind_c binds an `ms_abi` header.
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
