# Cairn implementation status

16 November 2026. Effective language contract: `Cairn_Language_Spec_v0.md`, normative `Cairn_C_Interop_Addendum.md` (draft 0.2), and `Cairn_Syntax_Addendum.md` (addendum 0.3). The C addendum completes section 14; the syntax addendum replaces section 11's implementation-block spelling and clarifies sections 5–6/13. The original agent prompt is supplemented by the C agent update and syntax addendum section 6.
The original design-package files and seed expectations are unchanged. All five extension files are preserved byte-for-byte with hashes and precedence in `design_extensions_manifest.json`; the older generated C-only manifest has been consolidated into it.

## Current scope

Partial M0/M1 native compiler, bootstrapped in C++20 with CMake/Ninja. Tested LLVM/Clang pins are 23.1.1 on Windows and 23.1.6 on Ubuntu Linux. It has its own UTF-8 source validation, lexer, parser, local module resolver, name/type checking, typed syntax representation, stable local identities, LLVM IR lowering, object generation, and native linking. This is an executable subset, not full M0/M1 conformance.

Implemented:

- Local source graphs with required dotted `module` declarations, imports and aliases, public/private checks, per-module constant scopes and deterministic qualified function symbols. Functions are visible throughout their defining module, including recursion and forward calls. Only explicitly imported public declarations are visible across modules.
- `bool`, signed/unsigned 8/16/32/64-bit integers, `usize`/`isize` (64-bit on supported targets), `f32`/`f64`, and void function results. Contextual numeric literals, default `i32`/`f64`, decimal/hex/binary integers, decimal floats/exponents, separators, and signed minimum literals.
- Immutable/mutable locals and parameters, nested lexical scopes, duplicate checks, explicit scalar top-level constants, direct calls, and return checking. Constants currently refer only to previously declared constants.
- Braced blocks, boolean `if`/`else`, `while`, C-style `for`, `break`, `continue`, and early returns.
- Checked arithmetic, division/remainder, negation, shift counts, integer conversions, bitwise operations, comparisons, and short-circuit boolean operations. Constant violations are diagnosed. Runtime failures report source path/line/column and panic category before aborting.
- Implicit lossless same-signedness integer widening; explicit checked numeric `as`. Integer/float conversions and floating narrowing are implemented. Runtime checks remain at `-O0` and `-O2`; floating operations do not use fast-math flags.
- `check`, `build`, `run`, `capabilities`; human and schema 1.0 JSON checking/build diagnostics. `check` accepts library modules without an entry; `build` requires `main(): void/i32` with no parameters.
- Serial whole-graph object/executable cache, per-module interface/source fingerprints, artifact validation, and optional stage timings. Dependency edits and removals invalidate or reject a build. The same checked typed representation feeds LLVM lowering. All loaded modules currently share one object.

Not implemented: cyclic imports, structs/methods, owners/moves, references/loans, optionals/results, cleanup/defer, arrays/text, standard libraries, C ABI exports/imports, generics, threads/async, manifests/package resolution, formatting, symbol/API/ABI queries, fix edits, debugger metadata, or an LSP. Unsupported features are rejected with E0901. `capabilities` enumerates the actual subset.

Ownership analysis always reports `unsupported`. Accepting only scalar values eliminates resource-lifetime analysis from the current subset; it is not evidence of a complete memory or data-race safety implementation. No language soundness proof is claimed.

## Parser contract

The executable precedence table lives in `src/parser.cpp`. Supported grammar:

```ebnf
module      = "module" path ";" {import} { ["public"] (function | constant) } ;
import      = "import" path ["as" name] ";" ;
function    = "fn" name "(" [parameter {"," parameter} [","]] ")"
              [":" scalar_or_void] block ;
parameter   = ["var"] name ":" scalar ;
constant    = "const" name ":" scalar "=" expression ";" ;
block       = "{" {statement} "}" ;
binding     = ("let" | "var") name [":" scalar] "=" expression ;
simple      = binding | expression | name assignment_op expression ;
statement   = block | simple ";" | "return" [expression] ";"
            | "if" "(" expression ")" block ["else" (block | statement_if)]
            | "while" "(" expression ")" block
            | "for" "(" [simple] ";" [expression] ";" [simple] ")" block
            | ("break" | "continue") ";" ;
```

Expression precedence, low to high: `||`, `&&`, `|`, `^`, `&`, equality, ordering, shifts, addition/subtraction, multiplication/division/remainder, unary and `as`, direct calls. Binary arithmetic is left associative. Chained comparisons require explicit boolean operations. Parenthesized comparisons may be compared as bools.

This is not the complete v0 grammar. Optional/reference grouping tests remain unsupported along with those types. The parser recovers supported syntax errors at statement/declaration boundaries, with a limit of 32 diagnostics plus a terminating resource diagnostic. Unsupported features and resource failures propagate immediately. Recovered syntax never reaches type checking, code generation, cache reuse, or execution. Dependency diagnostics retain their originating source coordinates. Limits: 4 MiB per source, 16 MiB per graph, 128 modules, import depth 64, 256 recursive parser levels, 256 expression tree levels. All locals must be initialized at declaration. Return analysis conservatively requires explicit all-path returns and does not infer divergent loops.

Imports map dotted names to `.crn` files under `--module-root`, defaulting to the entry file's parent. Import aliases default to the final name component. The file's module declaration must match the import. Symlinks must resolve within that root. Cycles are rejected as unsupported; diamonds compile each module once. Constants are evaluated in dependency order and declaration order within a module. There are no implicit re-exports. Root and imported sources are protected from output/timings overwrites, including filesystem aliases when the host can identify them.

## Decisions and trust boundaries

1. **Pinned backend boundary.** The installed Windows LLVM package supplies Clang and compiler runtime libraries but no complete LLVM development CMake package. Cairn emits textual LLVM IR and invokes pinned Clang directly with argv for object generation and linking. It does not translate Cairn into C or interpret source. LLVM headers stay outside the frontend. An in-process LLVM integration can replace this narrow boundary when a matching x64 development build exists.
2. **Runtime.** The only generated C is a fixed compiler-owned panic support routine using `fprintf`, `fflush`, and `abort`; it contains no source-program translation. It is compiled to a separate object. On Windows it suppresses abort dialog/reporting behavior. CMake records the host SDK include/library paths, and the driver uses bundled LLD for linking, including from a fresh ordinary shell. The trusted base is Cairn's frontend/lowering, LLVM, the host linker/CRT, and this panic primitive. No safe raw-memory API exists yet.
3. **Safety before optimization.** Overflow intrinsics and checked control-flow branches precede optimizer execution. Division by zero, signed minimum divided/remainder by -1, bad shift counts, and failed casts are guarded before instructions that could have undefined LLVM behavior. No unproved `nsw`, `nuw`, or pointer alias promises are emitted.
4. **Diagnostics.** Normative registries take precedence: E0102 type mismatch, E0501 invalid constant arithmetic, E0901 unsupported. Prototype extensions: E0001 UTF-8, E0002 resource limit, E0003 syntax, E0004 chained comparison, E0005 CLI arguments, E0006 unterminated comment; E0100 unresolved name/invalid character, E0101 duplicate name, E0104 immutable assignment, E0105 loop control, E0106 assignment place, E0107 entry contract, E0108 missing return. Host/tool failures now use E9000 file/tool errors, E9001 object/runtime compilation, E9002 linking. This separates them from normative E0601–E0612 C-interop and E0701–E0708 interface diagnostics; earlier temporary backend allocations in those ranges are superseded. Envelope schema remains 1.0. Source contract reports 0.2-draft, syntax addendum 0.3-draft in capabilities, and compiler 0.2.1-prototype. Runtime P0001 overflow, P0002 zero divisor, P0003 shift count, P0004 checked cast. No unsafe automatic fixes are offered.
5. **Cache.** Keys include exact bytes/paths of every loaded source, module root, compiler binary fingerprint, compiler/cache schema, pinned LLVM path/version/file timestamp, target triple, optimization mode, runtime source, and output path. Existing executable/object/IR bytes are checked against stored fingerprints. Two deterministic 64-bit fingerprints are non-cryptographic and are not content hashes for edit proposals. This is a trusted local, serial cache, not a shared adversarial cache. No simultaneous-writer protocol or package resolver exists. Private-body edits retain interface metadata when signatures/constants are unchanged, but still rebuild the entire graph. Linker/SDK replacement is not fully fingerprinted; clear `.cairn` after changing them. Compiler identity uses the actual executable path so invocation through POSIX PATH works.
6. **Development checkouts.** The supplied development libraries initially used incompatible 32-bit hosts. A later isolated x64 LLVM dependency build in `build-llvm-x64` successfully configured with the installed Clang, then was stopped at the user's request to defer it. It is ignored, can be resumed later, and is not linked into Cairn. Installed LLVM tools remain sufficient.
7. **Host patch pins.** The design prompt recommends one LLVM release. Windows already had 23.1.1; the user's official Ubuntu Clang 23 package installed 23.1.6. To validate Linux now without replacing the working Windows installation, each native host has an explicit exact patch pin and its own development/release tests. CMake checks the parsed complete version. This is a documented bootstrap configuration deviation, not a change to language or safety semantics. A common patch can replace the split after both hosts are retested.
8. **Module diagnostics.** A diagnostic captures the originating file and its scalar line/column coordinates before crossing module boundaries. Related byte offsets remain local to that file. Runtime checks carry per-module file globals. Extensions: E0110 missing module/alias, E0111 private declaration access, E0112 module-name mismatch, E0114 import escaping the declared root. Cycles use E0901 until supported.
9. **Floating semantics.** Ordinary operations follow target IEEE arithmetic, including infinities, NaNs, signed zero and gradual underflow, without fast-math reassociation. Decimal literals round directly to their expected precision; literal overflow is E0501 and underflow rounds toward representable zero/subnormals. `as` is required between existing float precisions and for integer/float conversions. Integer-to-float casts allow rounding; constant conversion avoids an intermediate double when targeting f32. Float-to-integer casts require a finite original value in the destination's numeric range, then truncate toward zero. Thus `255.5 as u8` and `-0.5 as u8` fail, while `7.5 as i32` yields 7. Large integer bounds are checked using representable exclusive powers of two before LLVM conversion instructions. Finite f64 values outside f32's finite range fail narrowing; representable infinities/NaNs and underflow remain valid. Runtime failures use P0004. Constant and runtime checks cover these same rules. Cross-platform bit identity and alternate rounding modes are not promised.
10. **C interop amendment and audit.** The existing user-language backend has no C import/export declarations, libraries, public headers, foreign storage, callbacks or header importer. Its only C call is the fixed trusted panic-support ABI, which is not evidence of M3 conformance. M3 now has three checkpoints: M3a manual functions/C scalars/opaque pointers/struct ABI/static-shared libraries/headers; M3b foreign storage/header constants/transparent aliases/open C enums/unions/callbacks/manifests; M3c explicit Clang-based binding generation/constant evaluation/real shims/cache contracts. All three remain unsupported in capabilities. The 35 supplemental fixtures are materialized and explicitly classified unsupported; their expected C behavior is not counted as passed. `bind-c` is rejected as an unsupported command before interpreting importer-specific options. No C constants are confused with external storage, native bool/enums are not promised C representations, and the addendum introduces no safe mutable native globals. The first ABI implementation must validate aggregate calls in both directions against the host C compiler and compile its actual generated headers as C11 and C++.
11. **Syntax amendment.** The accepted interface declaration is `struct Type: Interface, Other`; implementations are ordinary `fn Type.method` definitions in the defining module. The original archived section 11 `impl Interface for Type` example is superseded, not an alternative accepted syntax. Interfaces remain unsupported until exact signature/effect/visibility checks exist. Explicit `move` remains required for existing noncopyable values; fresh temporaries transfer directly. No implicit-move feature or automatic move fix has been added. The 21 supplemental cases retain their expected behaviors; 3 M1 inline/ordinary-function cases now run in both language modes, while the 18 ownership/interface cases remain unsupported.
12. **Inlining and source quality.** `inline fn` lowers to LLVM `inlinehint`, and `noinline fn` to `noinline`; no force-inline mechanism exists. All bodies are checked before optimization, and required panic checks/evaluation order are tested in both modes without requiring exact assembly expansion. The whole-graph source key already includes changed inline bodies; selective caller reuse is still unimplemented. C++ files use `.clang-format` (LLVM base, 4 spaces, 100 columns, attached/explicit braces, sorted includes) and `.clang-tidy` with diagnostics/analyzers/bug/performance checks. Deliberate exclusions cover signed bitwise operations used by the checked arithmetic implementation, optional-flow modeling of checked AST constants, low-signal swap/enum-size suggestions, and a confirmed MSVC standard-library bitmask-enum false positive. Enabled findings are errors. Read-only numeric helper parameters, startup exception handling, constexpr static data, vector reservations, and explicit range preconditions were improved while clearing real findings. The pre-push gate checks formatting and all C++ translation units using the CMake database, requires checked source/configuration to match HEAD, and rejects untracked source files. Windows uses LLVM tools 23.1.1; project-local Ubuntu tools match 23.1.6. No global Ubuntu package replacement was needed.

Build issues considered: the first Windows compiler link needed explicit `clang_rt.builtins-x86_64.lib` for 128-bit constant-evaluation division. CMake now locates the bundled runtime. Python's launcher/app alias was unusable in the sandbox; the build script supports `-PythonExecutable` and discovers user-local installations. Neither required weakening a language rule. A metadata review found public constant fingerprints must use evaluated values, not only the expression operator; a regression test covers public/private changes. Parser tree limits also cover long left-associated expressions, not only recursive parentheses.

Test-infrastructure regressions considered: repeated suites reused fixture directories; each suite now gets an isolated run directory. Hard-link creation was denied by the Windows sandbox; its separate test explicitly skips there and executes on Linux. These failures did not justify changing language invariants or supplied seed expectations. Linux additionally tests invocation through PATH; Windows separately tests building without developer-shell variables.

Backprop B1 (2026-11-16): adding syntax-recovery exception frames exhausted the Windows compiler's default 1 MiB stack before the 256-level parser guard could report its error. Validation invariant V1: bounded adversarial parser input must return structured E0002 before exhausting the host stack; resource-limit errors propagate through recovery. The existing `test_nesting_and_malformed_smoke` is its regression. The Windows compiler now reserves an 8 MiB stack; this is compiler-host configuration and does not change generated program semantics. The authoritative language artifacts remain unchanged.

## Validation and measurements

See the repository root README for exact build and test commands. The harness materializes every supplied seed, runs the supported subset, and checks later-stage rejection without counting it as feature conformance. It validates every JSON constraint used by the supplied diagnostics schema; this small dependency-free validator is not advertised as a general JSON Schema engine. It also verifies the original package SHA-256 hashes.

Generated results are under each CMake build directory's `test-work/`: `seed-results.json`, `parser-smoke.json`, and temporary native executables. Compile-only checking and actual program execution are separate test operations. Both language build modes are tested. Parser random-input smoke testing is bounded and is not a coverage-guided fuzz campaign or proof.

Module checkpoint checks (21 test groups per configuration):

| Native compiler configuration | Result | Suite seconds |
| --- | --- | ---: |
| Windows x64 Debug, LLVM 23.1.1 | 19 passed, 2 explicit skips | 27.50 |
| Windows x64 Release, LLVM 23.1.1 | 19 passed, 2 explicit skips | 20.97 |
| Ubuntu x64 Debug, LLVM 23.1.6 | 20 passed, 1 explicit skip | 93.55 |
| Ubuntu x64 Release, LLVM 23.1.6 | 20 passed, 1 explicit skip | 53.65 |

Windows skips the POSIX PATH regression and sandbox-denied hard-link creation. Linux skips the Windows SDK environment regression. Hard-link output protection executes successfully on Linux. These are native compiler/program runs on Windows and WSL Ubuntu, not cross compilation. The build scripts and raw test logs live under the corresponding build directories; a compact result artifact is `validation/native-modules.json`.

- All compiler configurations run development and release Cairn programs. Runtime overflow/division/remainder/negation/shift/cast failures retain their panic categories after optimization. A Windows regression test strips developer-shell SDK variables before compiling, linking, and executing a program.
- All 26 supplied fixtures were materialized: 3 supported seed cases passed their specified outcomes; 23 remain unsupported and are not counted as language conformance passes. Original package hashes and JSON diagnostic schema constraints passed.
- Deterministic parser smoke: 80 malformed inputs per suite, plus nesting/long-expression limits, UTF-8 validation, Unicode-scalar source columns, and first-error diagnostics. No crashes were found in this small workload; no coverage-guided fuzzing was run.
- `cairn run examples/arithmetic.crn` returns 30. `cairn run examples/modules/main.crn` returns 42 using a public imported function and constant. Imported panics identify the dependency source file in both language build modes.

Platform execution verified here: Windows x64 with Clang 23.1.1, MSVC 14.51 tools, Windows SDK 10.0.26100.0; Ubuntu 24.04.4 x64 under WSL with Clang 23.1.6, GCC/libc host support, CMake and Ninja. This establishes native tooling/code generation/execution for the advertised scalar/module subset, not standard-library or full-target conformance. macOS, ARM64, cross compilation, C ABI harnesses, sanitizers, and later-stage ownership/concurrency gates are unverified or unsupported.

Scalar checkpoint checks: full suites passed 25 test groups on each host/compiler configuration (Windows Debug 38.70 s, Windows Release 30.97 s, Linux Debug 78.08 s, Linux Release 76.08 s), with the same two Windows/one Linux platform skips. The final contextual large-hex/binary literal regression was then exercised by the two focused floating groups on all four configurations, both language optimization modes. Results are recorded in `validation/native-scalars.json`. Coverage includes NaN/infinity rejection in integer casts, signed zero, f32 narrowing, 64-bit exclusive bounds, integer-to-f32 double-rounding avoidance, IEEE arithmetic grouping, underflow, exponents, mutable float locals, and shift counts whose integer width differs from the shifted value. Contextual floating integer literals do not use an artificial u64 intermediate. All supplied seed expectations remain unchanged (3 implemented, 23 unsupported).

Parser/draft-0.2 checkpoint: full 27-group suites passed on Windows Debug/Release (41.93/34.00 s) and Linux Debug/Release (174.93/147.83 s), with the same two Windows/one Linux platform skips. All 35 C addendum cases remain explicitly unsupported; no foreign ABI or importer result is claimed. New recovery tests check multiple diagnostics, declaration resynchronization, dependency source spans, a bounded diagnostic count, deterministic JSON, and absence of executable output on syntax errors. `validation/native-parser.json` records the result. Linux tests ran concurrently on the WSL-mounted filesystem, so these suite durations are not compiler-performance comparisons.

Syntax/quality checkpoint: full 29-group suites passed on Windows Debug/Release (44.65/36.12 s) and Linux Debug/Release (179.89/150.88 s), with the same two Windows/one Linux platform skips. The three M1 syntax-addendum cases passed native observable-result/overflow checks in both language modes; 18 syntax ownership/interface cases remain unsupported, alongside the 35 C cases. Additional tests cover `noinline`, checked function bodies, conflicting modifiers, argument evaluation order, and retained overflow panics. All C++ sources/headers/templates passed clang-format and every translation unit passed clang-tidy with the configured enabled warnings treated as errors on both native hosts. `validation/native-syntax-quality.json` records this checkpoint. Supplied design-file hashes still match their original bytes.

The benchmark script generates a 35-function single-module workload and records per-stage and wall-clock durations for cache misses, no-op builds, private edits, public signature edits, and link-only work. Generics and dependency graph benchmarks are explicitly unsupported. Cold means an artifact-cache miss, not flushed OS caches. No C/Rust performance comparison is claimed.

Windows 11 build 26300, Intel Family 6 Model 183, 32 logical CPUs, Debug bootstrap compiler, Cairn `-O0`, LLVM 23.1.1, seven samples per workload. Raw wall-clock samples and stage measurements are preserved in `benchmarks/windows-x64-baseline.json` and `benchmarks/windows-x64-repeat.json`.

| Workload | Initial median / observed p95 (ms) | Repeat median / observed p95 (ms) |
| --- | ---: | ---: |
| Cache miss | 291 / 457 | 2995 / 4027 |
| No-op | 67 / 91 | 165 / 543 |
| Private-body edit | 287 / 447 | 2267 / 5454 |
| Public-signature edit | 298 / 424 | 2821 / 4304 |
| Link-only | 145 / 228 | 1336 / 2797 |

The first run preceded the SDK-path driver refinement. These measurements were not isolated from other host activity; variability is large, and seven samples give only a rough tail estimate. No performance budget or speed claim is established. Reproduce from a configured toolchain shell with `python scripts/benchmark.py build/cairn.exe --samples 7 --compiler-build Debug`.

The updated benchmark uses three local modules (entry, public API, 32 helpers). Imported private-body and public-signature edits rebuild the shared object. Seven samples, Debug bootstrap, Cairn `-O0`; independent native observations, not a controlled host comparison:

| Workload | Windows median / observed p95 (ms) | WSL Linux median / observed p95 (ms) |
| --- | ---: | ---: |
| Cache miss | 258 / 358 | 508 / 632 |
| No-op | 71 / 82 | 301 / 381 |
| Imported private-body edit | 252 / 274 | 504 / 771 |
| Imported public-signature edit | 258 / 273 | 472 / 599 |
| Link-only | 116 / 123 | 212 / 290 |

Raw results: `benchmarks/windows-x64-modules.json` and `benchmarks/linux-x64-modules.json`. Linux work/output was on the WSL-mounted Windows filesystem. Generic instantiations and selective caller/object reuse remain unsupported. No C/Rust speed claim is made.

## Next concrete task

The current scalar/module foundation and bounded syntax recovery are checked on native Windows/Linux. Next: M2 value structs and checked initialization, followed by structured type grouping, ownership, loans, and cleanup. Module-level object emission/selective caller reuse remain separate incremental-compilation work. M3a/M3b/M3c follow the normative C addendum; in-process LLVM integration remains deferred until needed. The active autonomous goal continues beyond routine checkpoints.
