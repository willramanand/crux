# Coval handoff

Prepared 16 November 2026 at the user's request to find a stopping point. Compiler/library development is stopping here; the goal is paused after saving this handoff. Full v0 and the original compiler milestones are not complete.

## Stopping point

- Checkout: `C:\repos\cairn`, branch `main`.
- Private remote: [willramanand/coval](https://github.com/willramanand/coval). The repository name, description and origin have already been corrected; the local directory retains its old name.
- Verified code baseline: `27b8629628a371aa9eca6cc84fdaa483244a5758`, version `0.3.7-prototype`.
- Previous target checkpoint: `1b3e9c08a900083bd710513a1d81763ed6587595`, version `0.3.6-prototype`.
- The handoff commit adds this document and ignores nested project `.coval` caches. It does not change the verified compiler code.
- The unfinished `0.3.8` text prototype is saved in a local Git stash, not merged or pushed. Generated example caches remain ignored on disk.

Windows Debug was rebuilt after removing the prototype. The six focused CTests covering parser, UTF-8 core/oracle, target model, runtime cache and formatter passed again. Windows Debug/Release and WSL Linux Debug/Release compiler executables report `0.3.7-prototype`. Do not use a cached `examples/text/.coval` executable as evidence of the current source: it belongs to the saved prototype.

## Latest user decisions: preserve these priorities

1. **Runtime encoding belongs in Coval standard-library source.** The native UTF-8 helper already pushed is for the C++ compiler's source validation and literal escapes. Do not turn that into the standard library's runtime encoding implementation. Write runtime UTF-8 validation, scalar iteration, encoding and text policy in Coval. Keep native support limited to the necessary audited allocation, storage/view mechanics and platform bridges. The uncommitted prototype had gone too far toward native runtime encoding; correct it before publishing that work.
2. **After the bounded text slice, make LSP/Zed/VS Code the next main focus**, ahead of filesystem implementation. The user explicitly wants substantial work making both editors pleasant to use. Do not keep expanding text, collections or compiler features indefinitely before starting it.
3. The first editor gate is actual comfortable editing of a representative standard-library module in **both** editors: highlighting, shared formatting, diagnostics, hover, navigation and useful completion, with responsive unsaved/incomplete-document handling, cancellation and protection against stale diagnostics.
4. Continue compiler development alongside tooling. Full LSP coverage is not a prerequisite for other progress. Formatter and LSP stay in C++ initially and reuse frontend infrastructure; thin editor integrations use the required editor technologies. Eventual Coval migration is backlog work, formatter first.
5. Filesystem contracts and real-backend conformance remain required after the text/editor priorities. Target fixtures alone do not satisfy the first filesystem milestone.
6. Keep explicit moves, unique ownership, deterministic cleanup, `pub` visibility/private defaults, exact explicit imports and symbol identity. General annotations/generation and closures remain deferred. Built-in `@target` selection is the separately approved exception.

## What is actually implemented

The compiler is a substantial but incomplete M0/M1/M2 C++20 implementation: checked scalar types/operations, modules/privacy, explicit symbol/module imports and aliases, structs, ownership/moves, reference loans, input-dependent returned borrows with `from`, cleanup/destructors/defer, optionals, enums/borrowed matching and by-value Result-carried references. See `docs/IMPLEMENTATION.md` for exact conservative restrictions.

`coval fmt` is implemented using shared lexer/parser/trivia/layout APIs, with file/stdin/check modes, strict configuration discovery, preservation checks, deterministic/idempotent output and safe refusal. See `docs/FORMATTING.md`.

Target selection uses one model across compiler/project tooling: OS, architecture, ABI/environment, LLVM triple and platform families. `@target::os`, `arch` and `family` support stacked AND conditions and conditional imports/declarations. Inactive code parses, then is excluded before resolution/checking/lowering; overlaps diagnose without precedence. Six profiles support checking; native execution is validated on Windows/Linux x64. See `docs/TARGETS.md`.

`src/utf8.h` is an allocation-free C-compatible scalar codec used by the native compiler's source validation and Unicode-escape processing. This does **not** mean public runtime `String`, `StringView` or standard-library encoding has been delivered.

**Not yet implemented on main:** public text APIs, a standard-library source package, general generics/collections/slices, LSP, Zed/VS Code extensions, filesystem APIs/backends, complete C interoperability, full ownership conformance, macOS/ARM64 runtime validation and whole-toolchain sanitizer acceptance.

## Saved text prototype

Local stash identifier:

```text
659cf830860a62874c3042baff7de083be069f0c
WIP text prototype before Coval encoding rework and LSP handoff
```

Inspect or restore without dropping the recovery copy:

```powershell
git stash show --stat --include-untracked 659cf830860a62874c3042baff7de083be069f0c
git stash apply 659cf830860a62874c3042baff7de083be069f0c
```

This stash is **local only**. A fresh remote clone will have the verified baseline and handoff, but not this prototype. Keep the stash until its useful changes are deliberately integrated or superseded. Applying it also restores in-development documentation; reconcile it with the user priorities above.

It contains:

- A candidate transparent `type Name = Type;` implementation, import/visibility/target support and interface fingerprints. This needs authoritative syntax/contracts and proper positive/negative tests before adoption.
- Literal expressions, compiler-known text view/storage types, static versus input-derived borrow tracking and an internal intrinsic-module table.
- LLVM lowering, opaque owned-buffer cleanup and a candidate embedded runtime bridge.
- Ordinary library wrappers under `stdlib/src/string.coval` and a local-package example under `examples/text`.
- The LSP-after-text priority in the editor/library planning documents, plus development notes B43/B44.

The prototype built and checked one Windows example, which executed with exit 42. **That is only a smoke test.** No full prototype conformance, safety/rejection suite, Linux runtime validation, formatting/tidy gate or final API approval is claimed. In particular, its native scalar-count/decode/boundary routines and use of the compiler codec in runtime code conflict with the user's latest direction. Do not restore it and push it unchanged.

When continuing text work:

- Implement runtime encoding algorithms in Coval; reuse common test vectors/oracles to keep compiler and library behavior consistent.
- Keep literal views allocation-free and immutable. Make `String.from` an explicit owned copy with a documented allocator policy.
- Prove borrowed-view origins through parameters, returns, optionals/results, copies, last use and defer. Reject local/temporary escapes and conflicting mutation/growth/movement/drop. Do not equate missing provenance with static lifetime.
- Keep opaque storage unforgeable and move-only. Test cleanup through nested values/results, moves, early returns and deferred calls, plus allocation-free view operations.
- Separate byte counts/access, Unicode scalar iteration and checked slicing boundaries. NUL and noncharacters are valid text; C strings and OS paths need explicit separate conversion contracts.
- Preserve the deferral of arbitrary user-defined borrowed aggregates. If an unsafe primitive is needed, give it an explicit contract and permission check without bypassing borrowing/type checking.
- Do not attach compiler magic to an ordinary empty user struct, substitute a name-matched source body, silently ignore syntax or add hidden public methods.

The ignored `build/text-stage/NEXT.md` contains earlier implementation investigation. It is exploratory and partly predates the encoding correction; this handoff and the user's instructions take precedence.

## Verified validation evidence

`docs/validation/native-target-selection.json` records all six CTests passing in Windows/Linux Debug/Release for `0.3.6`: 145 compiler groups, 21 project groups and 22 formatter groups per configuration. Windows/Linux selected programs execute at Coval O0/O2. Other profiles are analysis-only. Formatting/tidy passed on both hosts.

`docs/validation/native-utf8-core.json` records `0.3.7` precisely:

- Core tests over all **1,112,064** Unicode scalar values and an independent **165,819**-case strict Python oracle in all four native configurations.
- Project/formatter suites and source/parser regressions in all four configurations.
- Full **146**-group compiler conformance on Windows Debug and Linux Release; Windows Release/Linux Debug use four focused compiler groups at this checkpoint, following the prior full four-configuration baseline.
- AddressSanitizer/UndefinedBehaviorSanitizer passed for the Linux UTF-8 **component and probe only**. This is not whole-compiler/runtime sanitizer validation.
- Formatting/tidy passed without new suppressions. Platform skips and unsupported C-ABI fixtures remain explicit.

The stopping-point rebuild/check logs are under ignored `build/handoff-baseline-build-windows.log` and `build/handoff-baseline-checks-windows.log`. Earlier prototype smoke-test logs are `build/text-example-check.json`, `build/text-example-build.json` and `build/text-build-windows.log`; they must not be confused with baseline validation.

## Build and quality workflow

Windows pins: Clang 23.1.1, Visual Studio C++ x64 tools/Windows SDK. Linux: Ubuntu under WSL with Clang 23.1.6. A full LLVM source build is optional; the user need not install anything else for the current work.

```powershell
./scripts/build.ps1
./scripts/build.ps1 -Configuration Release
./scripts/check-cpp.ps1
```

Use the Windows build script to initialize SDK environment variables. The configured test Python is `C:/Users/willr/AppData/Local/Programs/Python/Python313/python.exe`.

```bash
bash scripts/build-linux.sh Debug
bash scripts/build-linux.sh Release
python3 scripts/check_cpp.py --build-dir build-linux
```

Use helper `.sh` files for complex commands crossing PowerShell/WSL quoting. Linux full compiler tests can put generated fixtures/caches in a fresh native `/tmp` directory while running the repository test script; record the exact command, executable hash and validation scope. This reduced test-harness filesystem work in a recent run, but is not a controlled performance claim.

Run clang-format and clang-tidy before pushing. `.githooks/pre-push` enforces committed source; do not bypass it. Do not rebuild a compiler executable while its tests are live. Poll confirmed running handles rather than restarting on observation timeouts. Native test runs have ended at this stopping point.

Authoritative inputs remain the active `docs/Coval_Language_Spec_v0.md`, normative addenda, user amendments and `docs/design_extensions_manifest.json`. Preserve supplied originals/seeds byte-for-byte. When editing a hashed amendment or active spec, refresh its manifest hash and rerun package-integrity validation. Do not create a competing root SPEC.md.

## Resume sequence

1. Read this handoff, inspect Git/stash state and confirm the goal has been resumed by the user.
2. Restore the saved prototype only if useful; review its limitations before building. Rebuild tools after changing source versions.
3. Finish a bounded, honestly reported text slice with runtime encoding in Coval and ownership/cleanup/encoding tests. Correct or replace the private bootstrap approach as required by the specification.
4. Make the language server and both editor integrations the next substantial work item. Inspect existing tooling first, reuse the formatter/frontend and validate real editing in both editors.
5. Continue remaining compiler safety and filesystem milestones. Do not mark the original goal complete at a checkpoint; full completion requires evidence for its actual requirements.

There is no external blocker requiring user action. Work stopped because the user requested a stopping point and handoff.
