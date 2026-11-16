# Coval package and native dependency management update

Continue the existing Coval implementation. Preserve completed work and the current compiler milestone. Apply `Coval_Rename_and_Toolchain_Update.md` first, then read the current specification and approved C-interoperability, syntax/ownership, and performance updates. This prompt replaces the earlier Cairn package-management update and incorporates the compiler/project-tool split.

The goal is a Cargo-like everyday workflow with first-class Coval and native C dependencies. Application authors should not need to write CMake, assemble include/library paths manually, or manage separate build systems for common dependencies. Package maintainers may integrate upstream native build systems behind explicit, reusable recipes.

Update the authoritative package/tooling specification now, then implement a small working slice behind the separated project tool. Do not interrupt the compiler core to build a public registry service or a general-purpose build-system replacement. Migrate existing Cairn project formats deliberately as described in the naming update; do not leave renamed lockfiles with silently changed resolutions.

## 0. Compiler and project-tool boundary

Implement package management and build orchestration in `coval`, not inside `covalc`. The compiler performs source/type/ownership checking and code generation from explicitly resolved inputs. It has no package-networking or native-recipe responsibility. The project tool constructs the dependency graph, prepares native inputs, invokes the compiler/linker through a documented interface, and handles package/native artifact caches.

Preserve compiler-owned semantic/incremental caches and shared frontend services rather than duplicating them in the package manager. Commands such as `coval check`, semantic queries, formatting, and explicit binding generation may dispatch to their appropriate components. Dispatch does not weaken their execution/network rules. Both executables ship together; users should not have to assemble the toolchain manually.

## 1. One package model and one everyday project CLI

Use `coval.toml` for declarations, `coval.lock` for resolved dependency state, and `.coval` for new sources. `coval` is the provisional project/package/build tool command; `covalc` is the separate standalone compiler. No independent package-tool brand has been selected. The intended everyday workflow is:

```text
coval new vortex-packer
coval add vortex_common --path ../vortex-common
coval build
coval run
coval test
```

Later, adding a maintained native wrapper package should be as simple as `coval add zlib`. This is a desired capability, not a claim that a zlib package or public registry already exists.

An illustrative initial manifest is:

```toml
[package]
name = "vortex-packer"
version = "0.1.0"

[dependencies]
vortex_common = { path = "../vortex-common" }
compression = { path = "../coval-zlib" }
```

Dependency keys are explicit source import aliases; do not silently introduce ambiguous package-name-to-identifier conversions. A package can contain Coval modules, native sources/recipes, bindings, or a reviewed wrapper around them. Raw imported functions remain unsafe unless a sound wrapper establishes their contracts.

Support workspace/local-path dependencies first. Add pinned Git sources next, resolving branches/tags to commits in the lockfile. Registry resolution can follow using the same package identity/source model. Do not make remote registry infrastructure a prerequisite for local programs.

## 2. Exact command and network behavior

- `add` updates declared dependencies and resolves/fetches them when needed. Adding a local package must not require network access.
- `fetch` obtains and verifies declared dependency sources/artifacts and resolution metadata; it does not compile packages or execute native recipes.
- Normal `build` may resolve/fetch missing declared dependencies, prepare bindings, and execute declared build steps. Reuse existing locked selections unless an explicit dependency change requires resolution; do not upgrade versions on every build.
- `run` and `test` perform required builds under the same dependency policy, then execute the explicitly requested programs/tests.
- `check`, API/symbol queries, and formatting checks do not fetch, run project code, or execute native build recipes. They consume local sources and already prepared bindings/interfaces. Missing dependencies or generated artifacts produce an actionable error naming the explicit preparation command.
- `--locked` rejects a missing/stale lockfile or a resolution change instead of modifying the lockfile. It may download an already locked artifact unless offline mode is also requested.
- `--offline` performs no network access and fails clearly when required sources/metadata/artifacts are absent. Combining it with `--locked` is the reproducible no-resolution-update mode.

This explicitly clarifies earlier wording about dependency fetching: normal builds may prepare declared dependencies; read-only checking remains non-executing and no-fetch. Distinguish dependency resolution, source acquisition, binding generation, native compilation, linking, and execution in logs and machine-readable status.

## 3. Native dependency routes

Implement a declarative native recipe for straightforward C source builds. It records sources, headers/include directories, definitions, language standard, target constraints, link inputs, and public requirements. The integrated driver invokes an explicitly selected C toolchain and linker; it must not assume embedding LLVM automatically provides a complete C compiler or platform SDK.

Preserve architectural support for these additional routes:

1. Maintained adapters for upstream CMake/Meson/configure projects, with explicit tools, inputs, outputs, and options.
2. Verified prebuilt or cached artifacts that match the target/configuration and provenance requirements.
3. An explicitly selected system-library provider, including discovery/version requirements.

Do not silently switch between bundled and system installations depending on the developer's machine. Do not rewrite every upstream project into a Coval-specific source list. A maintained package handles integration once so applications can consume it normally.

Ordinary Coval packages remain declarative; arbitrary dependency hooks are not enabled by default. A native build adapter explicitly executes upstream build definitions and is not treated as a harmless read-only fetch. Declare its tool/dependency inputs and control its environment. Upstream nested downloads must be resolved/pinned through the package graph rather than silently bypassing the lockfile. Do not claim hermetic or sandboxed execution unless that isolation is actually enforced.

Native recipes may wrap C++ implementations behind a C ABI when needed. The C ABI does not remove internal toolchain/runtime compatibility requirements. Track those requirements instead of treating any library with matching symbol names as interchangeable.

## 4. Reproducibility, identity, and native conflicts

The lockfile records immutable source selections, checksums where applicable, package/recipe identities, transitive selections, and relevant resolution configuration. Manifest requirements and locked selections are different concepts. Record native feature/linkage choices and their resolved sources.

Local/path dependencies remain editable. Their source changes invalidate build caches; they do not require rewriting the resolution lock on every function-body edit. `--locked` freezes dependency resolution, not a developer's working files. Lockfile paths should be portable relative identities where possible, not one machine's absolute home directory.

Distinguish build-host tools from target libraries. Build a code generator for the machine that executes it, and its output/native libraries for the selected target. Cross-compilation must not attempt to execute a target executable as a host build tool.

Assign native libraries a declared linkage/ABI identity. Detect incompatible transitive selections for the same native identity before linking. Different Coval wrapper names do not make duplicate incompatible copies of a native library safe. Report both dependency paths and the conflicting requirements; do not silently choose a version or insert unverified symbol-renaming tricks. Keep the initial version policy simple and documented.

Platform SDKs, system runtimes, and necessary external toolchains may still be prerequisites. Detect missing requirements before expensive builds, identify the selected provider, and explain the target-specific remedy. Do not advertise universal cross-compilation merely because a target is recognized.

## 5. Cache native builds and generated bindings

Cache verified downloads, resolved metadata, generated C bindings, native objects/libraries, and Coval interfaces/objects separately. Keys include applicable source/header hashes, transitive dependencies, recipe/generator versions, compiler/linker versions, precise target ABI/CPU features, build flags, definitions, linkage/PIC, and runtime/CRT choices. Track public/private native link requirements and ordering in the dependency graph.

Use the explicit Clang-based binding model from the C addendum. A package can supply generated bindings or a declared binding-generation step, with toolchain/target provenance. Required header/configuration changes invalidate bindings; an ordinary unrelated Coval source edit must not reparse an unchanged foreign SDK.

Use prebuilt/binary cache entries only when identity, configuration, and provenance match. If no entry exists, build from declared sources when supported; do not silently fall back to an arbitrary globally installed library. Keep offline behavior and cache miss diagnostics precise.

Preserve fast development builds. A no-op build should not re-resolve the graph, refetch sources, rerun native configuration, or regenerate unchanged bindings. Record actual timings rather than claiming performance from the presence of a cache directory.

## 6. Small first implementation

After the current compiler milestone is secure, implement:

1. Manifest parsing, local/path package identities, and deterministic dependency graph validation, including cycles and import-alias errors.
2. A versioned lockfile with explicit locked/offline behavior appropriate to implemented sources.
3. Two local Coval packages compiling and linking through the normal CLI.
4. One package compiling a small declared C source library, exposing its bindings, and linking it into a Coval executable. Avoid special-casing one library name in the compiler.
5. Correct reuse/invalidation for an unchanged build, a Coval source edit, a C source/header edit, and changed target/defines.

Use this with the Vortex asset packer as capabilities arrive. Pinned Git, maintained upstream-build adapters, workspaces beyond the minimal local model, prebuilt distribution, a registry, and publishing commands can be staged afterward. Report unsupported sources/routes through capabilities; do not generate placeholder packages or claim a registry exists.

If C ABI execution or the required compiler feature is not yet available, complete independent manifest/graph/cache work and mark the integration test unsupported. Do not weaken ownership, skip required safety checks, or change runtime semantics to make packaging demonstrations succeed.

## 7. Acceptance and handoff

Add meaningful tests for local dependency builds, offline operation, locked resolution failures, dependency cycles, aliases, missing sources/tools, native linking, target/host separation, native conflicts, and cache invalidation. Execute a real Coval-to-C call once available. Re-run existing compiler/C ABI tests affected by driver changes.

Validate machine-readable diagnostics and dependency/build plans. Expose package identity, resolved source, provider, target configuration, and unsupported states clearly enough for humans and agents to diagnose failures without reading opaque build-system logs. Avoid displaying credentials from source URLs or environment settings.

Update the specification and implement the first missing achievable slice; do not stop at a roadmap. At handoff, report implemented commands/source kinds, tests actually run, skipped checks with reasons, measured no-op/edit build behavior, and the next concrete task. No public registry, universal native compatibility, or sandbox guarantee should be claimed without implementation evidence.

All approved language syntax, explicit ownership, memory/data-race safety, C ABI, portability, and runtime performance requirements remain in force.
