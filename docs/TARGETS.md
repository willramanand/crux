# Configured targets and conditional source

The shared frontend target model is used by `cruxc`, `crux` and the data intended for the future language server. It records OS, architecture, ABI, environment, LLVM triple, pointer bits and family membership. Target selection describes compilation inputs; it does not claim SDK availability, C ABI conformance or runtime validation.

| Profile | OS | Architecture | ABI | Environment | Pointer bits |
| --- | --- | --- | --- | --- | --- |
| `windows-x64` | `windows` | `x86_64` | `msvc` | `msvc` | 64 |
| `windows-arm64` | `windows` | `aarch64` | `msvc` | `msvc` | 64 |
| `linux-x64` | `linux` | `x86_64` | `sysv` | `gnu` | 64 |
| `linux-arm64` | `linux` | `aarch64` | `aapcs64` | `gnu` | 64 |
| `macos-x64` | `macos` | `x86_64` | `darwin` | `darwin` | 64 |
| `macos-arm64` | `macos` | `aarch64` | `darwin` | `darwin` | 64 |

Architecture values use `aarch64` even where the profile alias uses `arm64`. OS names never encode pointer width; `win32`/`win64` are not OS identifiers. Additional/32-bit, musl, freestanding and deployment/SDK profiles are not implemented. Darwin profile descriptions are available for checking; they do not supply an SDK/deployment configuration.

`posix` membership is Linux and macOS. `windows` family membership is Windows/MSVC for either architecture. POSIX is a platform profile, not an OS or a promise of identical native APIs, errno values, filesystem semantics, link behavior or atomicity. Linux-only facilities must not be selected solely from `family("posix")`. Windows-targeted code remains Windows code when the host shell has POSIX-like facilities.

## Built-in conditions

```c
@target::os("windows")
@target::arch("x86_64")
fn operation() {}

@target::family("posix")
import platform::posix as backend;
```

Conditions take one compile-time string literal. String escapes decode before value validation; formatting preserves their original spelling. Stacked predicates combine with AND, in any order.

| Predicate | Values | True on |
| --- | --- | --- |
| `os` | `windows` `linux` `macos` `none` `uefi` | the profile OS |
| `arch` | `x86_64` `aarch64` `riscv64` | the profile architecture |
| `family` | `posix` `windows` `freestanding` | the family membership above |
| `abi` | `msvc` `sysv` `aapcs64` `darwin` `efiapi` | the ABI column |
| `env` | `msvc` `gnu` `darwin` `none` | the environment column |
| `endian` | `little` `big` | `little` on every profile |
| `pointer_width` | `16` `32` `64` | the pointer bits column |
| `feature` | a feature name (`avx2`, `sse4.2`, `neon`) | the CPU's static set after `--cpu` / `--target-feature` (root manifest `[target.<alias>] cpu` / `features`); default `x86-64` = SSE2 baseline; unknown names false |
| `any(..)` `all(..)` `not(..)` | nested predicates | or / and / not; `any` / `all` take at least one, `not` exactly one |
| `build::profile(p)` `build::feature(f)` | names | build predicates (`@build::` alone, qualified inside combinators) |

Values no profile has yet (`none`, `uefi`, `riscv64`, `freestanding`, `efiapi`, `big`, `16`, `32`) are valid and evaluate false. Repeated terms remain AND terms; contradictory valid terms select no definition. There is no overload or precedence rule for overlapping active alternatives.

Conditions written before `module` gate the whole module (D1030): inactive, the module is parsed and then emptied (no declarations, no imports opened), so `crux test` on another OS skips a `@target::os("windows") module win32_window;` file.

Imports, ordinary/member functions, structs, enums, constants and global-declaration syntax retain conditions in the shared parsed representation. All source in a loaded module is lexed/parsed, including inactive declarations. Selection then removes inactive declarations before import traversal, names, types, borrowing, interfaces and lowering. Missing SDK modules behind inactive imports are not opened. Syntax/unsupported-parser errors and invalid annotations still diagnose inside inactive code. General annotations/reflection/derivation remain unsupported.

Active mutable/nonconstant global storage remains unsupported; an inactive global can be parsed and excluded, while a selected one reports E0901. This does not introduce global constructors, unchecked mutable globals, general text expressions, generic declarations or foreign bindings. Block statements, variants of closed enums and match arms take conditions too (H5.4); conditions on fields, `let` statements or expressions are not supported attachment forms (E0122).

E0120 reports unknown target predicates, E0121 invalid values, E0122 invalid attachment/nonliteral arguments, and E0123 overlapping active definitions/aliases with a related origin. Ordinary unannotated duplicate declarations retain their existing diagnostics. Unsupported profiles/native build routes use E0901 (compiler) or PKG0901 (project tool). Parser-unsupported forms are not silently accepted because their condition is false.

## Commands and host separation

```text
cruxc check main.cx --target macos-arm64 --format json
crux check --target linux-arm64 --offline --locked
cruxc capabilities --target windows-arm64
crux capabilities --target macos-arm64
```

The compiler and project tool both use the configured profile for checking and pass it through prepared source plans/CLI inputs. No LLVM generation, native recipe or target-program execution occurs in checking. Native build/run/test currently require a matching validated Windows/Linux x64 host toolchain; nonhost builds fail explicitly instead of invoking host code generation. Profile recognition and cross-target checking are not cross-compilation or native execution support.

Capabilities expose the selected `target_model` and distinguish analysis-only profiles from native routes. Build metadata includes that model and per-module inactive byte spans; the frontend retains those spans for future editor analysis. LLVM IR declares the same triple passed to Clang/linking, and target identity participates in compiler input/cache keys. Native dependency recipes/bindings are still unsupported, not silently prepared. Prepared package graph/root/lock validation remains in force independently of skipping inactive imports.

The formatter preserves every target annotation and alternative without selecting for its host. The language server and editor packages are not implemented yet; configured-target invalidation and inactive-code presentation remain required work.

## Lightweight selector validation

The compiler suite generates small fixtures with incompatible selected signatures/types, checks each configured profile, and asserts exact success or diagnostic results. That detects accidental host selection without cross SDKs, linkers or target execution. Run just these groups against an existing build:

```powershell
python tests/test_compiler.py build/cruxc.exe build/target-validation -k target
python tests/test_project.py build/crux.exe build/cruxc.exe build/target-project-validation -k target
```

On Linux use the executable paths under `build-linux` without `.exe`. The selected host programs also execute at O0/O2; metadata tests compare emitted LLVM triples and inactive source spans. This validates selection behavior, conditional aliases, inactive dependencies, syntax/annotation errors, overlap diagnostics and configured-target forwarding. macOS/ARM64 checks remain analysis-only; none of these fixtures certify a filesystem backend.

## First filesystem milestone remains required

`docs/archive/spec/Crux_Target_Platform_Requirements.md` records the user amendment, including the first small real public filesystem operation. There is no public filesystem API/backend or standard-library source tree at this stage. Target fixtures and native selector programs are not filesystem conformance. Before implementing the operation, settle its public signature, portable behavior, native error mappings, cleanup/partial/concurrency semantics and controlled fault cases. Test the public Crux API on Windows/Linux before claiming those backends supported; macOS and other architectures remain unvalidated. The broader byte-read contract and short/mid-operation failure tests stay mandatory when read operations are introduced.

The user's follow-up prioritizes strings/encoding first. `STANDARD_LIBRARY.md` records UTF-8 literals/views and explicit owned strings before filesystem integration, plus preimplementation contracts for portable errors, a small metadata operation and later byte reads. These contracts are not implemented API/conformance claims.
