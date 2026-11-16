# Cairn

A C++20 compiler prototype for the [Cairn language design](docs/Cairn_Language_Spec_v0.md), using LLVM/Clang 23 for native object generation and linking. Tested host pins: Windows 23.1.1; Ubuntu 23.1.6.

The effective design contract is the original specification plus the normative [C interoperability addendum, draft 0.2](docs/Cairn_C_Interop_Addendum.md). The [agent update](docs/Cairn_C_Interop_Agent_Update.md) supplements the original implementation prompt. The expanded C surface is planned, not yet implemented.

The current executable slice supports local module imports and aliases, module privacy, integer, boolean and floating-point functions, pointer-width integers, local bindings, scalar constants, branches, loops, checked integer arithmetic, and checked numeric casts. It implements `check`, `build`, `run`, and `capabilities`, including schema-valid JSON diagnostics. This is a partial M0/M1 implementation, not a complete safe-language implementation.

## Build on Windows x64

Prerequisites: LLVM **23.1.1**, CMake 3.25+, Ninja, Python 3, and Visual Studio C++ x64 Build Tools with a Windows SDK. The installed Clang distribution is sufficient; LLVM development libraries are not needed for this subprocess integration.

```powershell
.\scripts\build.ps1
```

The script discovers the C++ tools, configures CMake, builds Cairn, and runs tests. For an optimized compiler build:

```powershell
.\scripts\build.ps1 -Configuration Release
```

The equivalent manual configuration, from an x64 Visual Studio developer shell:

```powershell
cmake -S . -B build -G Ninja '-DCMAKE_CXX_COMPILER=C:/Program Files/LLVM/bin/clang++.exe' -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

## Build on Linux x64

On the tested Ubuntu 24.04 WSL host: Clang **23.1.6** (`clang-23` and `clang++-23`), CMake 3.25+, Ninja, Python 3, GCC/libc headers and the native linker.

```bash
bash scripts/build-linux.sh
bash scripts/build-linux.sh Release
```

The script uses exact configured version checking. `CAIRN_LLVM_VERSION`, `CAIRN_CLANG`, and `CAIRN_CXX` may select another explicitly tested installation. Windows and Linux are separate native-host tests; cross compilation remains unsupported. The compiler currently invokes installed Clang, so a full LLVM source build is optional.

## Try Cairn

```powershell
.\build\cairn.exe capabilities --format json
.\build\cairn.exe check examples\arithmetic.crn --format json
.\build\cairn.exe build examples\arithmetic.crn -o build\arithmetic.exe
.\build\arithmetic.exe
$LASTEXITCODE  # 30
.\build\cairn.exe run examples\arithmetic.crn
.\build\cairn.exe run examples\modules\main.crn  # returns 42
.\build\cairn.exe run examples\scalars.crn  # returns 42
.\build\cairn.exe run examples\overflow.crn --release
```

`run` returns the native program's exit status; 30 is the successful result of the arithmetic example, not a compiler failure. The overflow example emits `P0001` with its source location to stderr and aborts in both build modes. `check` performs syntax, name, and type analysis without launching the backend or executing source code. Its `ownership` check reports `unsupported`.

`build --release` uses LLVM `-O2`; ordinary builds use `-O0`. Both retain runtime safety checks. Native linking requires the configured host C toolchain. The Windows build records its SDK include and library paths so the resulting compiler also works from ordinary shells. Reconfigure after moving or replacing the SDK.

Build artifacts, LLVM IR, cache inputs, and metadata are under `.cairn/`. Add `--timings build/timings.json` to collect measured stage durations. `-o` chooses the executable location. The cache validates every loaded module and output artifact. Any source edit rebuilds the graph's shared object; selective caller reuse and package resolution are not implemented.

`import demo.math as numbers;` loads `demo/math.crn` relative to the entry file's directory. Override that directory with `--module-root DIRECTORY`. The loaded file must declare `module demo.math;`. Calls and constants use the alias (`numbers.twice(20)`, `numbers.offset`); declarations are private unless marked `public`. Only direct imports are visible. Cyclic imports are explicitly unsupported. Diagnostics and runtime panics name the originating source file.

## Design and validation

The seven supplied design-package files are preserved byte-for-byte in [docs](docs/README.md), including the authoritative spec, prompt, unchanged conformance cases, diagnostic schema, and original package manifest. The original manifest describes the design handoff, not implementation status.

The three C interoperability additions are also preserved byte-for-byte, with their own [integrity manifest](docs/c_interop_manifest.json). The 35 [C interoperability cases](docs/c_interop_cases.json) supplement the original 26 cases. Until C support is advertised, the harness checks explicit E0901 rejection and reports the intended ABI/importer cases as unsupported; that does not validate their C behavior.

See [implementation status and decisions](docs/IMPLEMENTATION.md) for supported grammar, limitations, trusted runtime code, validation results, and the next task. The tests execute supported seeds and report later-stage seeds as unsupported, never as passed. The diagnostic validator checks every constraint used by the supplied schema without requiring Python packages.

Windows x64 and Ubuntu Linux x64 have native compilation and execution tests in Debug and Release compiler configurations. macOS and cross compilation are unsupported. Floats, pointer-width integers, ownership, borrowing, structs, errors, collections, C interoperability, concurrency, and the standard library are not yet implemented.
