# Crux toolchain contracts

The two native C++20 executables build and install together. `crux_frontend` shares the existing parser, semantic checks, ownership analysis, module loading and backend. `cruxc` supplies the standalone compiler CLI; `crux` handles TOML declarations, graph/lock validation and serial orchestration. The project driver invokes the adjacent compiler through argument vectors and an explicit versioned input file.

`crux fmt [FILE|DIR|@LIST]... [--check]` (no operand = the current package's sources) and `crux fmt --stdin --stdin-filepath PATH` use the shared frontend formatter directly without invoking `cruxc`, resolving dependencies or performing native builds. `crux-fmt.toml` controls indentation, width, braces and bounded wrapping/commas; `FORMATTING.md` documents discovery, stdin/JSON behavior, safety and current parser-syntax limits. Formatting dispatch is separate from project graph preparation and explicit migration.

`crux lsp [--stdio]` is a stdio language server over the same frontend: diagnostics, document symbols, hover, definition and shared formatting for unsaved documents, with `crux check`-style offline project context and no code generation, fetching, lock writes or native builds. `LSP.md` documents capabilities, bounds and limits.

Module declaration/import paths and module qualification use `::`; fields, instance methods and associated factories retain `.`. Fully qualified module paths require declared imports and preserve privacy. Migration converts recognized module paths while preserving literals, file paths and member dots; ambiguous shadowed names require an explicit edit.

Explicit imports resolve either a module or a public symbol. `import std::collection::Array;` introduces `Array`; `import graphics::Array as GraphicsArray;` introduces an alias with the defining type's identity. Public functions, constants, structs and enums are supported. `import std::collection;` introduces only `collection`, so its members retain `collection::Name` qualification. There is no automatic unqualified search. Duplicate introduced names and same-scope declarations produce E0101 with the earlier location and an alias hint, including unused imports. Nested locals retain lexical shadowing. Importing a symbol does not re-export it. `std` is the public library-root convention; the named standard-library APIs and general generics are not implemented yet. See `docs/archive/spec/Crux_Std_Imports_Amendment.md` and the executable `examples/imports` fixtures.

The current file loader first resolves an exact module path; otherwise it resolves the final component as a declaration in its exact parent module (or a declared package's entry module). It never searches arbitrary imported modules. Symbol imports authorize the imported symbol's full path as well as its short name; unrelated members still require a module or explicit symbol import. Missing/private symbols are errors even when unused. Resolution uses local sources or an explicit prepared source plan, without fetching dependencies. Source roots, package identities, cyclic-import rejection and cache validation remain in force. Shared import records retain the defining unit, declaration kind/name/span and import span for future editor services.

## Actual command inventory

| Tool | Implemented commands | Behavior |
| --- | --- | --- |
| cruxc | check, build, run, capabilities, --version | explicit source inputs; build emits/links; run explicitly executes |
| crux | new, add --path, fetch | writes project declarations/resolution; fetch never compiles or executes |
| crux | check, plan, capabilities, --version | reads prepared local metadata; no fetching or project execution |
| crux | build, run, test | reuses a compatible lock or resolves changed local declarations; run/test execute explicitly requested programs |
| crux | symbolize EXE [LOG] | rewrites a saved panic trace (LOG, default stdin) into `fn at file:line` frames against EXE via the configured llvm-symbolizer; never compiles |
| crux | fuzz MODULE::FN [-- ARGS] | builds a libFuzzer binary for one root-module target and runs it on `target/fuzz/MODULE.FN/corpus` |
| crux | migrate [DIRECTORY] | preflights and explicitly migrates legacy formats |
| crux | fmt [FILE\|DIR\|@LIST]..., fmt --stdin --stdin-filepath PATH | shared syntax formatter; optional --check/configuration; no semantic/build work |

Compiler options retain the actual subcommand spelling: `cruxc check FILE`, `cruxc build FILE -o OUTPUT`, `--release`, `--format human|json`, `--timings FILE`, `--module-root DIRECTORY`, `--trace-resources`, `--source-plan FILE`, `--cache-root DIRECTORY`, `--error-limit N`. Illustrative `--check`/emit flags in the design are not extra implemented options. Source-plan and module-root modes are mutually exclusive. The compiler does not read manifests, resolve/fetch packages or execute native recipes.

Project commands accept `--manifest-path PATH` (an existing manifest or directory), `--locked`, `--offline`, and `--format human|json` as applicable. `build`/`run` accept `-o`; `build`/`run`/`test` accept `--release` and `--debug[=none|lines|full]` (bare = `full`; forwarded to `cruxc build --debug=<level>`, which also takes `--remap-path-prefix=FROM=TO`); `check`/`build`/`run`/`test` accept `--error-limit N`. Tests are sorted standalone root-package `tests/*.cx` programs compiled separately against the same dependencies; each is the entry of a copy of the root package that also depends on the root package under its package name, so `import <package>;` reaches the library entry like a dependent's import (a `-` in the package name reads as `_`: `my-lib` -> `import my_lib;`; a name that is no identifier even then gets a warning and no alias) (RF1.h, D-B6). `crux build` on a library package (entry `lib.cx`) runs `cruxc check` and writes no executable; `-o` / `--timings` are refused there (PKG0001). Zero exit means success; compilation/nonzero execution stops with failure. An empty set reports an empty list. Attribute-based language test discovery is future work.

Git/registry sources, download/prebuilt caches, native recipes/adapters/system providers, binding generation, C ABI execution, API/ABI/symbol queries, standalone library artifacts, publishing and cross compilation are explicitly unsupported. Reserved routes never silently dispatch to another provider. Configured-target checking is supported independently of native cross compilation; `TARGETS.md` documents profiles, built-in conditions and host separation. Both tools accept `--target PROFILE`, and the project tool forwards that exact profile to compiler checking. `FORMATTING.md` documents the implemented formatter separately.

## Manifest and lock

~~~toml
[package]
name = "vortex-packer"
version = "0.1.0"
entry = "src/main.cx"

[dependencies]
vortex_common = { path = "../vortex-common", version = "0.1.0" }

[profile.dev]
debug = "full"      # none | lines | full (dev default full since H1.4, D298)
opt-level = 1       # 0 | 1 | 2 (dev default 0, release 2; 1 = fast-dev, P2 a6)

[profile.release]
debug = "none"
~~~

Debug level: `--debug` flag, else the root package's `[profile.dev]` / `[profile.release]` `debug`, else `full` for dev and `none` for release (D298; `cruxc build` alone defaults to `none`; `capabilities` lists the levels under `debug_info`). Only `dev` / `release` and the `debug`, `opt-level` and `sanitize` keys exist; any other profile, key or value is `PKG0001`. Windows writes CodeView into `<exe>.pdb` beside the executable (retired by a debug-off build); Linux keeps DWARF 5 inside the executable. Each level has its own cache keys: changing it rebuilds, repeating it is a no-op.

Optimization level (P2 a6, `docs/architecture/fast-builds-p2.md` D-P2.35, D-P2.36): `--opt-level=0|1|2` on `cruxc build|run` and crux `build`/`run`/`test`, else the root package's `[profile.dev|release] opt-level` (integer 0..2, else `PKG0001`), else 0 for dev and 2 for release. The level only picks code generation (CGU strategy, runtime variant, LLVM recipe, cache keys); `--release` still picks the profile (unsafe-checks default, source-plan chain, `@build::profile`). 1 = fast-dev: LLVM `default<O1>` + CodeGen Less + unrolling, runtime ~O2 at slightly lower compile cost; `cruxc check --opt-level` is `E0005` (check emits no code). crux forwards the flag only when it differs from the profile default.

Sanitizers (H1.5, `docs/architecture/debug-sanitizers.md` D508-D518): `cruxc build --sanitize=address|fuzzer|address,fuzzer` and crux `build`/`run`/`test --sanitize=<set>|none` (else the root package's `[profile.dev|release] sanitize`, else off; off forwards nothing, so sanitize-off IR is byte-identical to a build without the flag). `address` instruments every Crux function and links the ASan runtime (Windows: the runtime DLL is copied beside the executable and loaded only from there; Linux: static runtime, symbolizer path baked at configure time, a user `ASAN_SYMBOLIZER_PATH` wins). Reports name the Crux `file:line` with `--debug=lines` or `full`. Fuzzer sets build only through `crux fuzz MODULE::FN [--sanitize=fuzzer|address,fuzzer] [--release] [-- libFuzzer args]` (default `address,fuzzer`): FN is a root-module `fn FN(data: Slice<u8>)`; the binary is `.crux/build/fuzz-dev|fuzz-release/MODULE.FN`, findings go to `target/fuzz/MODULE.FN/artifacts/`, the exit code is libFuzzer's (a finding is non-zero). Text mode streams the fuzzer's output; `--format json` captures it (last 4 MiB per stream). Windows builds `address` and `address,fuzzer` (plain `fuzzer` off); `thread` is unbuilt (E0816). `capabilities` lists the buildable sets under `sanitizers`. Each set (and fuzz target) has its own cache keys.

Debugger formatters (H1.3b) ship in `share/crux/debug/` (source `runtime/debug/`): views and `std::collection::ArrayList<T>` list their elements, `std::string::String` shows its text, payload enums show only the active variant, optionals / results read `some(v)` / `none` / `ok(v)` / `err(e)`, `i8` / `u8` print as numbers. Windows: every debug PDB embeds `crux.natvis` (+ one entry per payload enum), so Visual Studio / cdb / WinDbg need nothing. LLDB: `command script import <toolchain>/share/crux/debug/crux_lldb.py` (once per session or in `~/.lldbinit`). GDB: `source <toolchain>/share/crux/debug/crux_gdb.py` (or in `~/.gdbinit`). Optionals are named `Optional<T>` in debug info.

Debuggers (H1.7 state): tested by the suite with lldb (Windows + Linux, `debug-info-*` ctests: break `file:line`, step, `bt` with the panic site, locals, enums, arrays / views) and, under the `debugger-ext` label (G11), gdb (Linux) and cdb (Windows; same PDB + natvis as Visual Studio and VS Code `cppvsdbg`). Visual Studio / VS Code rendering is a manual sign-off check (ROADMAP H1). At `--release` locals may show "optimized out", never a wrong value. Known gaps: `docs/hardening-debt.md` "debug" lines.

Panic traces (H1.6, D85-D86, D520-D528): a panic prints `crux-trace build-id=<hex>` and raw `crux-frame <n> 0x<addr>` lines; `crux run` / `crux test` symbolize them in the captured stderr against the executable just run, and `crux symbolize EXE [LOG]` does the same for a saved log. Symbolization spawns the configured `llvm-symbolizer` (argv, never a shell) with bounds: log 64 MiB, 256 frames, 4 KiB lines, 1 MiB symbolizer output, 64 inlined entries per frame, 30 s wall time; a build-id mismatch, a missing symbolizer, an exe without debug info (`--release` default) or any bound leaves the frames raw with a warning. Audit: `docs/audits/2026-11-21-h1-security.md`.

Defaults are `source_root="src"` and an existing `src/main.cx` or `src/lib.cx` entry. Versions currently mean optional exact local-package versions. Dependency keys are explicit source identifiers; package hyphens are not converted. Paths canonicalize for containment and deduplication. Cycles, conflicting aliases, missing sources, version mismatches, duplicate/colliding identities and unsupported provider/source fields fail explicitly. Limits: 256 MiB per manifest/lock, checked on read and before write, written via staged file + rename; no package-count or dependency-depth cap (graph walks use an explicit stack).

Lock TOML format version 1 records root identity and each package's id/name/version, local source path, declaration fingerprint and dependency edges. Paths are relative to the project root where possible. Declaration fingerprints cover source mappings and dependency requirements; bodies remain editable. Local fingerprints are cache identities, not cryptographic supply-chain verification. Remote integrity/provenance is future work.

A compatible lock is validated and reused without fresh selection or rewriting. `--locked` rejects missing/stale selections. `--offline` requires available local inputs; implemented sources use no network. `check`/`plan` reject absent/stale preparation with a `crux fetch` remedy. Body edits remain valid with `--offline --locked`.

## Explicit compiler input protocol

Source-plan TOML schema version 1 is separate from manifests and locks:

~~~toml
schema_version = 1
entry_package = "p_application"
[[packages]]
id = "p_application"
root = "/absolute/local/project"
source_root = "src"
entry = "src/main.cx"
[packages.dependencies]
numbers = "p_numbers"
[[packages]]
id = "p_numbers"
root = "/absolute/local/numbers"
source_root = "src"
entry = "src/lib.cx"
~~~

Ids are valid source identifiers; roots must exist. Relative entry/source-root paths must remain inside canonical package roots. Unknown fields/types, duplicate ids, undefined dependencies and unsupported versions report compiler E0005. The CLI entry must match its selected package entry. Empty entries reserve explicit non-Crux inputs; importing one reports unsupported bindings. Limits: 256 MiB plan, checked on read and before write; no package-count cap.

Packages have distinct semantic namespaces. Multiple aliases and entry-submodule imports share an entry's nominal types regardless of import order. Generated private symbols separate module/function boundaries with a character unavailable in source identifiers. Migration never rewrites public C symbols.

Visibility uses `pub` exclusively. Functions, methods, constants, types and fields remain module-private without it; exposing a type does not expose all members. Legacy `public` declarations receive a migration hint. This user amendment supersedes the spelling in preserved original documents.

## Reports, caches and execution

Compiler diagnostics retain schema 1.0; compiler capabilities retain schema 0.1 with additive features. Project JSON has its own schema 1.0 with `component:"crux"`: command/status/exit_code, offline/locked, packages, diagnostics, phase timings and optional compiler/program output. `compiler_report_json` contains the exact compiler JSON string; no human prose is parsed. `tests` lists paths, exit codes, compiler JSON and program output. Compiler output is captured whole (it is our own child process; a report grows with the error count). Program output from `crux run|test` is captured up to 4 MiB per stream; `program_output_truncated` (per test: `output_truncated`) says when it was cut. The parser stops a file after 32 errors by default; `crux check|build|run|test --error-limit N` (and `cruxc --error-limit N`) moves the cutoff, `0` disables it, and a malformed value is refused (PKG0001 / E0005). Nesting depth limits derive from the compiler's 256 MiB frontend thread stack and are reported as E0002 instead of crashing.

Graph validation reports actual lock reuse. Compiler/execution phase `cache_hit:null` means unmeasured. Compiler `--timings` provides its finer stages and cache decisions. A cache directory alone is not evidence of a hit.

`--timings FILE` (cruxc `check|build|run`; `crux build|run` passes it through to cruxc) writes schema 0.2: `{"schema_version":"0.2","cache_hit":bool,"llvm_loaded":bool,"milliseconds":{stage:ms},"counters":{...}}`. `llvm_loaded` is true when the LLVM shared library is mapped in the cruxc process (P1b D19); a cache hit reports false; additive, so the schema stays 0.2. Stages appear only when they ran. Since P1 step 5 the panic runtime is embedded: no `runtime_compilation` / `runtime_cache_validation` stage and no `runtime_cache_hit` field. Counters are deterministic: equal inputs and cache state give equal values on any host directory and cruxc build type; `scripts/perf_gate.py` gates them exactly (`benchmarks/perf-gate/expected.json`, pre-push).

- `functions_lowered`: `define`s in the emitted LLVM module (drop helpers and the entry point included); 0 on a cache hit.
- `ir_instructions`: instruction lines inside those definitions.
- `cgus_built` / `cgus_reused`: codegen units lowered + compiled vs taken from the per-CGU cache. O0: one unit per module, split into `ceil(bytes / 65536)` hash buckets over 64 KiB of source (P1c D33/D36); O2: one whole-program unit.
- `instances`: distinct generic fn instances monomorphized this build (R4c c4, D117; 0 without generics and on a no-op).
- `processes_spawned`: child processes cruxc started (since P1b only the link: verify and object generation run in-process); not the program `run` executes.
- `bytes_hashed`: bytes of compiler-determined content fingerprinted (module sources, interfaces; `module.ll` only under `--emit-llvm`). Native artifacts (object, executable, runtime) and key strings (paths, environment) are also hashed but vary per host or directory, so are not counted.

Schema 0.1 (before P1 step 3) had no `counters`. Test-only: `CRUX_INTERNAL_SLOW_LLVM_IR_MS=N` (decimal, at most 600000; anything else ignored) busy-waits N ms in `llvm_ir`, so perf-gate tests can show a slowed build failing the CPU-time ratio. Test-only: `CRUX_INTERNAL_SINK_CHECK=1` (exactly `1`) adds a `sink_check` stage after `llvm_ir` that rebuilds the module through the LLVM C API and fails E9000 if it disagrees with the IR text; a checked cache miss therefore reports `llvm_loaded` true, and a cache hit skips the check.

Compiler caches default to `.crux/compiler/cache`. The project driver explicitly roots these in the project, independently of invocation directory. Source-plan identity, loaded sources, interfaces, compiler/toolchain (LLVM library path + size + mtime + configured version, linker), options, target, runtime and relevant environment affect reuse. Codegen runs in-process through the LLVM C API (verify, then object emission in memory); no clang process is spawned, and `module.ll` is written only with `--emit-llvm`. The panic runtime (`runtime/panic.c`) is precompiled at compiler build time per O0/O2 x `--trace-resources` for the host target and embedded in `cruxc`; the key holds its content fingerprint (`crux-runtime-6`, panic runtime + the 128-bit helper archive), each build writes `panic.o` and `int128.a` to its private staging directory, and the old shared `runtime/` slots are ignored. `int128.a` (R1d, D45 / D531) is one `-O2` object per vendored compiler-rt source (`third_party/compiler-rt`, MANIFEST sha256 + source pin, ctest `compiler-rt-vendor`) archived with `llvm-ar`; the link list is the CGU objects, `panic.o`, `int128.a`, then the toolchain's libraries, so programs without 128-bit division or integer <-> float casts pull no member. Builds need no C headers. The link runs `lld-link` / the configured `ld.lld` (system `ld` when no matching LLD) directly, with the argument list the clang driver printed (`-###`) at configure time (`scripts/link_command.cmake`). Since 0.3.13 (P1c) codegen is split into codegen units (see `cgus_built` above), lowered + compiled on a worker pool (`-j N` on `crux build` / `cruxc build`, a positive decimal count; default = CPUs available to the process), and each unit's object is cached under a keyed BLAKE3 MAC and reused when its key matches. A build also records an input manifest; a later `crux build` whose inputs all match it exits in process without spawning `cruxc`. Native/binding/download caches are future work.

### Incremental builds: kill switch + verify (P2 b8)

Incremental state = input-manifest no-op, module summaries (P2 b4), CGU manifest + object store (per-CGU reuse, P2 b5 early cutoff on interface keys). Two public switches:

- `--no-incremental` (`cruxc build|run`, `crux build|run|test`) or `CRUX_NO_INCREMENTAL=1` (any value but empty / `0`; inherited by every cruxc crux spawns): read no incremental state. No no-op (crux's in-process one included), summaries written but not read, CGU manifest not read: every CGU is built and linked, so the output equals a clean build's (`--timings`: `cache_hit` false, `cgus_reused` 0, `units_summarized` 0). Records are still written, so the next normal build reuses the fresh objects. Use it when a build looks stale; report the case with `--verify-incremental`.
- `--verify-incremental` (`cruxc build`, `crux build|run|test`) or `CRUX_VERIFY_INCREMENTAL=1`: run the build as asked, then a clean shadow of it (`--no-incremental`, fresh cache root + output in a temp dir) and compare exit codes, every CGU object (CGU order, by digest) and the executable bytes. Windows debug builds: the exe is not compared (its PDB records the output path) and the no-op is skipped so the objects are. A match prints `--verify-incremental: matches a clean build (...)` to stderr and removes the temp dir; a difference fails (exit 1) with `the incremental build differs from a clean build: CGU <i> (module `<m>`) object differs ...` and keeps the repro dump `<temp>/crux-verify-<pid>-<n>/` (`inputs.txt` = both command lines + cwd + `CRUX_*` env, `inputs.toml` = the source plan, `incremental.record` / `clean.record` = per-CGU name, key, digest, reused, object path, `incremental.*` / `clean.*` = the first differing objects or executables). Costs one extra clean build; not for `--emit-obj` / `--emit-llvm`. Diagnostics of two failing builds are not compared (exit codes are).

Internal: `CRUX_INTERNAL_BUILD_RECORD=<file>` makes a build write that record; test-only `CRUX_INTERNAL_CACHE_FAULT=stale-object` reuses the previous build's object at a missing CGU's index (the stale-cache mutant the verify test catches).

Orchestration/capture is serial and uses structured argv, including paths with spaces/shell metacharacters. Parallel scheduling requires child-specific redirection. Execution is not sandboxed or hermetic. The configured LLVM C API shared library (`LLVM-C.dll` / `libLLVM-23.so`, loaded by absolute path at the first cache miss; verify + object generation in-process), linker and host SDK libraries are the current selected provider; a missing library (E9000, reconfigure), LLVM fatal errors and crashes during codegen (E9001) and unsupported targets fail explicitly. Clang runs only when cruxc itself is configured and built (library search, link argv capture, runtime precompile).

## Migration and compatibility

None (D-C305): pre-rename formats (`cairn.toml`, `cairn.lock`, `.crn`) are not read and there is no `migrate` command. The project tool reads only `crux.toml` / `crux.lock`; the compiler loads only `.cx` modules (a stray `.crn` file is ignored).

Current CMake names: `CRUX_CLANG`, `CRUX_LLVM_VERSION`, `CRUX_HOST_INCLUDE`, `CRUX_HOST_LIB`, `CRUX_LLD`. Corresponding legacy `COVAL_*` and then `CAIRN_*` cache settings migrate only when a new value is absent. Linux scripts also accept legacy CXX/BUILD_JOBS environment names as fallback. New names win. LLVM installation names, checkout paths, the private remote, supplied artifacts, historical measurements and third-party identities are preserved. <!-- rename-crux:keep -->

toml++ 3.4.0 is vendored with license/provenance under `third_party/tomlplusplus`. Builds need no network/bootstrap package manager. Python 3.11+ is required by verification only; both installed tools run without Python.
