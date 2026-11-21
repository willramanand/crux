# Crux naming and toolchain separation update

> History: this update first named the language **Coval** (compiler `covalc`, project tool `coval`, sources `.coval`, `coval.toml`, `coval.lock`). [Crux_Rename_Update.md](Crux_Rename_Update.md) renamed it to Crux on 2026-11-17; the text below uses the current names. <!-- rename-crux:keep -->

Continue the existing language implementation. The language's selected name is now **Crux**, replacing Cairn. Preserve completed implementation, tests, and approved semantics. This is a naming and responsibility-boundary change, not authorization to restart the compiler.

Apply this update before `Crux_Package_Management_Agent_Update.md`. Together they supersede earlier instructions that present the compiler and project/package manager as one undifferentiated executable.

## 1. Names and provisional tool commands

| Component or artifact | Canonical name |
| --- | --- |
| Language and overall toolchain | Crux |
| Standalone compiler executable | `cruxc` |
| Project/package/build executable | `crux` |
| New source-file extension | `.cx` |
| Project manifest | `crux.toml` |
| Resolution lockfile | `crux.lock` |

The package manager has not been assigned a separate final brand. Use `crux` as its **provisional command name**, independently implemented from `cruxc`. A later package-tool brand can change without redesigning these boundaries. Do not invent an additional final brand during this task.

Use one repository and one cohesive toolchain installation initially. Separate executables do not require separate repositories, unrelated versioning, duplicated frontend implementations, or multiple installation procedures.

## 2. Responsibility boundaries

### Crux language

The language specification defines syntax, types, ownership, error behavior, cleanup, memory/data-race safety, and standard-library contracts. Package source resolution and native recipe execution are tooling concerns, not source-language features.

### `cruxc` compiler

The compiler owns parsing, module checking against explicitly supplied inputs/import maps, type/ownership checking, lowering, LLVM code generation, source-level incremental work, and structured diagnostics. Retain a usable direct invocation for local source compilation/checking without requiring a registry or project manifest.

Illustrative intended invocations:

```text
cruxc --check src/main.cx
cruxc src/main.cx --emit object
cruxc src/main.cx --emit llvm-ir
```

Audit the existing argument parser before selecting final flag spellings, preserve needed capabilities, and document the actual interface. The compiler must not fetch packages, resolve registry versions, or run native build recipes. A final link can be driven by explicit compiler arguments or a dedicated linker step; package resolution is not hidden inside it.

### `crux` project tool

The project tool owns manifest discovery, dependency resolution/acquisition, lockfiles, native build recipes, package-level build scheduling/artifact caches, and orchestration of compiler/linker invocations. It exposes the everyday workflow:

```text
crux new vortex-packer
crux add vortex_common --path ../vortex-common
crux fetch
crux check
crux build
crux build --release
crux run
crux test
crux fmt --check
```

Existing query/binding commands such as `capabilities`, `symbols`, `api`, `abi`, and `bind-c` should remain available through documented tool dispatch. Dispatching to a compiler or binding/formatting component must preserve the command's read-only/network/execution contract. Do not create duplicate checking implementations just to put commands under the new executable.

The project tool passes resolved module identities, explicit import paths, target configuration, output paths, native link inputs, and build options through a documented compiler interface. Use structured arguments/response files and versioned machine-readable outputs as appropriate. Never scrape human diagnostic prose as an internal protocol or build shell command strings from unquoted paths.

### Shared compiler services

Keep a reusable frontend/checker layer for the standalone compiler, language server, formatter where appropriate, and semantic query tools. Reuse existing internal modules; this is not a requirement to introduce a complicated plugin framework. Separate the project/dependency graph from the compiler's source/semantic graph and coordinate cache dependencies explicitly.

## 3. Naming migration

First inspect repository instructions, current executable roles, tests, configuration, and local changes. Make a short inventory of affected surfaces and preserve unrelated edits.

Update project-owned current documentation, executable/build target names, help/version output, installer/package metadata, templates, fixtures, source discovery, CI invocations, scripts, editor associations, generated examples, and internal namespaces where appropriate. Use Crux language terminology consistently. Rename new source examples/templates to `.cx` and projects to `crux.toml`/`crux.lock`.

Do not perform an indiscriminate substring replacement across third-party code, unrelated projects, historical records, external package identities, credentials, or working remote URLs. Existing source filenames and released/public C symbols are compatibility surfaces. Migrate owned draft fixtures consistently; preserve any externally consumed symbol contract or provide a deliberate documented compatibility route rather than changing it accidentally.

For existing projects, implement a small explicit migration from `cairn.toml`, `cairn.lock`, and `.crn` files where those artifacts actually exist. Preserve manifest settings and locked dependency identities. If both old/new manifests or duplicate migrated sources are present, diagnose the conflict rather than arbitrarily selecting one. Temporary legacy command/file support may aid migration, but must be documented and distinguish the old compiler versus project-tool invocation. Do not silently maintain two competing project formats forever.

Update diagnostic/schema identifiers and documentation references only where required. Stable diagnostic codes and language behavior remain unchanged. Protocol shape changes require their own schema/version treatment; a branding change alone is not a reason to invent new fields or reinterpret old ones. Recalculate content hashes and fixture source spans when actual source bytes change.

Invalidate genuinely incompatible tool/cache entries through versioned keys. Do not wipe unrelated user caches or regenerate lock selections as a side effect of branding. Keep user checkout locations and remote repository references functional; local renaming does not imply that remote hosting has already changed.

## 4. Preserve all approved design decisions

- `name: Type`, contextual struct initialization, explicit optional `?`, and typed errors with `fails`/`try`.
- `struct Type: Interface` conformance with ordinary `fn Type.method(...)` definitions; no Rust-style implementation blocks.
- Explicit `move` for existing noncopyable values; fresh temporaries transfer directly. The implicit-move proposal was not adopted.
- Checked safety semantics in release builds, explicit unsafe boundaries, deterministic cleanup, and the staged concurrency model.
- Bidirectional C ABI, foreign storage/enums/aliases/unions/callback rules, and explicit cached binding generation.
- Competitive native runtime performance against equivalent optimized C/C++/Rust, plus independently measured fast development compilation.
- First-class cross-platform development and the existing staged implementation plan.

The language/compiler/project-tool split does not change those contracts or require immediate self-hosting. Keep the current bootstrap implementation language and backend integration unless an independent implementation reason justifies a change.

## 5. Verification and handoff

Build and run `cruxc` and `crux` as distinct executables. Verify a direct compiler check/compile, a project-tool build invoking the compiler, machine-readable diagnostics, source/template discovery, migrated manifest/lockfile behavior, and relevant C ABI regression cases. Paths with spaces must work. Queries/checking must not acquire networking or recipe execution merely because they are dispatched through `crux`.

Ensure the compiler remains usable without the package manager performing hidden preparation, while the project tool provides the convenient normal workflow. Report what is implemented versus reserved, compatibility aliases retained, tests actually executed, platform checks unavailable, and any intentional compatibility changes. Complete the first working separation rather than stopping at renamed help text or a roadmap.
