# Cairn

A C++20 compiler prototype for the [Cairn language design](docs/Cairn_Language_Spec_v0.md), using LLVM/Clang 23.1.1 for native object generation and linking.

The first executable slice supports one source module, integer and boolean functions, local bindings, scalar constants, branches, loops, checked arithmetic, and checked integer casts. It implements `check`, `build`, `run`, and `capabilities`, including schema-valid JSON diagnostics. This is a partial M0/M1 implementation, not a complete safe-language implementation.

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

## Try Cairn

```powershell
.\build\cairn.exe capabilities --format json
.\build\cairn.exe check examples\arithmetic.crn --format json
.\build\cairn.exe build examples\arithmetic.crn -o build\arithmetic.exe
.\build\arithmetic.exe
$LASTEXITCODE  # 30
.\build\cairn.exe run examples\arithmetic.crn
.\build\cairn.exe run examples\overflow.crn --release
```

`run` returns the native program's exit status; 30 is the successful result of the arithmetic example, not a compiler failure. The overflow example emits `P0001` with its source location to stderr and aborts in both build modes. `check` performs syntax, name, and type analysis without launching the backend or executing source code. Its `ownership` check reports `unsupported`.

`build --release` uses LLVM `-O2`; ordinary builds use `-O0`. Both retain runtime safety checks. Native linking requires the configured host C toolchain. The Windows build records its SDK include and library paths so the resulting compiler also works from ordinary shells. Reconfigure after moving or replacing the SDK.

Build artifacts, LLVM IR, cache inputs, and metadata are under `.cairn/`. Add `--timings build/timings.json` to collect measured stage durations. `-o` chooses the executable location. The cache supports serial whole-source builds and validates artifact fingerprints. It does not yet provide package dependency or private-caller invalidation.

## Design and validation

The seven supplied design-package files are preserved byte-for-byte in [docs](docs/README.md), including the authoritative spec, prompt, unchanged conformance cases, diagnostic schema, and original package manifest. The original manifest describes the design handoff, not implementation status.

See [implementation status and decisions](docs/IMPLEMENTATION.md) for supported grammar, limitations, trusted runtime code, validation results, and the next task. The tests execute supported seeds and report later-stage seeds as unsupported, never as passed. The diagnostic validator checks every constraint used by the supplied schema without requiring Python packages.

Linux has a conditional build/driver path but has not been compiled or executed here. macOS and cross compilation are unsupported. Ownership, borrowing, structs, errors, collections, C interoperability, concurrency, and the standard library are not yet implemented.
