# Cairn C interoperability update for an active coding agent

Continue the existing Cairn implementation; do not restart it or replace completed work. Read the revised `Cairn_Language_Spec_v0.md` and the new `Cairn_C_Interop_Addendum.md`. This is design draft 0.2 and completes the already intended bidirectional C interface.

Preserve the current executable milestone. Add the following through M3a, M3b, and M3c checkpoints:

1. Keep `extern C fn` and `export C fn`, correct target ABI lowering, static/shared linking, and generated headers.
2. Add `extern C let/var` for imported storage and `export C let/var` for compile-time-initialized C-compatible storage. Every Cairn access to C storage requires unsafe code; read-only imports are not compile-time constants. Ordinary safe mutable globals remain excluded.
3. Add `export C const` for integer-valued header constants, with no linker symbol. Do not confuse constants with addressable external `const` objects.
4. Add transparent `type Name = Type;` aliases and pointer-only `c opaque Name;` declarations. Preserve C typedef/tag identity and the target's C scalar types.
5. Add open `c enum Name: IntegerType` with named integer constants, unknown-value support, explicit raw conversion, and mandatory wildcard matches. Native Cairn enums stay closed. Export Cairn-authored C enums as fixed-width C11 typedefs plus constants; preserve actual imported C enum ABI identity.
6. Add `c union` with correct target layout and unsafe member access. Initially use real C shims or explicit diagnostics for bitfields, packing, flexible arrays, TLS, C atomics, volatile access, unsupported calling conventions, and varargs. Never approximate required layouts or erase qualifiers silently.
7. Support C callbacks with explicit function-pointer types and context/lifetime obligations. No implicit conversion from capturing closures or native functions. Retained callbacks need unregister-and-quiesce before context destruction.
8. Add explicit `cairn bind-c` using a pinned Clang frontend/tooling adapter, generating inspectable Cairn bindings, ABI metadata, and optional C shims. Cache by all transitive headers, target/configuration, definitions, toolchain, and generator inputs. Ordinary `check` must not rerun header import or execute project code.

Use the addendum's exact rules and diagnostics. `c_interop_cases.json` supplements the original `conformance_cases.json`; do not delete or weaken the original cases. Update `capabilities` for each supported checkpoint rather than claiming all of C works after scalar exports.

First audit current ABI code and add regression coverage without interrupting independent frontend work. Then implement the first missing checkpoint. Compile and execute C-to-Cairn and Cairn-to-C cases, including aggregates, globals, and callbacks. Compile generated headers as C11 and C++. Report target-specific execution separately from syntax-only or cross-compilation checks.

This update does not authorize rebuilding the compiler around a different ownership model, adding a preprocessor, or creating unchecked release semantics. Keep source syntax small and record non-default symbol/calling-convention details in binding/export configuration. Resolve internal implementation choices autonomously within these contracts.
