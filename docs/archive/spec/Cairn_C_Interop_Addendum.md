# Cairn C interoperability addendum

Design draft 0.2 — 16 November 2026

This addendum completes the foreign-interface requirements of the Cairn v0 design. It is normative alongside section 14 of `Cairn_Language_Spec_v0.md`; where the earlier 0.1 draft omitted these cases, the rules here apply. It describes planned compiler behavior, not the current state of an independently developed compiler.

The goal is bidirectional C interoperability for functions, storage, constants, types, aggregates, callbacks, and target-specific ABIs. Cairn does not inherit C's preprocessor or weaken safe ownership rules. Unsupported C features must be identified or bridged explicitly.

## 1. Supported surface and implementation order

| Item | Consuming C | Providing C |
| --- | --- | --- |
| Functions | `extern C fn` declarations | `export C fn` definitions |
| Global storage | `extern C let` and `extern C var` | `export C let` and `export C var` |
| Compile-time constants | Evaluated constant bindings | `export C const` emits header constants, not storage |
| Structs | Target-matched `c struct` | C-layout declarations in generated headers |
| Enums | Open `c enum` with resolved integer representation | Fixed-width typedef plus named constants |
| Typedefs | Transparent `type` aliases preserving ABI identity | Corresponding typedefs when reachable |
| Incomplete types | `c opaque Name;`, pointer use only | Opaque forward declarations for hidden implementation types |
| Unions | `c union`, unsafe member access | Matching C union declarations |
| Callbacks | C function-pointer types and explicit context | C-ABI functions; no implicit capturing-closure conversion |
| Bitfields, packed layouts, flexible arrays | Explicit C shims or a verified later extension | No native direct definition in the initial extension |
| C varargs, TLS, volatile, C atomics | Explicit unsupported diagnostics or C shims initially | Not silently exposed as ordinary functions/storage |
| Header importing | Explicit, cached Clang-based binding generation | Deterministic generated public headers |

Split M3 into implementation checkpoints without delaying the first working ABI slice:

1. **M3a:** manual function declarations, fixed-width/C scalar types, opaque pointers, ordinary C structs, static/shared linking, generated headers.
2. **M3b:** foreign storage, compile-time exports, transparent aliases, open enums, C unions, callback contracts, ABI manifests and diagnostics.
3. **M3c:** explicit header-binding tool, constant evaluation, supported inline/macro shims, target-aware cache and dependency tracking.

M3a can be reported complete independently. Full C interoperability requires the later checkpoints or an honest supported-surface report. All new declarations remain behind explicit C-oriented syntax; ordinary mutable native globals remain excluded from v0.

## 2. Function declarations, symbols, and linking

```c
extern C fn vendor_version(): u32;

export C fn cairn_api_version(): u32 {
    return 1;
}
```

`extern C` declares a symbol supplied by another object/library. `export C` defines a symbol supplied by Cairn. Default exported linker names equal the declared function name, with required platform-level decoration handled by the ABI backend. Module qualification does not silently prefix a C linker name. Duplicate final symbol names are errors.

The target's default C calling convention is selected unless a binding manifest explicitly overrides it. The compiler must preserve recognized imported calling conventions on functions and function pointers. Unsupported conventions produce E0608; they are not treated as the default convention. Calling-convention overrides, unusual linker names, symbol versions, and platform visibility/import attributes belong in binding/export configuration rather than proliferating source annotations.

`extern C` does not parse a header, download a library, discover a library by filename, or invoke a dynamic loader. The project declares target libraries and search paths. Dynamically loading plugins is a separate runtime facility with explicit handle and symbol lifetimes.

Imported calls require an unsafe block, even when their arguments are scalars. A safe wrapper is a reviewed contract, not an automatically inferred property of a header. `export C unsafe fn` documents obligations for foreign callers; actual unsafe operations in its body still require unsafe blocks.

Foreign callers must not unwind exceptions or use nonlocal jumps across live Cairn frames. Callbacks obey the same rule. No native `fails`, panic unwinding, or coroutine-frame representation is exported implicitly. C wrappers return explicit status/results and must document failure behavior.

## 3. Foreign storage versus compile-time constants

### Actual storage

```c
extern C let vendor_version_number: u32;
extern C var vendor_state: c_int;

export C let cairn_version_number: u32 = 1;
export C var cairn_debug_level: c_int = 0;
```

The corresponding public C declarations are:

```c
extern const uint32_t cairn_version_number;
extern int cairn_debug_level;
```

Rules:

- `let` is read-only through this binding; `var` is writable. Neither declaration is a compile-time value.
- Both reading and writing C storage from Cairn require unsafe code. This includes exported C storage accessed from Cairn: foreign code may alias it or participate in synchronization the compiler cannot see.
- Imported `let` does not imply that foreign agents can never change the value, that accesses are atomic, or that an ambient external lifetime is proved. Do not constant-fold a read from the initializer of a declaration that has no local definition, or assume synchronization from `const` alone.
- A read/write denotes an actual access according to the foreign contract; ordinary optimizer transformations still obey the selected memory model. This is not a promise of volatile semantics.
- Imported declarations have no initializer. Exported storage needs a compile-time initializer of a C-compatible trivially destructible type. No dynamic global initialization, owned text, allocator-bound containers, destructor registration, or scheduler startup is permitted.
- Exported mutable storage is a deliberate unsafe foreign-boundary exception to the ban on ordinary safe mutable globals. It does not create a new safe-global facility.
- Safe references may not be formed to foreign storage. Explicit raw-address operations are unsafe and preserve the binding's pointee constness. Any later conversion to a reference must prove lifetime, synchronization, alignment, initialization, and aliasing conditions.
- Data import/export decoration must be correct for static libraries and DLL/shared-library builds. Windows data imports are tested separately from function imports. Symbol aliases are configured explicitly, never guessed.
- Thread-local, volatile, and `_Atomic` storage are not imported as ordinary `let`/`var`. Emit a feature diagnostic or use a C accessor shim preserving their semantics.

Prefer accessor functions for public mutable state and for future ABI evolution. Direct data exports remain available for libraries that require them.

### Header-only constants

```c
export C const CAIRN_API_VERSION: u32 = 1;
```

This exports a named compile-time integer constant in the generated header, for example:

```c
#define CAIRN_API_VERSION UINT32_C(1)
```

It does not create a linker symbol or a stable address. Initial support covers integer-valued and enum-valued constant expressions whose values and signedness can be represented exactly in C11. Negative values and 64-bit limits must be emitted with correct constant expressions, not untyped decimal guesses. Unsupported floating, pointer, aggregate, or text constant exports receive E0606 until a precise representation is implemented. `export C let` is used when addressable constant storage is required.

Ordinary `public const` remains a Cairn API constant and does not automatically enter a C header. Imported numeric macros and enum constants may become ordinary compile-time constants; imported external `const` objects remain `extern C let`. These mechanisms must not be conflated.

## 4. Target C scalars, aliases, and qualifiers

Fixed-width public types generate `<stdint.h>` names where available. For external declarations whose types follow the platform's C model, the importer preserves C type identity through compiler-known types:

| Cairn type | Corresponding C type |
| --- | --- |
| `c_char`, `c_schar`, `c_uchar` | `char`, `signed char`, `unsigned char` |
| `c_short`, `c_ushort` | `short`, `unsigned short` |
| `c_int`, `c_uint` | `int`, `unsigned int` |
| `c_long`, `c_ulong` | `long`, `unsigned long` |
| `c_longlong`, `c_ulonglong` | `long long`, `unsigned long long` |
| `c_size`, `c_ptrdiff` | `size_t`, `ptrdiff_t` |
| `c_bool` | `_Bool`, spelled `bool` through `<stdbool.h>` in C11 headers |

Widths, alignments, and plain-`char` signedness come from the target configuration. `c_bool` is normalized to 0/1 by safe conversions `c_bool.from_bool(value)` and `.to_bool()`; it is distinct from native `bool` at the ABI boundary. A foreign object representation must obey C's valid `_Bool` representation rules before it is read as such a value. `f32`/`f64` map to C float/double only on supported target configurations with matching representations. Other representations require explicit support or rejection.

```c
type VendorSize = c_size;
type VendorFlags = c_uint;
```

`type Name = Type;` is a transparent alias, not a `distinct` type. Aliases retain origin/header metadata for binding queries but add no representation or conversion. Typedefs that name a record or enum must continue to refer to that same nominal declaration; an importer cannot accidentally generate two incompatible records for `struct X` and its typedef.

`const T*` is a raw pointer to a const-qualified pointee; it does not grant a safe immutable borrow. Top-level C pointer constness is represented by the binding's mutability when appropriate; nested qualifiers must be preserved in semantic type metadata and matching source forms. If the parser/backend cannot represent a required qualifier combination, reject it instead of dropping qualifiers. Dropping a C `restrict` annotation is allowed only if the wrapper remains unsafe, does not add stronger optimizer promises, and records the foreign no-alias caller obligation. Header annotations never manufacture native borrowing guarantees automatically.

Initial direct import rejects required `long double`, complex/vector extension types, unsupported qualifiers, and unsupported ABI-affecting attributes. A C shim may convert them to supported scalars or opaque handles. Do not approximate `long double` as `f64` merely because it works on one platform.

## 5. Enums and flags

```c
public c enum Status: u32 {
    ok = 0,
    failed = 1,
}

export C fn cairn_status(): Status {
    return Status.ok;
}
```

A `c enum` is an open nominal integer type with named constants. An explicit supported integer representation is required. Every value representable by that integer is valid, including unnamed values and aliases. It has no payloads and no destructor. Equality and bitwise operators work between values of the same C enum; arithmetic requires explicit raw-integer conversion. No flag-specific second enum syntax is introduced.

Compiler-known `Status.from_raw(value)` accepts the declared underlying integer type without requiring a named variant, and `value.raw()` returns that integer. Narrower/wider integer conversions remain checked separately. A `match` on a C enum must contain `_` even if all named constants are present; aliases cannot be treated as distinct exhaustive cases. Conversion to a closed native enum requires explicit validation, normally a match with a rejecting fallback. No unchecked `as NativeEnum` conversion is provided.

For Cairn-authored public C APIs, generated C11 headers use a fixed-width typedef and named constants rather than relying on an implementation-selected ordinary C enum representation:

```c
typedef uint32_t Status;
#define Status_ok UINT32_C(0)
#define Status_failed UINT32_C(1)
Status cairn_status(void);
```

The default constant name is `<C-type-name>_<member-name>`; collisions are errors. Explicit public-name overrides may be recorded in the export configuration.

An **imported actual C enum** retains its tag/typedef identity and target/compiler-selected underlying integer representation. Bindings must be regenerated for different targets or ABI flags. By-value argument/result lowering must match the original C declaration, not an independently invented fixed-width typedef. If an exported wrapper reuses that imported enum, its generated header includes the original configured public header rather than redefining the enum. If that dependency cannot be expressed, require a wrapper using a Cairn-authored fixed-width status type. Never silently change the enum ABI during re-export.

## 6. Structs, unions, arrays, and incomplete types

Ordinary `c struct` layout and aggregate call lowering remain as specified in section 14. Fixed arrays in records preserve their element count and target alignment. Array parameters declared in C are imported with their actual adjusted pointer function type, not as by-value Cairn arrays. Any annotated length or static minimum bound remains a foreign caller obligation.

```c
c opaque VendorContext;

extern C fn vendor_create(): VendorContext*?;
extern C fn vendor_destroy(context: VendorContext*);

c union NumberBits {
    public integer: u32;
    public real: f32;
}
```

Incomplete types have no constructible value, size, fields, or owner destructor in Cairn. They may occur behind raw pointers. Native implementation types exposed only as raw pointers also produce opaque C forward declarations. Allocating/destroying foreign opaque objects is done through their owner library's functions.

A `c union` has overlapping C-compatible, trivially destructible members with the target union size and alignment. It has no hidden tag. Initialization names exactly one member. Every member read/write requires unsafe code; the compiler does not infer an active variant or promise that reinterpretation yields a valid value. No safe reference to a union member may escape unsafe validation. Native tagged enums remain the preferred safe representation.

Initially, required bitfield records, packed/unaligned records, flexible-array-member records, and variable-length types are not directly defined or passed by value in Cairn. The binding tool may expose an opaque pointer-only type and generate C accessor/conversion wrappers where configured. A shim must preserve the original C declaration and calling convention. Replacing an unsupported aggregate by an equal-size byte array does not establish an equivalent by-value ABI and is forbidden.

Unknown or incomplete layout in an otherwise requested by-value signature produces E0607. A pointer-only opaque binding is a supported alternative only if its actual public signature uses a pointer; the importer cannot change a by-value signature into a pointer call without a separately compiled bridge.

## 7. Pointer and callback contracts

Raw C pointers are nullable unless a trusted explicit declaration/annotation says otherwise. An importer normally emits `T*?` or `(const T*)?`. Non-null annotations may be retained as caller obligations or used to generate reviewed checks; they do not establish lifetime, alignment, ownership, initialized length, or synchronization.

Opaque `void*` follows the same nullable convention. A zero-length buffer does not automatically permit a null pointer unless that function's contract does. Native `StringView`, slices, `own T`, and references are never substituted for raw C pointer parameters automatically. Creating a safe wrapper requires validating or otherwise establishing the complete contract.

```c
type EventCallback = (extern C fn(context: void*?, code: c_int))?;
```

Function-pointer type parameters may have optional descriptive names; names do not affect type identity. Parentheses make `?` apply to the callback rather than its return type. Callback types preserve the calling convention. The initial source implementation may use an `export C fn` as a C callback; local C-ABI-only functions can be introduced later without changing the callback ABI. Native function values or capturing closures do not convert implicitly.

The callback contract records whether C invokes it synchronously, retains it, invokes it on other threads, or can re-enter Cairn. Captured owned state uses an explicit context allocation and a corresponding release/unregister protocol. A borrowed stack context is valid only when all callback uses are proved to end before the scope exits. Unregistering must ensure in-flight callbacks have finished before releasing their context; removing a name from a registry alone is insufficient.

Foreign code calling back into a safe reference to the same object may violate exclusive borrowing. Safe wrappers must handle reentrancy and must not assume an unsafe C call is an isolated black box. Panics/foreign exceptions cannot unwind through the callback boundary. Main-thread-only callbacks stay on the required thread or use explicit marshaling.

Calling, storing, or copying a raw function pointer does not prove its code will remain loaded. A dynamically loaded library must stay alive until its functions, objects, and callbacks are no longer in use.

## 8. Header binding generation

Proposed explicit command:

```text
cairn bind-c --header vendor.h --module vendor --target linux-x64 --out bindings/vendor.crn
```

Use Clang as the C parser and semantic authority. A libclang or Clang tooling adapter must extract the required type/layout/ABI facts; use a stronger adapter or a C shim when a libclang query is insufficient. Do not write a second approximate C parser or reconstruct complex ABI classification from field sizes alone.

Inputs include selected root symbols, header/dependency files, include paths, macro definitions, C language mode, precise target/ABI flags, sysroot/SDK, and pinned toolchain identity. C11 is the default public-header baseline, not a claim that every imported third-party header is C11. Explicit supported C modes/extensions may be selected and are recorded.

Outputs:

- Inspectable `.crn` bindings using the same source grammar as handwritten code.
- A versioned binding manifest with C spelling/origin, Cairn spelling, linkage, calling convention, sizes/alignments/offsets where supported, enum representation, qualifiers, nullability, and ownership obligations known or unknown.
- Optional `.c` shims and their build inputs for selected constructs.
- A report of unsupported/skipped declarations and reasons.

Requested root declarations and their required dependencies must be represented correctly or generation fails. Unselected unsupported declarations may be skipped with a report. A successful partial import must not be advertised as full-header compatibility. No fake signature, empty function implementation, or silently omitted required field is allowed.

Binding generation is explicit and may run the declared local Clang frontend/preprocessor and later compile selected C shims. It may read declared SDK/dependency files but cannot fetch dependencies, run project binaries, or execute arbitrary package scripts. `cairn check` consumes generated bindings and does not secretly rerun header imports.

Cache keys cover all transitive headers, toolchain version, target/ABI flags, definitions, include resolution, language mode, sysroot identity, selected symbols, bridge configuration, and generator/schema version. A header edit, enum-width option, packing option, or include-path resolution change invalidates affected bindings. Normal source edits do not repeatedly parse an unchanged foreign SDK.

### Macros and inline functions

Numeric object-like macros that Clang can evaluate exactly may become typed constants. Enum constants preserve their values, including negative and large unsigned values. String, floating, pointer, and aggregate macros can be reported unsupported initially until exact translation rules exist.

Function-like macros and `static inline` functions are not external linker symbols. For selected supported signatures, an explicit C shim may expose a wrapper compiled against the original header. Its semantics are the wrapper's documented function semantics: macro repeated evaluation, lvalue behavior, caller scope, and variadic syntax do not automatically survive conversion to a function. Wrappers requiring different semantics must be hand-authored or rejected. No preprocessor is added to Cairn.

Constructs such as `errno` may be macro-based accessors or thread-local facilities. They must not be guessed into ordinary global-variable declarations. Generate an appropriate C accessor or report unsupported.

## 9. Generated public headers and ABI manifests

Generated headers target C11 plus supported C++ consumers. They contain includes, collision-checked typedefs, opaque declarations, struct/union definitions, enum constants, extern storage declarations, functions, include guards, visibility/import macros, and `extern "C"` guards as needed. Reachable imported public types use configured original-header includes to preserve identity rather than duplicate definitions.

The compiler emits a header only when every exposed declaration has a supported representation. Private native layouts never leak through pointer-only APIs. Native references, interfaces, owned collections, native bool/enums, `fails`, and async operations need deliberate C-facing adapters. Invalid exports produce E0609 rather than a plausible but incompatible header.

Version the ABI manifest independently of source-language syntax. Record exported symbol kind, source location, name overrides, calling convention, object mutability/storage, signature, public type layout, fixed/selected enum representation, imported public-header dependencies, and precise target configuration. Report unknown ownership effects as unknown. There is no cross-target universal binary ABI promise.

Libraries may require declared allocator/panic/compiler helper support. Link the needed support explicitly, without starting a scheduler or registering hidden dynamic constructors solely because an ordinary C export exists. No foreign caller may free a Cairn-owned allocation with an unrelated allocator unless the API explicitly establishes compatibility.

## 10. Diagnostics and required verification

Use the existing JSON diagnostic envelope, with these added stable codes:

| Code | Meaning |
| --- | --- |
| E0601 | Foreign-storage access requires unsafe code |
| E0602 | Write through read-only foreign storage |
| E0603 | Invalid foreign declaration or nonconstant exported storage initializer |
| E0604 | C enum match requires an unknown-value fallback |
| E0605 | Incompatible enum/typedef identity or unchecked conversion to a closed enum |
| E0606 | Constant/macro cannot be represented exactly by the supported binding rules |
| E0607 | Unsupported or unknown aggregate layout/ABI |
| E0608 | Unsupported calling convention, qualifier, or ABI-affecting type/attribute |
| E0609 | Native type/result cannot be exposed in the requested C ABI |
| E0610 | Requested C binding feature is not implemented, such as TLS/varargs/C atomics |
| E0611 | Duplicate or conflicting C symbol/header name |
| E0612 | Unsafe C union member access outside unsafe code |

`E0901` remains the compiler-wide unsupported-feature code when the entire extension is absent. Tests require the specific code once the corresponding parser/semantic capability is advertised. A skipped test is not a passing test.

`c_interop_cases.json` supplies positive, negative, mixed-language, and importer seed cases. Extend these with real development/release runs and platform ABI comparisons. Required verification includes functions and data in both directions, C/C++ header consumption, mixed scalar/aggregate argument and return passing, open-enum unknown values, typedef/tag identity, callbacks and retained contexts, static/shared libraries, declaration conflicts, import-cache invalidation, and unsupported-feature reports.

Run ABI-sensitive cases on actual supported target hosts; do not report Windows DLL data imports or macOS callbacks validated by Linux-only syntax checks. Compile-only C reference checks are useful but cannot establish that Cairn emits the same ABI. This package contains designed tests, not execution results for the user's independently running compiler.

## 11. Engineering references

The following primary references inform the implementation approach; the Cairn requirements above are design decisions:

- Clang declaration/type inspection: https://clang.llvm.org/docs/LibClang.html
- Enum representations, layout queries, qualifiers, and calling conventions: https://clang.llvm.org/doxygen/group__CINDEX__TYPES.html
- Platform and ABI-affecting attributes: https://clang.llvm.org/docs/AttributeReference.html
- Cross-compilation inputs and target libraries: https://clang.llvm.org/docs/CrossCompilation.html
