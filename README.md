# Crux

Crux is a C++20 language compiler prototype using LLVM/Clang 23 for native code generation and linking. The toolchain ships two native executables:

- **cruxc** compiles explicit sources and checks types, ownership and result obligations.
- **crux** manages projects, local dependencies, locks, build orchestration and requested execution.

Both tools use one C++ frontend for parsing, type checking and borrow checking. Self-hosting remains a long-term goal. The `frontend-cx-final` tag preserves the last revision with the experimental Clynx frontend. The private repository is [willramanand/crux](https://github.com/willramanand/crux); existing checkouts may retain their local `cairn` folder names.

The [Crux language specification](docs/Crux_Language_Spec.md) is the single normative authority. For day-to-day learning and API lookup, see the [Programmer's Manual](docs/manual/README.md), [Crux for Agents](docs/agents/crux-for-agents.md), and the [Standard Library Index](docs/std-index.md).

`crux fmt FILE...` provides canonical source formatting (`--check`, `--stdin`, `crux.toml`), and `crux lsp` provides compiler-backed diagnostics, symbols, hover, definition, code actions, and formatting over stdio.

Declarations and fields are private to their module by default. Use `pub fn`, `pub struct`, `pub const` or `pub field: Type` to expose them; an exposed type does not automatically expose its fields or methods.

Module declaration/import paths and module qualification use `::`; fields, instance methods and associated factories retain `.`. Fully qualified module paths require declared imports and preserve privacy.

Explicit public symbol imports introduce short names: `import library::Value;` and `import library::read as read_value;`. Module imports retain qualification and never add their members' short names automatically. Collisions are errors even for unused imports; aliases preserve defining-symbol identity and do not re-export symbols. The standard library uses the public `std` root; [executable import fixtures](examples/imports/README.md) demonstrate module resolution.

Built-in target conditions select declarations and imports with `@target::os`, `@target::arch`, `@target::family`, `@target::feature`, `@build::profile`, and `@build::feature`. See [Manual Chapter 12](docs/manual/12-targets.md) for target selection and freestanding contracts, and [Standard Library Index](docs/std-index.md) for exported `std` APIs.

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

Linux test builds [stage the std libraries](docs/architecture/linux-vendor-stage.md) beside `cruxc`.
The first run downloads missing pinned sources to the build directory. Use `--skip-tests` to skip
staging and the test run.

The [Linux push checks](docs/architecture/linux-ci.md) build Release on x64 with
Clang 23.1.6 and 23.1.7 and split the Fast tests between them.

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

Borrowed results default to the sole borrowed input or borrowed receiver. Use `fn choose(a: &i32, b: &i32): &i32 from b { return b; }` to select an explicit source. The compiler verifies the function body and retains the selected input loan until the result's last dependent use. References can be carried by value inside optional/nested `Result` payloads, including borrowed errors propagated by `try`. Borrowing result storage itself (`&Result`) and user-defined borrowed aggregates remain unsupported. See the [direct](examples/returned-borrows.cx) and [fallible](examples/borrowed-results.cx) examples and [Manual Chapter 6](docs/manual/06-borrowing.md).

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

Pre-rename project formats (`cairn.*`, `.crn`) are not read; there is no migration command.

## C++ quality and validation

Formatting uses LLVM defaults with four-space indentation, 100 columns, attached braces and explicit control-flow braces. clang-tidy enables compiler diagnostics, static analysis, practical bug/performance checks and selected readability checks. Enabled findings fail the gate.

~~~powershell
./scripts/check-cpp.ps1 -FixFormat
cmake --build build --target quality
git config --local core.hooksPath .githooks
~~~

On Ubuntu, `bash scripts/setup-linux-quality.sh` stages matching tools under ignored `build-linux-tools/`; run `python3 scripts/check_cpp.py --build-dir build-linux`. Vendor code and original attachments are excluded from source formatting. The pre-push hook (`.githooks/pre-push`, header lists the rules) is scoped to the pushed range: when it touches compiler build inputs (src/, runtime/, CMake, third_party/, tools/, stdlib/ (used by fmt-cx and the performance gate), C++ tests, smoke inputs) it builds incrementally (generating `build_id.hpp` and refreshing `compile_commands.json` for clang-tidy), runs check-cpp (clang-tidy on the changed sources plus includers), a 22-test core smoke set and the perf counter gate; a stdlib/ push adds `gen_std_index.py --check`; other docs / editors / `.cx` test pushes stay cheap (only that check, when `docs/std-index.md` or its generator changed). It checks the pushed commit, not the working tree: if HEAD differs or the tree is dirty it runs in a temporary detached worktree (cold build). `CAIRN_PREPUSH_FULL=1` forces the full C++ gate. The wider `ctest -C Fast -L fast` (`-C Fast` also enables `conformance-smoke`, which a plain `ctest` skips because full `conformance` covers it) runs via `scripts/gates.ps1` G2.

Sanitizers and fuzzing (Linux Clang): `bash scripts/build-linux.sh --sanitize` builds `build-linux-asan` with ASan + UBSan and runs the whole suite; `bash scripts/build-linux.sh --fuzz` builds libFuzzer harnesses `build-linux-fuzz/crux-fuzz-{lexer,parser,checker,borrow,formatter}`. Run one with a writable corpus first and `examples/` as seed, e.g. `crux-fuzz-parser corpus/ examples/ -max_total_time=60`. Other builds replay `examples/` through the same harnesses as `fuzz-replay-*` tests.

## Migrating compiler invocations

See the [language migration guide](docs/migration/language.md) for removing frontend selection from scripts, CI jobs and editor settings.

The daemon still caches validated source text, line indexes and eligible checked programs. It reparses imports when it cannot reuse a checked program or standard library snapshot. The retired frontend supplied the previous parsed AST codec.
