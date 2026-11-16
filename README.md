# Cairn

A C++20 compiler prototype for the [Cairn language design](docs/Cairn_Language_Spec_v0.md), using LLVM/Clang 23 for native object generation and linking. Tested host pins: Windows 23.1.1; Ubuntu 23.1.6.

The effective design contract is the specification, including the approved performance requirements, plus the normative [C interoperability addendum, draft 0.2](docs/Cairn_C_Interop_Addendum.md) and [syntax addendum, draft 0.3](docs/Cairn_Syntax_Addendum.md). The [C agent update](docs/Cairn_C_Interop_Agent_Update.md), syntax addendum section 6, and [performance update](docs/Cairn_Performance_Agent_Update.md) supplement the original implementation prompt. The expanded C and interface surfaces are planned, not yet implemented.

The current executable slice supports local module imports and aliases, module privacy, integer, boolean and floating-point functions, pointer-width integers, value structs with checked initialization, unique owning allocations, custom destructors and deferred calls, tagged optional values with `??` and `if let`, checked reference loans and native methods, tagged enums with exhaustive matching, typed results and `try` propagation, local bindings, scalar constants, branches, loops, checked integer arithmetic, and checked numeric casts. It implements `check`, `build`, `run`, and `capabilities`, including schema-valid JSON diagnostics. This is a partial M0/M1/M2 implementation, not a complete safe-language implementation.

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

## C++ quality checks

The project uses LLVM-based formatting with four-space indentation, 100-column lines, attached braces, explicit control-flow braces, and sorted includes. `.clang-tidy` enables compiler diagnostics, static analysis, practical bug checks, performance checks, and a small set of modernization/readability checks. Selected low-signal checks and a confirmed MSVC bitmask-enum false positive are excluded; enabled findings fail the gate.

After configuring the compiler:

```powershell
.\scripts\check-cpp.ps1 -FixFormat
cmake --build build --target quality
git config --local core.hooksPath .githooks
```

On Ubuntu, `bash scripts/setup-linux-quality.sh` downloads/extracts tools matching the installed Clang 23 package into ignored `build-linux-tools/` without changing global packages. Then run `python3 scripts/check_cpp.py --build-dir build-linux`. CMake also exposes separate `format-check` and `tidy` targets. Tool paths can be overridden with `--clang-format` and `--clang-tidy`.

The installed pre-push hook runs checks without changing files and requires the checked source/configuration to match the commit. Configure `core.hooksPath` in each new clone to enable it there. Generated build headers and attached design documents are excluded from source formatting.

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
.\build\cairn.exe run examples\structs.crn  # returns 42
.\build\cairn.exe run examples\optionals.crn  # returns 42
.\build\cairn.exe run examples\references.crn  # returns 42
.\build\cairn.exe run examples\ownership.crn --trace-resources  # returns 42
.\build\cairn.exe run examples\cleanup.crn --trace-resources  # returns 42
.\build\cairn.exe run examples\enums.crn  # returns 42
.\build\cairn.exe run examples\aggregate-results.crn  # returns 42
.\build\cairn.exe run examples\overflow.crn --release
```

`run` returns the native program's exit status; 30 is the successful result of the arithmetic example, not a compiler failure. The overflow example emits `P0001` with its source location to stderr and aborts in both build modes. `check` performs syntax, name, and type analysis without launching the backend or executing source code. Its `ownership` stage checks the accepted scalar/value/reference/owner subset and reports `passed` only after loan/move analysis. Destructors and deferred captures participate in the checked cleanup sequence.

`build --release` uses LLVM `-O2`; ordinary builds use `-O0`. Both retain runtime safety checks. Native linking requires the configured host C toolchain. The Windows build records its SDK include and library paths so the resulting compiler also works from ordinary shells. Reconfigure after moving or replacing the SDK.

Build artifacts, LLVM IR, cache inputs, and metadata are under `.cairn/`. Add `--timings build/timings.json` to collect measured stage durations. `-o` chooses the executable location. The cache validates every loaded module and output artifact. Any source edit rebuilds the graph's shared object; selective caller reuse and package resolution are not implemented.

The fixed runtime object can now survive source edits after its context, object bytes and recorded transitive headers validate. Linux builds select an installed LLD matching the pinned LLVM version when available. [Performance status and reproduction commands](docs/PERFORMANCE.md) cover two executed native workloads, ordinary and checked C/C++/Rust baselines, build timings, raw samples and remaining gaps. Runtime parity and fast compilation are independent targets; current kernel results do not establish full-language parity.

`import demo.math as numbers;` loads `demo/math.crn` relative to the entry file's directory. Override that directory with `--module-root DIRECTORY`. The loaded file must declare `module demo.math;`. Calls and constants use the alias (`numbers.twice(20)`, `numbers.offset`); declarations are private unless marked `public`. Only direct imports are visible. Cyclic imports are explicitly unsupported. Diagnostics and runtime panics name the originating source file.

## Design and validation

The supplied design package is preserved byte-for-byte, with the original specification archived at [docs/original/Cairn_Language_Spec_v0.md](docs/original/Cairn_Language_Spec_v0.md). The active spec includes the authorized performance amendment. Original and amended hashes are checked separately; the original manifest describes the design handoff, not implementation status.

The C, syntax and performance additions are preserved byte-for-byte in a combined [integrity/precedence manifest](docs/design_extensions_manifest.json). The 35 [C interoperability cases](docs/c_interop_cases.json) and 21 [syntax adjustment cases](docs/syntax_adjustment_cases.json) supplement the original 26 cases. The M1/M2 syntax cases run natively or check their specified move diagnostics; interface cases and the full C extension remain explicitly unsupported. Rejection checks do not validate their intended ABI or dispatch behavior.

See [implementation status and decisions](docs/IMPLEMENTATION.md) for supported grammar, limitations, trusted runtime code, validation results, and the next task. The tests execute supported seeds and report later-stage seeds as unsupported, never as passed. The diagnostic validator checks every constraint used by the supplied schema without requiring Python packages.

Windows x64 and Ubuntu Linux x64 have native compilation and execution tests in Debug and Release compiler configurations. Value structs, reference loans, native methods, floating-point and pointer-width scalars, and optional `inline`/`noinline` hints are implemented. macOS, cross compilation, interfaces, errors, collections, C interoperability, concurrency, and the standard library remain unsupported.

Value structs may contain scalars, other structs, owning handles and their optionals. An aggregate copies implicitly only when all fields copy and it has no custom destructor. Both `Player { health: 100 }` and contextually typed `{ health: 100 }` initializers check every field exactly once, in written evaluation order. Fields are private to their defining module unless marked `public`; mutable field access requires a `var` binding or parameter. Functions can pass and return these values, and copies are independent. Native struct layout remains an implementation detail; C layout is a later feature.

Optional scalars, structs, references and owners use `T?`. A contextual payload initializes a present value (`let score: i32? = 42;`); `null` requires an expected optional type. `value ?? fallback` evaluates the fallback only when absent, and `if let payload = value { ... }` binds only in its successful branch. Copyable payloads copy; an existing noncopyable optional requires `move value`. `== null`/`!= null` test presence. Explicit `(T?)?` grouping preserves nested presence; repeated unparenthesized `T??` suffixes are rejected. There is no implicit unwrap or integer truthiness. Optional-to-optional widening, optional constants, general optional equality and `match` remain unsupported. `&T?` and `&(T?)` have distinct checked meanings; `own T?` and `own (T?)` also remain distinct types.

Functions can accept non-escaping `&T` and `&mut T`. The checker tracks last uses, aliases, exclusive reborrows, disjoint fields, moves, branches and loop backedges. Shared references copy; existing exclusive references require `move` when transferred, with temporary reborrowing for calls. User functions cannot return references or store them in fields/globals, including through optionals. Conservative joins, nested reference-containing storage and cyclic loop-carried reborrows may report `E0902` rather than being accepted. This is a prototype borrow checker, not complete v0 ownership conformance.

Methods are ordinary `fn Counter.get(self: &Counter)` / `fn Counter.add(self: &mut Counter, amount: i32)` definitions in the type's defining module. `counter.add(2)` borrows the receiver according to its signature; other arguments use explicit borrowing. Factories without `self` use `Counter.create(...)`. Imported methods respect visibility, and field/method names cannot collide. Interface conformances remain unsupported.

`new Item { ... }` allocates a uniquely owned struct. Existing owners and structs containing them transfer with explicit `move`; fresh results transfer directly. Cleanup releases locals/parameters on scope exits, returns, `break` and `continue`, and destroys fields in reverse declaration order. Assignment evaluates its RHS before destroying the replaced value. Owner payload mutation requires a mutable binding or exclusive reference. Typed `&owner`/`&mut owner` can borrow its payload; `&(own Item)` borrows the handle itself. Partial moves and retained loans into owning temporaries are conservatively unsupported.

The default allocator is the host CRT `malloc`/`free`; allocation failure aborts with `P0005`. `--trace-resources` enables developer-only allocation/free IDs and aggregate cleanup events on stderr, with a separate cache key. Ordinary builds produce no resource trace. User allocator selection, fallible allocation and panic unwinding remain future work.

The owning-allocation checkpoint has passed Windows Debug/Release verification. Its Linux rerun is pending a WSL environment failure; the last completed Linux checkpoint is 0.2.4. Exact results are in [the validation record](docs/validation/native-ownership.json).

`drop fn Resource(self: &mut Resource) { ... }` defines one destructor in the type's module. Its body runs before automatic reverse field cleanup. Such values are noncopyable, including when held on the stack. Destructors cannot replace themselves, including through helpers; bounded call-effect summaries enforce this through aliases and recursive calls. Invalid destructor effects report `E0210`.

`defer call(...);` evaluates its receiver and arguments at registration and invokes the call on block exit, return, break or continue. Owned captures transfer explicitly; borrowed captures keep their loans until execution. Locals and deferred calls share one reverse-registration sequence. Assignment rearms a local's original declaration cleanup slot. Deferred nonvoid return values are destroyed immediately after the deferred call. Retaining a loan into an owning temporary still requires an explicit binding.

The custom-destructor/defer checkpoint passes all 63 Windows compiler test groups in Debug and Release, plus the native type test and C++ quality checks. Linux verification is still pending WSL recovery. See [the cleanup validation record](docs/validation/native-cleanup.json).

Enums support fieldless variants and named payloads: `enum Event { quit, resize { width: i32, height: i32 }, }`. Construct with `Event.resize { width: 20, height: 22 }` or a contextually typed `.resize { ... }`. `match event { .quit => 0, .resize { width, height } => width + height, }` is exhaustive and evaluates the scrutinee once. Payload bindings are immutable values; consuming a noncopyable enum requires `move event`. Ignored owned fields are still cleaned up. Statement matches also support block arms with return, break, continue, and defer.

Enum payload fields follow module privacy and can be marked `public`. Enum layout is an internal tagged representation, independent of C layout. Borrowed enum matching, enum methods/destructors, block arms in value-producing matches and optional matching remain unfinished. This enum checkpoint is progress toward M2, not complete M2 conformance.

The enum/match checkpoint passes all 71 Windows test groups in Debug and Release, plus the native type/storage test and C++ quality checks. It also fixes a host-wide-constant alignment crash exposed by the optimized compiler. Linux verification remains pending. See [the enum validation record](docs/validation/native-enums.json).

`fn read(): i32 fails Error` returns `Result<i32,Error>`. Return `ok(value)` or `err(error)`; void success uses `ok()`. `try read()` evaluates once, yields the success payload, or returns the same error type after normal cleanup. Match with `ok(value)` / `err(error)` arms. Results must be handled, transferred, returned or explicitly discarded with `discard expression;`; unused results report `E0301`, incompatible propagation reports `E0302`. Existing noncopyable payloads/results require explicit `move`.

Error propagation cleans completed initializer fields in reverse written order; an incomplete outer destructor never runs. It also releases prepared call arguments and incomplete defer captures. Result locals, parameters and returns support owning/optional payloads. Results stored in struct/enum fields, owning handles or references remain conservatively unsupported until handling obligations can be tracked through those projections. See [the runnable result example](examples/results.crn).

The Result checkpoint passes all 80 compiler test groups plus the native type/storage test on Windows and Linux in Debug and Release, with the expected platform skips. C++ formatting and clang-tidy pass on both hosts. WSL recovered without restarting Ubuntu. Exact results and fingerprints are in [the Result validation record](docs/validation/native-results.json).

Results can also contain other results, and `Result<T,E>?` is a supported optional value. Handle each active layer with `match`, `try`, `if let`, a checked callee or explicit `discard`. Proven-empty optionals have no pending result to handle. Ignoring an inner result with `_` does not handle it; bind and handle it, or explicitly discard the containing value. The [nested-result example](examples/nested-results.crn) combines an outer fallible operation with an optional inner result.

The nested-result checkpoint passes all 86 test groups plus native type/storage tests in Windows/Linux Debug and Release, with the expected platform skips. It also fixes lost owner-move information in short-circuit expressions. See [the validation record](docs/validation/native-nested-results.json) for results and fingerprints.
