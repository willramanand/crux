# Cairn implementation status

16 November 2026. Authoritative language contract: `Cairn_Language_Spec_v0.md`.
The original design-package files and seed expectations are unchanged.

## Current scope

Partial M0/M1 native compiler, bootstrapped in C++20 with CMake/Ninja and LLVM/Clang 23.1.1. It has its own UTF-8 source validation, lexer, parser, name/type checking, typed syntax representation, stable local identities, LLVM IR lowering, object generation, and native linking. This is an executable subset, not full M0/M1 conformance.

Implemented:

- One source file with a required dotted `module` declaration. Functions are visible throughout that module, including recursion and forward calls. `public` is recorded in interface metadata.
- `bool`, signed/unsigned 8/16/32/64-bit integers, and void function results. Contextual integer literals, default `i32`, decimal/hex/binary notation, separators, and signed minimum literals.
- Immutable/mutable locals and parameters, nested lexical scopes, duplicate checks, explicit scalar top-level constants, direct calls, and return checking. Constants currently refer only to previously declared constants.
- Braced blocks, boolean `if`/`else`, `while`, C-style `for`, `break`, `continue`, and early returns.
- Checked arithmetic, division/remainder, negation, shift counts, integer conversions, bitwise operations, comparisons, and short-circuit boolean operations. Constant violations are diagnosed. Runtime failures report source path/line/column and panic category before aborting.
- Implicit lossless same-signedness widening; explicit checked integer `as`. Runtime checks remain at `-O0` and `-O2`.
- `check`, `build`, `run`, `capabilities`; human and schema 1.0 JSON checking/build diagnostics. `check` accepts library modules without an entry; `build` requires `main(): void/i32` with no parameters.
- Serial whole-source object/executable cache, interface/source fingerprints, artifact validation, and optional stage timings. The same checked typed representation feeds LLVM lowering.

Not implemented: imports/multiple source files, floats, pointer-width integers, structs/methods, owners/moves, references/loans, optionals/results, cleanup/defer, arrays/text, standard libraries, C ABI exports/imports, generics, threads/async, manifests/dependency resolution, formatting, symbol/API/ABI queries, fix edits, debugger metadata, or an LSP. Unsupported features are rejected with E0901. `capabilities` enumerates the actual subset.

Ownership analysis always reports `unsupported`. Accepting only scalar values eliminates resource-lifetime analysis from the current subset; it is not evidence of a complete memory or data-race safety implementation. No language soundness proof is claimed.

## Parser contract

The executable precedence table lives in `src/parser.cpp`. Supported grammar:

```ebnf
module      = "module" path ";" { ["public"] (function | constant) } ;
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

This is not the complete v0 grammar. Optional/reference grouping tests remain unsupported along with those types. Parser recovery currently stops at the first error. Limits: 4 MiB source, 256 recursive parser levels, 256 expression tree levels. All locals must be initialized at declaration. Return analysis conservatively requires explicit all-path returns and does not infer divergent loops.

## Decisions and trust boundaries

1. **Pinned backend boundary.** The installed Windows LLVM package supplies Clang and compiler runtime libraries but no complete LLVM development CMake package. Cairn emits textual LLVM IR and invokes pinned Clang directly with argv for object generation and linking. It does not translate Cairn into C or interpret source. LLVM headers stay outside the frontend. An in-process LLVM integration can replace this narrow boundary when a matching x64 development build exists.
2. **Runtime.** The only generated C is a fixed compiler-owned panic support routine using `fprintf`, `fflush`, and `abort`; it contains no source-program translation. It is compiled to a separate object. On Windows it suppresses abort dialog/reporting behavior. CMake records the host SDK include/library paths, and the driver uses bundled LLD for linking, including from a fresh ordinary shell. The trusted base is Cairn's frontend/lowering, LLVM, the host linker/CRT, and this panic primitive. No safe raw-memory API exists yet.
3. **Safety before optimization.** Overflow intrinsics and checked control-flow branches precede optimizer execution. Division by zero, signed minimum divided/remainder by -1, bad shift counts, and failed casts are guarded before instructions that could have undefined LLVM behavior. No unproved `nsw`, `nuw`, or pointer alias promises are emitted.
4. **Diagnostics.** The supplied code registry takes precedence. E0102 is a type mismatch, E0501 invalid constant arithmetic, E0901 unsupported. Prototype extensions: E0001 invalid UTF-8, E0002 resource limit, E0003 syntax/literal syntax, E0004 chained comparison, E0005 CLI arguments, E0006 unterminated comment; E0100 unresolved name/invalid character, E0101 duplicate name, E0104 immutable assignment, E0105 loop control, E0106 assignment place, E0107 entry contract, E0108 missing return; E0600 tool/file error, E0601 code generation/runtime compilation, E0602 linking. Runtime P0001 overflow, P0002 zero divisor, P0003 shift count, P0004 checked cast. No unsafe automatic fixes are offered.
5. **Cache.** Keys include exact source bytes/path, compiler binary fingerprint, compiler/cache schema, pinned LLVM path/version/file timestamp, target triple, optimization mode, runtime source, and output path. Existing executable/object/IR bytes are checked against stored fingerprints. Two deterministic 64-bit fingerprints are non-cryptographic and are not content hashes for edit proposals. This is a trusted local, serial cache, not a shared adversarial cache. No simultaneous-writer protocol or package graph exists. Private-body edits retain interface metadata when signatures/constants are unchanged, but still rebuild the entire file. Linker/SDK replacement is not fully fingerprinted; clear `.cairn` after changing them.
6. **Development checkouts.** Inspection of `C:/repos/llvm-project/build` found `24.0.0git`, Debug, and a Hostx86/x86 compiler. The later `C:/repos/llvm-cairn-23/build` did contain compiled 23.1.1 libraries/tools, but its CMake compiler record identified X86 with 4-byte pointers and an i686 host triple. Neither was linked into the x64 Cairn compiler. An x64 dependency configuration was started in the workspace, then stopped when the user deleted that source checkout. The validated compiler uses installed 23.1.1 and requires neither checkout.

Build issues considered: the first Windows compiler link needed explicit `clang_rt.builtins-x86_64.lib` for 128-bit constant-evaluation division. CMake now locates the bundled runtime. Python's launcher/app alias was unusable in the sandbox; the build script supports `-PythonExecutable` and discovers user-local installations. Neither required weakening a language rule. A metadata review found public constant fingerprints must use evaluated values, not only the expression operator; a regression test covers public/private changes. Parser tree limits also cover long left-associated expressions, not only recursive parentheses.

## Validation and measurements

See the repository root README for exact build and test commands. The harness materializes every supplied seed, runs the supported subset, and checks later-stage rejection without counting it as feature conformance. It validates every JSON constraint used by the supplied diagnostics schema; this small dependency-free validator is not advertised as a general JSON Schema engine. It also verifies the original package SHA-256 hashes.

Generated results are under each CMake build directory's `test-work/`: `seed-results.json`, `parser-smoke.json`, and temporary native executables. Compile-only checking and actual program execution are separate test operations. Both language build modes are tested. Parser random-input smoke testing is bounded and is not a coverage-guided fuzz campaign or proof.

Final executed checks:

- `scripts/build.ps1`: Debug compiler built successfully without compiler warnings; final `ctest --test-dir build --output-on-failure` passed all 15 test groups in 49.97 seconds.
- `scripts/build.ps1 -Configuration Release`: Release compiler built successfully; all 15 test groups passed in 21.50 seconds.
- Both compiler configurations run development and release Cairn programs. Runtime overflow/division/remainder/negation/shift/cast failures retain their panic categories after optimization. A regression test strips developer-shell SDK variables before compiling, linking, and executing a program.
- All 26 supplied fixtures were materialized: 3 supported seed cases passed their specified outcomes; 23 remain unsupported and are not counted as language conformance passes. Original package hashes and JSON diagnostic schema constraints passed.
- Deterministic parser smoke: 80 malformed inputs per suite, plus nesting/long-expression limits, UTF-8 validation, Unicode-scalar source columns, and first-error diagnostics. No crashes were found in this small workload; no coverage-guided fuzzing was run.
- `cairn build examples/arithmetic.crn -o build/arithmetic.exe --format json` succeeded from a fresh shell; executing the emitted native binary returned 30.

Platform execution verified here: Windows x64 with installed Clang 23.1.1, MSVC 14.51 tools, and Windows SDK 10.0.26100.0. Linux is unverified; its conditional driver code does not establish host/code-generation/runtime conformance. macOS, ARM64, cross compilation, C ABI harnesses, sanitizers, and later-stage ownership/concurrency gates are unverified or unsupported.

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

## Next concrete task

Implement local imports and module resolution, including public/private access, source ownership across module diagnostics, public-interface dependencies, and executable tests on a native Linux host. Then add the remaining M1 scalar types and close the M0 parser recovery/grammar gaps before moving to M2 structs, initialization, ownership, and cleanup. A matched LLVM development build permits in-process integration in parallel with this sequence without changing Cairn semantics.
