# Crux

Crux is a C++20 language compiler prototype using LLVM/Clang 23 for native code generation and linking. The toolchain ships two native executables:

- **cruxc** compiles explicit sources and checks types, ownership and result obligations.
- **crux** manages projects, local dependencies, locks, build orchestration and requested execution.

Both reuse the existing frontend. The private repository is [willramanand/crux](https://github.com/willramanand/crux); existing checkouts may retain their local `cairn` folder names.

The [Crux specification](docs/Crux_Language_Spec.md) is one file: the base spec with every addendum and amendment folded in (C interop, syntax, systems hardware, naming, toolchain, package and performance); the folded sources live in [docs/archive/spec/](docs/archive/spec/). Supplied artifacts and historical measurements retain their original identities and bytes; [the extension manifest](docs/design_extensions_manifest.json) records precedence and hashes.

This is partial M0/M1/M2 implementation: checked scalars, modules/privacy, structs, references/loans, input-dependent returned references, unique ownership, cleanup, methods, destructors/defer, optionals, enums, and results including fields in by-value aggregates. Full ownership conformance, collections/text, interfaces, C interoperability, concurrency and the standard library remain unfinished. See [implementation status](docs/IMPLEMENTATION.md) and [toolchain contracts](docs/TOOLCHAIN.md).

First-class Zed and VS Code support is an [early parallel milestone](docs/archive/spec/Crux_Editor_Tooling_Requirements.md). The shared [formatter](docs/FORMATTING.md) now supports `crux fmt FILE...`, `--check`, stdin and project style configuration without type checking or builds. `crux lsp` provides compiler-backed diagnostics, symbols, hover, definition and formatting over stdio ([LSP.md](docs/LSP.md)); editor extensions and in-editor acceptance remain unfinished.

Declarations and fields are private to their module by default. Use `pub fn`, `pub struct`, `pub const` or `pub field: Type` to expose them; an exposed type does not automatically expose its fields or methods. Legacy `public` declarations require explicit migration to `pub`.

Module declaration/import paths and module qualification use `::`; fields, instance methods and associated factories retain `.`. Fully qualified module paths require declared imports and preserve privacy. Migration converts recognized module paths while preserving literals, file paths and member dots; ambiguous shadowed names require an explicit edit.

Explicit public symbol imports introduce short names: `import library::Value;` and `import library::read as read_value;`. Module imports retain qualification and never add their members' short names automatically. Collisions are errors even for unused imports; aliases preserve defining-symbol identity and do not re-export symbols. The standard library uses the public `std` root with allocation/target layers retained internally. Its proposed APIs remain future work; [executable import fixtures](examples/imports/README.md) demonstrate the implemented resolution behavior.

Built-in [target conditions](docs/TARGETS.md) select declarations and imports with `@target::os`, `@target::arch` and `@target::family`. Stacked conditions use AND; inactive source still parses but does not resolve imports or types. `cruxc check --target PROFILE` and project checking use one shared target model, including six Windows/Linux/macOS x64/ARM64 analysis profiles. Native execution is validated on Windows/Linux x64 only. The first real filesystem API/conformance milestone remains unfinished.

The next [standard-library foundation](docs/STANDARD_LIBRARY.md) starts with UTF-8 literals, views and owned strings before filesystem integration. The document records portable error/API contracts and the distinction between planned operations and tested backends.

## Build the toolchain

Windows x64 prerequisites: LLVM **23.1.1**, CMake 3.25+, Ninja, Python **3.11+** for tests, Visual Studio C++ x64 Build Tools and a Windows SDK.

~~~powershell
./scripts/build.ps1
./scripts/build.ps1 -Configuration Release
~~~

The script initializes the SDK environment and builds/tests both tools. Manual configuration from an x64 Visual Studio developer shell:

~~~powershell
cmake -S . -B build -G Ninja '-DCMAKE_CXX_COMPILER=C:/Program Files/LLVM/bin/clang++.exe' -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix build/toolchain
~~~

Ubuntu Linux x64 prerequisites: Clang **23.1.6** (`clang-23`, `clang++-23`), CMake 3.25+, Ninja, Python **3.11+**, native GCC/libc headers and linker.

~~~bash
bash scripts/build-linux.sh
bash scripts/build-linux.sh Release
~~~

Use `CRUX_CLANG`, `CRUX_LLVM_VERSION`, and (Linux script) `CRUX_CXX` to select an explicit installation. Existing `COVAL_*` and `CAIRN_*` toolchain settings migrate when their new names are absent; new explicit values take precedence. Existing LLVM directories need no rename. Installed Clang suffices for the subprocess backend; a full LLVM source build is optional. Cross compilation remains unsupported. <!-- rename-crux:keep -->

## Compile a source directly

~~~powershell
./build/cruxc.exe check examples/aggregate-results.cx --format json
./build/cruxc.exe build examples/arithmetic.cx -o build/arithmetic.exe
./build/arithmetic.exe
./build/cruxc.exe run examples/modules/main.cx
./build/cruxc.exe capabilities --format json
~~~

The arithmetic example returns 30; module and aggregate-result examples return 42. `--release` enables O2 while retaining checks. `--timings FILE` reports compiler stages; `--trace-resources` enables developer traces. Direct compilation needs no manifest.

`import demo::math as numbers;` loads `demo/math.cx` under the entry directory or explicit `--module-root`. Visibility, aliases, ownership and result obligations are checked. Cyclic source imports remain unsupported.

Borrowed results default to the sole borrowed input or borrowed receiver. Use `fn choose(a: &i32, b: &i32): &i32 from b { return b; }` to select an explicit source. The compiler verifies the function body and retains the selected input loan until the result's last dependent use. References can be carried by value inside optional/nested `Result` payloads, including borrowed errors propagated by `try`. Borrowing result storage itself (`&Result`) and user-defined borrowed aggregates remain unsupported. See the [direct](examples/returned-borrows.cx) and [fallible](examples/borrowed-results.cx) examples and [ownership amendment](docs/archive/spec/Crux_Ownership_Refinements.md).

Borrowed enum matches use `match &event` or `match &mut event`. Payload names bind `&T` or `&mut T`, so scalar reads use `*value`. Matching preserves ownership of the enum and its fields. See [the borrowed enum example](examples/borrowed-enums.cx).

## Use local packages

With the installed toolchain's `bin` on PATH:

~~~text
crux new vortex-common --lib
crux new vortex-packer
cd vortex-packer
crux add vortex_common --path ../vortex-common
crux check --offline --locked
crux build --offline --locked
crux run --offline --locked
crux test --offline --locked
~~~

The dependency key `vortex_common` is the explicit import alias, independently of the package name `vortex-common`. Edit `src/main.cx` to consume it:

~~~text
module main;
import vortex_common;
fn main(): i32 {
    if (vortex_common::value() == 42) { return 0; }
    return 1;
}
~~~

`crux.toml` declares local dependencies; versioned `crux.lock` records identities and edges with relative paths. Body edits invalidate compiler artifacts without rewriting locks. `fetch` prepares local resolution without compiling; `check`/`plan` require prepared metadata and never fetch or execute project code. `test` executes sorted standalone `tests/*.cx` programs; zero means success. Git/registry sources, native recipes, binding generation and C-call execution remain explicitly unsupported.

Legacy projects require `crux migrate DIRECTORY`. It preflights conflicts, preserves TOML settings and recognized lock selections, and renames owned `.crn` and `.coval` sources (with `cairn.*` or `coval.*` metadata). Unknown/stale locks fail without re-resolution or file changes. Direct `cruxc` temporarily accepts `.crn` inputs; duplicate old/new module files are diagnosed. <!-- rename-crux:keep -->

## C++ quality and validation

Formatting uses LLVM defaults with four-space indentation, 100 columns, attached braces and explicit control-flow braces. clang-tidy enables compiler diagnostics, static analysis, practical bug/performance checks and selected readability checks. Enabled findings fail the gate.

~~~powershell
./scripts/check-cpp.ps1 -FixFormat
cmake --build build --target quality
git config --local core.hooksPath .githooks
~~~

On Ubuntu, `bash scripts/setup-linux-quality.sh` stages matching tools under ignored `build-linux-tools/`; run `python3 scripts/check_cpp.py --build-dir build-linux`. Vendor code and original attachments are excluded from source formatting. The pre-push hook configures and builds incrementally first (generating `build_id.hpp` and refreshing `compile_commands.json` for clang-tidy), checks committed source without modifying it, then runs `ctest -C Fast -L fast` (about 10 s; `-C Fast` also enables `conformance-smoke`, which a plain `ctest` skips because full `conformance` covers it).

Sanitizers and fuzzing (Linux Clang): `bash scripts/build-linux.sh --sanitize` builds `build-linux-asan` with ASan + UBSan and runs the whole suite; `bash scripts/build-linux.sh --fuzz` builds libFuzzer harnesses `build-linux-fuzz/crux-fuzz-{lexer,parser,checker,borrow,formatter}`. Run one with a writable corpus first and `examples/` as seed, e.g. `crux-fuzz-parser corpus/ examples/ -max_total_time=60`. Other builds replay `examples/` through the same harnesses as `fuzz-replay-*` tests.

Native Windows/Linux development and optimized builds exercise both language optimization modes. Unsupported fixtures and platform skips are explicit. Completed checkpoints live in [validation records](docs/validation); [performance status](docs/PERFORMANCE.md) preserves measured baselines and their limits.
