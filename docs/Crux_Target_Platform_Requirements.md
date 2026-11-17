# Compile-time targets and platform API contracts

Approved user amendment, 16 November 2026. Implement compile-time target selection now, independently of general user-defined annotations/reflection. Inspect and extend the existing compiler, build tooling and libraries. Continue compiler/editor work; do not require every filesystem API or backend before the first real operation is delivered.

## Target model and selection

One shared description covers OS, architecture, ABI/environment, LLVM triple, pointer width and documented platform families. Compiler, project tool and future language server use it. Conditions evaluate against the configured compilation target, never the host running the tools. Host build-tool execution remains separate from target-library selection.

```c
@target::os("windows")
fn platform_id(): u32 { return 1; }

@target::os("linux")
fn platform_id(): u32 { return 2; }

@target::os("macos")
fn platform_id(): u32 { return 3; }

@target::os("windows")
@target::arch("x86_64")
fn windows_x64_operation() {}
```

Stacked conditions combine with AND semantics. Matching definitions are alternatives, not overloads or runtime dispatch. There is no precedence between overlapping conditions. Parse inactive source for syntax, then exclude it before import/name/type resolution and code generation. Inactive imports must not require their platform's SDK, bindings or libraries. Diagnose unknown predicates, invalid values, conflicting active definitions and unsupported backend selections. Unsupported language syntax must still be reported rather than silently ignored in inactive code.

`windows` is the OS identifier regardless of pointer width. `posix` is a family profile, not an OS: Linux and macOS may match it while retaining their own OS identity. Document membership and the particular API assumptions being used; family membership does not imply identical paths, permissions, sharing, links, native errors or atomicity.

Conditions attach to imports and declarations, including functions, types, constants and globals. Existing restrictions on unsupported global/native storage must not be weakened to manufacture support. Expose actual supported forms and diagnose remaining ones. Compiler built-ins do not approve arbitrary annotations, reflection, generation or syntax rewriting.

## Conditional backends

Public modules can select compatible implementations through ordinary aliases:

```c
@target::os("windows")
import std::platform::windows::fs as backend;
@target::os("linux")
import std::platform::posix::fs as backend;
@target::os("macos")
import std::platform::posix::fs as backend;
```

The public wrapper delegates through `backend` using normal type checking. A dedicated macOS backend may share POSIX helpers when its guarantees differ. No nominal interface or vtable is required. Conditional aliases and selected declarations obey ordinary visibility/collision rules; overlapping active choices are errors. Backend selection, native dependency selection and emitted LLVM settings must agree. Cross-target analysis or fixture execution is not evidence of native cross-compilation/runtime support.

## Portable API contracts

Before implementing a platform-dependent public API, define inputs/operations/preconditions; successful values and observable side effects; error categories/failures; ownership/cleanup and partial-operation behavior; concurrent-change guarantees; and platform-dependent or unsupported capabilities. Signature compatibility alone is insufficient.

The proposed `std::fs::read` contract must explicitly settle:

- Successful output contains bytes without text/newline conversion; empty files yield an empty array.
- Shared loops handle short native reads. A reported read error must never become successful truncated output.
- Internally owned resources are released on success and ordinary errors; allocation failure/panic policies stay unchanged.
- Specify supported file kinds and concurrent file-change behavior. Do not imply an atomic snapshot.
- State partial-output disposal and cleanup-error precedence. Expected OS failures use documented error returns.

Keep platform code narrow: native operations/results and native error translation. Share buffering, bounds/size checks, read/write loops and portable policy wherever practical. Do not duplicate complete high-level algorithms or add runtime dispatch just to facilitate tests.

## Portable errors

Use stable documented categories (for example NotFound, PermissionDenied, AlreadyExists, Unsupported, Other), aligned with the implemented error API. Preserve native error domain/code and details for unrecognized failures. Native code values and message text need not match across platforms. Do not misclassify unrelated errors. Define partial-operation and cleanup-failure precedence, including retention of secondary failure details where supported. Unsupported operations must not succeed as no-ops. Exact mappings and public type names must be documented and tested with the first operation, not claimed from this requirements record.

## Conformance and support

Use one behavioral suite against every supported public backend. Filesystem cases include known binary contents, empty/larger files, controlled missing/access failures, success/error resource release, injected short operations and mid-operation failures, native error mappings, side effects/partial operations and contract-specific platform cases. Controlled fault injection supplements real-platform tests. Distinguish portable guarantees from path, permission, sharing, link and atomic-operation differences; skips require explicit environment reasons.

A backend is supported only after its applicable shared and platform-specific tests pass on that platform. Cross-compilation and fixture-only checks cannot be labeled runtime validation. The first milestone is target selection plus one small real filesystem operation with a written contract and public-API conformance tests; a host-language helper by itself is not that milestone.

Compiler tests cover OS/architecture/family selection, stacked conditions, aliases, overlaps, inactive dependencies, syntax checking of inactive code and cross-target configuration. Formatter/grammars preserve these annotations. A future language server uses the configured target and identifies inactive spans through shared frontend data.

## Initial implementation inspection and work

At amendment intake, the compiler and project tool independently hard-coded Windows/Linux x64 host names/triples and rejected nonhost targets before parsing. There was no standard-library source tree, text/array/path implementation, language server or public filesystem API. A fixed trusted C panic/allocation support runtime was not a C-interop or filesystem implementation. The shared formatter had just been pushed as 0.3.5.

Work now begins with a shared target catalog and then parser conditions/early AST filtering, configured-target propagation, diagnostics, formatting and tests. Static target descriptions do not establish SDK, C ABI or runtime support. Preserve the first real-operation requirement while implementing the necessary library/runtime foundations; do not mark it complete from selection tests alone. Report implemented selection behavior, API/error contracts, actually tested platforms, conformance, limitations and next steps.
