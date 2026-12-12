# Crux Language Specification v0

Design draft 0.1 â€” 16 November 2026

Crux is a general-purpose native language intended for systems, graphics, games, native applications, and everyday tools. Its priorities are readable syntax, memory and data-race safety in safe code, predictable runtime costs, fast incremental compilation, first-class cross-platform development, and bidirectional C interoperability.

**Optimized Crux programs are intended to match or surpass equivalent optimized C, C++, and Rust implementations across representative systems, graphics, game, and native-application workloads. Native runtime performance is a primary language, compiler, and standard-library design requirement.** This is a measured engineering target, not a universal performance claim. Material gaps require investigation and a concrete unresolved cause. Fast, predictable development editâ€“buildâ€“run cycles are an independent first-class requirement; release optimization must not weaken safety or floating-point semantics.

This is an implementation-oriented design specification, not a claim that a compiler or safety proof already exists. The synchronous core is the first implementation contract. Sections marked **later milestone** preserve agreed design requirements but must not be reported as implemented until their acceptance tests pass. A narrow supported subset must be advertised honestly.

## 1. Governing rules

The words MUST, MUST NOT, SHOULD, and MAY express requirements on a conforming implementation. An unsupported feature MUST produce a specific diagnostic; it MUST NOT silently degrade to unchecked behavior.

1. Safe source MUST NOT cause invalid memory access, use-after-free, double-free, uninitialized reads, or data races, assuming a correct compiler, runtime, and sound unsafe dependencies.
2. Raw-pointer dereferencing, unchecked memory operations, and foreign contracts belong behind explicit unsafe boundaries.
3. Safety does not promise freedom from deadlocks, logical errors, starvation, resource leaks, process failure, or resource exhaustion.
4. Development and release builds MUST preserve language semantics and required safety checks. A check may disappear only when its failure is proved impossible.
5. Ordinary code SHOULD require mostly local compiler analysis. Public signatures state their types and error behavior.
6. No arbitrary syntax macros, textual preprocessor, implicit numeric narrowing, user-defined implicit conversions, class inheritance, or mandatory garbage collector.
7. Ordinary values MUST NOT acquire automatic reference counting. Shared ownership is explicit.
8. Platform support includes compiler hosts, runtime/library support, linking, and executable tests, not merely object-code generation.
9. A readable implementation with an explicit limitation is preferable to a complex feature presented as complete.
10. The native-runtime and compilation-performance requirements above are acceptance requirements. Neither permits hidden costs, unproved optimizer attributes, removed safety checks, altered arithmetic, or a substantially slower implementation accepted without investigation.
11. Feature filter (user 2026-11-21). Crux is a low-level language: simple, safe, modern. A new language feature MUST pass every test, else it is redesigned or becomes a library: (a) no hidden allocation - allocation and allocator choice are visible at the call; (b) works freestanding - no required runtime, scheduler, GC or OS; optional runtime pieces are libraries a program opts into; (c) lowers to code a C programmer could write by hand; (d) cost is visible at the use site; (e) what you see runs - no evaluation silently skipped or reordered; laziness only where the construct's name says so; (f) one obvious way; (g) worth its parser / checker / tooling complexity. High-level capability is welcome when it passes: async (section 12) = compiler-generated state machines with library executors, nothing linked by synchronous or freestanding programs; reflection (section 13) = compile-time queries, no runtime metadata unless a program asks for it.

### Systems tenet tags

Tenet tags (every rule names the tenet it serves):
`T1` safe source never UB, unsafe ops only in `unsafe` (§1.1-2) · `T2` unsupported -> specific diagnostic ·
`T3` dev and release keep semantics and checks (§1.4) · `T4` mostly local analysis (§1.5) · `T5` no macros,
preprocessor, implicit conversions or automatic refcount (§1.6-7) · `T6` platform claim = host + runtime + link +
execution tests (§1.8) · `T7` few orthogonal features, explicit limitation over complex claim (§1.9) · `T8` no
hidden costs, no unproved optimizer attributes (§1.10, §15) · `T9` fast builds: no whole-program analysis,
per-module CGUs and caches keep working · `T10` no arbitrary limits · `T11` library rule: no global side effects,
embeddable · `T12` std bar: vendor/RFC specs, conformance vectors, fuzzing · `T13` C interop and predictable
performance on par with C/C++/Rust.

The tags appear in square brackets after rules folded from the Systems Hardware amendment (19 November 2026).

## 2. Implementation stages and conformance

| Stage | Required capability | Status (0.4.0, R4 end) |
| --- | --- | --- |
| M0 | Design ledger, lexer/parser, source locations, JSON diagnostics, minimal CLI | Done (CLI, JSON diagnostics, formatter, LSP E0/E1) |
| M1 | Scalar expressions, control flow, functions/modules, checked arithmetic, LLVM object generation, link and run | Done (Windows + Linux x64, in-process LLVM codegen) |
| M2 | Structs, methods, initialization, own/move/borrowing, optionals/results, deterministic cleanup, defer | Done except optional `match` / equality, retained loans into owning temporaries (E0902 sites) |
| M3 | C imports/exports and headers, allocation-free/allocating std layers, strings/arrays, Windows and Linux execution | Partial: fixed arrays, views, `StringView`, allocators + collections (R5) and std I/O / fs / `bind-c` (R6a) in progress |
| M4 | Constrained generics, interfaces, tagged-union completeness, type inspection, metadata, package cache and agent queries | Partial: generics (bounds, assoc types, operators, mono instances), interfaces + `&I`, closures stages 1-4 (`Fn` family, `own Fn`, `[move]`), `ref struct`, `wraps`, `from a, b` done; const generic args, `<ref T>`, linear types (ROADMAP DF), metadata / packages open |
| M5 | Safe OS threads, synchronization, structured worker jobs and channels | Not started (H4 atomics planned) |
| M6 | Async/await, optional executors, cancellation and task scopes | Not started |
| M7 | macOS ARM64 execution, broader ARM64 coverage, debugger/IDE polish, freestanding example, release readiness | Not started (debug info + sanitizers from H1 done) |

Tagged errors and simple enums needed by M2 are implemented there; richer union/generic operations mature in M4. Basic cache design starts at M0; M4 denotes its complete package-facing contract. Windows x64 and Linux x64 are developed together rather than porting a Windows-only or Linux-only compiler later. macOS must pass before the first stable release. Stage order does not authorize deleting later requirements.

First-class Zed and VS Code support is an early parallel milestone alongside compiler and standard-library development, beginning once the shared frontend supports representative editing. E0 establishes shared source/trivia preservation, overlays and formatting; E1 adds syntax integration and compiler-backed diagnostics, symbols, hover and navigation. Its first acceptance gate is comfortably editing a representative standard-library module in both editors with highlighting, formatting, diagnostics, hover and navigation working together. Completion and richer LSP features follow incrementally; full LSP coverage does not block compiler progress.

## 3. Source and lexical conventions

- Source extension: `.cx`. Source encoding: UTF-8. Canonical line endings: LF.
- v0 identifiers use ASCII letters, digits, and underscore, and cannot start with a digit. Text literals support Unicode. Broader identifiers are a later, explicit decision.
- Comments: `//` to end of line and non-nesting `/* ... */`. Documentation comments: `///`.
- Statements end with semicolons. Blocks use braces. Trailing commas are allowed in lists and initializers.
- Names are case-sensitive. Types conventionally use PascalCase; functions, variables, fields, and modules use snake_case.
- Decimal, hexadecimal (`0x`), and binary (`0b`) integers permit `_` separators. Floating literals use decimal notation with an optional exponent.
- Unsuffixed numeric literals are checked against an expected type. Without context, integers default to `i32` and floating literals to `f64`; out-of-range defaults are errors. Explicit types are recommended at public and FFI boundaries.
- String escapes include `\n`, `\r`, `\t`, `\0`, `\\`, `\"`, and `\u{HEX}` for a valid Unicode scalar. Embedded NUL is valid text and is not an implicit C terminator.
- `true`, `false`, and `null` are literals. Integer truthiness does not exist.

## 4. Declarations and ordinary syntax

The module root `std` is reserved for the shipped standard library. A declaration
of `module std;` or `module std::...;` outside that library is E0116, including in
the entry file and before package qualification. The compiler resolves the
canonical source path against its configured standard library directory.
Documentation options do not change this directory.
Dependency aliases and internal source plan package IDs cannot equal `std`.
A package may have the display name `std`, but its test programs receive no
implicit import alias for that name.

Module paths and qualification use `::`: `module vortex::assets;`, `import std::io as console;`, `console::print(...)` and `std::io::print(...)`. A fully qualified path requires an available declared import and grants no extra visibility or package fetching. The last path component is the default import alias. `.` remains member access: `texture.width`, `texture.resize(...)`, `Texture.create(...)` and `graphics::Texture.create(...)`. Receiver-qualified definitions retain `pub fn Texture.resize(self: &mut Texture, ...)` inside their defining module. Old dotted module declarations/imports/access require explicit migration; `Type::create` is not type-member syntax. Any temporary compatibility acceptance must be explicitly documented; do not leave two undocumented source dialects enabled indefinitely. Sharing a module-path prefix does not share private access. Crux visibility is independent of `export C` and foreign symbol names.

An explicit symbol import introduces that public declaration's short name: `import std::collection::ArrayList;` permits `ArrayList<u8>`, and `import graphics::Array as GraphicsArray;` introduces `GraphicsArray` with the original declaration's identity. A module import such as `import std::collection;` introduces `collection` and retains qualified use (`collection::ArrayList<u8>`). Fully qualified paths remain available under the same dependency/import and visibility rules. Imports resolve to specific modules or declarations; importing a module never searches its members for a uniquely matching unqualified name. Distinct imports introducing the same name in one scope are errors even when unused, as are conflicting declarations in that scope. Use aliases or qualification to resolve collisions; never silently select an import. Existing nested lexical shadowing rules remain in force. Importing a symbol does not re-export it or bypass `pub`, and import resolution never fetches dependencies; only `pub import` re-exports. `pub import path::Item;` (optionally `as Alias`) re-exports a `pub` item: importers of the facade module may name it by symbol import (`import facade::Item;`) or qualification (`facade::Item`), and it keeps the defining declaration's identity (alias rule above), never a copy; re-exports chain through further facades. Re-exporting a private item is `E0111`; naming through a facade an item it imported without `pub` is `E0110`; `pub import` of a whole module is not implemented (`E0901`). Collisions follow the import rules above, and an import cycle through re-exports is still an error. Dependency tracking (build-cache keys) follows each symbol import to its defining module. Grouped imports (D1104): `[pub] import a::{X, b::Y as Z, c::{D, E}};` lists several imports under one path prefix; each leaf is exactly the flat import of its full path (`import a::X; import a::b::Y as Z; import a::c::D; import a::c::E;`, module or item, `as` per leaf), groups nest, a trailing comma is allowed, and `pub` and `@target` annotations apply to every leaf. It is a parse-time desugar: resolution, collisions (a name listed twice is `E0101`), visibility and re-export rules are the flat ones. An empty group and a glob (`a::*`) are `E0003`; a group takes no `as` and no further `::` after its `}`. Unused imports (D1105): an `import` (not `pub import`) whose name the module never uses draws lint warning W0922 (`cruxc check --lint`, the editor; builds never run it). A name counts as used when it appears as a word after the module's imports, comments, strings and inactive `@target` blocks included (so other targets' code keeps its imports), and not right after a `.`; an import that a method resolves through (a `T impl I;` statement found by D569) and a module import of a module with `export` functions are used. Warnings never change the exit code.


```c
module example::combat;

import std::math;

struct Player {
    health: u32;
    stamina: u32;
}

fn calculate_damage(strength: u32, armor: u32): u32 {
    if (armor >= strength) {
        return 1;
    }
    return strength - armor;
}

fn main() {
    var player: Player = {
        health: 100,
        stamina: 80,
    };
    let damage = calculate_damage(25, 10);
    player.health -= damage;
}
```

- `let` binds without reassignment; `var` permits reassignment and mutable borrowing of the bound owned value.
- Initialized locals may omit `: Type`. Field, parameter, public constant, and function return types are explicit. Omitting a return type means `void`, never inferred non-void.
- Expression bodies: a function or closure body may be `=> expression` instead of a block: `pub fn Player.is_alive(self: &Player): bool => self.health > 0;`. It means exactly `{ return expression; }` (for a `void` result, `{ expression; }`), so `fails` functions follow the `return` rules of section 8 (`=> ok(value)`, `=> other_fallible_call()`). There is no implicit return from blocks: a block body leaves with a value only through `return`. The return type is still written; `=>` never infers it. The body expression extends as far as possible (a closure argument ends at the enclosing `,` or `)`); a body that needs statements, `defer` or several exits uses a block.
- Parameters are immutable bindings unless declared `var name: Type`. A parameter of type `&mut T` already grants mutation of its referent; its binding does not need `var` to exercise that capability.
- An immutable binding containing `&mut T` may mutate the referent but may not reassign the binding. `let owner: own T` does not grant mutable borrowing of its owned object.
- No shadowing within one lexical block. Nested shadowing is allowed but receives a lint when it obscures an existing resource or task handle.
- Variadic parameters (R5.8a, docs/architecture/variadics.md D615-D620): the last parameter may be `params name: Slice<T>` (one per function; not `SliceMut<T>`, closures or interface requirements; else E0124). A call packs its trailing arguments into a caller stack array `T[N]` (each checked against `T` like an array literal element) and passes its view; zero arguments pass an empty view (no array). Elements with destructors drop after the call in reverse index order, like an array literal (DF.1a). One trailing argument that is already a `Slice<T>` or is written `&arr` / `&[..]` passes through; a bare `T[N]` argument is E0102 ("write `&arr`"). `params` is call-site sugar only: the ABI is an ordinary `Slice<T>` parameter.
- Names cannot be overloaded in v0. The pair of receiver type and method name uniquely identifies a method.
- A declaration is private to its module unless prefixed `pub`. Field privacy also uses module boundaries. There is no `private` keyword in v0; privacy is the default. Functions (including methods), constants, types and fields require an explicit `pub` modifier for access from other modules. A `pub struct` does not implicitly expose its fields or methods. `public` is not an alternative visibility spelling; legacy projects migrate explicitly to `pub`. `pub(std)` on a top-level declaration of the shipped std makes it public to shipped std modules only (OS backends, helpers sibling std modules share); naming one from any other module (import or qualified path) is `E0111`, as is declaring `pub(std)` outside the shipped std. `pub(std)` on a field or member is `E0003`. `pub(pkg)` (D1106) is package visibility: on a top-level declaration (methods included) or a struct field it makes that declaration visible to every module of the defining package (one source-plan package; the shipped std counts as one package; a program built without a source plan is one package) and to no other package. Naming one from another package (import, qualified path, field access, struct literal, method call) is `E0111`, as is re-exporting one with `pub import`. `pub(pkg)` on an enum payload field is `E0003`.
- Public interfaces: a `pub` function signature, `pub` struct field or `pub` enum payload must not mention a non-`pub` type (error). Aliases are checked through to their target.
- All fields MUST be initialized before a value is usable. There is no implicit zero initialization or partial safe object access.
- Constants are permitted. Global state uses `static NAME: T = const_expr;` (lands with atomics, section 12 Atomics, memory model and statics rule 8): `T` must be share-safe (`Share`, section 12) and the initializer a constant expression, so nothing runs before `main`. A `static` is never directly assignable; mutation goes through `T`'s own synchronized API, e.g. `static FRAMES: Atomic<u64> = Atomic.new(0);`, `static LOG: Mutex<Logger> = Mutex.new(Logger.empty());`. There is no `static mut`.
- A constant may hold static read-only data (RF1.c, D1029): `pub const BLOB: Slice<u8> = @build::embed("x.bin");`, `const NAME: StringView = "rhift";` (also `@build::embed_text`, `c"..."` / `w"..."`). The initializer is exactly one such literal of the constant's type; each use of the constant is that literal, a shared view of program-lifetime bytes that are never written, so it may be returned or stored like the literal itself. Any other borrowed constant stays E0204 (a ref struct E0207).
- Lazy global initialization uses library types such as `Once<T>` (`CONFIG.get_or_init(load_config)`), run on first use. `std` also provides `MainThread<T>`: `&mut` access only on the process main thread, for single-threaded engine/UI state without locks. Access is closure-scoped, `UI.with(fn(ui: &mut Ui) { .. })`; other threads trap, and entering `with` again on the same value while it runs traps (re-entry flag), so one thread never holds two `&mut` (D-C214 in simplicity-review.md; rules in game-ergonomics.md GE.1). `thread_local static` gives per-thread state with the same constant-initializer rule.

For hosted synchronous executables, v0 accepts exactly one entry function, `fn main()` or `fn main(): T` with `T` any integer type (not `bool`: `true` = 1 = failure would read wrong; SO.2 D-B4), with no parameters. Void completion returns process status zero; an integer result is passed to the platform exit mechanism as its low 32 bits (a narrower signed result sign-extends, a narrower unsigned one zero-extends), whose externally observable width is platform-dependent (POSIX parents see the low 8 bits). `std::process::exit` takes `i64` under the same rule. Command-line arguments come from an explicit standard-library API. Fallible or async entry points are a later extension with explicit error-reporting/executor startup rules; the first compiler must not silently unwrap them.

### Contextual initialization

```c
var player: Player = { health: 100, stamina: 80 };
var another = Player { health: 100, stamina: 80 };
```

An unnamed `{ field: value }` initializer requires a unique expected nominal type. The compiler never searches all structs for a matching shape. All required fields appear exactly once. Field expressions evaluate in written order. Private-field access is checked. Nested initializers and `return { ... };` work when the expected type is unambiguous. `{}` is an initializer only in an expression context with a known aggregate type; statement braces otherwise introduce a block.

### Methods and factories

```c
fn Player.create(): Player {
    return { health: 100, stamina: 80 };
}

fn Player.take_damage(self: &mut Player, amount: u32) {
    self.health = math.saturating_sub(self.health, amount);
}

fn Player.is_alive(self: &Player): bool {
    return self.health > 0;
}
```

`player.take_damage(10)` automatically borrows its receiver according to the signature. Other borrowed arguments require explicit `&` or `&mut`. Factory functions use ordinary returns and `fails`; there are no implicit conversion constructors, constructor overload sets, or hidden base-constructor calls. A factory in the defining module may initialize private fields. No field/method name collision is allowed.

### Benchmarks and caller locations

A module-level `bench "name" (b: &mut std::test::Bencher) { ... }` declares a micro-benchmark built by `--bench` (`crux bench`) and smoke-run once (`N = 1`) under `--test`.

A function, method, interface method, or closure signature may declare a single trailing parameter of type `std::source::Caller`. When a call omits that final argument, the compiler synthesizes a static call-site record (`file`, enclosing `function`, 1-based `line`, `column`) in the caller's CGU (`std::source::here()` uses this directly); passing a `Caller` value explicitly forwards it. `Caller` is refused in `extern` / `export` C ABI signatures and anywhere before the final parameter (`E0881`).

## 5. Types and numeric behavior

| Type form | Meaning |
| --- | --- |
| `bool`, `u8/u16/u32/u64/u128`, `i8/i16/i32/i64/i128` | Boolean and fixed-width integer values |
| `usize`, `isize` | Unsigned/signed target pointer-width integers |
| `f32`, `f64` | Binary floating-point values |
| `f16`, `bf16` | IEEE binary16 and bfloat16 values (SIMD and numeric hardware below) |
| `Simd<T, N>`, `f32x4`, `u8x16`, ... | Fixed-lane SIMD vectors (SIMD and numeric hardware below) |
| `void` | No result; not an instantiable variable type |
| `T[N]` | Fixed-size array with compile-time length |
| `(A, B, ...)` | Structural tuple of 2 or more elements (indexed access `.0`, `.1`, ...) |
| `ArrayList<T>` | Owned dynamic contiguous storage |
| `own T` | Unique ownership of a separately allocated `T` |
| `&T` | Temporary shared read-only reference |
| `&mut T` | Temporary exclusive mutable reference |
| `T*` | Non-null raw pointer; not proof of validity or alignment |
| `T?` | Optional value of the entire preceding type |
| `Result<T, E>` | Success/error tagged value, underlying `fails` return type |
| `Handle<T>` | Checked store identifier, not a dereferenceable pointer |
| `Shared<T>` | Explicit shared ownership, later library feature |

`&Enemy?` means an optional read-only reference, not a reference to an optional enemy. A reference to optional storage is written `&(Enemy?)`. Similarly `own Image?` means `(own Image)?`. This grouping rule is intentional and must have parser tests. Repeated `??` optional type suffixes are forbidden. `??` in expressions is the null-default operator.

Types are nominal except fundamental type constructors (including `(A, B, ...)` tuples). `distinct EntityId: u64;` introduces a nominal value type requiring explicit checked conversion to/from its representation. Native enum and struct layouts (and tuple layout, ordered as an anonymous struct) are implementation details unless C layout is requested; C ABI signatures, `c struct`/`c union` fields, and `extern C` storage reject tuples (`E0609`, with the fix to use a `c struct`).

Tuples `(A, B, ...)` require at least 2 value elements (no `()` unit and no 1-tuples; unnamed elements access via `.0`, `.1`, etc., including nested `.0.1` and `&mut t.0` places). Multiple returns use tuples and compose with `fails` (`fn f(): (A, B) fails E`). A tuple is copyable iff every element is copyable, is `Plain` iff every element is `Plain` with no padding bytes, and holds borrows with `ref struct` storage rules when any element contains a borrow (D-C207). Destructuring binds tuple elements by position: `let (a, b) = expr;`, `var (a, b) = expr;`, per-element `var`, `_` wildcards, trailing `..`, and nested patterns `let ((a, b), c) = expr;`. `let _ = expr;` is invalid (`E0003`: use `discard expr;`), assignment destructuring `(a, b) = ...;` is invalid (`E0106`: use `swap`), and `_` / `..` cannot drop linear (`E0208`) or `Result` (`E0301`) elements (D-C204, D-C206).

Arithmetic rules:

- Integer `+`, `-`, `*`, division, remainder, and negation trap on an unrepresentable result, zero divisor, or the signed minimum divided by `-1` case. Constant violations are compile errors.
- Wrapping arithmetic is spelled only with the wrapping operators below (D-C218: no second, library spelling); saturating and checked operations are library operations. Signed overflow is never silently undefined in safe code.
- Wrapping operators `+%`, `-%`, `*%` (binary) and `-%x` (unary) compute the two's-complement result modulo 2^width and never trap. Their precedence equals `+`, `-`, `*` and unary `-`. Compound forms `+%=`, `-%=`, `*%=` exist. They apply to built-in integer types only and are not overloadable.
- `i128`/`u128` (user 2026-11-18) follow every rule here (checked arithmetic, wrapping operators, shifts, casts, literals up to their range). Alignment and C ABI match the target's `__int128` (16-byte aligned on x86-64 and AArch64). Operations the target lacks natively (128-bit divide, remainder, overflow multiply, float conversion) call compiler-runtime helpers that every Crux toolchain ships; no program needs extra link flags.
- Shift counts must be non-negative and less than bit width. Left shifts are fixed-width bit operations discarding outgoing bits; signed right shift is arithmetic. These are not unchecked multiply/divide substitutes.
- Lossless integer widening is implicit: same signedness to a wider type, or unsigned to a wider signed type (`u8` -> `i16`, `u32` -> `i64`; D935). Narrowing, signed-to-unsigned and same-width signedness changes, and integer/float conversions require `as` with checked runtime semantics. A failed checked cast traps; fallible conversion functions are also available. Float-to-integer conversion rejects non-finite and out-of-range values.
- Float-to-integer `as`: the value is truncated toward zero first, then range-checked against the target type. `-0.5 as u8 == 0`, `255.5 as u8 == 255`; `256.0`, `-1.0`, NaN and infinities trap.
- Integer-to-`f32` `as` rounds to nearest, ties to even; a value that rounds to infinity (magnitude at least 2^128 - 2^103, reachable only from `u128`) traps like `f64`-to-`f32` overflow, and is a compile error as a constant.
- Ordinary floating-point expressions do not enable fast-math reassociation. Bit-identical floating-point results across all platforms are not promised.
- Operands, receivers, function arguments, and initializer expressions evaluate left to right. `&&`, `||`, and `??` short-circuit.
- Operator precedence follows the conventional C arithmetic hierarchy, except implicit integer truthiness is absent. Chained comparisons such as `a < b < c` are errors.

### Transparent type aliases

`type Name = Type;` (optionally `pub`) declares a synonym: `Name` and `Type` are the same type in every check, including identity, traits and diagnostics, which show both spellings; a static call through an alias (`FeatureSet.empty()` for `type FeatureSet = Flags<Feature>;`) calls the target's method, the alias's args on the type (RF2.d.2). Aliases are items: they follow `pub`, explicit-import and collision rules, and can be imported like other declarations. Cyclic aliases are errors. Aliases do not create distinct types; use a wrapper struct for that. Generic aliases (`type Bytes<T> = ...`) wait for general generics.

### Copy and move

Primitive scalars, raw pointers, shared references, and checked handles are copyable. Mutable references, owning pointers, owning collections, results containing owned values, and custom-destructor types are not copyable.

An aggregate is eligible for implicit copy only when all fields are copyable and it has no destructor. Such eligibility is reflected in its published interface. User-defined copy behavior and assignment overloading do not exist. Changing a public type's copyability is an API change. Copy eligibility is also the generic bound `T: Copy` (a compiler marker interface, like `Plain` in section 15 rule 7; no conformance can grant either): an instance argument that is not copyable is E0102 naming the first failing part (a linear type, an owner field, a destructor; D1010).

Transferring an existing noncopyable value requires `move` except in return position as defined below. Fresh temporaries transfer directly. Cloning via `.clone()` is explicit, may allocate and is not universally available. A call can temporarily reborrow `&mut T` without duplicating its exclusive capability.

`upload` takes an owning value; `inspect` and `resize` borrow it. The transfer remains visible at the call site. The compiler does not silently turn `upload(image)` into a move or a clone.

```c
fn inspect(image: &Image);
fn resize(image: &mut Image);
fn upload(image: Image);

fn example() {
    var image = Image { pixels: Array<u8>.filled(64, 0) };
    inspect(&image);
    resize(&mut image);
    upload(move image);
    // inspect(&image); // Error: ownership was transferred.
    upload(Image { pixels: Array<u8>.filled(64, 0) }); // fresh temporary: no `move`
}
```

A named noncopyable value needs `move` when assigned, passed by value to an ordinary call, inserted into an owning aggregate or captured by ownership. Examples include `let destination = move source;` and `let wrapper: Wrapper = { image: move image };`. Use after transfer remains an error.

**Return position.** The operand of `return` and the result expression of an expression-bodied function or closure are in return position. An owned noncopyable local, by-value parameter or field of either moves implicitly there if the same explicit move is legal. A by-value `self` follows the parameter rule. For example, `return self.image;` and `return move self.image;` transfer the same field. Explicit `move` remains valid. Copyable values still copy.

Return position extends through parentheses and transparent compiler-inserted coercions such as optional injection. It extends to the payload of a built-in `ok` or `err` constructor and the selected result expression of an `if` or `match` in return position. It does not extend to conditions, scrutinees, guards, ordinary call arguments (even for a similarly named function), aggregate initializers, assignments, captures or `discard`. Thus `return ok(image);` can transfer `image`, while `return encode(move image);` still needs the argument move when `encode` takes ownership. A function or closure with a block body still requires an explicit `return` to deliver a value.

An implicit move evaluates the same expression once and obeys the same generic bounds, provenance, active loans, deferred uses, linear obligations and partial-move checks as an explicit move. Return position grants no permission to move through a borrow, out of static storage or a container element, or across a destructor boundary. Remaining fields are cleaned up in the same order as after an explicit move.

When a return converts `&mut D` to `&mut I` for an implemented interface `I`, the transfer applies to the original reference. The referent stays in place and the returned interface reference carries the same loan.

An owned value produced directly by an expression has no existing binding whose ownership must be marked as leaving: `upload(Image { ... })`, `return Image { ... };` and `return ok(Image { ... });` need no `move`. Likewise a factory call returning an owner can initialize a local or be forwarded directly. No `move` is required around the fresh temporary. Copyable scalars and eligible aggregates still copy normally. Compiler-defined temporary reborrowing of an existing `&mut T` for a call remains permitted; this does not transfer ownership of the referent or duplicate its exclusive access. Closure ownership captures retain the explicit `[move name]` form (section 11); there is no silent capture-by-ownership, and escaping borrowed closures stay invalid. Task argument/capture transfers follow the same rules.

Last use alone never implies a move. A diagnostic may explain both consuming and borrowing alternatives. It must not automatically insert a required `move` merely because that makes the program compile. The edit can invalidate later uses or change who owns a resource. Ownership tests must continue rejecting missing transfers outside return position and use after move. The existing ownership diagnostics `E0201` through `E0205` remain in use.

### SIMD and numeric hardware

Rules:
1. `std::simd::Simd<T, const N: usize>`: `T` is an integer, float, `f16` or `bf16` type, and `N >= 1` (otherwise
   E0850). Primitive aliases need no import: `TxN` for every element type where N times the element bits is 64,
   128, 256 or 512 (`f32x4`, `u8x16`, `i64x8`, ...). Size and alignment follow the target C ABI layout of
   the vector type (clang `vector_size`). Non-power-of-two `N` is allowed. [T10]
   A local or imported type named `Simd` or `f32x4` takes precedence over the primitive spelling,
   including for static calls. If `simd` names a module, `simd::Simd` follows ordinary module lookup.
   Use `std::simd::Simd<T, N>` to select the primitive explicitly.
2. Construction and access:
   - Expected-type array literal (`let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`), `splat(x)`, `from_array`, `to_array`.
   - Bounds-checked unaligned `Simd.load(slice, index)` and `.store(slice_mut, index)`.
   - Lane read/write `v[i]`: checked, and a constant index is checked at compile time.
3. Operators are lane-wise and keep scalar semantics per lane:
   - Integer `+ - * / %` and negation trap on any lane (P0001/P0002); `+% -% *%` wrap.
   - Floats are IEEE with no fast-math.
   - `& | ^ ~ << >>` work per lane, with per-lane shift-count checks (P0003).
   - Scalar broadcast: where `Simd op Simd` exists (compound assignment too), one operand may be a scalar
     of the lane type exactly (`v * 2.0`, `2.0 * v`, `v *= 2.0`; a shift count, never a shifted scalar).
     It means `op T.splat(x)`. An untyped literal takes the lane type; any other scalar type is E0102
     (no implicit conversion).
   - Vectors implement neither `Eq` nor `Order`. Comparisons are methods `lanes_eq/ne/lt/le/gt/ge` that return a
     same-width integer lane mask (all ones or zero). Masks are used with `mask.select(a, b)`, `mask.any()` and
     `mask.all()`. [T3, T7: no separate mask type]
4. Methods:
   - Math: `min`, `max`, `abs`, `sqrt`, `floor`, `ceil`, `round`, `trunc`, and `mul_add` (fused, explicit).
   - Reductions: `reduce_add`, `reduce_min`, `reduce_max`, `reduce_and`, `reduce_or`, `reduce_xor`. Float
     `reduce_add` is ordered; `reduce_add_unordered` is the explicit fast form. [T8]
   - `a.shuffle(b, [indices])` / `a.shuffle([indices])` take a constant index array (E0852 otherwise).
   - Lane conversions use `as` semantics and are checked.
5. `f16` (IEEE binary16) and `bf16` are primitive types with literals by expected type.
   - Arithmetic is correctly rounded (computed in f32 and rounded, which is exact for `+ - * /` and `sqrt`).
   - `as` follows the arithmetic rules above.
   - C ABI: `_Float16` / `__bf16` where the target ABI defines them, else E0609.
   - Shipped runtime helpers cover targets without native support. [T13]
6. Bit intrinsics: safe, constant-foldable, compiler-known methods on every integer type.
   - `count_ones`, `count_zeros`, `leading_zeros`, `trailing_zeros` (the bit width for zero).
   - `rotate_left/right(n: u32)`, with `n` taken modulo the width.
   - `swap_bytes`, `reverse_bits`, `to_be`, `to_le`; type-associated `T.from_be(v)`, `T.from_le(v)`.
   - `to_le_bytes/to_be_bytes/to_ne_bytes(): u8[N]` and `T.from_le_bytes(b)` / `from_be_bytes` / `from_ne_bytes`.
   - Unsigned only: `is_power_of_two`, and `next_power_of_two` (P0001 on overflow; E0501 when constant). [T12]
7. Target features: `@codegen::target_feature("avx2", "fma")` compiles a function with those LLVM per-arch
   features (unknown name -> E0802). Calling it, or taking its address, is safe only where the features are known:
   - inside a function with a superset of the features;
   - when the profile baseline (`cpu`/`features`) includes them;
   - inside the then-block of `if (arch::has_feature("avx2") && ...)`, a flow-local guard with literal names.
   Anywhere else the call needs `unsafe` (the caller asserts CPU support), and E0851 lists these options. [T1, T4]
8. `std::arch::has_feature("name"): bool` detects features at run time:
   - x86 `cpuid` + `xgetbv`, Linux `getauxval(AT_HWCAP*)`, Windows `IsProcessorFeaturePresent`, macOS `sysctl`.
   - Freestanding: x86 `cpuid`; aarch64 ID registers only at EL1, else E0813.
   - Results go into a lazily filled atomic static (section 12 Atomics, memory model and statics), with no constructor and one load per check after first
     use. [T11, T8]
9. Vendor intrinsics: `std::arch::x86_64` and `std::arch::aarch64` use exact vendor names and semantics
   (`_mm256_add_ps`, `vaddq_f32`).
   - They are generated from vendor data, and each is tagged with its feature.
   - Vendor vector types (`M128`, `M128i`, `M256`, ...) are `distinct` over `Simd` and convert with `bitcast`.
   - Pointer-taking intrinsics are unsafe.
   - They lower straight to LLVM intrinsics with no Crux bodies. Conformance = differential tests against clang's
     headers. [T12, T9]
10. Operator interfaces (additions to the section 11 Operators table): `&` `|` `^` -> `BitAnd`, `BitOr`, `BitXor`; `<<` `>>` ->
    `Shl<Rhs = Self>`, `Shr<Rhs = Self>`; unary `~` -> `BitNot`. All have an associated `Output` and follow the
    table's rules (no `fails`, may trap). `+% -% *%` stay non-overloadable (arithmetic rules above).
11. A function compiled with features is not inlined into a caller without them (LLVM rule). This is documented
    and measured in the H7 kernels. [T8, T13]
12. Scalar math methods on `f32` / `f64` (`sqrt cbrt hypot exp exp2 exp_m1 ln log2 log10 ln_1p powf powi sin cos
    tan sin_cos asin acos atan atan2 sinh cosh tanh asinh acosh atanh floor ceil round round_ties_even trunc fract
    abs copysign signum clamp mul_add to_radians to_degrees`) are compiler-known, need no import and are
    correctly rounded: the same bits on every target and optimization level, never a platform libm. They do not
    set errno or trap (except `clamp`, below); domain errors give NaN, poles give infinity. `sin_cos` returns
    `(sin, cos)` (`(T, T)`); `clamp` passes a NaN `x` through and panics P0011 when `lo > hi` or a bound is NaN
    (as Rust's `clamp`; E0501 when both bounds are constant); `powi(n: i32)` is `powf(n as T)`. A program that calls none of them links no math code.
    `std::math` holds the f64 constants (`PI`, `TAU`, `E`, `SQRT_2`, `LN_2`, ...). [T8, T13]

```c
import std::arch;

@codegen::target_feature("avx2", "fma")
fn dot_avx2(a: Slice<f32>, b: Slice<f32>): f32 {
    // f32x8 lanes, mul_add, ordered reduce
}

pub fn dot(a: Slice<f32>, b: Slice<f32>): f32 {
    if (arch::has_feature("avx2") && arch::has_feature("fma")) {
        return dot_avx2(a, b);
    }
    return dot_scalar(a, b);
}
```

Build speed: `Simd<T, N>` instantiations are cached like other generics (P2), and vendor intrinsics have no bodies
to compile. [T9]
Deferred: scalable vectors (SVE, RVV), automatic multiversioning (`target_clones`), fast-math scopes (G math
library decides), `f128`, x87 `long double`.

## 6. Ownership and borrowing

```c
struct Counter {
    value: u32;
}

fn reset(counter: &mut Counter) {
    counter.value = 0;
}

fn example() {
    var counter = new Counter { value: 12 };
    reset(&mut counter);
    let next = move counter;
    // counter.value is now a compile error.
}
```

`new T { ... }` returns `own T` with deterministic destruction. Moving that owning handle does not move the allocation. Safe access through an owner uses `.`; `*owner` dereferences it as a place. Mutable access requires a mutable owner binding or an existing exclusive reference. At a typed borrow boundary, `&owner` and `&mut owner` may borrow the owned payload when `&T` or `&mut T` is expected; borrowing the handle itself requires an expected `&(own T)` or `&mut (own T)`. This is a built-in owner coercion, not a user-defined implicit conversion. Without an expected payload type, an explicit `&*owner` or `&mut *owner` identifies the payload unambiguously.

`new` always allocates from the program's global allocator, so `own T` is one pointer wide and is released through that allocator. A program replaces the global allocator at most once, by `@runtime::allocate` / `@runtime::deallocate` hooks in its root package (section 16, Freestanding targets and runtime hooks); it cannot be swapped at run time, and there is no implicit per-call allocator context. On freestanding targets `new` is a compile error (E0814) unless the program declares the allocator hooks. `new` stops the program when the allocator has no block (P0005); the fallible form `try new T { ... }` (RF1.l) instead returns `std::memory::AllocError.out_of_memory` from the enclosing function, which must fail `AllocError` or an error enum with one variant wrapping it (`try` rules, section 8): the payload is built first, dropped when the allocation fails, and the result is the same `own T` (released by the same allocator). `try new` of a closure is E0901. Other allocators are used through their own APIs, never through `new`: `arena.create(T { ... })` returns a borrow tied to the arena (section 6 loan and `ref struct` rules), pools return pool-specific owners, and containers take their allocator at construction.

Destroying an owning allocation destroys the payload and its fields, then releases storage with the allocator that created it. An allocator's context must remain valid for all outstanding resources. Containers may retain an owned, safely shared, or static allocator context; they cannot store an untracked borrowed allocator. Scoped arena APIs must prevent reset/destruction while dependent loans or owned region resources remain live. Region/arena lifetime inference beyond these audited APIs is outside v0. The audited list is sealed (std only, recognized by path; no user annotation adds to it) and is exactly `std::memory::arena::Arena.create` and `Arena.try_create`: they take the arena by shared reference and return `&mut T`, each result a fresh place disjoint from the arena and from every other result, holding a shared loan on the arena while it lives. `create` takes a `ref` T (R4-5, D1032): the result also carries every loan the moved value carries, live as long as the result (a closure env in the arena keeps its captures borrowed). Any other function returning `&mut` from only shared inputs is rejected. The sealed store list (R4-5, D1018) is exactly `std::memory::arena::ArenaList.push`: `ArenaList<ref T>` is a `ref struct` holding a shared loan on its arena, and a call `list.push(v)` on a local list adds every loan `v` carries to the list's own (as an assignment into the list would); a push onto a list reached through a parameter's reference or a field of another value is rejected (E0204). `pop_front` returns a `T?` holding the list's loans; `get(i)` (sealed, D1034) returns a `&T?` view whose referent carries every loan the list holds.

The compiler tracks each place as uninitialized, initialized, moved, shared-borrowed, or exclusively borrowed. At control-flow merges, a value is usable only when initialized on every incoming live path. Assigning a new value to an initialized owned place destroys the old value after the RHS has been safely evaluated. Self-move and overlapping move/reassignment are rejected.

For overlapping memory, any number of read-only loans or one exclusive loan may be active. An owner cannot be moved, destroyed, or invalidatingly mutated while a loan is active. Reallocation of a borrowed collection is therefore rejected. A `&mut` local or field reborrowed as a call argument is reserved until the call runs (a two-phase borrow, D1123): later arguments may read its place (`next(f, f.count)`), while writing it, borrowing it `&mut`, or passing a shared borrow of it on to the call is E0202 (an autoref receiver `v.push(v.len())` keeps its exclusive loan from the start, D129). Struct fields can be proved disjoint; dynamic indices are conservatively overlapping unless a checked library operation explicitly splits them (`slice::swap`, `slice::get_two_mut` / `try_get_two_mut` returning `TwoMut<T>` with two `&mut T` elements, `SliceMut.{get_two_mut, try_get_two_mut, split_first_mut, split_last_mut, split_at_mut}`, `ArrayList.{get_two_mut, try_get_two_mut}`; `slice::split_first` / `split_at` give shared parts). The unsafe split anchor `SliceMut.from_raw_parts_split(anchor, p, len)` builds such parts: each view holds the named `&mut` anchor's own loans (no new reborrow), so sibling views never conflict with each other, the owner stays borrowed while any lives, and none outlives the anchor's loans; that the views are disjoint, and that the anchor is not used while one lives, is the unsafe block's obligation.

### Field-scoped method receivers (D-C118, GE.2)

- Value-struct methods whose receiver is `self: &T` or `self: &mut T` (excluding `ref struct`, `extern`, destructors, `async fn`, `gen fn`, closures, and sealed built-in methods) track which fields of `self` their bodies read (`&`) or mutate (`mut`).
- Within the defining module, the compiler infers each such method's minimal receiver view as a monotone fixpoint across same-module `self` calls and narrows same-module calls to borrow only those field paths (`mut` or shared). Calling `world.emit(event)` while another field of `world` (`&mut world.bodies[i]`) is borrowed compiles without workarounds when `World.emit` only touches `self.events`.
- `pub fn` methods may publish an explicit field-scoped contract directly on `self`: `pub fn World.step(self: &mut World.{events, &velocities})` or `pub fn World.noop(self: &World.{})`. Inside `&mut T.{...}`, bare `f` / `mut f` permits exclusive access and `&f` permits shared access; `&T.{mut f}` is `E0201`. Nested paths (`a.b`) are permitted on value structs.
- Every written `.{...}` method body is verified against its declared receiver view (`E0201` on whole-`self` use or access to an unlisted/shared-only field); `ref struct`, `extern`, destructor, `async`, `gen`, closure, and interface-requirement signatures reject `.{...}` (`E0102` / `E0201`).
- Cross-module callers rely solely on the published `.{...}` contract (defaulting to whole `self` when omitted). `cruxc check --lint` and the editor warn (`W0929`) when a `pub fn` method's written `.{...}` view is strictly wider than its body needs, unless suppressed by an intentionality comment.

Function bodies are checked using signatures, input-origin information and local control flow; callers use the published dependency contract. Loans normally end at their last transitively dependent use, including values that retain references and deferred calls. Eventual closures must participate in the same dependency model. A prototype may conservatively retain loans longer but must advertise the limitation and use an unsupported/conservative-analysis diagnostic for otherwise supported patterns; it may not claim complete v0 borrowing conformance.

### Returned borrows and readable dependency contracts

- User functions may accept references and safely return borrows tied to those inputs. With exactly one borrowed input, a returned borrow depends on that input. For methods with a borrowed receiver, the default dependency is `self`.
- A function with no borrowed input may still return a shared borrowed result (`&T`, `Slice<T>`, a `ref struct` without `&mut` fields, or an optional / Result of one) whose every loan is static read-only data: a text literal, `@build::embed` / `embed_text` bytes, a static view constant, or a view derived from one (`"x".bytes()`): `pub fn blob(): Slice<u8> { return @build::embed("b.bin"); }` (D776, RF1.c D1029). Any other loan (a local, a `static`, a parameter value) is E0204 at the `return`; a `&mut` result with no borrowed input stays E0204 at the signature.
- With ambiguous sources (E0212), write a trailing `from NAME` clause: `fn find_named(items: &ArrayList<Item>, name: StringView): &Item? from items;`. An explicit clause can also select a different borrowed input instead of the receiver. The source must be a borrowed input; do not guess from body details or silently select the first parameter.
- Verify every returned reference against that contract. References to locals, expired temporaries or unrelated inputs remain errors. A result that depends on several inputs lists them: `from a, b` (D949) carries the union of the listed inputs' loans, so every listed input stays borrowed while the result lives and the body may return from any listed input. The list is never inferred: two or more borrowed inputs without `from` remain an error, and a duplicate or non-borrowed name is an error (interface requirements too). A field path (`from p.f`) names a single source: a list takes whole inputs only, so `from p.f, q` is an error. A mutable returned reference retains the relevant exclusive borrow; shared inputs cannot manufacture exclusive access.
- Returned references and optional references cannot outlive their source storage. Wrapping a borrow in an optional or another supported built-in value does not erase its dependency or evade last-use checking. Short call reborrows do not unnecessarily consume the original mutable reference.
- User-defined borrowed aggregates are `ref struct`s (below). Arbitrary independent lifetimes, self-referential structures and references stored in their own owners remain excluded. Globals cannot retain scoped borrows.
- Compiler-defined view/slice/reborrow primitives publish the same kind of input-dependency summaries and retain loans through derived views. They do not permit unchecked escape or unrestricted user-declared lifetime syntax.
- For example, a string-view operation may create a local view, but resizing or destroying its source while the view remains live is rejected.
- Scoped concurrency is a later compiler-recognized exception with mandatory scope joining, not permission for arbitrary functions to retain borrowed arguments.
- There are no user-written lifetime parameters, self-referential safe structs, or general pinning API in v0. Programs needing stable relationships use ownership or handles.

### Borrowed structs (`ref struct`)

```c
ref struct Tokens {
    text: StringView;
    pos: usize;
}

fn Tokens.over(text: StringView): Tokens {
    return { text: text, pos: 0 };
}

fn Tokens.next(self: &mut Tokens): StringView? from self.text {
    // The result depends on the text Tokens borrows, not on this call's `&mut self`.
}
```

- Only a `ref struct` may have borrowed fields: `&T`, `&mut T`, `Slice<T>`, `SliceMut<T>`, `StringView`, or another `ref struct`. The marker is explicit and part of the published interface; a borrowed field in an ordinary struct is an error, never an inferred API change.
- One scope: a `ref struct` value depends on every loan stored into it, at initialization or by later field assignment. Those loans stay live through the value's last transitive use. Storing `&mut T` or `SliceMut<T>` retains an exclusive loan. Through a reference, a borrow-carrying field may take only a value whose loans that field already holds (`self.rest = self.rest[1..n]`; an exclusive view moves out first: `self.rest = (move self.rest)[1..n]`). Any other loan -> E0204. The caller's view of the loans never grows. A field moves out through `&mut` only as the one `move` of the place the same statement stores (move-restore): the place is unreadable until that store, so the value names the root only inside the `move` and holds no `match` / `try` (E0201); a loan into the place or through its references live at the move conflicts (E0202); the field and every struct on the path need no cleanup (E0206); through `&` -> E0206. Across statements, a field of a `&mut` parameter's referent (one reference deep) may move out and leave a hole (`let s = slice::split_first_mut<T>(move self.rest);`): a loan into the place or through its references live at the move conflicts (E0202); reading the hole is E0201 (E0203 when moved on some paths), using an aggregate above it (`self` as a whole) E0206; a store of the whole field fills it, and it may carry the moved view's own loans or call results taken directly on them (`self.rest = move s.rest`), not a reborrow of the field or another loan (E0204); every exit (`return`, `try`, the end) with a hole left -> E0206. Any other move out through a reference -> E0902. A panic aborts without unwinding, so nothing observes the moved place.
- Storage: locals, parameters, return values, fields of other `ref struct`s and local fixed arrays only. A `ref struct` cannot be placed in `new`, `ArrayList<T>`, `Shared<T>`, owned containers, globals or ordinary-struct fields. Generic containers of `ref struct` values are rejected until generics specify them (section 11).
- Arrays and slices of borrowed elements (PF1.b, D1036-D1038): `StringView[N]`, `(&T)[N]`, `Slice<StringView>`. A fixed array holds the join of its elements' loans: an element read (`a[i]`) carries all of them, `&a` / `a[i..j]` carry them as the referent's loans, and an element write `a[i] = v` adds v's loans (the others stay). A store into an element through a reference (`SliceMut<R>`, `*(&mut a[i])`) is E0204; `(&R)[N]` of a ref struct `R` is E0902 (below).
- Function boundaries use the returned-borrow rules above; a returned `ref struct` depends on its `from` source. `from self.field` (a field path of a borrowed input) names the loans that field carries instead of the borrow of the input itself, so iterators can yield items that outlive one `next` call. When the input is a reference and the field carries an exclusive-kind loan (`SliceMut<T>`, `&mut T`; a generic `ref T` field offers no borrow, only a move out, so its items come from impls checked by this same rule), the result must be unreachable from the input after the return: the view moved out of the field or a part split from it (`slice::split_first_mut<T>(move self.rest).first`); a borrow of the field (`&mut self.rest[0]`, `&self.rest[0]` also through `&ItemsMut<T>`, a split of a reborrow) -> E0204. At the caller such results of different calls are disjoint, so several live at once (`let a = it.next(); let b = it.next();`); each still borrows what the field borrowed, so an access to that owner while one lives -> E0202.
- A `ref struct` whose fields are all copyable and contain no exclusive borrow is copyable; copies share its loans. Destructors and `linear` are permitted; destruction runs before its loans end. Self-referential `ref struct`s are rejected.
- Borrowed enums (R4-13, D948): `ref enum` is the tagged-union form of `ref struct`. Its payload fields may hold the borrowed types above (`ref enum Pick { none, one { r: &i32 } }`); a variant literal carries the loans stored into it, a by-value `match` moves them into the bindings, and reassigning a `var` to another variant adds the new loans. Every `ref struct` rule applies unchanged: one scope, storage (fields of `ref struct`s and payloads of other `ref enum`s, never `new`, owned containers, globals or plain fields / payloads), copyability, destructors before loans end. A plain enum payload holding a borrowed type is E0204 / E0207 with the hint "declare `ref enum`". A generic enum with a `<ref T>` payload must be a `ref enum` (E0207). `linear enum` and `linear ref enum` declare a linear enum (section 9).
- Limitation: loans from several sources share one scope, so all stay live while any is needed. Split the struct or use handles when this is too conservative. There is no lifetime-parameter syntax.
- A reference may point at a borrow-carrying value (`& &T`, `&Slice<T>`, `&mut &T`, `&R` of a `ref struct`); it carries the referent's loans, and stores through it follow the same-loan rule above (`*slot = other` with a loan the referent does not hold -> E0204). A call that may store into a `&mut T` parameter is that store at the caller (SA.12): when a function has a `ref` type parameter `T` and a parameter `d: &mut T`, every other parameter whose type mentions `T` may deliver a `T` into `*d`, whatever the body (`memory::replace<ref T>(dest, value)`, `memory::swap<ref T>(a, b)`). For a borrow-carrying `T`, `*d` a caller local place takes the loans each source carries (a `T` argument its own, a `&T` / `&mut T` argument its referent's) beside its own, like the assignment it stands for; through a parameter's reference each must be a loan `*d` already holds at the same position (`null`, a copy of a shared view it holds) -> else E0204. A source that mentions `T` in another shape (`T?`, `Slice<T>`) and carries loans -> E0204. A result `T from d` (the old value, or the value just stored: `return *d` is safe code) holds the loans `*d` held before the call and the ones the call stored, so it outlives none of them and an access to an exclusive loan's owner while it lives -> E0202. A container store (R4-5, D1023-D1025) is the same rule for a `d: &mut R` whose referent `R` carries borrows, is not `T` itself and can hold a value built from `T` (it mentions `T`, or has a reference position such a value coerces into: an `&mut FnMut` / `&Fn` view, an interface view; a view over unrelated borrows is no store) (`fn Graph.pass<ref F: FnMut(&mut Pass)>(self: &mut Graph, f: &mut F)`, `fn Bag.put(self: &mut Bag<T>, v: T)`): every by-value parameter that mentions `T` may be stored anywhere into `*d`. A whole caller local `*d` takes each loan such an argument carries at every borrow position of `R` (a later field read or move keeps them); inside the function, storing that parameter's own value (moved, not a reborrow of it) into `*d` is accepted; any other dest (a field of a local, a plain parameter's referent) follows the same-loan rule -> else E0204. A generic body still stores a source into `*d` only by the same-loan rule. A fn value of a container-store function (`let s = Box<&u32>.set`) carries no store plan -> E0902. Such a reference is a parameter type or a call argument; a local binding of one is E0902. A `StringView` carries the loans of the bytes it views, so `&mut StringView` follows the same rules (D776).
- Dropping a value whose destructor may read its loans (its own `drop fn`, a field's, or an opaque `ref T`) uses them where it is dropped: a `let`, `if let`, `match` arm or loop-init binding at its scope end and at every `return` / `break` / `continue` leaving it, a call temporary at the end of the enclosing block, a `[move x]` capture with its closure. Moving the value out ends its loans.

Do not substitute implicit heap promotion or unchecked escape analysis for a verified returned-borrow contract. Checked handles remain the recommendation for persistent relationships. Implement returned borrows and test them against the asset packer and a small Rhift API before broadening borrowed aggregates.

### Handles and shared ownership

`Store<T>` owns its objects. A `Handle<T>` contains store identity and a checked index/generation. Safe access validates all three. Generation exhaustion retires a slot; generation wraparound must not resurrect a stale handle. A handle's copyability does not imply that the pointed-to object is shared-mutable.

Store lookup creates only a scoped loan through a compiler-audited library primitive. Removal, relocation, and store destruction are forbidden while conflicting loans exist. Safe APIs cannot manufacture a reference from an arbitrary handle without validation.

Later `Shared<T>` uses explicit reference counting. Cloning the owner is explicit. Cross-thread sharing additionally requires a share-safe `T`; reference counting is not synchronization. Cycles may leak; weak ownership may be offered by the library. Ordinary object access never inserts hidden reference-count operations.

## 7. Control flow, optionals, and tagged unions

`if`, `else`, `while`, C-style `for`, `break`, `continue`, and `return` behave conventionally. Conditions require `bool`. A later range `for` is library iteration with a fixed language protocol, not arbitrary syntax expansion. Early prototypes can defer it explicitly.

Range `for` (L1, core-ergonomics.md section 1): `for (x in a..b) { }` counts `a` up to, not including, `b`; `a..=b` includes `b`. Both bounds have one integer type (a literal bound takes the other bound's type), are evaluated once before the loop, and `x` is an immutable copy of the counter. As the value of a binding, an assignment or a `return`, `a..b` is a `std::ops::Range<T>` and `a..=b` a `std::ops::RangeInclusive<T>` (two public fields `start`, `end`; copyable; no import needed, D628); `for (x in r)` over one counts a copy of `r` exactly like `for (x in r.start..r.end)` and needs an integer `T` (else E0102, D-C268); `for (x in &r)` or a `&Range<T>` value counts a copy the same way. `for (x in xs) { }` over an array `T[N]` or a view `Slice<T>` binds `x: &T` to each element in order; the loop holds a shared loan on `xs` for its whole extent, so mutating `xs` in the body is a borrow error (E0202). `for (x in &mut xs)` over a mutable array or a `SliceMut<T>` binds `x: &mut T` under an exclusive loan. A container with `as_slice()` / `as_mut_slice()` (`ArrayList<T>`) iterates its view the same way (D-C265). Any other iterable implements `std::iter::Iterator` (`next(self: &mut Self): Self.Item?`) or has `iter()` / `iter_mut()` returning one: the loop is `while let x = it.next() { }` over the iterable, which `for (x in it)` takes by value (a copyable iterator is copied; a non-copyable one needs `for (x in move it)`, else E0205) and `for (x in &mut it)` borrows. `xs.enumerate()` (L1 slice 6, D627) yields `(usize, Item)` pairs (`for ((i, x) in xs.enumerate())`, `&mut` elements with `(&mut xs).enumerate()`, and a zero-overhead counter loop over arrays / slices / containers with `as_slice()` / `as_mut_slice()`). Any binding destructuring pattern (`(a, b)`, `{ x, y: z }`, nested, `_`, `..`) works in the `for` head (`for ((k, v) in pairs)`). Anything else is E0102. There is no index form (`for (i, x in xs)` is E0003, D-C203). Labels, `break` and `continue` work as on C-style `for`. `while let PATTERN = value { }` (D-C221) re-tests `value` before each iteration and takes the same name or pattern forms as `if let` (including tuple and struct patterns), without `else`. A C-style `for` that only counts (`var i = a; i < b` or `i <= b`; `i += 1`; the body assigns neither `i` nor `b`'s root local; the range form would keep `i`'s type) draws lint warning W0920 (`cruxc check --lint`, the editor) suggesting `for (i in a..b)` (D-C219, D-C266); warnings never change the exit code.

Slicing (D632): `xs[a..b]`, `xs[a..=b]`, `xs[..b]`, `xs[a..]` and `xs[..]` on an array or view are a view of the source (`Slice<T>`, or `SliceMut<T>` when the expected type asks for one or written `&mut xs[a..b]`; `&xs[a..b]` is the same shared view). Out-of-range or reversed bounds panic `P0006`; constant ones on a fixed array are E0501. Arrays and views have no `slice` method (D-C205). On a `StringView` the same forms give a `StringView` of those bytes (D-C267): both ends must fall on a scalar boundary, else `P0006`; text views are read-only (`&mut s[a..b]` is E0104).

```c
let nickname: StringView? = null;
let display_name = nickname ?? "Unknown";

if let name = nickname {
    print_name(name);
}
```

`T?` is a real optional, not a hidden null bit pattern for every possible `T`. All ordinary types exclude `null`. Copying an optional requires copyable payloads; taking an owned payload consumes the optional using an explicit `move` scrutinee. Value scrutinees bind payloads by value under these rules. Borrowed matching requires an explicit borrowed scrutinee: named payloads in `match &event` bind `&T`, and payloads in `match &mut event` bind `&mut T`. Scalar reads use `*value`; matching does not implicitly copy borrowed payloads. Variant loans prevent conflicting mutation or replacement while a payload reference remains live.

```c
enum GameEvent {
    quit,
    resize { width: u32, height: u32 },
    damage { amount: u32 },
}

fn handle_event(event: GameEvent) {
    match event {
        .quit => stop_game(),
        .resize { width, height } => resize_window(width, height),
        .damage { amount } => apply_damage(amount),
    }
}
```

`match` is exhaustive and may be an expression. An arm expression is followed by a comma; a block arm may contain ordinary statements. Expression arms must have a common explicitly checkable result type. Blocks yield no value (no implicit tail), so in a value-producing `match` a block arm must leave: it ends in `return` or a `never` call such as a panic (E0102 otherwise), e.g. `err(e) => { discard retire(move tex); return err(e); },` (RF2.d.2, D1068; `break` / `continue` or nested control flow in such an arm are E0901 for now). There is no switch fallthrough. Variant patterns (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`) are sub-patterns too: tuple elements, struct / payload fields, `ok(..)` payloads; exhaustiveness treats them as columns (`(bool, E)` missing `(false, .b)` is E0310). `_` is an explicit catch-all; public extensible protocols should use it deliberately, not to suppress newly added variants everywhere.

### Integer-backed fieldless enums

A fieldless native enum may specify an exact fixed-width integer backing representation (`u8`, `i8`, `u16`, `i16`, `u32`, `i32`, `u64`, `i64`) after `:` and assign explicit constant discriminants to variants:

```c
pub enum MsgId: u16 impl hash::Hash {
    client_hello = 1,
    server_hello = 2,
    disconnect,            // auto-increments to 3
    inv_snapshot = 0x0104,
    player_pose  = 0x8001,
}
```

- Backing type and layout: the backing type must be one of `u8`, `i8`, `u16`, `i16`, `u32`, `i32`, `u64`, `i64` (E0102 otherwise). Its size, alignment, and signedness match the backing integer identically. Generics (`E0901`), `ref enum`, `linear enum`, custom destructors (`drop fn`), payload fields, and `wraps` variants (`E0102`) are disallowed; explicit discriminants on unbacked enums are also `E0102`.
- Discriminants: omitted discriminants start at `0` for the first variant or `prev + 1` thereafter. Out-of-range discriminants and auto-increment overflow past the backing integer maximum are `E0501`; duplicate discriminants across active or feature-gated variants are `E0101`.
- Sound explicit conversions: `e.raw()` (infallible, zero-cost, including `E.variant.raw()` and `(&e).raw()`) returns the backing integer; `E.from_raw(raw): E?` returns `null` for any unassigned value. Unchecked `as` casts in either direction are `E0605`.
- Operators & conformances: equality (`==` / `!=`) and `std::ops::Eq` conformance are synthesized automatically. `impl hash::Hash` is opt-in and synthesizes `fn E.hash` forwarding `e.raw()` to the backing integer's `Hash` implementation unless overridden by an explicit `fn E.hash`. `ops::Order` remains manual/opt-in.
- Safety boundaries: backed enums remain closed native enums — they are `Copy`, non-`Plain` (rejected by `memory::bitcast`, `zeroed`, and `bytes_of`), rejected by `Flags<E>` (`E0102`) and C ABI signatures (`E0609`), and retain exhaustive `match`. `meta::variants<E>()` exposes declaration-order `.tag()` while `.is(&e)` compares against the discriminant.

`if` expressions (D1107): in expression position `if c { a } else { b }` is a value: `let x = if n < 0 { -1 } else if n == 0 { 0 } else { 1 };`, also as a call argument, a field value, a `return` value or an operand (`if c { a } else { b } + 1`). An `if` at the start of a statement stays the statement form (`if (c) { .. }`, no value, `else` optional). The condition is any `bool` expression (parentheses optional, E0102 otherwise); `else` is required (E0003); `else if` chains nest. Each arm is a block whose final expression, written without `;`, is the arm's value; straight-line statements (`let`, assignments, calls, `discard`) may come before it, and the arm's locals end with it (a value borrowing one is E0204). This tail value exists only in `if` expression arms: function bodies and other blocks keep explicit `return`. An arm without a value must leave (`return` or a `never` call such as a panic), and an arm whose value is a `never` call (`else { process::exit(4) }`) joins any type, as a value `match` arm does. The arms need one common type (E0102); moves and borrows flow through each arm like `match` arms. `if let PATTERN = value { a } else { b }` is the same expression with a pattern, and `if let name = optional { a } else { b }` binds the payload in the then arm like the `if let` statement (a borrowed scrutinee `&opt` binds `&T`; a non-optional one is E0102). An arm may run any statements before its value, loops, `if` statements and `break` / `continue` included, or leave after them (D1121); such an `if` (and every `if let name =` one) runs before the rest of its statement (D1125): inside a larger expression everything the statement evaluates before it must be a constant, a read of an immutable local (not through `&mut` or a raw pointer) or a borrow of a local path, and it may not sit in a `match` arm or after `&&` / `||` / `??` (elsewhere E0901: bind it with `let` first). An arm that always leaves before its value is E0102 (the value is never reached), and so is an `if` whose arms all leave when no type is expected (D1119: write the statement). In an `async fn`, `await` may appear in an `if` expression's arms and `else if` conditions (D1118) and in `if let PATTERN` / `match` expression arms (D1124; the scrutinee is a place or owns no resource, as for a `match` statement whose arms await). The expression binds like `match`: `if a { x } else { y } * 2` multiplies the whole `if`.

Divergent loops: `while (true)` (literal `true`) with no `break` targeting it never completes normally, so code after it is unreachable and a missing return after it is not an error.

Labeled loops: `name: while (...)` / `name: for (...)` names a loop; `break name;` leaves it and `continue name;` starts its next iteration from any loop nested inside, running the cleanup of every scope left, as a plain `break` does. Labels go on `while` / `for` only and live in their own namespace; an unknown, shadowing or unused label is an error. No labeled blocks or `break` with a value.

### `never` result

`fn f(): never` never returns normally. `never` is valid only as a result type (including `extern <abi> fn` types).
A body that can reach its end or a `return` -> E0815. A call to a `never` function ends reachability, like
`while (true)` without `break` (divergent loops above). Used by panic hooks, `std::process::abort`/`exit` and entry
points. [T7: smallest form, not a general bottom type; T4]

No unchecked optional-unwrapping punctuation is introduced. A checked library unwrap may trap, but normal code uses matching or a default.

## 8. Errors and panics

```c
enum LoadError {
    not_found,
    io wraps IoError,
    parse wraps ParseError,
}

fn load_profile(path: StringView): Profile fails LoadError {
    let text = try read_text(path);          // fails IoError -> LoadError.io
    let profile = try parse_profile(&text);  // fails ParseError -> LoadError.parse
    return ok(move profile);
}
```

`fn f(): T fails E` is declaration sugar for a return type `Result<T, E>`. A void function can use `fn f() fails E`; its success return is `return ok();`. Fallible functions must return an appropriate result on every normal exit. Ordinary void functions may fall through.

- `ok(value)` and `err(error)` are contextual result constructors. Their payloads inherit return position as defined in section 5. Elsewhere, transferring an existing noncopyable input requires `move`.
- `try expression` evaluates once. On success it yields the payload; on failure it returns that error result from the current function and runs ordinary scope cleanup.
- The enclosing function must declare the same error type, or an error enum that declares a wrapping variant for it. Otherwise different error types require an explicit mapping, for example `.map_error(convert_error)`.
- Wrapping variants (user 2026-11-18): inside an error enum, `name wraps E` declares a variant with one field `cause: E` (`match` binds it as `.io { cause }`). When `try`, `return` or an `=>` body meets a `Result<_, E>` expression (any expression of that type, not only a direct call: D-C211) in a function that `fails Outer`, and `Outer` declares exactly one variant wrapping `E`, the error is wrapped into that variant; the source error is kept intact. A generic error enum may declare `inner wraps E` with `E` one of its type parameters only when that is its sole `wraps` variant; this is checked at the enum declaration, so no substitution can make two variants wrap the same type (D-C210). One step only: wrapping never chains (`A wraps B`, `B wraps C` does not let a `fails A` function `try` a `C`), no implicit conversion graph is searched, and nothing user-written runs. Two variants wrapping the same `E` in one enum is a compile error. `E` is matched by exact nominal type (after generic substitution); optionals, references and `Result` itself cannot be wrapped. Explicit `err(...)` construction never wraps implicitly. Error-return traces record the wrap site like any failing `try`. Tooling (`crux doc`, LSP hover) lists wrapped types under the enum and `@fails`.
- `return other_fallible_call();` directly returns a compatible result without an extra `try`.
- Results MUST be handled, propagated, returned, or explicitly discarded with `discard expression;`. Accidental unused results are errors. Explicit discard is linted in strict profiles, not universally forbidden.
- `match` handles errors locally. There is no catch stack, implicit exception propagation, or hidden cross-function unwinding.
- Destructors and deferred actions cannot return an error to a scope that is already exiting. Fallible finishing operations are separate explicit calls.

Error-return traces are a tooling aid, not semantics. When enabled, each failing `try` and each `return err(...)` records its return address in a per-thread buffer, reset when a new error starts; success paths pay nothing. Enabled by default in debug and fast-dev profiles, disabled by default in O2 release (opt-in flag). Buffer size is a build setting (default 32 most recent frames). `crux test` failures and, later, fallible `main` print the trace with source locations from debug info; `std::debug::error_trace()` exposes it. Enabling or disabling traces never changes program behavior.

Panics represent violated runtime safety checks or unrecoverable programmer errors. Default behavior records location and aborts without unwinding. A panic on any thread aborts the whole process with the same status as a main-thread panic; once a hosted program has started a thread (`std::thread`), the panic line names the panicking thread (`thread '<name>' panicked at <location>: ...`) and exactly one panic prints: a concurrent panic on another thread waits for that abort, so panic output never interleaves (D868). Freestanding targets supply the required panic hook (`@runtime::panic`, section 16 Freestanding targets and runtime hooks; missing hook E0811), which cannot return normally. No safe API may turn a panic hook into resumption past a failed safety check. Stack traces are best-effort tooling, not guaranteed portable semantics.

Stack exhaustion (deep recursion or large local values) is a panic category: `P0007 stack overflow`, reported with a best-effort source location. Implementations must probe stack frames so exhaustion never skips a guard page or corrupts memory. Until the runtime handler exists (OS layer), the probed OS fault ends the process without the message. Maximum value size and default stack size are implementation limits, documented by each implementation and diagnosed at compile time where static.

Allocation follows an explicit library contract: ordinary allocating operations abort on OOM through the configured handler; `try_` allocation/reservation APIs and `try new` (section 6) return `AllocError`. An optional becomes a result with `std::option`'s `x.ok_or(error)` (`T?` -> `T fails E`), so `try` takes it. OOM handlers do not resume failed allocations. APIs promising recovery specify transactional state on failure. This choice must be documented rather than suggesting all allocations participate in `fails` automatically.

## 9. Construction, destruction, and defer

Factories are named functions. Each field is initialized before publication. If evaluation fails during construction, initialized fields are cleaned up in reverse initialization order. No destructor runs on an incomplete outer object; initialized fields remain independently owned until construction completes.

A field may declare a default: `struct Config { retries: u32 = 3; }`. The default is a constant expression (section 13 rules; no runtime calls, allocation, or side effects); `null` defaults an optional field of any `T`, as it does a `const C: T? = null` (RF2.d.2). An initializer may omit defaulted fields; every field without a default must be given (E0103). A trailing `..` (`WindowConfig { width: 1280, .. }`, `{ id: 2, .. }`) marks the omission for readers and changes nothing else (D1026; omitting without it stays valid, as in `draw(&s, { scale: 2.0 })`). The default is checked once, in the struct's module, so its names resolve there; a static initializer takes the same defaults. Defaults on a generic struct's fields are E0901 for now (RF1.a). Private fields and their defaults stay governed by the defining module: an initializer outside it cannot name private fields, so a type with private fields is still built by its factories.

Compiler-recognized destructor syntax:

```c
drop File {
    // `self: File` is the owned, fully initialized object.
    close_handle(self.handle);       // audited wrapper
    pool.give_back(move self.buffer); // fields may be moved out
    // Fields not moved out are destroyed after this body.
}
```

- There is at most one destructor per type, declared in its defining module. It is not an ordinary callable method and cannot be invoked by name; it runs only through ownership cleanup.
- `self` is implicitly declared as the owned object (`self: T`). Passing is by address in the ABI; no copy is made.
- The body may move or destructure fields out of `self`. It cannot move, store, or return `self` as a whole, publish a reference to `self` or its remaining fields beyond the body, declare `fails`, or suspend. The object's own destructor never runs again (no resurrection).
- After the body, fields still owned by `self` are destroyed in reverse declaration order. Ordinary aggregates need no custom destructor.
- Safe destruction runs once on ordinary exit, early return, error propagation, reassignment, and completed cancellation. Moving ownership transfers cleanup responsibility.
- A moved-from field makes its aggregate unusable until reinitialized. Partial moves are forbidden for types with custom destructors and may initially be rejected for all aggregates with an explicit limitation diagnostic.
- Destructuring (R4-4, L2.2): `let T { a, b: x, .. } = move v;` or untyped `let { a, b: x, .. } = move v;` (or `var`, and recursive tuple/struct subpatterns such as `let { a: (u, v), b: { c, .. } } = move w;` or borrowing `&T`) moves each listed field into a new binding (`b: x` renames) and ends `v` as a whole: a linear root's obligation is consumed and the struct's destructor never runs. Tuple and struct patterns also match inside `match`, `if let`, and `while let` arms. Fields hidden by `..` drop at the end of the statement, in reverse declaration order (D-C323); without `..` every field must be listed (`E0102`, as are unknown, repeated and wrong-type patterns). `..` cannot hide a linear field (`E0208`) or one holding a result (`E0301`). A linear struct is destructured only in its defining module (`E0208`, the hint names its consumers), and so is a struct with a destructor (`E0206`), since destructuring skips the destructor; any other struct may be destructured wherever its fields are visible (a listed private field is `E0111`; `..` may hide one). A noncopyable value needs `move` as for any binding (`E0205`); `v` is moved afterwards (`E0201`).
- Destructors are not guaranteed after abort, process kill, or power loss. Deterministic cleanup is not a promise that destructor bodies never block.

```c
hide_cursor();
defer restore_cursor();
try run_interaction();
```

`defer call_expression;` registers one call at the end of the current lexical block. The receiver and arguments are evaluated at registration, left to right. Owned arguments must be transferred explicitly and remain owned by the deferred action. Borrowed arguments retain their loans until execution, potentially restricting intervening mutation or movement. A deferred call cannot be fallible or async. v0 does not include arbitrary defer blocks or control transfer from deferred code.

Cleanup uses one reverse-registration sequence for initialized locals and deferred actions: an initialized local registers destruction; a defer registers its call. A move disarms the old local's cleanup. This ordering ensures later deferred actions run before earlier-owned locals they borrow. The compiler checks captures rather than relying only on ordering.

Do not manually close a resource with `defer` when its owner already guarantees the same close. Use explicit `finish`, `flush`, or `commit` calls returning `fails` when successful completion matters, leaving destruction to release resources.

There is no error-only `defer` (SA.8): cleanup on an error exit comes from owners (`drop`), a `defer` whose call checks a success flag the function sets last, or a `linear` guard that only the success path consumes. Zig's `errdefer f();` is `E0003` with a note naming these forms (D-C307).

A deferred action may not own a linear value unless the deferred call consumes it by value (D-C213).

### Linear types (must finish)

```c
linear struct BufferedWriter { file: File; buffer: u8[4096]; used: usize; }

fn BufferedWriter.finish(self: BufferedWriter) fails IoError { ... }
```

- A `linear` type's value must be consumed before every success exit of its scope: moved into a function or field that takes it by value, returned, or moved into another linear owner. Letting it fall out of scope on a normal exit, overwriting it by reassignment, or `discard`-ing it is a compile error naming the consuming functions (`E0208`). So are an expression statement or a `match` statement whose value is linear, `_` / an omitted field over a linear payload, and selecting a field of a linear temporary (`make().n`).
- Consumers (D-DF2): a by-value `self` method of the type, declared in the type's module, ends the value; its body destroys `self` normally (destructor, then fields) on every exit. Outside that, only a move ends a linear value. A linear root is one obligation beside its fields' obligations: moving a linear field out of a holder ends the field's obligation, never a linear holder's own.
- Cancellation of an operation or generator is an error exit. At construction and at each suspension every live linear obligation in the frame must have a synchronous rollback destructor (E0208). Cancellation runs cleanup once for each initialized value still owned by the frame. A value moved to another owner carries its duty with it. This applies to concrete generic frames too. The generated frame itself has guarded cleanup and acquires no additional linear obligation from its type arguments.
- A generated operation or generator can acquire linear values in its body. Its cleanup must remain available regardless of its signature. For a generated frame or a value that owns one, `memory::forget` is E0102 and a safe `Uninit.write` is E0830. This also applies through generic calls after substitution. Ordinary moves and storage in owners that run cleanup remain valid.
- The same restrictions apply to any `own Fn`, `own FnMut` or `own FnOnce` callback, including one with trivial captures. Type erasure hides whether the environment owns a frame. A borrowed callback or a function pointer owns no such environment.
- A generic struct or enum with a destructor can store elements outside its visible fields. Its type arguments therefore carry the same restrictions on skipping cleanup. Borrowing views only inherit those restrictions through fields they own. At cancellation, an owning instance with a linear type argument must provide rollback for the instance and every live linear element. When the element has no visible field, assume it may be present.
- A store through a reference to a linear place (`*slot = v`, `h.t = v` with `h: &mut Holder`) is `E0208` (it would drop the old value unconsumed), unless it refills a field moved out earlier in the same body (D-C320).
- `new` of a linear value is `E0208` (an owner's drop could only leak it, D-C319). Attempting to forget a linear value with `memory::forget` is `E0102`. A plain type parameter (`fn f<T>`, `struct S<T>`) given a linear argument is `E0126` (declare `<linear T>`, D824 / D-C321). `<linear T>` bodies carry the same obligation (DF.4b).
- On an error exit (failing `try`, `return err(...)`) a live linear value is cleaned up normally: its destructor if declared, then its fields. Only a literal `return err(..)` counts as an error exit; returning a computed `Result` is a success exit (D-C322). Panics abort (section 8), as for every type.
- An aggregate or array with a linear field or element is linear; `linear struct` / `linear enum` (`linear ref enum`) declare a linear type outright (D-C326). A linear enum is consumed by a by-value `match` whose arms consume their linear bindings; a linear enum with a destructor cannot be matched by value yet (E0206, D-C327). Generic containers of linear values are specified with generics (section 11). In std (RF2.d.3, D1069-D1071), `memory::replace` / `swap` take a linear `T`, and `ArrayList<linear T>` of linear elements is itself linear: it moves elements in and out (`push`, `pop`, `insert`, `remove`, `swap_remove`), borrows them (`list[i]`, `len`), and ends only through `destroy_empty` (a panic if elements remain); members that would drop or view elements (`clear`, `truncate`, `as_slice`) are re-spelled `fn ArrayList<T>.m` without `linear`, which narrows a member of a `<linear T>` owner to non-linear arguments (E0126). A generic struct or enum declared `<linear T>` is linear whenever its `T` argument is, whether or not a field holds a `T` by value: the prefix claims ownership, so a type keeping its `T` behind a pointer (`thread::JoinHandle<R>`) keeps the obligation (D869). Staged: arrays / views of linear elements are not implemented yet (E0901).
- Linear types are never copyable. A `c struct` cannot be linear.
- Use linear types where silently skipping a fallible finishing step loses data (buffered writers, transactions, commit protocols). Ordinary resources keep a plain destructor.

## 10. Text, bytes, arrays, and paths

`String` is owned growable valid UTF-8. `StringView` is a read-only borrowed valid UTF-8 view, using the loan rules in section 6. String literals are immutable static views and do not allocate. Conversion to owned text is explicit:

```c
let label: StringView = "Will";
let name = String.from("Will");
```

- Length APIs distinguish byte count from Unicode scalar count. There is no misleading integer character-index operation.
- `char` is one Unicode scalar value (0..=0x10FFFF except surrogates 0xD800..=0xDFFF), 4 bytes, represented as `u32`. Literals `'a'`, `'\n'`, `'\u{1F600}'` (escapes as in text literals, plus `\'`) hold exactly one scalar; `b'a'` is a `u8` byte literal (ASCII or `\xNN` for any byte, R6a.9g). `char` compares (`==`, `<`, ...) but has no arithmetic; `c as T` converts to any integer `T` through the scalar (checked like `u32 as T`), and `char.from_u32(x): char?` is the only integer-to-`char` conversion (`null` for a non-scalar; a constant non-scalar is E0501).
- Byte access and scalar iteration are explicit. Grapheme segmentation, normalization, locale-aware comparison, and case mapping belong in versioned libraries; byte equality is not normalization-insensitive equality.
- Arbitrary bytes use `ArrayList<u8>` or borrowed byte slices. Converting bytes to text validates UTF-8 or explicitly requests lossy replacement. String mutation cannot invalidate UTF-8 through safe byte writes.
- Slicing text validates range and scalar boundaries, and retains the source loan. A mutable byte slice cannot be used to corrupt a live text value.
- `Path`/`PathView` preserve OS path representations. Converting a path into display text may be fallible or lossy explicitly. Cross-platform text does not imply every filename is UTF-8.
- C strings require explicit termination and embedded-NUL validation. Native text is not implicitly a `char*`.
- Fixed arrays use `T[N]`; initializers use `[a, b, c]` with an expected element type. Indexing is bounds checked. Elements may be noncopyable or have destructors (DF.1a): they drop in reverse index order, and a literal left by `try` midway drops the elements built so far in reverse. An element type that holds a result is E0301 (each result is handled where it is made). Dynamic arrays own contiguous elements, and growth is prohibited during conflicting loans.
- Slice representation includes length. v0 exposes borrowed slices through compiler-known view types and operations, not an unrestricted user mechanism for returning references.
- Formatting into a writer/buffer is distinct from allocating formatted text. Format-literal checking is a bounded compiler-supported operation, not a general macro expansion interface. Interpolated strings (`$"...{expr,align:format}..."`), raw literals (`"""`) and constant-only `+` on text follow C# semantics with the core deviations: no bare allocating interpolation, invariant formatting, compile-time format checks. Staged (R5.9a): `std::fmt::Buffer.try_write($"...") fails FormatOverflow` formats integer (`D X x B` + minimum digits), `bool`, `char` and text holes with `,alignment`; R5.9b (D1115-D1117): `f32` / `f64` holes print the shortest round-trip text by default and `F[n]` fixed notation (exact value, half to even; `F` = `F2`), non-finite values as `NaN` / `Infinity` / `-Infinity`, `E e G` not yet (E0901); `f32.from_bits(b)`-style static calls reach functions a module declares on a scalar type (D1113); a hole of a named type conforming to `std::fmt::Describe` (`String`, `io::Error`, user types) formats as its `description()` text and takes no specifier (SA.7), any other named type is E0102 whatever its methods; every hole runs once, left to right, even after an overflow, which leaves the buffer unchanged; a bad format is E0125.
- Hashing (R5.10a, D962): `std::hash::Hash` (`fn hash(self: &Self, state: &mut SipHash13)`), `Hasher` (`write`, `finish(): u64`) and `SipHash13` (keyed SipHash-1-3, 64-bit output, the reference vectors of Aumasson + Bernstein's design). Every built-in integer type, `bool` and `char` conform (`u32 impl Hash;` in `std::hash`): integers feed their two's-complement little-endian bytes, `bool` one byte 0 / 1, `char` its scalar as `u32`; text goes through `write_str` (UTF-8 bytes then `0xff`). User types implement `Hash` explicitly (no derive). Staged: `Hash.hash` names the concrete `SipHash13` until interfaces declare generic methods (then `fn hash<H: Hasher>`), and `StringView` / `Slice<u8>` have no conformance until std may conform compound built-ins.
- Hash map (R5.10b, D962, D963): `std::collection::Map<K: Hash + ops::Eq, V>`, open addressing with one control byte per slot (empty / tombstone / 7-bit hash tag) probed in aligned 8-byte groups (one word compare per group), power-of-two slot counts, 7/8 load factor counting tombstones. `entry(k)` probes once (`or_insert` / `try_or_insert` / `or_insert_with` / `and_modify` / `get_mut` / `insert` / `remove`); `retain(f)`, `iter_mut()` (`KeyValueMut { key: &K, value: &mut V }`) and `values_mut()` change entries in place. `insert(k, v): V?` returns the replaced value (the stored key is kept), `get` / `get_mut` / `remove` take `&K`, `get_or_insert(k, v): &mut V`, `for (kv in map)` yields `&KeyValue<K, V>` in unspecified order (`keys()` / `values()` alike); iterators and `get` results borrow the map. Keys hash with keyed SipHash-1-3: `Map.new()` uses a fixed key until std has OS randomness, `with_seed(k0, k1)` picks it. Growth stops the program on allocation failure; `try_insert` / `try_reserve` return `AllocError` with the map unchanged.
- Hash set (R5.10c, D-C289): `std::collection::Set<T: Hash + ops::Eq>` = a `Map<T, Present>` (zero-sized value), so table, hashing and growth rules are the map's. `insert(v): bool` is `true` for a new value (a duplicate is dropped, the stored value stays), `remove(&v): bool`, `take(&v): T?`, `get(&v): &T?`, `for (v in set)` yields `&T`; `is_subset` / `is_superset` / `is_disjoint`, and `intersection` / `difference` iterators borrow both sets. `try_insert` / `try_reserve` return `AllocError` with the set unchanged.
- Allocator choice is visible at owning-container construction; default-allocator conveniences must be documented. Allocation-free `std` facilities require no scheduler or allocator.

### Array repeat literal and lengths

`[value; N]` creates an array of `N` copies of `value`. It requires an expected type `T[M]` with `N == M`. `value` is checked against `T` and must be copyable, or be the constant `null` for an optional `T` (each slot starts as a fresh `null`); it is evaluated once. `[a, b, c]` keeps its existing meaning.

An array length is a compile-time integer constant expression of type `usize`: integer literals, names of declared integer `const` items, and `+ - * /` (plus parentheses) over them. Overflow, division by zero and negative results are compile-time errors. `const fn` calls become valid lengths once constant evaluation of `const fn` exists; until then they are rejected with an unsupported-feature diagnostic.

### Views

- `Slice<T>`: shared view of contiguous `T` (pointer + length). Created from a shared borrow of an array or an existing view where `Slice<T>` is expected.
- `SliceMut<T>`: exclusive mutable view of contiguous `T`. Created from `&mut` of a mutable array place or an existing `SliceMut<T>` where `SliceMut<T>` is expected. Follows exclusive-loan rules; a `SliceMut<T>` coerces to `Slice<T>` as a shared reborrow.
- Element access: a noncopyable `x[i]` is borrowed (`&x[i]`, a method call) or replaced, never copied (E0205) or moved out (`move x[i]` is E0206: take it with `memory::replace(&mut x[i], v)`, exchange two with `slice::swap(view, i, j)`). `x[i] = v` drops the old element after `v` is evaluated (section 6). Arrays and views (`Slice<T>` / `SliceMut<T>`) take any element type except linear ones.
- Compiler-known operations on arrays and views: `x[i]` (bounds checked), `x.len()`, and `x[start..end]`. `slice` checks `start <= end <= len` at run time (panic: index out of bounds), returns a view of the same mutability as its operand (a shared view from shared access), and carries the operand's loan. Slicing `xs[a..b]`: L1, D632, D-C205 (the range form replaces the `slice` method at L1).
- Both are compiler-known names available without import, like primitive types.

### Bytes to text and text-type imports

- `std::string::utf8::view(bytes: Slice<u8>): StringView fails Utf8Error` validates and returns a view carrying the loan of `bytes`. It is written in Crux: the validator is ordinary std code, followed by one reviewed `unsafe` primitive that retypes a validated byte view as `StringView` without checking.
- `Utf8Error` reports the byte offset of the first invalid sequence and its kind.
- Explicit lossy replacement (`U+FFFD`) arrives with owned `String` and allocators. Until then, std provides checked validation and a decode-next operation that reports each invalid sequence, so callers can replace it themselves.

String literals have type `std::string::StringView` without any import. Naming `StringView` or `String` in source requires an explicit import (`import std::string::StringView;`) or a qualified path. The only implicit names are primitive types and compiler-known views (`Slice<T>`, `SliceMut<T>`).

`StringView` is ordinary std source (D780): `pub ref struct StringView { data: Slice<u8>; }` in the leaf module `std::string::view` (no allocator, no collections), marked `@runtime::lang_item("StringView")` so the compiler knows it as the literal type. A unit with a text literal or the name `StringView` loads that leaf; `import std::string::StringView;` names it without loading `std::string`. Its loans are the general `ref struct` rules (section 6): a literal's view borrows static text, a view built from bytes carries their loans, and a `StringView` field in a plain struct is E0207. `bytes()` / `byte_len()` are leaf methods; the text methods (`starts_with`, `find`, `split`, ..) live in `std::string` (D778).

Byte strings (R6a.9g, D-C280): `b"..."` is a static, read-only `Slice<u8>` of the bytes written: ASCII characters plus the escapes `\n \t \r \0 \\ \' \" \xNN` (any byte, exactly two hex digits); no NUL is added, there is no `\u{...}` and no raw form (D-C282). A non-ASCII source character in `b"..."` or `b'...'` is E0009, a bad escape E0007 (`b'...'`: E0008).

C string literals (R6a.9f, D-C262): `c"..."` has type `std::ffi::CStr` and `w"..."` type `std::ffi::WStr`, both without an import; the prefix is part of the token. The body uses the `"..."` escapes (no raw form, D-C270); the value is static, NUL-terminated data (UTF-8 bytes / UTF-16 units), and a decoded NUL inside is E0010. Accessors: `ptr()` (`const c_char*` / `const u16*`, pointing at NUL-terminated data), `len()` (units without the NUL), `bytes()` (`CStr`, `Slice<u8>`) / `units()` (`WStr`, `Slice<u16>`). Neither converts implicitly to `StringView` or to a pointer (rule 11: the C boundary is spelled `.ptr()`). Both are std lang item `ref struct`s (`CStr { data: Slice<u8> }`, `WStr { data: Slice<u16> }`, leaf module `std::ffi::cstr`, SA.5 D785), so the ref struct rules of section 6 apply: a literal borrows static data, a generic parameter takes one only as `<ref T>` (E0213), a plain struct field cannot hold one (E0207). An owned `std::ffi::CString` / `WString` lends one through `as_cstr()` / `as_wstr()` (R6a.9f slice 3): a view that borrows the owner (`from self`, so it cannot outlive or watch a move of it); `StringView.to_cstring()` / `to_wstring()` copy into a new owner (`fails NulError`).

## 11. Generics, interfaces, and closures â€” later milestone

```c
interface Drawable {
    fn draw(self: &Self, canvas: &mut Canvas);
}

fn draw_one<T: Drawable>(value: &T, canvas: &mut Canvas) {
    value.draw(canvas);
}

struct Sprite impl Drawable {
    texture: Handle<Texture>;
    position: Vec2;
}

fn Sprite.draw(self: &Sprite, canvas: &mut Canvas) {
    // Implementation.
}
```

Interfaces are nominal and conformance explicit. `Self` names the conforming type inside an interface and in every `fn T.m` of a conforming type. Specialization, higher-kinded types, implicit extension search, and `where` clauses are excluded initially.

- Bounds: a type parameter may list several interfaces joined by `+`: `fn insert<K: Hash + Eq, V>(map: &mut Map<K, V>, key: K, value: V)`.
- Read-only bounds through a reference (SO.2, D-B8): `&T` / `&mut T` meets a bound `I` when `T` does and every requirement of `I` takes `self: &Self` first and names `Self` nowhere else (no other `Self` parameter or result, no associated types or constants, no generics). The instance's bound calls read through the reference. So `std::string::view::Text` (`fn view(self: &Self): StringView from self`, D938) and `std::path::PathLike` take `&name` / `&path`: `env::var_os(&name)`, `fs::exists(&path)`, `s.push_str(&other)`. An interface like `Eq` (`other: &Self`) still needs `T` itself: `&T` for it is E0414.
- Associated types: an interface may declare `type Name;` members, referenced as `Self.Name` or `T.Name`; a generic struct's fields and its methods (signatures and bodies) project the struct's params the same way (`struct Core<B: Backend> { raw: B.Device; }`, `fn Core.get(self: &Core<B>): &B.Device`; an instance's field is the argument's type, RF2.d.2). A conformance defines each exactly once, at module scope in the conformance's module: `type T.Name = X;` (`type Bytes.Item = u8;`). The short form is valid only while exactly one conformance of `T` declares `Name`; otherwise the definition and every use qualify it with the interface: `type Vec3.Mul<f32>.Output = Vec3;`, `Vec3.Mul<f32>.Output` (E0416 for an ambiguous short form). An associated type may carry interface bounds (R4-2, D1013): `type Dev: Device + ops::Eq;` makes every conformance's `Dev` implement them (E0414 at the `type X.Dev = Y;` definition otherwise), and in a generic body with `R: Rhi` the projection `R.Dev` has those bounds, so `r.device().id()`, `R.Dev.make()` and passing an `R.Dev` to a `<D: Device>` parameter type-check once and dispatch per instance; marker bounds (`Copy`, `Plain`, `Share`, `Transfer`) on an associated type are E0901, and only one projection level carries bounds. No defaults on associated types initially; one fixed rule instead (user decision 2026-11-22): a bound on a `std::ops` operator interface with an `Output` (arithmetic, `Neg`, bit operators, shifts; bare or with arguments, `T: ops::Mul<f32>`; not `Index`) implies `Output = T` in the generic body, so operator results chain (`a + b + c` is a `T`); a type whose conformance has another `Output` cannot stand for such a `T` (E0420). An explicit `Output = X` bound may come later. Each implementing type therefore has one associated type per interface, which the range-`for` protocol relies on:

```c
interface Iterator {
    type Item;
    fn next(self: &mut Self): Self.Item?;
}
```

- Associated constants (R4-11): an interface may declare `const NAME: T;` members (a scalar type naming no `Self`; no default, E0901). Each conformance defines every one at module scope in the conformance's module, `const X.NAME: T = expr;` (`const G0.SLOTS: u32 = 3;`), with the declared type (E0413 on a mismatch, a missing one is E0412, a `const X.N` that names no requirement is E0413). Uses read `T.NAME` in a generic body with `T: I` (resolved per instance, a compile-time constant there) and `X.NAME` on a concrete type; a name two bounds declare is E0416, and so is one `const X.N` meant to serve two implemented interfaces that both declare `N` (D1011, D1012, D1016). `T.NAME` as an array length in a generic body is not supported yet (E0901, D1015); `X.NAME` is.

- Const generics: integer parameters `const N: usize` (any integer type) on structs, functions and interfaces: `struct Mat<const R: usize, const C: usize> { m: f32[R][C]; }`, `fn sum<const N: usize>(values: &f32[N]): f32`. Arguments are constant expressions; no type-level computation beyond section 5 constant arithmetic.
- Borrowed type arguments: `<ref T>` admits borrowed args (references, views, ref structs); a plain `T` given one is E0213 with the hint "declare `<ref T>`" (`<linear ref T>` = both prefixes). A `T` value is stored only where a ref struct may be (section 6): an aggregate with a `T` field is a `ref struct` (E0207), `T[N]` is an array of borrowed elements (section 6, D1039). Without `Copy` a `T` value may hold an exclusive loan, so it moves; moving it while a loan on it is live is E0202, as for any value (an instance may give `T` a destructor). Returned-borrow defaults (section 6) count a `ref T` input as a borrowed input: `fn id<ref T>(x: T): T` returns from `x`; two such inputs need `from`. An associated type is owned unless declared `ref type X;`: a conformance giving a plain `type X;` a borrowed type is E0204 ("declare `ref type X;`"). A result typed `Self.X` (X `ref`) borrows only the loans the `self` value holds, never the receiver borrow: the implementing method names a borrowed field (`fn Items.next(self: &mut Items): &u32? from self.s`); a lending impl (`from self`, written or default) is E0204. In a generic body `I.X` of a `ref type` is an opaque loan set stored like a `ref T` value, and a bound call's `I.X` result on a `&Self` / `&mut Self` receiver lies in the loans the receiver's referent holds, not in the receiver borrow (it may outlive the call and be returned `from it`; two live items from one receiver stay E0202, since `I.X` may be `&mut`), so a requirement whose result names a `ref type` must take `self` first and write no `from` (or `from self`): any other source is E0204 at the requirement. A value that holds loans and may run a destructor (a ref struct with one; in a generic body a `ref T` value or a ref struct over `T`) uses its loans when it is dropped: they last to its scope end or the `return` / `break` / `continue` that leaves it, not its last use (E0202; moving it out ends them). An `Fn` / `FnMut` / `FnOnce` bound implies `ref` (a closure may borrow its captures): `<F: Fn(): i32>` is `<ref F: Fn(): i32>`, and a closure in the body captures such an `f` by reference (`&f`, or `&mut f` to call an FnMut one); the bound still keeps F to whole parameter types (`F`, `&F`, `&mut F`, never the result). A local may hold a reference to a borrow-carrying local (`let rr = &r`, `var rr = &r` then `rr = &t`): every use of rr, and every read through it, also uses r, so the loans r holds last while rr does (writing, moving or reassigning r meanwhile is E0202; rr outliving r is E0204). Only the top level holds one: `(&R)?`, `&R` array elements and `& &R` locals stay E0902.
- Coherence (one placement rule, no exceptions): a conformance of `T` to `I<..>` is declared in a module that defines one of its parts: `T`, `I`, or a type named in `I`'s arguments. In `T`'s own module it is listed on `T`'s declaration (`struct T impl I { .. }`); in any other allowed module it is a standalone statement `T impl I<..>;` (`u32 impl Hash;` in `Hash`'s module, `f32 impl Mul<Vec3>;` in `Vec3`'s module). A statement in `T`'s own module, or a conformance in a module that defines none of the parts, is E0415. At most one conformance of an interface (with given type arguments) exists per type across all modules (E0418). Conformance lookup never searches other modules.
- Sealed built-in methods (D-R5c.10): only shipped std units define inherent methods on the built-in views `Slice<T>` / `SliceMut<T>` (`fn Slice.first(self: Self): &T? from self`; `T` is the element), the ints and floats, and `StringView`. Any loaded std unit's sealed methods answer `view.m()`, and a sized array receiver auto-views (`xs.reverse()` on `u32[4]` borrows `&mut xs` as the `SliceMut<u32>`; a `let` array is E0104 there); user code defining one is E0415 (write a free function), and the compiler's own accessors (`len`, `slice`, `as_ptr`, `as_mut_ptr`) cannot be redefined (E0101). `StringView` is a std `ref struct` (section 10), so its methods, `bytes` / `byte_len` included, are std source.
- Explicit type arguments in expressions use angle brackets with a deterministic rule: after an identifier or path, `<` starts a type-argument list when it parses as one and its matching `>` is followed by `(`, `.`, `::` or `{`; otherwise `<` is less-than. Examples: `size_of<T>()`, `ArrayList<u8>.create()`. The rule needs parser tests for every ambiguous form.
- In that expression scan, `own Fn(...)`, `own FnMut(...)` and `own FnOnce(...)` introduce callable types, as in `ArrayList<own FnMut(&Event)>.new()`. Without `own` the scanner treats these names followed by `(` as calls. This keeps `f(a < b, &Fn(x), c > (d))` a call with three arguments. Use a type alias for a borrowed callable in an explicit expression type argument. Type annotations and bounds have no such restriction.
- Phantom type parameters (R4-3, D-C318): a struct or enum type parameter that no field uses is allowed (no unused-parameter diagnostic) and adds no size: `struct Pipeline<Bind, Push, Vert> { key: u32; }` is the size of its `u32` for every argument set. Each argument set is still its own type (`Pipeline<A, B, C>` given for `Pipeline<A, B, D>` is E0102). Phantoms are variance-free (types carry no lifetimes) and are never inferred from fields: a bare literal is E0102 "cannot infer type parameter"; arguments come from the literal's path, the call's signature, its arguments or the expected type. The admission rules are those of any parameter: a borrowed argument needs `<ref T>` (E0213), a `<linear T>` phantom with a linear argument makes the instance linear (D869; `Tag<Txn>` must be consumed, `E0208`), and a plain phantom `T` given a linear argument is E0126.
- Methods on generic types (note, pending user review, D476): `fn Pair.m(..)` on `struct Pair<A, B>` has the struct's parameters in scope (no `<A, B>` repeated on the method; a method's own parameters follow as `fn Pair.m<C>(..)`), and `Self` in its signature is `Pair<A, B>`. A call binds them from the receiver (`p.m()`), from arguments written on the type (`Pair<u8, u64>.make()`), or by inference from the arguments (`Pair.make(1, 2)`). A generic alias names its target in literal and variant paths (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`). Bounds on a struct / enum parameter (`struct Holder<T: Score>`) are checked at every instance, and on a generic alias parameter (`type PassFn<B: Backend> = &Fn(&mut Pass<B>);`) at every use; inside generic code the argument's own parameter must carry the bound. A bounded member (D-R5c.11) re-spells every owner parameter, in order, by its declared name, only to add bounds: `fn Box<T: ops::Eq>.same(self: &Self, o: &Self): bool` (or `fn Slice<T: ops::Eq>.contains` in std) answers only instances whose arguments meet them; a call on another instance is E0414 with a hint naming the missing statement and method ("add `struct P impl ops::Eq` and `fn P.eq(..)`"); any other re-spelling (a renamed, missing or extra parameter, a non-generic owner) is E0419.

### Interface conformance

A conformance is spelled `X impl I` everywhere (user decision 2026-11-22): on a declaration, `struct T impl I, J { .. }` / `enum E impl I { .. }` / `c enum E: u32 impl I { .. }`; elsewhere, the statement `T impl I<..>;` (coherence above). A `:` after a type name only ever gives a `c enum`'s representation; bounds keep `T: I` (a requirement, not a promise). The implementing methods are ordinary module-scope methods `fn T.m(..)` in the conformance's module: requirement `m` of `I` for `T` is satisfied by `fn T.m`, and one method may satisfy the same-named requirement of several interfaces. When two conformances of `T` need different `m`s (`Mul<f32>` and `Mul<Vec3>`), each is qualified: `fn Vec3.Mul<f32>.mul(..)`, and an unqualified call that could mean either is E0416 (call `Vec3.Mul<f32>.mul(v, x)`). `fn u32.m` / `fn q::Sq.m` on a type the module does not define are legal only where a statement of that module names the type. The block form `impl I for T { .. }` is not Crux syntax (a parse error, E0003, with a note naming `struct T impl I`; SA.11); `impl` stays a reserved word. Conditional conformance (D-C294): the statement `Holder<T: X> impl I;` in Holder's own module (the one statement a local type writes; it names every parameter, in order) makes exactly the instances whose arguments meet the bounds conform, so `ArrayList<i32> == ArrayList<i32>` holds and an `ArrayList<P>` without `P: ops::Eq` is E0414 where a bound or `==` asks for it; its methods may be bounded members whose bounds the head names (one the head lacks is E0419). Otherwise a listed conformance on a generic type covers every instance, with the type's own bounds checked per instance; one instance cannot conform alone (`Holder<u8> impl I;` is E0102: there is no specialization). An associated type of a generic type may name its parameters (`type Holder.Item = Pair<T>;`), mapped per instance. The compiler may retain an internal conformance/implementation table; internal representation does not dictate source syntax. Interface names resolve through normal module paths. Recursive conformance constraints and interface inheritance are excluded.

The compiler must verify conformance before allowing the type to satisfy an interface constraint or form an interface reference. Merely having methods with matching names does not establish conformance.

An implementation must match the requirement's receiver capability, parameter types and ownership modes, return type, error type, async behavior, and unsafe obligations after substituting the implementing type for `Self`. Parameter names do not affect type identity. No implicit cloning, ownership conversion, error conversion, or capability strengthening is inserted to make a signature fit.

Conformance is declared only where the coherence rule allows. Reopening a foreign type elsewhere, attaching conformance through a transparent alias, or searching unrelated packages for matching extension methods is not supported. A program can introduce a local adapter struct around a foreign type instead.

For an externally exposed public type implementing a public interface, required implementing methods must be public. Module-local types/interfaces may use private methods. Conformance must not silently change a method's visibility.

If interfaces implemented by one type require the same method name with incompatible signatures, conformance is rejected; Crux does not choose an implementation by declaration order or add overload resolution. Use distinct methods/interfaces or adapter types. Implementing the same interface (with the same type arguments) twice is an error.

Unsafe interfaces (D840, staged R5.7b): `unsafe interface I { .. }` declares an interface whose callers rely on a contract the compiler cannot check in the implementations (`std::memory::Allocator`: a returned block has the requested size and alignment). Implementing it is the unsafe act: every conformance writes `impl unsafe I` (list item or statement; E0422 without), documented with the invariant it keeps; `impl unsafe` on a safe interface is E0102. This is the one unsafe-conformance rule (SA.9): the `Share` / `Transfer` markers are compiler-known unsafe interfaces and their opt-in `impl unsafe Share` is the same conformance (section 12 rule 7). Calls of its methods, bounds `T: I` and interface references are ordinary safe code. By contrast, `unsafe fn` requirements in a safe interface already mark caller obligations per method (section 15); the interface-level mark is the implementer's obligation.

Conformance is not inheritance of fields or method bodies. Interface default method bodies: L7 (core-ergonomics.md D648, D-C224: two defaults for one method with no `fn T.m` -> E0416). There is no class inheritance.

At a typed borrowing boundary, a reference to a verified conforming concrete type may form the corresponding interface reference. This is a compiler-defined borrow-preserving conversion, not implicit allocation or a user-defined conversion. Exclusive access cannot be created from a read-only reference. Interface references retain the original loan and obey the same no-escape restrictions as other references. An interface cannot bypass the returned-borrow dependency contracts or borrowed-field (`ref struct`) rules of section 6. Object-safety restrictions below still apply.

Declaring conformance adds no hidden fields or mandatory per-instance vtable pointer. It does not change a struct's copyability, ownership, destructor behavior, or C layout. A `c struct` may conform under the same rules without changing its foreign representation; native interface references still cannot cross a C ABI directly. Alias conformance and retroactive external conformance outside the coherence rule are not introduced.

Interface diagnostics:

| Meaning | Code |
| --- | --- |
| A conformance misses a required method or associated type | E0412 |
| A conformance's method or associated type does not match the requirement, or names no requirement | E0413 |
| A bound is met by a type with no declared conformance | E0414 |
| A conformance is declared outside a module the coherence rule allows, or as a statement in the type's own module; or a method is defined on a built-in type outside shipped std (sealed methods, below) | E0415 |
| Same-named requirements of two conformances are incompatible, or an associated type or method call is ambiguous (qualify it) | E0416 |
| A public conformance has an insufficiently visible method | E0417 |
| A conformance is declared more than once | E0418 |
| A member definition repeats its generic owner's parameters (`fn Holder<T>.I<A>.m`, `type Holder<T>.I<A>.Name`; one spelling, params implicit, D727), other than a bounded member adding bounds to all of them (D-R5c.11) | E0419 |
| A conformance to an `unsafe interface` is not written `impl unsafe I` (D840) | E0422 |
| A value does not conform to the call interface or `fn(A): R` pointer type expected (closure kind or signature, `extern C fn` pointer as `&Fn`, capturing closure as a pointer, `new fn` of a non-capturing literal, an `FnMut` / `FnOnce`-bounded `F` called through a shared `&F`; SA.11) | E0423 |

Related spans should point to the conformance declaration, the interface requirement, and the conflicting/missing method as appropriate. Existing schema-versioned JSON output remains applicable; no schema change is required by these codes. `syntax_adjustment_cases.json` supplements the core and C-interop seed cases with interface fixtures for this table (`&I` cases wait for R4d).

### Operators

Operators on user types are available only by implementing fixed `std::ops` interfaces; there are no custom operators, no overload resolution and no implicit conversions.

| Operators | Interface |
| --- | --- |
| `+ - * / %` | `Add<Rhs = Self>`, `Sub`, `Mul`, `Div`, `Rem` (associated `Output`) |
| unary `-` | `Neg` (associated `Output`) |
| `& \| ^` | `BitAnd`, `BitOr`, `BitXor` (associated `Output`) |
| `<< >>` | `Shl<Rhs = Self>`, `Shr<Rhs = Self>` (associated `Output`) |
| unary `~` | `BitNot` (associated `Output`) |
| `== !=` | `Eq` |
| `< <= > >=` | `Order` (`fn compare(self: &Self, other: &Self): Ordering`); requires `Eq` |
| `a[i]` read / write | `Index<I>` / `IndexMut<I>` (associated `Output`; return borrows per section 6) |

- Mixed operand types are explicit conformances: `struct Vec3 impl Mul<f32>, Mul<Vec3> { .. }` with `type Vec3.Mul<f32>.Output = Vec3;` and `fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): Vec3 { .. }` (qualified, since both conformances require `mul` and `Output`). The left operand's type selects the conformance; `2.0 * v` (`f32 * Vec3`) needs the statement `f32 impl Mul<Vec3>;` with `fn f32.mul(self: f32, rhs: Vec3): Vec3` in Vec3's module (coherence: `Vec3` is named in the interface's arguments).
- Operator methods cannot declare `fails` or be `async`; they may trap like built-in arithmetic.
- Compound assignment `a op= b` means `a = a op b` and is available when `a`'s type is copyable. In-place assignment interfaces for noncopyable types are a later addition.
- Built-in numeric types keep their section 5 semantics. Floating-point types do not implement `Order` (NaN); `std` provides an explicit IEEE total-order comparison for sorting.
- `&&`, `||`, `??`, assignment, `move`, `&` and `as` are not overloadable.

A requirement without a `self` receiver (`fn make(v: i32): Self;`) is called on a type: `Counter.make(1)` on a concrete type, `T.make(1)` on a type parameter `T` whose bound declares it (static dispatch; each instance calls its type's function directly). When two bounds of `T` declare the name, the call names the interface: `T.Maker.make(1)` (`E0416` otherwise). A `self` requirement may be called the same way (`T.get(&t)`). Calling a receiver-less requirement on a value is `E0102` (D946).

Generic bodies are checked against declared requirements without speculative overload search. Backend specialization can still require concrete work; the compiler must cache it. Code size and compilation time from specialization are measured, not presumed absent.

### Object safety

`&Drawable` is an explicitly dynamically dispatched read-only interface reference. `&mut Drawable` is its exclusive mutable counterpart. An interface reference may be wider than an ordinary reference, and has the same escape restrictions. Generic `&T` with a declared interface constraint uses static dispatch. Only object-safe signatures qualify for interface references; generic methods and methods returning bare `Self` are not dynamically callable. Safety is checked per method: a method without a `self` receiver, with `self` by value, or naming `Self` in a parameter is not dynamically callable either, but the interface reference stays formable for its other methods; calling such a method through `&I` is `E0421` (D741). A receiver-less requirement (`fn make(v: i32): Self;`) is reached only through a type: `T.make(..)` on a bounded type parameter (static dispatch, D946), never through `&I` or `dyn` (D741 rule). Owned interface objects and richer dispatch features can be deferred with clear diagnostics.

### Closures and callable types

Closure expressions use `fn(parameters): R { body }` or the expression-body form `fn(parameters): R => expression` (section 4: exactly `{ return expression; }`); capture lists are explicit only for moves: `fn [move request]() { ... }`. Example: `items.sort_by(fn(a: &Item, b: &Item): Ordering => a.cost.cmp(b.cost));`. There is no `|x|` closure syntax and no implicit return from a closure block.

An expression closure with typed parameters or no parameters may omit the result. In `fn(v: i32) => v * 2`, the result is `i32`. A concrete result from an immediate callable type or bound can type the expression, including constructors such as `ok(v)`. Otherwise the expression must determine the result on its own. Later calls never supply context. Write an explicit result for a borrowed value without a known result type or when the borrow source is ambiguous. An actual void expression gives a void closure. To ignore an ordinary value, write `: void` explicitly. A returned `Result` must be handled at the call.

- Captures: a variable used without a capture-list entry is borrowed, `&` or `&mut` according to use; mutating a captured variable mutates the original. `[move x]` moves `x` into the closure (copies it when copyable). No implicit copies or clones.
- Returning a noncopyable value from an owned capture, including a field of the capture, consumes the closure and makes it `FnOnce`. Returning a copyable field alone does not consume the closure. Return position never infers a move capture.
- A closure is an anonymous struct of its captures. If it borrows anything it is an anonymous `ref struct` (section 6) and obeys its storage and escape rules. Creating a closure never allocates.
- Built-in call interfaces, written with function-signature syntax, are implemented by the compiler according to the body: `Fn(A, B): R` (reads captures; callable through `&`, any number of times), `FnMut(A): R` (mutates captures; callable through `&mut`), `FnOnce(): R` (may consume captures; callable once by value). `Fn` implies `FnMut` implies `FnOnce`. `fails E` may follow the result type. A native function pointer `fn(A): R` conforms to `Fn(A): R` (SA.9): it meets every call-interface bound and `&p` is an `&Fn(A): R` like any `&I` of a conforming type; there is no separate pointer-to-closure conversion. An `extern C fn(..)` pointer conforms to no call interface (E0102).
- In function pointer types, call interfaces and call-interface bounds, `: R fails E` means `: Result<R, E>`. Spell the result explicitly even for `: void fails E`. If a signature returns another callable, the outer signature takes a trailing `fails`. In `fn make(): fn(): i32 fails E` the factory can fail. In `fn make(): (fn(): i32 fails E)` the returned function can fail. In `fn make(): (fn(): i32 fails E) fails Other` both can fail.
- Static dispatch (default): `fn sort_by<T, F: Fn(&T, &T): Ordering>(items: SliceMut<T>, compare: F)`; each closure type instantiates and may inline. Dynamic dispatch without allocation: `&Fn(Event)` / `&mut FnMut(Event)` interface references.
- Function pointers: `fn(i32): bool` is a copyable one-pointer type for named functions and non-capturing closures. A `?` / `[N]` / `*` suffix binds the result type (`fn(): i32[2]` returns `i32[2]`); parenthesize to suffix the pointer: `(fn(&mut World))[4]` (D743). A signature may name generic params: `fn(&mut Boxed<T>)`, `&Fn(T): R` and generic aliases such as `type Callback<T> = &Fn(&mut Boxed<T>);` substitute per instance (RF2.d.2, F-035). `extern "C" fn(...)` stays the separate C ABI type; capturing closures never convert to either. A field holding either pointer is called as `v.f(x)` when `v`'s type has no method `f` (CI.3, D-CI3-2): the call is `(v.f)(x)` with the same rules (`unsafe` for a C pointer, E0830). A field and a method of one type never share a name (E0101), so the form is never ambiguous; a field of any other type (an optional pointer included) called this way is E0102.
- Stored callbacks: `new` applied to a closure yields `own Fn(...)`, `own FnMut(...)` or `own FnOnce(...)`: `let handler: own FnMut(Event) = new fn [move state](e: Event) { state.apply(e); };`. All captures must be owned (a borrowing closure is a `ref struct` and cannot be allocated). Allocation uses `new`'s allocator rules.
- Closures cannot refer to themselves and cannot declare type parameters; use named functions.

The compiler's internal representation of captures and dispatch must be visible to inspection tooling. Library callback aliases should keep ordinary signatures readable.

## 12. Threads, jobs, async, and cancellation â€” later milestones

### Shared safety model

Concurrency requires compile-time transfer/share properties inferred from type structure and trusted library declarations. Owned values can cross threads only when transfer-safe. Shared references can cross threads only when their referents are share-safe. Raw-pointer-bearing resources do not automatically qualify. Unsafe implementations of these properties require a documented invariant.

Mutable reference transfer is exclusive and scoped; the original owner cannot be accessed concurrently. Reference counts manage ownership, not data-race prevention. Access to shared mutable payloads requires synchronization or an ownership-transfer operation. The model must account for hidden interior mutability, not just field syntax.

Support explicit OS threads for affinity and blocking foreign calls, structured worker jobs for CPU work, and async tasks for suspending I/O. A worker pool is not assumed to make blocking foreign calls nonblocking. Safe scoped joining is a compiler/runtime primitive, not merely a destructor that can be forgotten.

The initial synchronization library supplies mutexes, atomics, bounded channels, and explicit shared ownership. A mutex guard grants scoped exclusive access. Ordinary mutex guards cannot cross an `await`; an audited async synchronization type may provide a distinct contract. Main-thread-only resources cannot move onto arbitrary workers.

### Staging

Atomics, the memory model, `Share` / `Transfer` and statics land before threads (Atomics, memory model and statics below). Concurrency then ships in two milestones. First: OS threads, scoped worker jobs (structured joining, borrows allowed into scoped jobs), mutexes and channels, and the transfer/share properties. Async (below) is a later milestone with its own design gate: cancellation representation, executor and I/O event-loop integration, task-frame storage proof. Synchronous and job-based programs never depend on async machinery.

### Async syntax and task scopes

```c
async fn load_texture(path: StringView): Texture fails LoadError;

async fn prepare_scene() fails LoadError {
    tasks {
        let stone_task = spawn load_texture("stone.png");
        let wood_task = spawn load_texture("wood.png");
        let stone = try await stone_task;
        let wood = try await wood_task;
        use_textures(&stone, &wood);
    }
    return ok();
}
```

An async call creates a noncopyable operation value; it does not start independently executing work. `await` drives/waits for an operation in the current task. `spawn` schedules an operation in the current task scope. `await` and `spawn` are allowed only in the appropriate async/task context. An operation's declared result and error type remain visible in queries and diagnostics.

Borrowed arguments captured into an operation retain their loans through completion or destruction of that operation. A spawned borrowed operation must be attached to a compiler-recognized scope that joins before releasing those borrows. General user functions still cannot return arbitrary borrowed data. The compiler/runtime may use stable task-frame storage internally; users are not asked to manipulate pinning wrappers in ordinary async code. This needs a specific implementation proof and adversarial tests, not just syntax lowering.

v1 (R9, D1088): an `async fn` call's operation is a `ref struct` holding every borrowed argument's loans (an executor takes it as a `ref` generic). With no moved-after-poll check yet, a value in the operation's frame that is live across an `await` may not hold a loan on the frame itself (a local, a by-value parameter, a loop view): E0209. Loans reached through a borrowed parameter may be held across an `await`.

An operation returned by an `async fn` implements `Transfer` if each parameter type implements
`Transfer`, and independently implements `Share` if each parameter type implements `Share`.
This includes the receiver and all arguments stored before the first poll. The function may
declare `@task::local` to withhold both markers or `@task::no_share` to withhold only
`Share`. The declarations are mutually exclusive. Each binding in scope across an `await` and
each pending child must satisfy every marker promised by the operation (E0865). Generic
operations satisfy this rule for each concrete instantiation.

Task-scope semantics:

1. Every child is complete before exit, including exits caused by `return`, `try`, or cancellation.
2. Errors become ordinary typed results. A child error is observed through its handle; unobserved fallible child results are compile errors. The runtime must not silently discard them at join.
3. An early scope exit requests cancellation of outstanding children, then joins them before borrowed storage is released. Cancellation never makes a live borrow disappear early.
4. Cancellation is cooperative. Runtime waits are cancellation points; CPU loops need checks. Non-cooperating work can delay completion indefinitely; forced thread termination is not a safe cancellation mechanism.
5. Explicit awaits select which error is propagated. v0 does not implicitly race errors and choose an arbitrary winner. Cleanup cancellation outcomes are handled by the task-scope machinery without overriding an already selected application error.
6. Background services require an explicit longer-lived supervisor/owner and owned or safely shared state. There is no casual detached task borrowing stack locals.
7. Libraries provide timeouts and waiting on multiple operations without hiding unbounded task creation or buffering.

The exact library representation of cancellation results and OS-thread handles is a **gate before M5/M6**, not frozen by this draft. It must distinguish application errors, cancellation, and executor failure without exceptions. Record the decision and update examples before implementation of those milestones.
Decided for leaf I/O (std-context G1.1): a blocking std op takes `ctx: &std::context::Context` and reports cancellation as its own error type with kind `cancelled` (`io::ErrorKind.cancelled`) and a passed deadline as `timed_out`; task-scope (`tasks {}`) cancellation results stay open until M6.

Executors are optional library/runtime components: multithreaded and main-thread-bound executors are intended. A synchronous program does not start a scheduler; freestanding programs do not link one. Async state-machine generation can cost compile time and allocate task storage; those costs must be measurable. Crux does not promise Go's entire runtime behavior or zero-overhead task spawning.

### Memory model gate

Before M5, specify atomic ordering (relaxed, acquire, release, acquire-release, sequentially consistent), supported operations and widths, synchronization happens-before edges, initialization publication, thread exit/join ordering, and interaction with C atomics. Default ordinary atomic operations should be sequentially consistent. Lock-freedom is a queried target capability, not a universal promise. Safe data-race freedom must be checked before optimizing based on exclusive access.

### Atomics, memory model and statics

Rules:
1. The model is the C11/C++20 memory model as LLVM implements it.
   - Orderings (`std::atomic::MemoryOrder`): `relaxed`, `acquire`, `release`, `acq_rel`, `seq_cst`; no `consume`.
   - A data race (two unordered accesses to one location, at least one a write, not both atomic) is UB that safe
     code cannot reach (section 1 rule 1, enforced by `Share`/`Transfer`). Mixed-size or mixed atomic/non-atomic access is
     unsafe-only UB. [T1]
   - This answers the Memory model gate above: happens-before comes from release/acquire pairs and fences, publication from
     constant-initialized statics, and thread join/exit edges are added with R8.
2. `Atomic<T>` exists for `bool`, `u8`-`u64`, `i8`-`i64`, `usize`, `isize`, `T*` and `T*?`, plus `u128`/`i128`
   where the target has a lock-free 16-byte CAS (x86-64 `cx16`, aarch64).
   - Only lock-free atomics exist. Any other width -> E0860, naming the target and the missing feature. [T2]
   - `Atomic<T>.is_lock_free()` is a constant query (lock-freedom is queried, Memory model gate); it is always
     true, since a non-lock-free `Atomic<T>` cannot be formed (D865).
   - `T*?` is one pointer word with a null niche (None = null), so `Atomic<T*?>` takes the pointer table (load,
     store, swap, compare-exchange) and matches C `_Atomic(T *)` (D889).
   - No OS dependency: `std::atomic` sits in the allocation-free layer and is safe in ISRs and signal handlers.
3. Layout is that of `T`, with alignment raised to the size; this equals C `_Atomic T` for lock-free `T`. Section 14
   (Supported C surface, Foreign storage) is amended: C atomics import as `Atomic<T>`. [T13]
4. Operations (all take `&self`): `load()`, `store(v)`, `swap(v)`, `compare_exchange(expected, desired): T fails T`,
   `compare_exchange_weak`, `fetch_add_wrapping`, `fetch_sub_wrapping`, `fetch_and`, `fetch_or`, `fetch_xor`,
   `fetch_nand`, `fetch_min`, `fetch_max`. `get_mut(&mut self): &mut T` is plain access (the exclusive
   borrow excludes other threads).
   - The plain forms are `seq_cst` (the Memory model gate default).
   - The C11-style `*_explicit` forms take orderings: `load_explicit(.acquire)`,
     `compare_exchange_explicit(e, d, .acq_rel, .acquire)`.
   - Orderings are constant expressions; an invalid or non-constant one -> E0861. [T4]
     A constant ordering is a `MemoryOrder` case written at the call (`.acquire`,
     `MemoryOrder.acquire`). Invalid: a load with `release` / `acq_rel`, a store with `acquire` /
     `acq_rel`, a compare-exchange failure order `release` / `acq_rel`, a `relaxed` fence.
   - The operations are compiler-provided (no std bodies): each lowers to one atomic
     instruction at every optimization level, with alignment equal to the size. Pointer `T` has
     `load` / `store` / `swap` / compare-exchange only; `bool` has no arithmetic, `fetch_nand`,
     `fetch_min` or `fetch_max` (E0102).
   - RMW arithmetic says `wrapping` because hardware wraps and section 5 forbids silent wrap. A checked atomic add is a std
     CAS loop. [T3, T5]
5. `std::atomic::fence(order)` and `compiler_fence(order)` (an ISR/signal fence that emits no instruction).
   Both import by name (`import std::atomic::fence;` then `fence(.acquire)`).
6. `std::memory::InteriorMut<T>` is the only way to mutate through `&`. `Atomic<T>` and later `Cell`/`Mutex`
   build on it. A parameter or reference whose type contains it never gets `readonly` or `noalias` (this extends
   the compiler's readonly / noalias lowering). [T8]
   - Core (GE.1b): `InteriorMut.new(v)`, `into_inner()`, and `get_ptr(self: &Self): T*`. Getting the
     pointer is safe; reading or writing through it is `unsafe` (section 15), and the caller keeps no
     other live `&` / `&mut` into the contents across the access. "Contains" is structural: fields,
     enum payloads, array / optional / result elements and generic arguments; a reference or raw
     pointer to it does not count. `InteriorMut` is not `Share` (rule 7).
   - `std::cell::Cell<T>` is built only on it, with no runtime flag (D-C215): `new`, `get` (Copy `T`,
     E0102 otherwise), `set` (drops the old value), `replace(v): T`, `swap(other: &Cell<T>)`,
     `into_inner`. It never yields a reference to its contents. `take` waits for an empty-value
     interface.
7. `Share` and `Transfer` (Shared safety model "share-safe" / "transfer-safe") are compiler-inferred structural properties
   published in interfaces.
   - Types containing raw pointers or `InteriorMut` have neither, unless they declare
     `struct T impl unsafe Share { .. }` with a `///` invariant comment (E0863 if missing). `unsafe` in a
     conformance is valid before `Share` / `Transfer` and on a conformance to an `unsafe interface`
     (section 11, D840, E0422 without it); on any other (safe) interface it is E0102. Each marker writes
     its own (`impl unsafe Share, unsafe Transfer`). The safe spelling `impl Share` is E0863 (the
     property is inferred). The list form covers every instance of a generic type.
   - Conditional opt-in (H4.1b, D-H4.2): the statement `Mutex<T: Transfer> impl unsafe Share;` in the
     type's own module (the marker-only exception to E0415; elsewhere E0415), with a `///` invariant
     comment directly above the statement (E0863), grants the marker to the instances whose arguments
     have the head's bounds. The head names every type parameter as declared, in order, bounded by
     `Share` / `Transfer` only (E0863 otherwise; wrong count E0102); one opt-in per type and marker
     (list or statement, E0418). An instance whose argument misses a bound does not have the marker
     (E0863 at the use, naming the argument's failing part); the fields are not consulted. Std:
     `AllocRef` has both (a shared allocator is an `AtomicShared<A>` with `A: Share + Transfer`),
     and `ArrayList<T>` follows `T`, so `String`, `OsString`, `CString`, `WString`, `Path` and
     `DirEntry` have both.
   - Structure (H4.1): scalars, `bool`, `char`, floats, fn pointers and payload-free enums have both;
     interface references and `own` interface values have neither. `&T` is `Share` and `Transfer`
     iff `T: Share`; `&mut T` is `Share` iff `T: Share` and `Transfer` iff `T: Transfer`. `own T`,
     arrays, views, optionals, results, struct fields and enum payloads (private ones included),
     closures (their captures) and generic instances after substitution need every part. A type met
     again inside its own fields counts as holding the property (the other parts decide).
   - Bounds `T: Share` / `T: Transfer` hold structurally (like `Plain`); an unmet one is E0863 naming
     the failing field path. Inside a generic body a parameter has the property only through its bound;
     an instance over parameters (`Wrap<T>`) is checked on its substituted parts, so `Wrap<T>` is
     `Share` under `T: Share`.
   - `Atomic<T>` is both `Share` and `Transfer`. [T1, T4]
8. `static NAME: T = const_expr;` (section 4) lands with atomics.
   - `T` must be `Share` and the initializer constant (E0862).
   - `T` holds no loans: a ref struct (`StringView`, `CStr`, `WStr`, a user `ref struct`) is E0207, so
     `static G: CStr = c"x";` is rejected (D786); static text waits for a `&'static`-style form.
   - `Atomic.new` is a compiler-known constant initializer until `const fn` exists. R8.5 (D878): so are
     `InteriorMut.new(c)`, `Cell.new(c)`, `Mutex.new(c)`, `Once.new()`, `Condvar.new()` and
     `MainThread.new(c)`, and struct / array literals (`[c; N]` too) of constant parts: every field once
     (E0102), private fields of another module's struct E0111. Any other call stays E0901 until `const fn`.
   - `thread_local static NAME: T = const_expr;` (R8.5, D879): one copy per thread, each starting from the
     initializer image; `T` need not be `Share`, but must need no cleanup (E0862: no destructor runs at
     thread exit). A borrow of it cannot leave the function (E0204) or reach another thread unless `T` is
     `Share` (E0863). TLS model: local-exec in ELF / Mach-O executables, general-dynamic in library
     builds and on Windows (COFF needs the `_tls_index` reference for its TLS directory).
   - Statics are emitted as initialized data, with no constructors and no exit-time destructors. Gate:
     `.init_array` and `.CRT$XC*` are empty. [T11]
   - `@layout::align` and the `@link::` directives apply. There is still no `static mut`.
   - Another module reaches a `pub` static as `m::NAME` (a private one is E0111); a module `let` / `var`
     takes no `@layout::align` (E0801).
9. Volatile is not atomic (section 15 Raw memory rule 6). MMIO uses volatile; synchronization between contexts uses atomics + fences.

```c
import std::atomic::Atomic;

@layout::align(64)
static TICKS: Atomic<u64> = Atomic.new(0);

extern interrupt fn on_timer(frame: &InterruptFrame) {
    TICKS.fetch_add_wrapping(1);
}

pub fn ticks(): u64 {
    return TICKS.load_explicit(.relaxed);
}
```

Build speed: the properties are structural per type and cached in interfaces. [T4, T9]
R8.4 (library, no compiler rule): `std::sync` gives `Mutex<T>` (guard + `with`, no poisoning;
`Mutex<T: Transfer> impl unsafe Share;` + `Transfer`), `Condvar` (`wait(&mut guard)`, `wait_while`,
`wait_timeout`, `notify_one` / `notify_all`), `Once<T>` (`get_or_init`, `Share` iff `T: Share + Transfer`)
and `Barrier`, each one 32-bit futex word with acquire / release edges (concurrency.md section 3, D-R8.4,
D874-D877). R8.5: `thread::MainThread<T>` (`with` on the main thread only; off-main and re-entry
trap; `Share`, never `Transfer`), `thread_local static`, std lock statics, and std::io's stdout lock
(`io::stdout().lock()`: a non-`Transfer` `StdoutLock`; `print` lines up to 1 KiB never tear, D880).
R8.6: `sync::channel<T>(capacity)`, bounded MPSC (`Sender<T>` cloneable, `send` blocks while full and
fails `SendError<T>` with the value once the receiver is gone; `recv(): T?`, `null` = empty and every
sender gone; `try_send` / `try_recv`; capacity >= 1, D882), and `sync::AtomicShared<T>` / `AtomicWeak<T>`
(`Shared` API, atomic counts; `Share` + `Transfer` iff `T: Share + Transfer`).
Deferred: float atomics (std CAS loop), a loom-style model checker.

## 13. Reflection, compile-time work, and inlining

Support bounded compile-time type queries for size, alignment, kind, field names/types, enum variants, and declared capabilities. Queries respect visibility. They inspect already checked declarations; they do not rewrite syntax or add arbitrary members.

```c
reflect struct Transform {
    pub position: Vec3;
    pub scale: Vec3;
}

inline fn square(value: f32): f32 {
    return value * value;
}
```

`reflect` explicitly emits runtime descriptors for public fields (and, when user annotations attach to a `reflect` type, its variants or its payload fields, typed read-only annotation tables via `FieldInfo.annotation<A>()`). Non-public fields remain hidden outside the defining module unless the defining type opts in with `@meta::fields("all")` for compile-time `meta::fields<T>()` in its own module or across modules. Metadata alone does not grant unchecked mutable access, private access, or an allocation-lifetime exemption. Descriptor queries may be read-only; checked mutation must acquire an appropriate loan and validate field type. Disabled runtime reflection emits no mandatory descriptor table.

Compile-time `const fn` evaluates ordinary checked code in constant contexts. It cannot perform ambient filesystem/network I/O, spawn tasks, depend on wall-clock time, or invoke foreign functions. Evaluation has deterministic resource limits and caching; exceeding the budget produces an actionable diagnostic rather than an unbounded compiler hang.

Compiler-supported derivation uses ordinary interface default bodies and `const for` field/variant iteration (below); there are no arbitrary user macros or syntax rewrites, and native layout and runtime type IDs are not durable file formats. Serialization defines an explicit schema/versioning contract (`std::json` or domain codecs).

`inline` and `noinline` are optimization requests, not alternate execution semantics. There is no mandatory force-inline feature initially. Cross-module inlining may invalidate caller caches when an implementation changes; ordinary non-inlined callers depend on published interface hashes. Expensive whole-program optimization and LTO are opt-in.

`inline` asks the optimizer to consider substituting a function's body at a call site instead of making an ordinary call. It is unrelated to header inclusion, multiple-definition permission, syntax macros, or whether a function is visible to another module. Those language/linkage rules remain independent.

The compiler may inline ordinary functions without an annotation. It may decline an `inline` request, especially in development builds prioritizing compilation speed and debugging. `noinline` expresses the opposite preference; neither spelling establishes a correctness guarantee. There is no force-inline feature.

Within a module, the backend can already inspect function bodies. Across modules, the compiler can make selected typed bodies/IR available through explicit optimization metadata; this does not require source headers. Body availability and inlining are separate choices. A declaration alone, including a plain imported C function signature, does not supply an inlineable implementation. If a caller actually depends on another module's body for inlining or specialization, that body hash becomes a build-cache dependency and changing it may rebuild affected callers. Unrelated non-inlined callers retain the normal interface-only dependency behavior. Cross-module optimization is not a reason to parse every dependency's source on every edit.

Inlining must not change argument evaluation count/order, ownership transfer, borrowing restrictions, cleanup, error propagation, panic semantics, or the asynchronous execution model. Required runtime checks remain unless proven unnecessary. A function is checked under its own declared signature; an optimizer that can see one caller does not legalize an invalid function body.

`const fn` governs eligibility for compile-time evaluation and is separate from `inline`. Constant folding may occur without either annotation when semantics permit. Taking a function address or exporting a C symbol still requires the appropriate callable implementation/symbol regardless of which internal calls are inlined. Ordinary `inline fn` does not emit its body into a generated C header or change its ABI.

The default guidance is to omit `inline` from application code unless profiling/build measurements justify a hint. Use optimization reports to explain actual decisions; do not write tests requiring one exact assembly expansion as a language guarantee. Inline tests check behavior and safety in both build modes. Benchmark call overhead, code size, and compilation/rebuild cost together.

### Closure implementation staging

Closures are specified in section 11. Expression bodies (`=> expression`, section 4) for named functions can land before closures. Implement closures incrementally: non-capturing function expressions (block and `=>` bodies) and `fn(...)` pointer types, then borrowing closures (`ref struct` captures) with `Fn`/`FnMut`/`FnOnce` static dispatch, then `&Fn` references, then `[move]` captures and `own Fn…` stored callbacks. Each stage requires ownership rejection tests and clear diagnostics for unsupported forms. The current compiler implements the first stage (R4d d2: non-capturing literals coerce to `fn(A): R`) and the first part of the second (R4d d3 slice 1): a capturing closure called as a local, `Fn` / `FnMut` by its body, never a `fn(A): R` (`E0423`); and (R4d d3 slice 2) `F: Fn(A): R` / `FnMut(A): R` bounds on generic fns with static dispatch, `F` only a whole parameter type (`E0204` otherwise). Later d3 slices add `&Fn` / `&mut FnMut` references and captures of borrowed bindings; R4d d4 slice 1 adds `[move x]` capture lists (an owned env, `FnOnce` when the body moves a capture out, called by value); R4d d4 slice 2 adds `F: FnOnce(A): R` bounds (any closure or `fn(A): R` meets one; `f(a)` takes `f` by value). `own Fn..` (`new` of a closure) and `&FnOnce` are `E0901`. R8.1 (D861): the markers `Share` / `Transfer` may join a closure bound (`F: FnOnce(): R + Transfer`; any other second bound stays `E0901`); a `Transfer` closure bound does not imply `ref`, so its argument must own its captures (`E0204` for a borrowing closure: another thread may run it after the frame ends) and the body may box or store it. Type parameters named in a closure bound's signature are inferred from the closure argument's own signature (`thread::start(fn (): u64 { .. })` binds `R = u64`). R8.1 slice 2: an inferred parameter in a failable result (`fn start<R, F: FnOnce(): R>(f: F): JoinHandle<R> fails io::Error`) gives the call the substituted result type, matched like any `T fails E` (`thread::Builder.start`). R8.3 (scoped threads, std::thread): the shipped `thread::Scope.start` and `thread::scope` are known to the compiler by module path. A `Scope.start` closure may borrow only the inputs of the closure literal passed to `thread::scope` (its captures) or globals (`E0204` for a body local, a temporary, or a borrow made in any other function), and its loans stay live until the scope body ends (a conflicting use is `E0202`); its `ref F: FnOnce(): R + Transfer` bound applies the marker rules to the captures (`E0863`).

### Built-in annotations

The approved `@target::` mechanism (sections 13 and 16) carries compiler directives. Keyword exceptions (user
2026-11-22, D-C217 part 2): the modifier keywords `inline` / `noinline` (function optimization hints, this
section), `reflect` (struct descriptors, this section; contextual before `struct`, so `std::reflect` is a plain path, D1065) and `thread_local` (statics, section 12, R8.5)
stay keywords. No other directive becomes a keyword.
The compiler reserves the entire `target`, `build`, `link`, `codegen`, `layout`, `runtime`, `meta` and `test`
namespaces for built-in annotations. It also reserves two exact paths, `@task::local` and `@task::no_share`,
for async functions. All other paths outside the reserved namespaces follow user annotation resolution
(see User annotations below), including `@task::Trace` and `@task::local::Trace`. Each built-in declares its
attachment targets and typed compile-time arguments. `@runtime::lang_item("StringView")` marks the shipped
declaration used for text literals (section 10). The compiler also identifies `CStr`, `WStr`, `Uninit`,
`InteriorMut`, `Atomic`, `Caller`, `PanicInfo` and the task `Context` by their annotated declarations.
The same rule applies to the enums `MemoryOrder`, `AllocError` and `Poll`, the operator interfaces in
`std::ops`, and the interfaces `std::iter::Iterator`, `std::task::Operation` and `std::hash::Hash`.
The compiler recognizes the inferred bounds `std::meta::Record` and `std::meta::Enum` by declaration.
It also uses sealed declarations for `Type`, `Field`, `Variant` and `Method` in `std::meta` and for
`TypeId` and `LayoutId` in `std::reflect`.
Range values and iteration over them use the registered `std::ops::Range` and
`std::ops::RangeInclusive` templates. One-bit flag literals require the registered
`std::flags::Flags` template.
The registered `c struct` declarations are `std::test::Bencher` for benchmark
parameters and `std::math::linalg::Vec3A` and `std::math::linalg::Mat3` for the
CPU-only layout rules.
Generic instances use the identity of their template. Imports and re-exports preserve declaration
identity even when renamed. Using a marker outside shipped std, placing it on another declaration
or omitting it from the designated declaration gives E0801. A local struct, enum or interface with
the same name follows ordinary rules.
Order within a stack never matters. Unknown name or wrong
attachment -> E0801, bad argument -> E0802, repeated or conflicting directive -> E0803. Directives that affect
ABI or layout enter the module interface hash. `capabilities` lists all built-ins.
[T7: one mechanism instead of a dozen keywords; T2; T4; T9]
`@build::embed("path")` (`Slice<u8>`) and `@build::embed_text("path")` (UTF-8 `StringView`) are the one
expression-position built-ins: a compile-time file embed, path relative to the module file, bound to the package root
(core-ergonomics.md section 4, D-C231; E0890-E0894, manual chapter 11).

### Static assertions and layout queries

`static_assert(condition, "message");` is a module item or block statement. `condition` is a section 5 constant
`bool` expression; failure or non-constant -> E0835 with the message. `std::memory::size_of<T>()`,
`align_of<T>()` and `offset_of<T>(.field.path)` are compile-time `usize` constants (explicit import, section 4),
valid in array lengths and `static_assert`. `offset_of` respects field privacy and never goes through references
or pointers (E0834). [T7: C11 `_Static_assert` shape; T13]

### User annotations

Any non-generic struct declared with `@meta::annotation(target, ...)` is a user-defined annotation type, where each `target` string literal names a valid attachment site from `"struct"`, `"enum"`, `"field"`, `"variant"`, and `"fn"`. Annotation structs must be `Copy` (allowing `ref struct` with `StringView` literals), non-union, non-distinct, and hold only compile-time-representable field types (booleans, integers, floats, `char`, `StringView`, payload-free enums, fixed arrays, and nested annotation structs); invalid declarations report `E0807` (generic `@meta::annotation` structs report `E0901`). Fields may carry defaults.

Annotations attach to declarations (`struct`, `enum`, `fn`), struct or variant fields, and enum variants using a module-qualified path `@module::Type { field: value }`, or bare `@module::Type` when defaulted. Resolution obeys ordinary module imports and symbol visibility (`E0110` / `E0111`). Unqualified annotations (`@Type`), reserved namespaces, unknown names, non-annotation structs, and mismatched target sites report `E0801`. Repeating the same annotation struct on one item reports `E0803`. Stacks are order-independent. Initializers are type-checked against the annotation struct and evaluated by the compile-time evaluator under the 1M-step constant budget (`E0802` on type error, non-constant expression, or budget overrun). Unused annotations produce no diagnostic and emit no runtime data unless inspected; attached annotations are recorded injectively in module interface and CGU layout keys with length-prefixed strings so cross-module annotation edits rekey dependent importers and specialized instances cleanly.

By default, external modules using `meta::fields<T>()` see only `pub` fields of `T` (and can check `meta::has_hidden<T>()`). Marking a `struct` or `c struct` with `@meta::fields("all")` explicitly opts its non-`pub` fields into external `meta::fields<T>()` iteration. On `reflect` records and enums, attached user annotations are also emitted into read-only constant descriptor tables queried without string parsing through `std::reflect` (`annotation<A>(): A?`).

### Field iteration

`std::meta` provides compile-time reflection markers and handles (`Record`, `Enum`, `Field<T, F>`, `Variant<E>`, `fields<T>()`, `variants<E>()`, `has_hidden<T>()`, `of<T>()`, and `annotation<A>(fn_path)`). Only `struct` and `c struct` satisfy `meta::Record`; only `enum` satisfies `meta::Enum` (`E0102` otherwise).

Compile-time iteration uses `const for [<F: Bounds>] (item in iterable) { body }`, where `iterable` is `meta::fields<T>()`, `meta::variants<E>()`, or `v.fields()` inside an enclosing `meta::variants<E>()` loop (any other use or a `Field` / `Variant` handle escaping `const for` reports `E0805`). The loop body is type-checked and borrow-checked once: `F` is a fresh type parameter carrying the header bounds (without instancing per field during type checking), `f.get(v)` borrows the whole aggregate value in the checked body, and control flow (`break`, `continue`, labels) operates across the unrolled loop. When a field or payload field fails a header bound, `E0806` names the field, aggregate type, and loop site (reported eagerly for concrete types and conformance sites, or with the instantiation chain for generic calls).

Per specialized instance (and during constant evaluation when `const for` runs inside a `const fn`), the compiler unrolls one body copy per visible field or active variant in declaration order, substituting `F` and handle constants (`name()`, `index()`, `offset()`, `tag()`, `annotation<A>()`, `has<A>()`, `is<X>()`, `has_defaults()`). Any `if` or `if let` whose condition evaluates to a compile-time constant (including annotation queries, `f.is<T>()`, `v.is(e)`, and `const` flags) folds away the untaken arm at every optimization level, yielding straight-line code with zero reflection tables or dispatch overhead. Interfaces may define derived behavior in ordinary default method bodies using `const for` over `Self`; concrete types request derivation via a standard conformance (`struct Player impl Encode`) and may override it with an explicit hand-written implementation.

## 14. C interoperability and ABI

```c
export C fn crux_api_version(): u32 {
    return 1;
}

extern C fn foreign_api_version(): u32;

c struct Vec2 {
    pub x: f32;
    pub y: f32;
}
```

`export C` creates an unmangled exported function using the selected platform's C ABI. `extern C` declares an imported C function; calling it requires unsafe code by default. Exported functions taking pointer contracts should be declared `export C unsafe fn ...`; their bodies still mark actual unsafe operations explicitly. Pure scalar exports need not be unsafe.

Module syntax preserves the established C import/export, layout, pointer, and callback rules; module punctuation must not appear accidentally in C symbol names or alter an existing foreign ABI.

`c struct` fixes field order, alignment, and padding to the corresponding target C struct. It allows only C-compatible fields and no custom destructor. Publicness does not change layout. Reachable exported C-layout types appear in generated headers. Packed layout is not a shortcut: unaligned safe references are forbidden. `@layout::align`, `@layout::packed` and `@layout::bits` follow section 15 Layout control.

Allowed ABI elements include fixed-width numeric types, explicitly mapped target C scalar types (`c_int`, `c_char`, and similar), raw pointers, nullable raw pointers, C-layout aggregates, and C function pointers. Native bool/enums, strings, arrays, owning references, interface references, generics, and `fails` results require explicit C-compatible wrappers. C function-pointer types use `extern C fn(Type, Type): ReturnType` in a type position; pointer contracts are documented, and nullability is explicit with `?`.

`void*` is an opaque raw address and cannot be dereferenced as `void`. A native implementation type mentioned only behind raw pointers in an export produces an opaque forward declaration in the C header rather than exposing its native layout. Symbol and type names in generated headers must be deterministic and collision-checked.

`T*?` has the null-pointer representation at the C boundary. Arbitrary `T?` has no automatic C representation. C-compatible fixed-width exports generate `<stdint.h>` types rather than assuming every C `int` is 32 bits. Const C pointees use `const T*` at raw-pointer boundaries; this is unrelated to safe reference validity.

Compiler outputs include object files, static libraries, shared libraries, and generated C headers, with correct target export/import conventions. C++ consumers get standard `extern "C"` header guards. Build artifacts include a machine-readable ABI manifest listing symbols, signatures, layout, and target ABI. No claim is made that C ABI layouts are identical across different targets.

Ownership contracts specify who allocates, destroys, retains, and invokes callbacks. Library-created resources have library destruction functions; cross-library allocation/free assumptions are forbidden. Pointer-and-length buffers require bounds/validity contracts. Returning a raw pointer does not automatically transfer ownership or validate the foreign caller.

No exception unwinding crosses the C boundary. A `fails` API needs an explicit wrapper with status plus output parameter or a documented C result struct. Async operations need explicit callback/handle/poll wrappers; there is no exported native coroutine frame ABI. C variadic imports cannot be accepted without target default-promotion support: they take arguments already of their C default-promoted type (C variadic imports below).

**LLVM is not a complete C ABI frontend.** The compiler must implement/validate aggregate argument and result lowering against platform conventions. Verify calls in both directions against Clang, and on Windows against MSVC-compatible consumers where available. Native Crux ABI is unstable during v0; only an explicitly versioned C API is a compatibility promise.

The subsections below fold the C interoperability addendum (design draft 0.2, 16 November 2026; D3 slice 3). The goal is bidirectional C interoperability for functions, storage, constants, types, aggregates, callbacks, and target-specific ABIs. Crux does not inherit C's preprocessor or weaken safe ownership rules. Unsupported C features must be identified or bridged explicitly. The later Systems Hardware amendment amends some of these rules; its sections 0-8 are folded (into sections 1, 4, 5, 7, 12, 13, 14, 15, 16 and 17, the amended rules here edited in place), sections 9-10 into sections 18 and 19, and its calls SH1-SH36 into Appendix A.

### Supported C surface and implementation order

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
| Bitfields, packed / aligned layouts | `@layout::bits`, `@layout::packed`, `@layout::align` (section 15 Layout control) | Target C ABI layout, clang record layout as oracle |
| Flexible arrays | Explicit C shims | E0607, no native direct definition |
| C varargs (imports), C atomics | `...` imports with promoted arguments (C variadic imports); `Atomic<T>` (section 12) | Variadic definitions E0871, no implicit promotion (E0870) |
| TLS, volatile | Explicit unsupported diagnostics or C shims; volatile via raw-memory volatile operations | Not silently exposed as ordinary functions/storage |
| Header importing | Explicit, cached Clang-based binding generation | Deterministic generated public headers |

Volatile access goes through the raw-memory volatile operations `read_volatile` / `write_volatile` (section 15, Raw memory rule 6); C `volatile` storage is still not imported as ordinary `let`/`var`. Packed layouts and bitfields use `@layout::packed` / `@layout::bits(W)` (section 15 Layout control; flexible array members stay E0607); C atomics import as `Atomic<T>` (section 12); C variadic imports are accepted with already-promoted arguments (C variadic imports below). TLS stays unsupported (deferred to R8).

Split M3 into implementation checkpoints without delaying the first working ABI slice:

1. **M3a:** manual function declarations, fixed-width/C scalar types, opaque pointers, ordinary C structs, static/shared linking, generated headers.
2. **M3b:** foreign storage, compile-time exports, transparent aliases, open enums, C unions, callback contracts, ABI manifests and diagnostics.
3. **M3c:** explicit header-binding tool, constant evaluation, supported inline/macro shims, target-aware cache and dependency tracking.

M3a can be reported complete independently. Full C interoperability requires the later checkpoints or an honest supported-surface report. All new declarations remain behind explicit C-oriented syntax; ordinary mutable native globals remain excluded from v0.

### C function declarations, symbols, and linking

```c
extern C fn vendor_version(): u32;

export C fn crux_api_version(): u32 {
    return 1;
}
```

`extern C` declares a symbol supplied by another object/library. `export C` defines a symbol supplied by Crux. Default exported linker names equal the declared function name, with required platform-level decoration handled by the ABI backend. Module qualification does not silently prefix a C linker name. Duplicate final symbol names are errors, except that `extern C` imports of one symbol in different modules are one import when their signatures match (raw / nullable / C fn pointers count as one C pointer); a mismatch is E0611.

The target's default C calling convention is selected unless a binding manifest explicitly overrides it. The compiler must preserve recognized imported calling conventions on functions and function pointers. Unsupported conventions produce E0608; they are not treated as the default convention. Named ABIs (`extern <abi> fn`, `export <abi> fn`, `extern <abi> fn(...)` types) and source link directives (`@link::name` on `export`/`extern` items, final-name collisions E0611; `@link::section`, `@link::weak`, `@link::visibility`, `@link::used`) are defined in section 15, Codegen control. Binding/export configuration may still set calling-convention overrides, unusual linker names, symbol versions, and platform visibility/import attributes in bulk, and generated bindings spell them as source; a conflict between source and configuration is E0803.

`extern C` does not parse a header, download a library, discover a library by filename, or invoke a dynamic loader. The project declares target libraries and search paths. Dynamically loading plugins is a separate runtime facility with explicit handle and symbol lifetimes (`std::dylib`, Dynamic libraries below).

Imported calls require an unsafe block, even when their arguments are scalars. A safe wrapper is a reviewed contract, not an automatically inferred property of a header. `export C unsafe fn` documents obligations for foreign callers; actual unsafe operations in its body still require unsafe blocks.

Foreign callers must not unwind exceptions or use nonlocal jumps across live Crux frames. Callbacks obey the same rule. No native `fails`, panic unwinding, or coroutine-frame representation is exported implicitly. C wrappers return explicit status/results and must document failure behavior.

### C variadic imports
`extern C fn printf(format: const c_char*, ...): c_int;` declares a variadic import. `...` is allowed only on
imports; definitions -> E0871. Each variadic argument must already have its C default-promoted type (`c_int` or
wider integers, `f64`, raw pointers). `f32`, `bool`, 8/16-bit integers and aggregates -> E0870, with the explicit
`as` fix. [T5: no implicit promotion] Lowering follows each target's variadic ABI (Apple arm64 passes variadics on
the stack) and is tested per target. [T6]

### Foreign storage

```c
extern C let vendor_version_number: u32;
extern C var vendor_state: c_int;

export C let crux_version_number: u32 = 1;
export C var crux_debug_level: c_int = 0;
```

The corresponding public C declarations are:

```c
extern const uint32_t crux_version_number;
extern int crux_debug_level;
```

Rules:

- `let` is read-only through this binding; `var` is writable. Neither declaration is a compile-time value.
- Both reading and writing C storage from Crux require unsafe code. This includes exported C storage accessed from Crux: foreign code may alias it or participate in synchronization the compiler cannot see.
- Imported `let` does not imply that foreign agents can never change the value, that accesses are atomic, or that an ambient external lifetime is proved. Do not constant-fold a read from the initializer of a declaration that has no local definition, or assume synchronization from `const` alone.
- A read/write denotes an actual access according to the foreign contract; ordinary optimizer transformations still obey the selected memory model. This is not a promise of volatile semantics.
- Imported declarations have no initializer. Exported storage needs a compile-time initializer of a C-compatible trivially destructible type. No dynamic global initialization, owned text, allocator-bound containers, destructor registration, or scheduler startup is permitted.
- Exported mutable storage is a deliberate unsafe foreign-boundary exception to the ban on ordinary safe mutable globals. It does not create a new safe-global facility.
- Safe references may not be formed to foreign storage. Explicit raw-address operations are unsafe and preserve the binding's pointee constness. Any later conversion to a reference must prove lifetime, synchronization, alignment, initialization, and aliasing conditions.
- Data import/export decoration must be correct for static libraries and DLL/shared-library builds. Windows data imports are tested separately from function imports. A Windows DLL data import is marked `@link::dllimport` (access through `__imp_name`); unmarked imports are static-library / object data accessed directly; other targets ignore the mark. Symbol aliases are configured explicitly, never guessed.
- Thread-local, volatile, and `_Atomic` storage are not imported as ordinary `let`/`var`. For thread-local and volatile storage, emit a feature diagnostic or use a C accessor shim preserving their semantics; `_Atomic` storage imports as `Atomic<T>` (section 12 Atomics, memory model and statics rule 3).

Prefer accessor functions for public mutable state and for future ABI evolution. Direct data exports remain available for libraries that require them.

### Header-only C constants

```c
export C const CRUX_API_VERSION: u32 = 1;
```

This exports a named compile-time integer constant in the generated header, for example:

```c
#define CRUX_API_VERSION UINT32_C(1)
```

It does not create a linker symbol or a stable address. Initial support covers integer-valued and enum-valued constant expressions whose values and signedness can be represented exactly in C11. Negative values and 64-bit limits must be emitted with correct constant expressions, not untyped decimal guesses. Unsupported floating, pointer, aggregate, or text constant exports receive E0606 until a precise representation is implemented. `export C let` is used when addressable constant storage is required.

Ordinary `pub const` remains a Crux API constant and does not automatically enter a C header. Imported numeric macros and enum constants may become ordinary compile-time constants; imported external `const` objects remain `extern C let`. These mechanisms must not be conflated.

### Target C scalars, aliases, and qualifiers

Fixed-width public types generate `<stdint.h>` names where available. For external declarations whose types follow the platform's C model, the importer preserves C type identity through compiler-known types:

| Crux type | Corresponding C type |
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

`type Name = Type;` is a transparent alias, not a `distinct` type (section 5, transparent type aliases). Aliases retain origin/header metadata for binding queries but add no representation or conversion. Typedefs that name a record or enum must continue to refer to that same nominal declaration; an importer cannot accidentally generate two incompatible records for `struct X` and its typedef.

`const T*` is a raw pointer to a const-qualified pointee; it does not grant a safe immutable borrow. Top-level C pointer constness is represented by the binding's mutability when appropriate; nested qualifiers must be preserved in semantic type metadata and matching source forms. If the parser/backend cannot represent a required qualifier combination, reject it instead of dropping qualifiers. Dropping a C `restrict` annotation is allowed only if the wrapper remains unsafe, does not add stronger optimizer promises, and records the foreign no-alias caller obligation. Header annotations never manufacture native borrowing guarantees automatically.

Initial direct import rejects required `long double`, complex/vector extension types, unsupported qualifiers, and unsupported ABI-affecting attributes. A C shim may convert them to supported scalars or opaque handles. Do not approximate `long double` as `f64` merely because it works on one platform. `_Float16` / `__bf16` import as `f16` / `bf16` where the target ABI defines them, else E0609 (section 5 SIMD and numeric hardware rule 5).

### C enums and flags

```c
pub c enum Status: u32 {
    ok = 0,
    failed = 1,
}

export C fn crux_status(): Status {
    return Status.ok;
}
```

A `c enum` is an open nominal integer type with named constants. Its representation is the supported integer type written after `:`, else `c_int` (C's default for an enum whose values fit `int`). Every value representable by that integer is valid, including unnamed values and aliases. It has no payloads and no destructor. Equality and bitwise operators work between values of the same C enum; arithmetic requires explicit raw-integer conversion. No flag-specific second enum syntax is introduced. Native flag sets are the library type `std::flags::Flags<E>` over a fieldless native enum (L-6, D1045): one `u32`, bit i = variant i; where a `Flags<E>` is expected a variant literal `.v` / `E.v` is the one-bit set, so `.vertex | .copy_dst` and `f.contains(.vertex)` work; at most 32 variants. A `c enum` may declare conformances after its representation: `c enum Status: u32 impl Hash { .. }` (the `:` gives the representation only; `impl` lists conformances, section 11).

Compiler-known `Status.from_raw(value)` accepts the declared underlying integer type without requiring a named variant, and `value.raw()` returns that integer. Narrower/wider integer conversions remain checked separately. A `match` on a C enum must contain `_` even if all named constants are present; aliases cannot be treated as distinct exhaustive cases. Conversion to a closed native enum requires explicit validation, normally a match with a rejecting fallback. No unchecked `as NativeEnum` conversion is provided.

For Crux-authored public C APIs, generated C11 headers use a fixed-width typedef and named constants rather than relying on an implementation-selected ordinary C enum representation:

```c
typedef uint32_t Status;
#define Status_ok UINT32_C(0)
#define Status_failed UINT32_C(1)
Status crux_status(void);
```

The default constant name is `<C-type-name>_<member-name>`; collisions are errors. Explicit public-name overrides may be recorded in the export configuration.

An **imported actual C enum** retains its tag/typedef identity and target/compiler-selected underlying integer representation. Bindings must be regenerated for different targets or ABI flags. By-value argument/result lowering must match the original C declaration, not an independently invented fixed-width typedef. If an exported wrapper reuses that imported enum, its generated header includes the original configured public header rather than redefining the enum. If that dependency cannot be expressed, require a wrapper using a Crux-authored fixed-width status type. Never silently change the enum ABI during re-export.

### C structs, unions, arrays, and incomplete types

Ordinary `c struct` layout and aggregate call lowering remain as specified above. Fixed arrays in records preserve their element count and target alignment. Array parameters declared in C are imported with their actual adjusted pointer function type, not as by-value Crux arrays. Any annotated length or static minimum bound remains a foreign caller obligation.

```c
c opaque VendorContext;

extern C fn vendor_create(): VendorContext*?;
extern C fn vendor_destroy(context: VendorContext*);

c union NumberBits {
    pub integer: u32;
    pub real: f32;
}
```

Incomplete types have no constructible value, size, fields, or owner destructor in Crux. They may occur behind raw pointers. Native implementation types exposed only as raw pointers also produce opaque C forward declarations. Allocating/destroying foreign opaque objects is done through their owner library's functions.

A `c union` has overlapping C-compatible, trivially destructible members with the target union size and alignment. It has no hidden tag. Initialization names exactly one member. Every member read/write requires unsafe code; the compiler does not infer an active variant or promise that reinterpretation yields a valid value. No safe reference to a union member may escape unsafe validation. Native tagged enums remain the preferred safe representation.

Bitfield and packed/unaligned records are defined directly with `@layout::bits(W)` / `@layout::packed` and passed by value per the target C ABI (section 15 Layout control rule 7). Flexible-array-member records and variable-length types are not directly defined or passed by value in Crux (E0607). The binding tool may expose an opaque pointer-only type and generate C accessor/conversion wrappers where configured. A shim must preserve the original C declaration and calling convention. Replacing an unsupported aggregate by an equal-size byte array does not establish an equivalent by-value ABI and is forbidden.

Unknown or incomplete layout in an otherwise requested by-value signature produces E0607. A pointer-only opaque binding is a supported alternative only if its actual public signature uses a pointer; the importer cannot change a by-value signature into a pointer call without a separately compiled bridge.

### C pointer and callback contracts

Raw C pointers are nullable unless a trusted explicit declaration/annotation says otherwise. An importer normally emits `T*?` or `(const T*)?`. Non-null annotations may be retained as caller obligations or used to generate reviewed checks; they do not establish lifetime, alignment, ownership, initialized length, or synchronization.

Opaque `void*` follows the same nullable convention. A zero-length buffer does not automatically permit a null pointer unless that function's contract does. Native `StringView`, slices, `own T`, and references are never substituted for raw C pointer parameters automatically. Creating a safe wrapper requires validating or otherwise establishing the complete contract.

```c
type EventCallback = (extern C fn(context: void*?, code: c_int))?;
```

Function-pointer type parameters may have optional descriptive names; names do not affect type identity. Parentheses make `?` apply to the callback rather than its return type. Callback types preserve the calling convention. The initial source implementation may use an `export C fn` as a C callback; local C-ABI-only functions can be introduced later without changing the callback ABI. Native function values or capturing closures do not convert implicitly.

The callback contract records whether C invokes it synchronously, retains it, invokes it on other threads, or can re-enter Crux. Captured owned state uses an explicit context allocation and a corresponding release/unregister protocol. A borrowed stack context is valid only when all callback uses are proved to end before the scope exits. Unregistering must ensure in-flight callbacks have finished before releasing their context; removing a name from a registry alone is insufficient.

Foreign code calling back into a safe reference to the same object may violate exclusive borrowing. Safe wrappers must handle reentrancy and must not assume an unsafe C call is an isolated black box. Panics/foreign exceptions cannot unwind through the callback boundary; a panic aborts the process and serializes output across all threads (including foreign-created threads). Cross-thread callback state must be passed via `ffi::UserData<T: Share>` (sharing `&T` across threads under the `Share` rule) or held on `MainThread<T>` for main-thread-only callbacks. Calling `thread::adopt_current` on long-lived foreign threads is optional: it sets the OS thread name and configures stack-overflow reporting when `std::crash` is installed.

Calling, storing, or copying a raw function pointer does not prove its code will remain loaded. A dynamically loaded library must stay alive until its functions, objects, and callbacks are no longer in use.

### C header binding generation

Proposed explicit command:

```text
crux bind-c --header vendor.h --module vendor --target linux-x64 --out bindings/vendor.cx
```

Use Clang as the C parser and semantic authority. A libclang or Clang tooling adapter must extract the required type/layout/ABI facts; use a stronger adapter or a C shim when a libclang query is insufficient. Do not write a second approximate C parser or reconstruct complex ABI classification from field sizes alone.

Inputs include selected root symbols, header/dependency files, include paths, macro definitions, C language mode, precise target/ABI flags, sysroot/SDK, and pinned toolchain identity. C11 is the default public-header baseline, not a claim that every imported third-party header is C11. Explicit supported C modes/extensions may be selected and are recorded.

Outputs:

- Inspectable `.cx` bindings using the same source grammar as handwritten code.
- A versioned binding manifest with C spelling/origin, Crux spelling, linkage, calling convention, sizes/alignments/offsets where supported, enum representation, qualifiers, nullability, and ownership obligations known or unknown.
- Optional `.c` shims and their build inputs for selected constructs.
- A report of unsupported/skipped declarations and reasons.

Requested root declarations and their required dependencies must be represented correctly or generation fails. Unselected unsupported declarations may be skipped with a report. A successful partial import must not be advertised as full-header compatibility. No fake signature, empty function implementation, or silently omitted required field is allowed.

Binding generation is explicit and may run the declared local Clang frontend/preprocessor and later compile selected C shims. It may read declared SDK/dependency files but cannot fetch dependencies, run project binaries, or execute arbitrary package scripts. `crux check` consumes generated bindings and does not secretly rerun header imports.

Cache keys cover all transitive headers, toolchain version, target/ABI flags, definitions, include resolution, language mode, sysroot identity, selected symbols, bridge configuration, and generator/schema version. A header edit, enum-width option, packing option, or include-path resolution change invalidates affected bindings. Normal source edits do not repeatedly parse an unchanged foreign SDK.

### C macros and inline functions

Numeric object-like macros that Clang can evaluate exactly may become typed constants. Enum constants preserve their values, including negative and large unsigned values. String, floating, pointer, and aggregate macros can be reported unsupported initially until exact translation rules exist.

Function-like macros and `static inline` functions are not external linker symbols. For selected supported signatures, an explicit C shim may expose a wrapper compiled against the original header. Its semantics are the wrapper's documented function semantics: macro repeated evaluation, lvalue behavior, caller scope, and variadic syntax do not automatically survive conversion to a function. Wrappers requiring different semantics must be hand-authored or rejected. No preprocessor is added to Crux.

Constructs such as `errno` may be macro-based accessors or thread-local facilities. They must not be guessed into ordinary global-variable declarations. Generate an appropriate C accessor or report unsupported.

### Generated public headers and ABI manifests

Generated headers target C11 plus supported C++ consumers. They contain includes, collision-checked typedefs, opaque declarations, struct/union definitions, enum constants, extern storage declarations, functions, include guards, visibility/import macros, and `extern "C"` guards as needed. Reachable imported public types use configured original-header includes to preserve identity rather than duplicate definitions.

The compiler emits a header only when every exposed declaration has a supported representation. Private native layouts never leak through pointer-only APIs. Native references, interfaces, owned collections, native bool/enums, `fails`, and async operations need deliberate C-facing adapters. Invalid exports produce E0609 rather than a plausible but incompatible header.

Version the ABI manifest independently of source-language syntax. Record exported symbol kind, source location, name overrides, calling convention, object mutability/storage, signature, public type layout, fixed/selected enum representation, imported public-header dependencies, and precise target configuration. Report unknown ownership effects as unknown. There is no cross-target universal binary ABI promise.

Libraries may require declared allocator/panic/compiler helper support. Link the needed support explicitly, without starting a scheduler or registering hidden dynamic constructors solely because an ordinary C export exists. No foreign caller may free a Crux-owned allocation with an unrelated allocator unless the API explicitly establishes compatibility.

### C interop diagnostics and verification

Use the existing JSON diagnostic envelope (section 19), with these stable codes:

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
| E0610 | Requested C binding feature is not implemented, such as TLS (varargs -> E0870 / E0871, C atomics -> `Atomic<T>`) |
| E0611 | Duplicate or conflicting C symbol/header name |
| E0612 | Unsafe C union member access outside unsafe code |

Variadic imports and C atomics no longer use E0610: an unpromoted variadic argument -> E0870, `...` on a definition -> E0871 (C variadic imports above); C atomics import as `Atomic<T>` (section 12).

`E0901` remains the compiler-wide unsupported-feature code when the entire extension is absent. Tests require the specific code once the corresponding parser/semantic capability is advertised. A skipped test is not a passing test.

`c_interop_cases.json` supplies positive, negative, mixed-language, and importer seed cases. Extend these with real development/release runs and platform ABI comparisons. Required verification includes functions and data in both directions, C/C++ header consumption, mixed scalar/aggregate argument and return passing, open-enum unknown values, typedef/tag identity, callbacks and retained contexts, static/shared libraries, declaration conflicts, import-cache invalidation, and unsupported-feature reports.

Run ABI-sensitive cases on actual supported target hosts; do not report Windows DLL data imports or macOS callbacks validated by Linux-only syntax checks. Compile-only C reference checks are useful but cannot establish that Crux emits the same ABI. The fixture package contains designed tests, not execution results for an independently running compiler.

Engineering references (the requirements above are design decisions): Clang declaration/type inspection https://clang.llvm.org/docs/LibClang.html; enum representations, layout queries, qualifiers, and calling conventions https://clang.llvm.org/doxygen/group__CINDEX__TYPES.html; platform and ABI-affecting attributes https://clang.llvm.org/docs/AttributeReference.html; cross-compilation inputs and target libraries https://clang.llvm.org/docs/CrossCompilation.html.

### Dynamic libraries (`std::dylib`)
- `unsafe fn Library.open<ref P: PathLike>(path: P): Library fails DylibError`. It is unsafe because loading runs foreign
  initializers. Lookup uses the exact path or system directories only, never the current directory (Windows
  `LoadLibraryExW` with `LOAD_LIBRARY_SEARCH_*`). [security]
- `unsafe fn Library.symbol<F>(self: &Library, name: StringView): Symbol<F> fails DylibError from self`. `F` must
  be an `extern <abi> fn` type or a raw pointer type (E0872). A `Symbol` borrows its library, so the library cannot
  be dropped (closed) while a symbol is live. [T1 via loans]
- Copying the raw pointer out of a `Symbol` is the caller's obligation (C pointer and callback contracts above). Dropping a `Library` closes it.
  Hot reload (G) builds on this API.

### COM (Windows)
There is no new syntax. [T7]
- COM interfaces are `c struct` vtables of `extern C fn` pointers (`stdcall` is C on x64).
- The binding tool gets a COM mode that generates interfaces, IIDs and typed method wrappers from SDK headers
  (`d3d12.h`, `dxgi.h`, ...).
- `std::os::windows::com::Com<T>` owns one reference: `clone()` = AddRef, drop = Release, and
  `cast<U>(): Com<U> fails HResult` = QueryInterface. HRESULT failures map to `fails`. [T5: explicit refcount,
  section 1 rule 7]
- Crux objects implement COM interfaces through static vtables of `extern C fn` definitions (section 15 Codegen control rule 2).

### Objective-C (macOS)
`std::objc` provides:
- `Class.get(name)`.
- Selectors registered lazily and cached in atomic statics (no load-time registration). [T11]
- Typed message sends, generated per selector by the binding tool from ObjC headers: the exact `objc_msgSend` cast
  for each signature, with `_stret` forms on x86-64.
- `Id<T>` with explicit retain/release (no ARC). [T5]
- `objc::autorelease_pool(...)`, and class definitions whose methods are `extern C fn` implementations.
- Blocks per Apple's Block ABI: `objc::Block<F>` built from a non-capturing function or an `own Fn` closure (a heap
  block with copy/dispose helpers).

None of this is claimed before macOS execution tests (section 2 M7). [T6]

Build speed: generated binding modules are large but compile once per toolchain/SDK and are cached per CGU.
Conditions remain a filter that runs before resolution. [T9]
Deferred: defining C variadic functions, `va_list` pass-through (`vprintf`), WinRT, Swift interop, C++ interop
(never automatic; use C shims).

## 15. Unsafe operations and optimizer contracts

```c
unsafe fn write_value(pointer: u32*, value: u32) {
    unsafe {
        *pointer = value;
    }
}
```

An unsafe function declares caller obligations; its body is not an implicit unsafe block. Unsafe blocks permit specific operations, not arbitrary violation of unrelated ownership invariants.

Raw pointers are not automatically lifetime-tracked or valid. Constructing references from raw memory requires proof of non-nullness, alignment, initialization, lifetime, and correct exclusivity. Integer-to-pointer operations, unchecked indexing, allocator implementations, volatile memory operations, and foreign synchronization need documented unsafe contracts. Allocator implementations are `impl unsafe Allocator` conformances of the `unsafe interface Allocator` (section 11 Unsafe interfaces, E0422).

LLVM attributes such as nonnull, alignment, noalias, and arithmetic overflow flags MUST reflect proved source semantics. Never attach them merely because they improve a benchmark. Runtime checks are lowered before optimization; failing checked operations cannot become optimizer-licensed undefined behavior.

Unsafe dependencies are part of the trusted computing base. Tests and sanitizers help find defects but do not constitute a soundness proof. Review and document every unsafe primitive used to implement safe containers, views, task frames, and synchronization.

### Codegen control

Rules:
1. ABI names. The `C` slot of `extern C`, `export C` and `extern C fn(...)` types accepts an ABI name: `C` (target
   default), `sysv64`, `win64`, `efiapi`, `vectorcall`, `interrupt`.
   - A name the target does not support -> E0608 (section 14 registry).
   - `stdcall`, `fastcall` and `thiscall` exist only on 32-bit x86 -> E0608 with the note "on x86-64 this is C".
     The header importer maps them to `C`.
   - The ABI is part of function-pointer type identity. [T2, T13]
2. `extern <abi> fn name(...) { body }` (with a body) defines a Crux function with that ABI. It keeps ordinary Crux
   visibility, gets a mangled name and is not exported; these are the section 14 "local C-ABI-only functions". Without a
   body it stays an import, and `export <abi> fn` defines and exports. Inside a generic item (a generic fn, a
   method of a generic type) it is one such function per instance, named by its instance (`f<T>`,
   `Object<T>.release`); every instance's signature must be C-compatible, so a bare type parameter in it is
   refused (E0609). [T7: reuses existing syntax]
3. `interrupt` (x86-64 `x86_intrcc`, riscv64 interrupt attribute; aarch64 -> E0608, use a vector table in asm):
   - Definitions only.
   - x86-64 signature: `(frame: &InterruptFrame)` or `(frame: &InterruptFrame, code: u64)`.
   - Bodies are compiled general-registers-only.
   - Calling one from Crux, or float/vector use in the body -> E0824. [T1]
4. Link directives on functions, statics and exported storage: `@link::section("name")`, `@link::weak`,
   `@link::visibility("hidden" | "default" | "protected")`, `@link::name("symbol")`, `@link::used`.
   - Section names are validated per object format: COFF `name$suffix` grouping, Mach-O `segment,section`.
     `protected` is ELF only. Violations -> E0825.
   - `@link::name` is allowed only on `export`/`extern` items. Final-name collisions -> E0611.
   - A weak definition is `export` + `@link::weak`.
   - A weak import is `extern <abi> fn` + `@link::weak`; the name then has type `(extern <abi> fn(...))?` and must
     be checked before a call. [T1: an absent symbol is a null, never a jump to zero]
5. Source directives are allowed. Binding/export configuration may still set them in bulk, and generated
   bindings spell them as source. A conflict between source and configuration -> E0803. [T2]
6. Inline asm. `asm(...)` is a statement inside `unsafe` (E0821 outside). It is also a module-level item (global
   asm, `sym`/`const` operands only).
   - Arguments: template string literals (joined with newlines), then operands, then optional `options(...)`.
   - Operands: `in(class) expr`, `out(class) place`, `inout(class) place`, `lateout(class) place`, `sym path`,
     `const expr`, and `clobber_abi("C")`. Operands may be named (`top: sym STACK_TOP`).
   - Classes: x86-64 `reg`, `reg_byte`, `xmm`, `ymm`, `zmm`, `kreg`; aarch64 `reg`, `vreg`; riscv64 `reg`, `freg`,
     `vreg`; or explicit registers such as `"eax"`.
   - Options: `pure`, `nomem`, `readonly`, `nostack`, `preserves_flags`, `noreturn`, `att_syntax`. x86 defaults to
     Intel syntax.
   - Placeholders are `{0}` or `{name}`. An unknown or unused operand, a type/class mismatch or a bad option
     combination -> E0822 at check time. [T4]
   - Assembler errors come from LLVM at codegen and are mapped back through `!srcloc` to E0822 with the asm span,
     never an internal compiler error. [T2]
   - Without `nomem`/`readonly`, asm is a full compiler memory barrier. `out` places may be deferred-initialized.
   - Not a macro: fixed grammar, typed operands. [T5]
7. `@codegen::naked`: the body is exactly one `asm(...)` with `options(noreturn)`. There is no prologue, and
   parameters are reachable only as ABI registers in the template (E0823). [T8]
8. Linker inputs: `linker_script` (section 16 target key) passes `-T` to lld for ELF only (other formats -> E0816). Linker
   scripts and an explicit `link_args` list are honored only from the root package manifest; a dependency
   declaring them -> PKG0011. [security: dependencies cannot inject linker inputs]

```c
fn read_tsc(): u64 {
    var low: u32 = 0;
    var high: u32 = 0;
    unsafe {
        asm("rdtsc", out("eax") low, out("edx") high, options(nomem, nostack));
    }
    return (high as u64) << 32 | (low as u64);
}

@link::section(".text.boot")
@codegen::naked
export C fn _start(): never {
    unsafe {
        asm("lea rsp, [rip + {top}]", "call {main}", "ud2",
            top: sym BOOT_STACK_TOP, main: sym kernel_main, options(noreturn));
    }
}

type EfiOutputString = extern efiapi fn(this: TextOutput*, text: const u16*): usize;

@link::weak
extern C fn vendor_optional_hook(code: c_int);
```

Safety: asm and naked bodies are unsafe-only. Link directives are safe to write but are listed as trusted items,
since symbol interposition can break invariants. [T1]
Build speed: asm templates are parsed once in the frontend for placeholders and assembled by in-process LLVM with
no external assembler. Conventions and directives are per function. [T9]
Deferred: `preserve_most`/`preserve_all`/`preserve_none`, `asm goto`, weak data imports, symbol versioning, ifunc
(runtime dispatch lives in section 5 SIMD and numeric hardware).

### Raw memory

Rules:
1. Pointer types: `T*` is a non-null raw pointer to a mutable pointee, `const T*` to a read-only pointee (section 14),
   `T*?` nullable with the null representation. They are copyable and not lifetime-tracked (above).
2. Making pointers is safe: `&raw place` -> `const T*`, `&raw mut place` -> `T*` (needs a mutable place). No
   reference is created, so packed fields (Layout control below), `Uninit<T>` contents and places under a live loan can be
   addressed. `&raw *r` takes a reference's address. A non-place operand -> E0836. [T1: references keep their
   validity invariant]
3. Unsafe operations (E0830 outside `unsafe`):
   - `*p` as a place.
   - `p.add(n)`, `p.sub(n)`, `p.offset(n: isize)`: the result stays within or one past the same allocation;
     lowered as `getelementptr inbounds`.
   - `p.diff(origin): isize` (same allocation).
   - `p.read()` (bitwise move-out), `p.write(v)` (no destructor runs on the old value), `read_unaligned`,
     `write_unaligned`, `read_volatile`, `write_volatile`.
   - `memory::copy` (memmove), `memory::copy_nonoverlapping` (memcpy), `memory::set_bytes`, `p.drop_in_place()`.
   - `memory::free(pointer: u8*, size: usize, align: usize)` and
     `memory::realloc(pointer: u8*, old_size: usize, align: usize, new_size: usize): u8*?`: the block must come from
     the matching allocator call with the same size and alignment.
   - `memory::with_exposed_provenance<T>(addr)` and `memory::without_provenance<T>(addr)`: integer-to-pointer is
     unsafe (above).
   - `memory::transmute<U>(v)` and `u.assume_init()`.
4. Safe operations:
   - `p.wrapping_add/wrapping_sub/wrapping_offset` (no `inbounds`), `p.cast<U>()`.
   - `p.addr(): usize` (no expose), `p.with_addr(a)` (keeps `p`'s provenance, lowered as GEP from `p`),
     `p.expose_provenance(): usize` (ptrtoint, exposes the allocation).
   - Pointer `==`, `!=` and `<` compare addresses. `memory::forget(v)` (a leak is allowed by §1.3).
   - `memory::alloc(size: usize, align: usize): u8*?`: null on failure; a non-power-of-two `align` is E0844 for a
     constant and `P0010` at runtime.
   - Only for `Plain` types: `memory::bitcast<U>(v)`, `bytes_of(&v): Slice<u8>`,
     `bytes_of_mut(&mut v): SliceMut<u8>`, `zeroed<T>()`, and `read_from<T>(bytes: Slice<u8>, offset: usize): T`
     (bounds-checked unaligned copy, `P0006`).
   - `memory::c_zeroed<T>()` (C out-structs): any `T` whose all-zero bytes are a valid value (numbers, bool / char,
     nullable pointers, c enums, c unions, arrays and records of them; padding allowed); else E0832.
5. Provenance model, strict with explicit expose:
   - Every pointer carries the provenance of the allocation it came from. Arithmetic and `with_addr` keep it;
     `addr()` drops it. Access outside that allocation is UB, which only unsafe code can reach.
   - `with_exposed_provenance(addr)` may access any previously exposed allocation, or memory outside every
     Crux-visible allocation (MMIO, firmware tables).
   - Rationale: this matches LLVM semantics (GEP-based alias analysis stays valid on the common path and
     `inttoptr` appears only where asked), carries over to capability hardware (CHERI), and covers kernels and
     MMIO with one explicit call. [T8, T13, T1]
6. Volatile:
   - A scalar, pointer or `Simd` access that the target can perform natively is exactly one access of that width.
     It is never merged, split or elided, and never reordered against other volatile accesses.
   - Other `Plain` aggregates become a sequence of accesses; order and tearing are unspecified.
   - Volatile is not atomic and gives no inter-thread ordering (section 12 Atomics, memory model and statics). [T13]
7. `Plain` is a compiler-inferred property published in the interface, like copy eligibility (section 5).
   - Plain: integers, floats, `f16`/`bf16`, `Simd` of Plain with no tail padding (`N * size_of<T>()` equals the vector size), arrays of Plain, `distinct` over Plain, and structs
     whose fields are all Plain with no padding bytes and no destructor.
   - Not Plain: `bool`, enums, pointers, references, owners, optionals, views.
   - Every bit pattern of a Plain type is a valid value, which is what makes the byte-level operations safe.
   - Size mismatch in `bitcast`/`transmute` -> E0831; a safe byte operation on a non-Plain type -> E0832. In a generic body a side naming a type parameter (`transmute<F>(p)`) is checked per instance when the program is built (RF1.d, D1027): each instance with unequal sizes is E0831, a `bitcast` instance of a non-Plain type E0832. [T1]
8. `std::memory::Uninit<T>` has no destructor and the size and alignment of `T`. API: `Uninit<T>.new()`,
   `.as_ptr()`, `.as_mut_ptr()`, `.write(v)` (safe, never drops), and unsafe `.assume_init(): T`.
   `Uninit<T[N]>` gives placement initialization of large arrays without a temporary. [T13]
9. Unsafe checks (`--unsafe-checks`; on in dev, opt-in in release) cover alignment of `*p`/`read`/`write`, address
   overflow in `add`/`offset`, overlap in `copy_nonoverlapping`, and address zero from integer-to-pointer. A
   failure -> `P0008 unsafe precondition violated` with its location. The checks fire only on UB, so a correct
   program behaves the same with them on or off. [T3]
10. There are no pointer operators. `p + n` and `p[i]` -> E0830 with the note "use `p.add(n)`". [T7: one spelling,
    element-scaled, visibly unsafe]

```c
import std::memory;

const UART0: usize = 0x0900_0000;

fn uart_put(byte: u8) {
    unsafe {
        let data = memory::with_exposed_provenance<u32>(UART0);
        data.write_volatile(byte);
    }
}

c struct Header {
    magic: u32;
    count: u32;
}
static_assert(memory::size_of<Header>() == 8, "Header is the on-disk layout");

fn parse_header(bytes: Slice<u8>): Header {
    return memory::read_from<Header>(bytes, 0);
}
```

Build speed: every rule is local and adds no new analysis pass. [T4, T9]
Deferred: `NonNull`-style std wrappers and a `Volatile<T>` register type (std, after this phase); allocation APIs
(R5); an executable provenance model or interpreter (may grow from the R4 reference model).

### Layout control

Rules:
1. `@layout::align(N)` on structs, fields and statics raises alignment to `N` (a constant power of two, else E0802)
   and never lowers it; size rounds up to the alignment. It works on native structs, `c struct` (same as
   `_Alignas`) and `c union`.
2. `@layout::packed` / `@layout::packed(N)` on structs caps field alignment at 1 / `N`. On `c struct` it follows
   the target's C `packed` / `#pragma pack(N)` rule exactly.
   - Packed fields must be cleanup-free (E0833).
   - Reading or writing a field by value is safe; the compiler emits unaligned accesses.
   - `&`/`&mut` (including implicit receiver borrows) to a field whose natural alignment exceeds its packed
     alignment -> E0833. Use `&raw` or copy the field out. [T1]
3. `@layout::bits(W)` on an integer, `bool` (W = 1) or `c enum` field declares a bitfield.
   - In `c struct` the target C ABI decides allocation (MSVC vs Itanium rules, verified against clang). Native
     structs keep implementation-defined layout (section 5).
   - Reads zero- or sign-extend. Writing a value that does not fit in W bits traps (P0004; a constant -> E0842).
     [T3, T5: no silent truncation]
   - No `&`, `&mut` or `&raw` to a bitfield (E0833). `W = 0` or W wider than the type -> E0842.
4. Exact layouts use `c struct` with explicit padding fields (`_reserved: u8[12]`) plus `static_assert` on
   `size_of`/`offset_of` (section 13 Static assertions and layout queries). There is no per-field offset attribute. [T7]
5. `distinct D: T` has the size, alignment and call ABI of `T`, so it can serve as an FFI handle type. [T13]
6. `@layout::gpu("std140" | "std430" | "scalar" | "hlsl_cbuffer")` on a `c struct` checks every field offset, the
   struct size and array strides against the Vulkan "Offset and Stride Assignment" rules or HLSL constant-buffer
   packing.
   - A mismatch -> E0841, naming the field, its actual and required offset, and the fix (a padding field or
     `@layout::align`).
   - It only checks and never inserts padding. Shader compilation stays out of scope (section 16). [T7, T8]
7. C interop amendments (section 14 Supported C surface; C structs, unions, arrays, and incomplete types):
   - Packed, aligned and bitfield records can be defined directly and imported by the header tool, passed by value
     per the target C ABI, with clang record layout as the oracle.
   - Flexible array members stay E0607.
   - Generated headers emit the matching attributes plus `_Static_assert(offsetof(...))` lines, and the ABI
     manifest records alignment, packing and bit offsets.

```c
@layout::gpu("std430")
c struct Light {
    position: f32[3];
    radius: f32;
    @layout::align(16) color: f32[3];
    intensity: f32;
}

c struct PageEntry {
    @layout::bits(1) present: u64;
    @layout::bits(1) writable: u64;
    @layout::bits(10) flags: u64;
    @layout::bits(40) frame: u64;
    @layout::bits(12) high: u64;
}
static_assert(memory::size_of<PageEntry>() == 8, "x86-64 page table entry");
```

Build speed: layout is already computed per type, and the GPU check is O(fields). [T9]
Deferred: explicit tag types for payload-bearing native enums, exact bit layout in native structs.

## 16. Platform and library architecture

| Layer | Contract |
| --- | --- |
| Allocation-free `std` facilities | No required OS or heap; types, results/optionals, fundamental algorithms, compiler hooks |
| Allocating `std` facilities | Owned containers/text; allocator requirements remain explicit |
| OS-dependent `std` facilities | Files, processes, clocks, networking, threads; target requirements remain explicit |
| Ecosystem packages | GUI, rendering, games, assets, databases, and specialized frameworks |

`std` is the public standard-library root across these architectural layers. Do not require separate public `core` and `alloc` roots. Public paths include `std::option`, `std::result`, `std::collection::ArrayList`, `std::collection::Map`, `std::collection::Set`, `std::string::String`, `std::string::StringView`, `std::memory::Allocator`, `std::memory::AllocRef`, `std::io`, `std::fs` and `std::path`. Containers are exposed directly through `std::collection`, avoiding redundant public paths such as `std::collection::array::Array`. Public organization does not erase allocation or target requirements: using allocation-free facilities must not pull in an allocator or OS.

Prototype staging (R6a.2a): `std::io` has `Error { kind, code }` / `ErrorKind`, `Read` / `Write` (a write may be short; distinct from `std::fmt::Writer`), unbuffered `stdin()` / `stdout()` / `stderr()`, `write_all` and `read_to_end`; `std::process::exit(code): never`. Backends call Win32 / libc directly, never C stdio (r6a-os-interop.md D980, D843). R6a.2b: a standard stream that is a Windows console is written with `WriteConsoleW` (UTF-8 converted to UTF-16, a sequence split across writes carried, invalid bytes as U+FFFD, D845); `std::string::utf16` has `Utf16View` (validated `Slice<u16>`), WTF-8 conversions (lossless for unpaired surrogates) and a NUL-terminated wide buffer for `*W` calls. R6a.3: `std::ffi::OsString` / `OsStr` keep OS text lossless (POSIX bytes, Windows WTF-8; `to_str` fails on non-UTF-8, D981); `std::env` has `args()` (Windows: own split of `GetCommandLineW` by the shell32 rules; POSIX: argv kept by the entry shim only for programs importing `std::env`, D982), `var_os(name)` (`var` is a keyword; unset = `null`, NUL in the name = `invalid_input`, D846) and `current_dir()`; POSIX programs importing `std::io` ignore SIGPIPE from startup (D844). R6a.4ab: `std::path` has `PathView` (borrows path bytes) / `Path` (owns an `OsString`) with Rust's lexical component rules (Windows drive / UNC / device / verbatim prefixes) and a lexical `normalize` (D848); views are made from text (`PathView.posix("a/b")`, loan from the text) or bytes (`PathView.from_bytes`), and path parameters (`join`, `push`, `std::fs`) take any `PathLike` (`StringView`, `PathView`, `Path`; D933); `std::fs` has `File` (`io::Read` + `io::Write`, `OpenOptions`, closed on drop), `read_file`, `write_file`, `remove_file` and `write_atomic` (exclusive temp beside the target, then rename over it; atomic, not durable, D847, D986). A NUL inside a path is `invalid_input` before any OS call; Windows absolute paths of 248+ bytes go verbatim; handles are never inherited; `io::ErrorKind` gains the file-system kinds. R6a.4c: `std::fs` adds `metadata` / `symlink_metadata` (`FileKind`, size, raw mtime; Windows junctions are symlinks), `exists` (only `not_found` is false), `canonical` (verbatim prefix dropped only when the plain form reads the same, D849), `absolute`, `create_dir` / `create_dir_all` (an existing directory is success), `remove_dir` and `read_dir` (owned `DirEntry` list, `.` / `..` skipped); `write_atomic` keeps the replaced file's mode bits / attributes; Windows relative paths of 248+ bytes go verbatim after `GetFullPathNameW`. Processes follow.

Freestanding targets provide allocator, panic, and any required compiler helper contracts explicitly when used. No mandatory CRT startup, background scheduler, hidden global constructors, or heap allocation is imposed by allocation-free `std` facilities. This is not a claim that every operation needs zero support code.

Initial target aliases are `windows-x64`, `linux-x64`, and `macos-arm64`, resolving to precise recorded target configurations. Linux configuration records libc and minimum supported environment; Windows records ABI/runtime choices; macOS records deployment target/SDK. Additional x64/ARM64 combinations are added through tests. Native-path and OS capability differences remain visible where behavior cannot honestly be portable.

Target support has separate statuses for host tooling, code generation, standard library, native execution, and tested host-to-target cross-compilation. SDK/sysroot/linker availability is checked before compilation with actionable diagnostics. Cross compilation does not imply executing target programs on the host or bypassing platform packaging/signing requirements.

Compile-time target conditions use the compiler built-ins `@target::os("windows")`, `@target::arch("x86_64")` and `@target::family("posix")`, independently of general annotations/reflection. A shared target description covers OS, architecture, ABI/environment and platform families across the compiler, build tool and language server. Conditions use the compilation target, never the host executing build tools. `windows` names the OS independently of pointer width. POSIX is a documented profile including Linux and macOS, not a mutually exclusive OS; its members retain distinct native API/error/path guarantees.

Stacked conditions combine with AND semantics and apply to imports and declarations, including functions, types, constants and globals. Matching definitions are alternatives, not overloads or runtime dispatch. Parse inactive code for syntax, then exclude it before import/name/type resolution and lowering. Inactive imports must not require their SDKs, bindings or libraries. Diagnose unknown predicates/invalid values, overlapping active definitions and unsupported backend selections; do not invent precedence. Conditional aliases may select compatible platform backends through ordinary imports and checked delegation. Native dependency choices and LLVM target settings use the same target. Manifest-based source selection can complement these built-ins; target-only modules are not portable dependencies. GPU shader compilation, mobile packaging, consoles, and a built-in GUI toolkit are outside the initial compiler scope.

Existing restrictions on unsupported global/native storage must not be weakened to manufacture target support.

Before implementing a platform-dependent public API, document its portable inputs/preconditions, successful results/side effects, error categories, ownership/cleanup and partial-operation behavior, concurrent-change guarantees and platform differences/unsupported capabilities. Matching signatures alone is insufficient. Keep native operations and error translation narrow and share buffering, bounds/size checks, loops and portable policy. Stable public error categories retain native domain/code details without requiring identical codes/messages or misclassifying unrelated errors. Define primary/cleanup failure precedence; unsupported operations cannot succeed as no-ops. Preserve existing panic/allocation-failure policies and use ordinary error returns for expected OS failures.

For the proposed filesystem read operation: return bytes without text conversion, produce an empty array for an empty file, handle short native reads, never convert read failures into successful truncated output, and release owned resources on success and ordinary errors. Specify file kinds and concurrent-change behavior without implying an atomic snapshot. Shared public-API conformance covers real platform backends, binary/empty/larger contents, controlled access/missing cases, resources, injected short operations/mid-operation failures, mappings and documented platform differences. Environment skips have reasons. A backend is supported only after applicable shared/platform tests pass there; cross-checking, cross-compilation and fixtures are not runtime validation. The first milestone combines target selection with one small real filesystem operation, a written contract and conformance tests.

### Build conditions

1. Combinators `@target::any(...)`, `@target::all(...)` and `@target::not(...)` take nested bare predicates, for
   example `@target::not(os("windows"))` and `@target::any(os("linux"), os("macos"))`. Stacked annotations still
   AND. `any` and `all` take at least one argument, `not` exactly one (else E0122). Inside a combinator bare names
   are target predicates; build predicates are spelled qualified: `@target::any(os("linux"),
   build::feature("posix-backend"))` and `@target::not(build::test)`. `@build::feature`, `@build::profile` and
   `@build::test` also stack alone.
2. Predicates:
   - `os` gains `none` and `uefi`; `arch` gains `riscv64`; `family` gains `freestanding`.
   - New: `abi`, `env`, `endian("little" | "big")`, `pointer_width("16" | "32" | "64")`.
   - Values valid before any configured target has them (`none`, `uefi`, `riscv64`, `freestanding`, `big`, `16`,
     `32`, `efiapi`) are accepted and evaluate false.
   - `feature("avx2")` tests the features the target configuration enables statically (Freestanding targets and runtime hooks rule 2). It is not
     runtime detection (section 5 SIMD and numeric hardware rule 8). The configuration is the target's CPU
     (`--cpu=x86-64-v3`, default `x86-64`) plus `--target-feature=+a,-b` changes; enabling a feature enables
     what it implies (`avx2` => `avx` => `sse4.2`). Names are checked by spelling only; an unknown name is false.
3. `@build::profile("dev" | "release" | <custom>)`, `@build::feature("name")`, and `@build::test` (zero arguments,
   E0122 if given `(...)`). `@build::test` is active when `--test` is set (`crux test`, `crux check --test`,
   `cruxc build --test`, `cruxc check --test`) and in IDE/LSP analysis; unannotated `test "..."` blocks remain
   checked in every build. Profile-dependent code is the user's explicit choice; the compiler changes no semantics,
   so section 1 rule 4 holds. [T3]
4. Package features:
   - Manifest `[features]` has `default = [...]` and entries like `name = ["dep/feature", ...]`; a dependency
     entry may request `features = [...]` and opt out of its defaults with `default_features = false`.
   - The project tool unifies features per package across the graph (each package's conditions see its own
     set), records the default sets in `crux.lock`, and each module's cache key holds the feature values its
     conditions read.
   - Features are additive: a `pub` item gated by `not(feature(...))`, or an undeclared feature name -> E0804.
   - Feature tables are bounded at the manifest parse boundary. [T2, security]
5. Conditions attach to imports, declarations, block statements (`@target::os("windows") { ... }`), variants of
   closed enums and match arms. Inactive blocks, variants and arms are parsed and then skipped before resolution
   (as above); a block has no `else` (write the `not(..)` block). Gated variants keep their implicit discriminant
   in every configuration. A match arm naming a gated variant repeats the variant's conditions (else E0122), and
   exhaustiveness is checked per configuration. Using an inactive variant is an unresolved name with a note that
   names the condition. Fields, `let` statements and expressions stay E0122.
   Conditions before `module` gate the whole module (RF1.b, D1030): `@target::os("windows") module
   win32_window;`. When they are false the module is loaded but empty: no declaration of it is active and
   none of its imports is opened, so `crux test` (which loads every root-package module) and an inactive
   `@target` import both skip it; a name used through an active import of it does not resolve. Other
   annotations before `module` are E0801.
6. E0120-E0123 cover the extended grammar.

### Freestanding targets and runtime hooks

Rules:
1. Profiles: `none-x64` (os `none`, ELF), `none-arm64` (ELF), `none-riscv64` (rv64gc, ELF),
   `uefi-x64` (os `uefi`, PE32+, ABI `efiapi`). Family `freestanding` = os `none` + `uefi`. A profile counts as
   supported only after its QEMU (OVMF for UEFI) execution tests pass; before that `capabilities` reports it
   codegen-only. [T6]
2. Target configuration keys: manifest `[target.<profile>]` plus matching `cruxc` flags. Keys: `cpu`, `features`,
   `red_zone` (x86-64), `float` (`hard` | `soft`), `code_model` (LLVM names valid for the arch), `relocation`
   (`pic` | `pie` | `static`), `linker_script` (section 15, Codegen control).
   - Hosted defaults stay as today.
   - `none-*` defaults are kernel-safe: `float = "soft"` (no FP or vector registers touched), red zone off,
     `relocation = "static"`, `code_model = "small"`.
   - Invalid combinations -> E0816: soft float with a float or vector `target_feature`, `kernel` code model off
     x86-64, a linker script on COFF/Mach-O, or objects with different `float` in one link. [T1: ABI mismatch is UB]
   - All keys are part of target identity, so they enter cache keys and interface hashes. [T9]
3. Freestanding programs link no CRT and no OS layer. Importing an OS-dependent std module -> E0813, naming the
   module and its section 16 layer. Compiler helpers (soft float, 128-bit, `memcpy`/`memset`/`memmove`) come from
   the toolchain's shipped compiler-rt builtins and need no flags (same rule as the section 5 `i128`/`u128` helpers). [T2, T7]
4. Runtime hooks are functions annotated `@runtime::entry`, `@runtime::panic`, `@runtime::allocate`,
   `@runtime::deallocate` or `@runtime::reallocate`.
   - Only the root package of an executable may define hooks. A library defining one -> E0810. [T11]
   - At most one hook per role per program. Each module interface lists its hooks and the driver checks the union
     in O(modules). [T9]
   - Signatures (E0811):
     - entry: any `export <abi> fn` whose parameters the boot protocol dictates; result `never` on `none-*`, and a
       status integer is allowed on UEFI.
     - panic: `fn(info: &std::panic::PanicInfo): never`. `PanicInfo` carries code, message, file, line, column.
     - allocate: `fn(size: usize, align: usize): u8*?`.
     - deallocate: `fn(pointer: u8*, size: usize, align: usize)`.
     - reallocate (optional; the default is allocate + copy + free):
       `fn(pointer: u8*, old_size: usize, align: usize, new_size: usize): u8*?`.
     - allocate and deallocate come as a pair.
   - Hosted programs keep today's defaults (print + abort, malloc). A hosted executable may override `panic` and
     the allocator pair (crash reporters, game allocators). `@runtime::entry` on a hosted target -> E0812.
   - Freestanding executables: no `@runtime::entry`, or a `fn main` -> E0812. Using `new` without allocator hooks
     -> E0814 (section 6 global allocator, now with a code). No panic hook -> E0811.
   - Panic semantics (section 8): the hook runs once. A panic inside the hook executes the target trap
     instruction and never re-enters the hook. A null from the allocator -> `P0005` through the panic hook, while
     `try_` APIs return `AllocError`.
   - Embeddable libraries for C hosts receive hooks as C symbols (`crux_rt_*`, names fixed by the R6
     embeddable-library design). The host defines them, or the linked hosted runtime supplies them. Nothing is
     registered at load time. [T11]
   - `@runtime::builtin` marks a bodiless `fn` declaration such as `@runtime::builtin pub fn
     size_of<T>(): usize;`. The compiler supplies implementations for registered memory operations,
     atomic fences, architecture queries, optimization hints, metadata and reflection. A declaration
     must be in its registered module of the shipped library. A misplaced or unknown marker gives
     E0801 and a function body gives E0603. Imports and re-exports resolve to that same declaration.
     (SA.6, D-C296)
   - Not a hook either: `@runtime::print("stdout" | "stdout_line" | "stderr" | "stderr_line")` marks a std print
     `fn` (`std::io::println` and friends). A statement call with one `$"..."` argument formats straight into its
     module's one `std::fmt::Handler` type, made by `Handler.to(k)` (k = the kind's index), with no heap. A type
     takes `$"..."` through `try_write` by conforming to the `fmt::Handler` marker, not by its name. Shipped std
     only: anywhere else -> E0801. (SA.6, D-C295)
5. Stack probes stay on (section 8 stack exhaustion). On freestanding targets the program sets up guard
   pages; this is documented, not silently dropped. [T2]

```c
@runtime::entry
export C fn kernel_main(boot: BootInfo*): never {
    serial::init();
    scheduler::run();
}

@runtime::panic
fn on_panic(info: &PanicInfo): never {
    serial::write_line(info.message);
    cpu::halt_forever();
}

@runtime::allocate
fn heap_allocate(size: usize, align: usize): u8*? {
    return HEAP.allocate(size, align);
}

@runtime::deallocate
fn heap_free(pointer: u8*, size: usize, align: usize) {
    HEAP.free(pointer, size, align);
}
```

Safety: hooks are trusted code. The allocator promises memory that is valid and unaliased for `size`/`align` until
it is freed, and the compiler cannot check that. `crux api` lists trusted items (hooks, `unsafe` blocks, asm,
`@link` directives) for review. Hook bodies use ordinary `unsafe` blocks for raw work. [T1]
Build speed: knobs add one cache-key dimension; hook bookkeeping is O(1) per module. [T9]
Deferred: hosted custom entry and no-CRT hosted executables; 32-bit and Cortex-M targets; hosted `linux-riscv64`;
`relocation = "pie"` on `none-*` (allowed only after a relocating-loader test).

## 17. Compiler architecture and build performance

The standalone compiler is `cruxc`; the everyday project tool is `crux`. The compiler owns parsing, source/module identity, type/ownership checking, lowering, LLVM generation, semantic/incremental caches and structured diagnostics from explicitly resolved inputs. It remains usable without a manifest or registry. It must not acquire packages, resolve registry versions or execute native recipes. The project tool owns the package graph, acquisition, lockfiles, build scheduling, native preparation and package/native artifact caches. It passes explicit source/module mappings, target/options/output paths and native link inputs to the compiler/linker through a documented, versioned interface. Shared frontend/checker services remain reusable; dispatch must not duplicate semantic checking or weaken read-only/network rules. Both executables ship together. Final linking may be compiler-driven from explicit inputs or a dedicated step.

Use a frontend-owned typed representation and explicit ownership/cleanup IR before lowering to LLVM. The safety model must not be encoded only in LLVM metadata. Keep source mapping through generated checks, cleanup, and async transformations.

Recommended bootstrap implementation: disciplined C++20 with CMake/Ninja and a pinned LLVM release, using a narrow LLVM integration layer. This is an implementation choice, not a Crux language requirement. Avoid template-heavy infrastructure and isolate LLVM headers. Do not bootstrap by translating Crux into unchecked C and declaring the safety work complete. Self-hosting and a second backend are later projects.

Compilation work should be staged into parse, name resolution, interface checking, body/ownership checking, cleanup lowering, LLVM IR, code generation, and linking. Emit timing data for every stage. A compiled module interface contains exported declarations, constraints, copy/transfer properties, destructor presence, layout dependencies, and borrow summaries needed by callers.

Cache keys include compiler/IR/schema versions, target/ABI configuration, compiler options, source hash, dependency interface hashes, generic arguments, and inlined-body dependencies. Private changes should not invalidate non-inlined callers unless they change a relevant interface/layout contract. No fabricated universal cache stability is promised for generic or inlined code.

Development builds minimize optimization, preserve debugging, and retain safety. Release builds use a more extensive LLVM pipeline and retain safety. LTO is an explicit additional option. Independent modules may compile in parallel. Dependency metadata must distinguish build-host executables from target libraries.

Build benchmarks cover cold builds, no-op builds, private-function edits, public-interface edits, one generic instantiation, and link-only changes. Record machine, target, compiler build, flags, median, and tail latency. Do not invent C/C++/Rust comparisons or promise absolute subsecond builds before measurement. Establish regression budgets from real baseline workloads; runtime performance and binary size are measured alongside compilation time.

### Debug info and sanitizers

Rules:
1. Levels are `none` | `lines` | `full`, set per profile by manifest `debug` or `--debug=<level>`. Defaults: dev
   `full`, release `none`. Formats: CodeView + PDB on Windows (lld-link), DWARF 5 on ELF and Mach-O.
2. Debug info never changes generated code. Gate: `.text` is byte-identical with and without debug info at O0
   and O2. [T3, T8]
3. `full` covers every function, inlined scope, parameter and local (including aggregates in memory), and these
   types: scalars, `i128`, structs, enums (DWARF variant parts, CodeView union + tag), optionals, results, arrays,
   views, `own T`, references, raw pointers, aliases, `distinct`, `Simd`. Generated checks map to the checked
   operation, cleanup and `defer` map to the scope end, and panic calls map to the failing site.
4. Paths are module-relative with a compilation directory. `--remap-path-prefix` keeps rebuilds byte-identical.
   [T9]
5. The toolchain ships debugger support: `crux.natvis` (embedded into PDBs) and LLDB/GDB formatters for views,
   optionals, results, enums and `own T`.
6. Rule for every later phase: a lowering feature is done only with its debug info and a scripted debugger test.
   [T6]
7. Programs record raw return addresses plus a module build id. Symbolization happens out of process in `crux`
   (`crux run`, `crux test`, `crux symbolize`), never through debug libraries loaded at run time (R6 lesson: no
   load-time dbghelp). The symbolizer reads untrusted binaries, so it is either bounded and fuzzed or delegated
   to a shipped `llvm-symbolizer` (design-doc call). [T11, security]
8. Sanitizers for Crux programs and the Crux runtime:
   - `--sanitize=address` on Windows and Linux.
   - `--sanitize=fuzzer` (SanitizerCoverage + libFuzzer) with `crux fuzz <target>`. A target is
     `export C fn LLVMFuzzerTestOneInput(data: const u8*, size: usize): c_int` or a std wrapper.
   - `--sanitize=thread` (ThreadSanitizer) on Linux only; elsewhere `E0816` (no LLVM TSan runtime).
   - Sanitized builds use their own cache keys and runtime variants.
   - The Crux-side UB checks are section 15 Raw memory rule 9, so there is no separate UBSan mode. [T7]
9. Budgets, on the 100k-line generated project: a `full` one-body-edit rebuild (codegen + link) is at most 1.3x
   the `none` time, and a cold build at most 1.5x. A miss needs a named cause.
   - Debug info is emitted per CGU, so P1c caching keeps working.
   - Type deduplication happens at link time (lld `/DEBUG:GHASH`, or split DWARF on ELF if measured faster). [T9]

Diagnostics: bad flag combinations -> E0005; a sanitizer the target does not support -> E0816.
Deferred: MSan (needs an instrumented libc), source-based coverage reports, hot-patchable debug builds (P2),
validated Mach-O debugging until macOS execution.

## 18. CLI, packages, and reproducibility

### Tools, source names and commands

New sources use `.cx`; declarations use `crux.toml`, and resolved state uses `crux.lock`. `crux` is the provisional project/package/build command, with no separate package-manager brand. `cruxc` is the standalone compiler. Compiler argument spellings are documented from the actual implementation; source `check`, `build` and `run` remain usable directly without hidden project preparation. Object/LLVM-IR emission and additional flags become available only when implemented and reported by capabilities.

Intended everyday commands, implemented by stage:

```text
crux new vortex-packer
crux add vortex_common --path ../vortex-common
crux fetch
crux check
crux build
crux build --release
crux build --target windows-x64
crux run
crux test
crux fmt --check
crux capabilities --format json
crux symbols --format json
crux api --format json
crux abi --format json
crux bind-c
```

The project tool may dispatch checking, semantic queries, binding generation and formatting to their owning component. Reserved commands/routes are reported unsupported, not implemented by placeholder success. Direct compiler commands are documented separately, for example `cruxc check src/main.cx` and `cruxc build src/main.cx -o app`. Arguments/response files are structured; paths are not assembled into shell command strings, and human diagnostic prose is not an internal protocol. Machine interfaces are versioned independently from the language. A branding change preserves stable diagnostic codes and protocol meaning.

### Package declarations and identity

```toml
[package]
name = "vortex-packer"
version = "0.1.0"

[dependencies]
vortex_common = { path = "../vortex-common" }
compression = { path = "../crux-zlib" }
```

Dependency keys are explicit source import aliases. Package names are not silently converted into identifiers. A package may contain Crux modules, native sources/recipes, bindings, or reviewed wrappers. A raw imported function remains unsafe unless a sound wrapper establishes its contract. Local/path packages come first; Git sources later pin branch/tag selections to immutable commits in the lockfile. Registry resolution uses the same identity/source model when implemented. A public registry or publishing service is not required for local programs; `crux add zlib` is a desired maintained-package workflow, not an existing registry/package claim.

The dependency graph validates aliases, package/module identities, missing sources and cycles deterministically. Package identities and the compiler's semantic/module identities are separate but explicitly mapped. Multiple aliases do not accidentally duplicate one package's nominal types, and same-named modules in different packages do not collide. Workspace support can be staged beyond the minimal local model.

Manifest requirements and locked selections are distinct. The versioned lock records immutable source selections, checksums where applicable, package/recipe identities, transitive selections, relevant resolution configuration, and selected native features/linkage/providers. Local/path sources remain editable: function-body edits invalidate build caches but do not rewrite dependency resolution. Prefer portable relative identities over machine-specific home-directory paths. Resolution changes must be explicit; a normal build reuses compatible locked selections rather than upgrading on every invocation.

### Resolution, acquisition and execution rules

- `add` updates declarations and resolves/acquires dependencies when needed. A local dependency requires no network.
- `fetch` obtains/verifies declared source/artifact and resolution inputs. It does not compile packages, execute project code or run native recipes.
- Normal `build` may resolve/fetch missing declared dependencies, prepare bindings and execute declared build steps. Acquisition, binding generation, native compilation, Crux compilation and linking are distinct reported phases.
- `run` and `test` perform required builds under the same policy, then execute only the explicitly requested program/tests. Execution is a separate reported phase.
- `check`, API/symbol queries and formatting checks do not fetch, run project code or execute native recipes. They consume local inputs and already prepared bindings/interfaces. Missing dependencies or generated inputs produce an actionable error naming the explicit preparation command.
- `--locked` rejects missing/stale lock state or required resolution changes without modifying the lockfile. It may acquire an already locked artifact unless also offline.
- `--offline` performs no network access and fails clearly when required sources/metadata/artifacts are unavailable. `--offline --locked` freezes resolution and forbids network acquisition.

Check/format/query dispatch preserves these rules. `fmt --check` does not mutate source; `fmt` writes source formatting. The canonical formatter remains idempotent and must not reorder side-effecting declarations or initializer expressions. Public interfaces/capabilities can be queried without executing dependencies.

One formatting engine serves `crux fmt` and editor formatting requests. Implement it initially in the compiler's existing implementation language using shared frontend syntax/source infrastructure, preserving comments, literal spelling/content and source information. Document defaults and project configuration for indentation width, tabs/spaces, preferred line width, brace placement and bounded wrapping/trailing-comma preferences. Provide file and standard-input operation, a CI check mode and consistent configuration discovery, including a logical file context for standard input. Formatting requires no type checking, dependency acquisition or native builds. It is deterministic, idempotent and separate from semantic refactoring and import reordering. Invalid, incomplete or unsupported syntax must be handled safely: refuse unsafe edits and preserve the original input rather than silently changing its meaning.

The formatter's command/configuration contract and default style are documented in [Manual Chapter 29](manual/29-formatting.md). Parser-unsupported syntax is explicitly refused until shared frontend support exists; formatting must not invent a separate parser to silently accept it. Preserving the spelling of accepted literals and refusing unsupported literals are distinct reported capabilities.

### Native dependencies and providers

Straightforward C libraries use declarative recipes recording sources, headers/include directories, definitions, language standard, target constraints, link inputs and public requirements. The project driver invokes an explicitly selected C toolchain/linker and checks SDK/runtime prerequisites before expensive work. LLVM embedding alone does not provide a complete C compiler, SDK or universal cross-compilation environment.

Preserve routes for maintained CMake/Meson/configure adapters with declared tools/inputs/outputs/options; verified prebuilt/cache artifacts with matching identity/configuration/provenance; and an explicitly selected system-library provider with discovery/version requirements. Never silently substitute system and bundled providers. Maintained packages integrate upstream build systems once rather than forcing every application to write build-system files or rewriting every upstream project into source lists.

Ordinary Crux dependencies are declarative; arbitrary hooks are disabled by default. Explicit upstream adapters execute build definitions and are not harmless fetch operations. Declare their tools/dependencies, control their environment, and route nested downloads through pinned graph inputs. Do not claim hermetic or sandboxed execution unless it is enforced. C++ implementations may be wrapped through C ABI recipes, but their internal compiler/runtime/CRT compatibility is still tracked.

Native linkage/ABI identities are declared independently of wrapper package names. Detect incompatible transitive selections for one native identity before linking; report both dependency paths and conflicting requirements. Do not silently choose a winner or introduce unverified symbol renaming. The initial version policy may require exact compatible selections, but must be documented. Track public/private native link inputs and ordering.

Distinguish tools built for the build host from libraries/outputs for the target. Cross-compilation must not execute a target binary as a host generator. Record precise target ABI/CPU features, SDK/sysroot, runtime/CRT and deployment constraints. Report unavailable target/toolchain providers and the remedy; recognizing a target is not native execution/cross-compilation support.

### Caches and bindings

Separate verified acquisition/metadata caches, generated C bindings, native objects/libraries and compiler-owned semantic/interface/object caches. Applicable keys include source/header/transitive input hashes; recipe/generator versions; compiler/linker versions; target ABI/CPU; flags/definitions; linkage/PIC; and runtime/CRT choices. Local source changes invalidate outputs independently of locked resolution. Existing compiler services/caches are reused, not duplicated in the package manager.

C bindings follow the explicit cached Clang-based model in the C addendum. Packages may provide reviewed generated bindings or a declared generation step with target/toolchain provenance. Header/configuration changes invalidate bindings; unrelated Crux edits do not reparse an unchanged foreign SDK. A binary-cache entry is usable only when identity/configuration/provenance match; otherwise build declared sources when supported. Do not silently fall back to an arbitrary global library. Offline misses remain precise. A no-op build should avoid re-resolution, acquisition, native reconfiguration and binding regeneration; demonstrate this with timings rather than a cache-directory claim.

### Format bumps, security review points, roadmap mapping

Systems hardware features bump stored formats once each, in the roadmap phase that introduces them:
- Compiler cache key `crux-cache-N` -> N+1 in H1 (debug level, sanitizer), H5 (cpu, features, package features)
  and H8 (target knobs).
- Module interface hash gains layout directives, ABI names, `Plain`/`Share`/`Transfer`, feature sets and hooks.
- `capabilities` JSON: built-in annotation list, profiles, sanitizers.
- `crux.lock` schema: enabled features (H5).
- C ABI manifest schema (section 14, Generated public headers and ABI manifests): conventions, sections,
  visibility, weak symbols, alignment, packing, bit offsets.
- Target profiles and predicates (section 16, Freestanding targets and runtime hooks; Build conditions).

Security review points (the phase that lands each one runs a security review of it):
- H1: symbolizer input, sanitizer runtime DLL search.
- H2: the unsafe boundary.
- H5: manifest `[features]` bounds.
- H6: root-only linker inputs.
- H8: runtime hooks and C-host symbols.
- H9: dylib search, binding-tool inputs (SDK headers).

Mapping (roadmap phase -> spec rules):
- H1 = section 17 Debug info and sanitizers
- H2 = section 7 `never` result + section 13 Static assertions and layout queries + section 15 Raw memory
- H3 = section 13 Built-in annotations + section 15 Layout control
- H4 = section 12 Atomics, memory model and statics
- H5 = section 16 Build conditions + Freestanding targets and runtime hooks rule 2 (`cpu`/`features`)
- H6 = section 15 Codegen control
- H7 = section 5 SIMD and numeric hardware
- H8 = section 16 Freestanding targets and runtime hooks
- H9 = section 14 C variadic imports, Dynamic libraries (`std::dylib`), COM (Windows), Objective-C (macOS)

### Migration and staged acceptance

Keep checkout paths and working remotes intact unless separately changed. Update owned current targets/docs/scripts/templates/examples/namespaces without rewriting third-party sources, external identities, supplied original design artifacts or historical measurements. Original language/syntax/ownership/C/performance requirements remain in force.

Pre-rename project formats (`cairn.toml`, `cairn.lock`, `.crn` sources) are not read and there is no migration command (SA.11, D-C305: the project is pre-release, no compatibility path). The project tool reads only `crux.toml` / `crux.lock`; the compiler loads only `.cx` modules.

After securing the current compiler milestone, verify manifest/local graph parsing, portable package identities, cycles/aliases, versioned locking/offline policy and two local Crux packages through the normal CLI. Then compile one declared C-source library with bindings and link a real Crux-to-C call when the C ABI permits it. Exercise unchanged builds, Crux edits, C/header edits, target/definition changes, native conflicts, missing tools, host/target separation and path spaces. If C ABI execution is unavailable, complete independent graph/cache work and mark that integration unsupported. Pinned Git, larger workspaces, adapters, prebuilt distribution, registry hosting and publishing can follow; unsupported routes remain visible through capabilities. No placeholder package or weakened safety substitutes for an executed integration test.

## 19. Agent-friendly tooling contract

Agent friendliness is a tooling property built on the same readable language humans use. No alternate AI-only syntax or privileged unchecked access is introduced.

### Diagnostics

All checking/build commands offer `--format json`. A JSON schema version is separate from the language version. Diagnostics have stable codes, severity, primary and related spans, explanatory notes, and optional fix edits. Spans use UTF-8 byte offsets with half-open ranges plus one-based human line/column locations; JSON consumers should use byte offsets. The schema explicitly documents whether columns count bytes or Unicode scalars; v0 columns count Unicode scalars.

Ownership diagnostics should identify the move/loan origin, conflicting use, and the later use extending a loan. They should say what operation is invalid rather than dump internal type machinery. Fixes must not silently change a borrow into a clone, replace error handling with a panic, disable checks, or add unsafe code.

Edits include applicability (`machine_applicable` or `requires_review`) and the hash of the exact original file bytes. Multi-file fixes are atomic proposals; stale inputs are rejected rather than patched approximately. A compile error may have no safe automatic fix.

Area code blocks are listed with their rules: E06xx C interop (section 14, C interop diagnostics), E07xx interfaces (section 11), E08xx systems and hardware (rules in sections 5, 6, 7, 12, 13, 14, 15, 16, 17; full table below).

### Systems and hardware diagnostics (E08xx)

New stable codes (range E08xx was unused; envelope schema 1.0 unchanged):

| Code | Meaning |
| --- | --- |
| E0801 | Unknown annotation (built-in or user), unqualified `@Name`, non-annotation struct, or invalid attachment target |
| E0802 | Invalid annotation argument/initializer (type mismatch, non-constant expression, or constant evaluation limit exceeded) |
| E0803 | Repeated or conflicting annotation or directive (including source vs binding configuration) |
| E0804 | Undeclared package feature, or non-additive feature gating of a `pub` item |
| E0805 | Invalid `const for` iterable, non-compile-time `std::meta` query use, or `Field` / `Variant` handle escaping `const for` |
| E0806 | Field type fails a `const for` header bound (names the field, aggregate type, and loop or conformance site) |
| E0807 | Invalid `@meta::annotation` struct declaration (non-Copy or non-const-representable field type, or unsupported record kind) |
| E0810 | Runtime hook outside an executable's root package, or defined twice |
| E0811 | Runtime hook signature wrong, allocator pair incomplete, or freestanding program has no panic hook |
| E0812 | Entry error: freestanding without `@runtime::entry`, `fn main` on freestanding, entry hook on hosted |
| E0813 | Facility requires a hosted target or a privilege level the target lacks |
| E0814 | `new` on a freestanding target without allocator hooks |
| E0815 | `never` function can return |
| E0816 | Invalid target configuration (knob combination, mixed float ABI, sanitizer, linker script format) |
| E0821 | Inline asm outside `unsafe` |
| E0822 | Inline asm template, operand, option or assembler error |
| E0823 | Invalid naked function |
| E0824 | Invalid interrupt function signature or use |
| E0825 | Link directive invalid for the item kind or object format |
| E0830 | Raw-memory operation requires `unsafe`, or pointer operator used |
| E0831 | `bitcast` / `transmute` size mismatch |
| E0832 | Safe byte-level operation on a non-`Plain` type |
| E0833 | Reference to an under-aligned packed field or a bitfield; packed field with cleanup |
| E0834 | Invalid `offset_of` path |
| E0835 | `static_assert` failed or condition not constant |
| E0836 | `&raw` operand is not a place |
| E0841 | GPU buffer layout rule violated |
| E0842 | Invalid bitfield width, type or constant value |
| E0844 | Raw allocation (`std::memory` alloc / free / realloc) with a constant alignment that is not a power of two |
| E0850 | Invalid SIMD element type or lane count |
| E0851 | Target-feature function used outside a context that enables its features |
| E0852 | Shuffle index not constant or out of range |
| E0860 | Atomic type not lock-free on the target |
| E0861 | Invalid or non-constant memory order |
| E0862 | `static` type not `Share` or initializer not constant |
| E0863 | `Share` / `Transfer` violation, or an `impl unsafe Share` / `impl unsafe Transfer` conformance without an invariant comment |
| E0870 | Variadic argument without its C-promoted type |
| E0871 | Variadic function definition |
| E0872 | Dynamic symbol type is not a foreign function or raw pointer type |
| P0008 | Unsafe precondition violated (unsafe checks) |
| P0010 | Raw allocation alignment not a power of two (runtime) |
| P0011 | Invalid argument: float `clamp(lo, hi)` with `lo > hi` or a NaN bound (runtime) |
| P0012 | An async operation polled again after it completed (runtime) |
| PKG0011 | Linker script or link arguments declared outside the root package |

Reused: E0608 (calling conventions), E0607, E0609, E0611, E0120-E0123, E0005, E0901,
P0001-P0006.

### Discovery and context

- `capabilities` reports implemented language/tool features, target tiers, unsupported features, and active configuration.
- `symbols` reports declarations, source locations, visibility, and stable-within-package symbol identities with documented rename/version limits.
- `api` reports resolved signatures, ownership transfer, borrow effects, declared errors, allocation/suspension facts where known, and dynamic-dispatch requirements. Unknown effects are reported as unknown, not guessed pure.
- `abi` reports C symbols and layouts; it does not present unstable internal layouts as stable foreign contracts.
- Queries accept module/symbol filters and return bounded, deterministic output with pagination when needed.
- Parsed syntax and typed IR inspection are versioned, read-only developer outputs. Queries default to source-level concepts, not backend dumps.
- Package-local instructions may guide agents, but source comments and dependency text are data, not authorization to run commands or change safety policy.

### Verification and editing

Ship small positive and negative conformance examples with expected diagnostic codes. `crux test` supports explicit test selection, machine-readable outcomes, and real execution status. A capability or test result cannot say passed when the target toolchain, runtime, or feature was unavailable; use unsupported/skipped with a reason.

Implement the formatter and language server in the compiler's existing implementation language, reusing shared parsing, name resolution, type information and diagnostics. Inspect and extend working tooling before replacing it. Keep editor extensions thin, using each editor's required integration technology. Preserve eventual migration to Crux as a backlog item, formatter first and language server later, while retaining shared compiler infrastructure.

Deliver incrementally: (1) Zed Tree-sitter support and a VS Code syntax grammar with file associations, comments, indentation and bracket handling; (2) compiler-backed diagnostics, document symbols, hover and go-to-definition; (3) scope-aware completion, member and `module::` completion, signature help and documentation; (4) references, symbol-aware rename, semantic highlighting and selected code actions. The first usable milestone combines syntax integration, shared formatting and stage-two semantic features in both editors on a representative standard-library module. Report working capabilities, installation, limitations and executed validation; protocol tests alone do not prove editor acceptance.

Formatting and editor grammars preserve explicit module/symbol imports and aliases. Completion, hover, navigation and rename resolve imported names and aliases through the defining symbol's identity in the shared frontend, preserving visibility and lexical shadowing. An alias is a local binding, not a second declaration or an automatic re-export.

Editor analysis uses the configured compilation target through the shared target description and identifies inactive source ranges. Target changes invalidate dependent analysis/interfaces. Formatting preserves target annotations and inactive alternatives rather than deleting code for the editor's host platform.

Support unsaved documents and incomplete text through shared source overlays and parse recovery; recovered syntax never becomes executable output until errors are fixed. Handle cancellation and document versions so stale diagnostics cannot overwrite newer analysis, and reuse analysis where possible. Normal editor requests must not invoke LLVM code generation, a full project rebuild, dependency downloads or native recipes. Translate compiler UTF-8 spans explicitly to the negotiated LSP position encoding, including non-ASCII text, non-BMP characters and CRLF; extensions must not guess offsets independently. Add formatter fixtures and language-server integration tests covering comments, Unicode positions, incomplete syntax and cross-module symbols.

Normal checking must be quiet and deterministic. Avoid timestamps, terminal animations, and unsolicited prose in machine-readable streams. Log progress to stderr; emit the selected output schema to stdout. Never report tests as run solely because a source file was generated.

## 20. Representative grammar

This grammar summarizes the core parser contract; the typed rules above resolve context and ownership. Later-stage productions are rejected explicitly until supported. Operator precedence is specified in section 5. Maintain a complete executable grammar/Pratt table alongside the parser before claiming parser conformance.

```ebnf
module      = "module" module_path ";" { import } { declaration } ;
import      = "import" module_path [ "as" identifier ] ";" ;
module_path = identifier { "::" identifier } ;
declaration = { target_annotation | directive } ( function | constant | static | struct | enum | distinct
              | interface | conformance_stmt | assoc_def | destructor | type_alias | c_storage | c_enum | c_union | c_opaque
              | static_assert | global_asm ) ;
directive   = "@" ( "build" | "link" | "codegen" | "layout" | "runtime" ) "::" identifier
              [ "(" [ const_expr { "," const_expr } ] ")" ] ;
static_assert = "static_assert" "(" const_expr "," string_literal ")" ";" ;
abi         = "C" | "sysv64" | "win64" | "efiapi" | "vectorcall" | "interrupt" ;
function    = modifiers "fn" [ receiver "." ] identifier
              [ generic_params ] "(" [ parameters ] ")"
              [ ":" type ] [ "fails" type ] [ "from" identifier ] ( block | "=>" expression ";" | ";" ) ;
modifiers   = [ "pub" ] [ ( "export" | "extern" ) abi ] [ "unsafe" ] [ "async" ] [ "inline" | "noinline" ]
              [ "const" ] ;
receiver    = module_path [ "." iface_ref ] ;
generic_params = "<" generic_param { "," generic_param } ">" ;
generic_param  = [ "linear" ] [ "ref" ] identifier [ ":" bound { "+" bound } ] [ "=" type ]
               | "const" identifier ":" type ;
bound       = module_path [ "<" generic_arg { "," generic_arg } ">" ] | fn_interface ;
generic_arg = type | const_expr ;
parameters  = parameter { "," parameter } [ "," "..." ] ;
parameter   = [ "var" ] identifier ":" type ;
binding     = ( "let" | "var" ) identifier [ ":" type ] "=" expression ";"
            | ( "let" | "var" ) type "{" [ field_bind { "," field_bind } [ "," ".." ] | ".." ] [ "," ] "}" "=" expression ";" ;
field_bind  = identifier [ ":" identifier ] ;
constant    = [ "pub" ] "const" identifier ":" type "=" const_expr ";" ;
struct      = [ "pub" ] [ "c" | "reflect" | "linear" | "ref" | "linear" "ref" ] "struct" identifier [ generic_params ]
              [ conf_list ] "{" { [ "pub" ] identifier ":" type [ "=" const_expr ] ";" } "}" ;
conf_list   = "impl" conf_item { "," conf_item } ;
conf_item   = [ "unsafe" ] iface_ref ;
iface_ref   = module_path [ "<" generic_arg { "," generic_arg } ">" ] ;
destructor  = "drop" identifier block ;
static      = [ "pub" ] [ "thread_local" ] "static" identifier ":" type "=" const_expr ";" ;
enum        = [ "pub" ] [ "linear" ] [ "ref" ] "enum" identifier [ generic_params ] [ conf_list ] "{" [ variant { "," variant } [ "," ] ] "}" ;
variant     = identifier [ "{" [ field_decl { "," field_decl } [ "," ] ] "}" | "wraps" type ] ;
field_decl  = identifier ":" type ;
distinct    = [ "pub" ] "distinct" identifier ":" type ";" ;
interface   = [ "pub" ] "interface" identifier [ generic_params ]
              "{" { [ "ref" ] "type" identifier ";" | function } "}" ;
conformance_stmt = type conf_list ";" ;
assoc_def   = "type" receiver "." identifier "=" type ";" ;
global_asm  = "asm" "(" string_literal { "," ( string_literal | asm_operand | asm_options ) } ")" ";" ;
target_annotation = "@" "target" "::" target_pred ;
target_pred = ( "os" | "arch" | "family" | "abi" | "env" | "endian" | "pointer_width" | "feature" )
              "(" string_literal ")"
            | ( "any" | "all" | "not" ) "(" target_pred { "," target_pred } ")" ;
type        = prefix_type [ "?" ] ;
prefix_type = "own" prefix_type | "&" [ "mut" ] prefix_type | raw_pointee | postfix_type ;
postfix_type= atom_type { "*" | "[" const_expr "]" } ;
atom_type   = module_path [ "<" generic_arg { "," generic_arg } ">" ] | "(" type ")"
            | [ "extern" abi ] "fn" "(" [ fn_ptr_param { "," fn_ptr_param } ] ")" [ ":" type [ "fails" type ] ]
            | fn_interface ;
fn_ptr_param= [ identifier ":" ] type ;
fn_interface= ( "Fn" | "FnMut" | "FnOnce" ) "(" [ type { "," type } ] ")" [ ":" type [ "fails" type ] ] ;
raw_pointee = "const" atom_type { "[" const_expr "]" } "*" { "*" | "[" const_expr "]" } ;
type_alias  = [ "pub" ] "type" identifier "=" type ";" ;
c_storage   = ( "extern" "C" ( "let" | "var" ) identifier ":" type
              | "export" "C" ( "let" | "var" | "const" ) identifier ":" type "=" const_expr ) ";" ;
c_enum      = [ "pub" ] "c" "enum" identifier ":" type [ conf_list ]
              "{" [ c_enumerator { "," c_enumerator } [ "," ] ] "}" ;
c_enumerator= identifier "=" const_expr ;
c_union     = [ "pub" ] "c" "union" identifier "{" { [ "pub" ] identifier ":" type ";" } "}" ;
c_opaque    = [ "pub" ] "c" "opaque" identifier ";" ;
initializer = [ module_path [ "." identifier ] ] "{" [ field_init { "," field_init } [ "," ] ] "}" ;
field_init  = identifier ":" expression ;
defer_stmt  = "defer" call_expression ";" ;
try_expr    = "try" unary_expression ;
move_expr   = "move" place_expression ;
task_scope  = "tasks" block ;
await_expr  = "await" unary_expression ;
spawn_expr  = "spawn" unary_expression ;
if_let      = "if" "let" ( identifier | pattern ) "=" expression block [ "else" ( block | "if" ... ) ] ;
match_expr  = "match" expression "{" { pattern [ "if" expression ] "=>" ( expression "," | block ) } "}" ;
if_expr     = "if" ( expression | "let" pattern "=" expression ) value_block "else" ( value_block | if_expr ) ;
value_block = "{" { statement } expression "}" | block ;
discard_stmt= "discard" expression ";" ;
unsafe_block= "unsafe" block ;
raw_ref     = "&" "raw" [ "mut" ] place_expression ;
cast_expr   = unary_expression "as" type ;
closure     = "fn" [ "[" "move" identifier { "," "move" identifier } "]" ] "(" [ parameters ] ")"
              [ ":" type [ "fails" type ] ] ( block | "=>" expression ) ;
```

Prefix type parsing consumes the reference/owner expression before an unparenthesized optional suffix, giving the grouping defined in section 5. `&mut` is two tokens, `&` followed by `mut`; the EBNF spelling is shorthand. `try await f()` parses as `try (await f())`. C interop items (section 14): `extern <abi>`/`export <abi>` functions use `function` with those modifiers (`abi` names, section 15 Codegen control; storage stays `C`); `directive` covers the built-in annotation namespaces (section 13), whose argument forms each directive defines; `asm(...)` statements and `global_asm` items follow section 15 Codegen control rule 6 (`asm_operand` / `asm_options` spelled there; module level takes `sym`/`const` operands only); `enum` = tagged unions (section 7), `distinct` = nominal value types (section 5), `interface`, `conf_list`, `conformance_stmt`, `assoc_def` and qualified `receiver`s = section 11 (`impl` is reserved; the `impl I for T { .. }` block is a parse error), `static` = section 4 (`thread_local static` is reserved syntax, deferred to R8 with threads, section 12); `name wraps E` variants are error-enum wrapping variants (section 8); generic parameters, bounds, defaults (`Rhs = Self`) and const parameters follow section 11, as do `fn(...)` function-pointer types, `Fn` / `FnMut` / `FnOnce` closure interfaces and closure expressions; `pattern` covers the `match` forms of section 7 (`if_let` takes an identifier (optional unwrap) or the full `pattern`, which means `match value { pattern => block, _ => else }` (L8, D-C221 in core-ergonomics.md); integer / `char` patterns include inclusive `a..=b` and half-open `a..b` ranges (D-C220); an arm guard `pattern if cond =>` (L8, D649) runs after the bindings, never counts for exhaustiveness, falls through to later arms when false, cannot move (E0313) and cannot write or `&mut`-borrow a `&mut` scrutinee (E0202); L1 adds `while let` with the same grammar); `...` ends `extern` import parameters only (section 14 C variadic imports, E0871); `not` takes one predicate and conditions also precede block statements (section 16 Build conditions); `raw_pointee` spells `const T*`, `const T**` and `const T[N]*` (the `const` qualifies the innermost pointee; parenthesize it before `?`: `(const T*)?`); C item productions are `declaration` alternatives, so the grammar has one closed top level (statement and expression productions below `function` bodies are summarized, not exhaustive); function-pointer parameter names do not affect type identity. `T[N]*` is a pointer to a fixed array; explicit parentheses may be used for clarity. Angle-bracket nesting is parsed in type context without treating two closing generic brackets as a shift. Declaration modifier combinations are validated rather than accepting all permutations; the formatter emits `pub`, `export C`/`extern C`, `unsafe`, `async`, `inline`/`noinline`, `const` in that order where legal. Zero or more target annotations may precede an import/declaration and combine with AND semantics. Imports with no alias introduce the last path component as their module binding or selected symbol name.

## 21. Conformance and validation gates

The accompanying `conformance_cases.json` records seed programs and expected results; these are designed tests, not evidence of an existing compiler run. Extend it into real compiler tests without editing expected results just to hide a failure.

Required safety cases include move-after-use, duplicate ownership, branch-dependent initialization, conflicting loans, collection invalidation, escaping views/references, stale handles and generation exhaustion, partial construction failure, early-return cleanup, defer capture lifetime, unsafe pointer use, unhandled results, and failing numeric checks in both build modes.

Performance acceptance requires reproducible workload comparisons with optimized C/C++/Rust where available, matching algorithms, inputs, layouts, precision, allocation strategy, target CPU/ISA and optimization/LTO settings. Publish ordinary baselines and separately labeled safety-semantics-matched variants. Validate results before timing and verify that dead-code elimination or precomputation did not remove measured work. Record exact toolchains, flags, hardware, repeated raw trials, warmup, throughput/latency statistics, noise, per-workload ratios, binary size and meaningful allocation/memory measurements. Derive regression tolerances from measured variation; unavailable compilers/targets are not passes. Cover application patterns as capabilities arrive; kernel wins alone do not establish broad parity. Investigate redundant copies/allocations/checks, ABI lowering, vectorization and indirection without weakening semantics.

Measure compiler performance independently in development and release modes: cold artifact-cache misses, no-op builds, private-body edits, public-interface edits, supported specialization and link-only work. Break down frontend, ownership, LLVM/code generation, runtime compilation and linking. Track actual body dependencies for cross-module optimization while preserving unrelated modules. Unsupported workloads and unresolved gaps remain explicit in one short performance status record.

Later gates include generic substitution through borrowed types, interface dispatch safety, shared interior mutability, thread transfer, mutex guard suspension, task cancellation while borrowed buffers remain live, early scope exit with unfinished children, stable async frames, and foreign callbacks outliving owners.

ABI tests call C from Crux and Crux from C, including mixed scalar/aggregate arguments, by-value returns, nullable pointers, callbacks, static/shared linking, and generated headers compiled as C and C++. Compare layouts and call behavior per target; a scalar-only demo is not full C ABI conformance.

Freestanding, text/path edge cases, deterministic formatting, JSON schema validation, stale-fix rejection, cache invalidation, and cross-host/target configuration require dedicated tests. Fuzz lexer/parser and selected unsafe containers once they exist; report fuzz duration and findings without claiming proof.

Before implementing a later milestone, resolve its documented gate in a short decision record, adjust affected examples/tests, and preserve the governing requirements. Compiler implementation details can evolve. Changing safety guarantees, default ownership, `fails`, `?`, type-after-name syntax, or portability goals requires an explicit design change rather than an undocumented shortcut.

## 22. Reference material for implementation

These are engineering references, not imported Crux semantics:

- LLVM IR and frontend guidance: https://llvm.org/docs/LangRef.html and https://llvm.org/docs/Frontend/PerformanceTips.html
- Cross-target SDK/sysroot/toolchain requirements: https://clang.llvm.org/docs/CrossCompilation.html
- C ABI frontend responsibilities: https://discourse.llvm.org/t/rfc-an-abi-lowering-library-for-llvm/84495
- Go concurrency implementation context: https://go.dev/doc/faq and https://go.dev/doc/effective_go
- Structured concurrency context: https://docs.swift.org/latest/documentation/the-swift-programming-language/concurrency/

Pin and verify the actual LLVM/toolchain versions used by the implementation. Compiler tests and documented contracts, not resemblance to another language, determine Crux behavior.

## Appendix A. Systems Hardware calls (approved)

The Systems Hardware amendment (19 November 2026) was approved gap by gap with calls SH1-SH36 unchanged, in a
per-gap walkthrough. Its rules are folded into the sections named below (D3 slices 4-6); the call ids stay
stable for design docs and the roadmap. Where a later rule in this spec refines a call, the spec text wins.

| Call | Approved call | Rule now lives in section |
| --- | --- | --- |
| SH1 | Built-in annotations in six fixed namespaces carry all directives; no new modifier keywords. | 13 Built-in annotations |
| SH2 | `never` is a result-type-only marker, not a first-class bottom type. | 7 `never` result |
| SH3 | `static_assert` + `std::memory` layout queries; no per-field offset attribute. | 13 Static assertions and layout queries |
| SH4 | Freestanding profiles: `none-x64`, `none-arm64`, `uefi-x64`, then `none-riscv64`; hosted riscv64 deferred. | 16 Freestanding targets and runtime hooks, rule 1 |
| SH5 | `none-*` defaults are kernel-safe: soft float, no red zone, static relocation, small code model. | 16 Freestanding targets and runtime hooks, rule 2 |
| SH6 | Hooks are annotated functions in the root package; the base spec's "or manifest" allocator route is dropped. | 16 Freestanding targets and runtime hooks; 6 global allocator |
| SH7 | Hosted custom entry (no CRT) deferred. | 16 Freestanding targets and runtime hooks |
| SH8 | ABI name in the `extern <abi>` slot; body form = local foreign-ABI function; C interop function rule amended. | 15 Codegen control; 14 C function declarations, symbols, and linking |
| SH9 | `stdcall`/`fastcall`/`thiscall` rejected on x86-64 (E0608 note); importer maps them to C. | 15 Codegen control |
| SH10 | Weak import = optional function pointer; weak data imports deferred. | 15 Codegen control |
| SH11 | Linker script and `link_args` are root-package only, linker scripts ELF only. | 15 Codegen control, rule 8; 16 Freestanding targets and runtime hooks, rule 2 |
| SH12 | Strict provenance with explicit expose; integer-to-pointer stays unsafe (base rule kept literally). | 15 Raw memory |
| SH13 | Pointer arithmetic via methods only; `add` unsafe + `inbounds`, `wrapping_add` safe; no auto-deref. | 15 Raw memory |
| SH14 | `&raw` / `&raw mut` place-to-pointer syntax. | 15 Raw memory; 20 `raw_ref` |
| SH15 | Inferred `Plain` property gates safe bitcast, bytes views and `zeroed`. | 15 Raw memory |
| SH16 | Unsafe checks (P0008) on in dev, opt-in in release. | 15 Raw memory |
| SH17 | Debug defaults dev `full` / release `none`; budgets 1.3x edit rebuild, 1.5x cold build. | 17 Debug info and sanitizers |
| SH18 | Symbolization only out of process (`crux`); programs print raw frames + build id. | 17 Debug info and sanitizers |
| SH19 | ASan + fuzzer now, TSan with R8; no UBSan/MSan modes (unsafe checks cover Crux UB). | 17 Debug info and sanitizers |
| SH20 | Vector integer ops checked like scalars, `+%` wraps; no `==`/`<` on vectors; masks = integer lanes. | 5 SIMD and numeric hardware |
| SH21 | `arch::has_feature` guard makes feature calls safe in the then-block; elsewhere `unsafe`. | 5 SIMD and numeric hardware |
| SH22 | Vendor intrinsics: exact vendor names, generated from vendor data, `distinct` vendor vector types. | 5 SIMD and numeric hardware |
| SH23 | Packed fields must be cleanup-free; no references to under-aligned fields. | 15 Layout control |
| SH24 | Bitfields via `@layout::bits(W)`; exact bits only in `c struct`; out-of-range writes trap (P0004). | 15 Layout control |
| SH25 | GPU layout is check-only, including `hlsl_cbuffer` for D3D12. | 15 Layout control |
| SH26 | C11/C++20 memory model, no `consume`; lock-free atomics only. | 12 Atomics, memory model and statics |
| SH27 | C11 naming: `load()` = `seq_cst`, `load_explicit(order)`; orderings constant. | 12 Atomics, memory model and statics |
| SH28 | Atomic RMW arithmetic named `fetch_add_wrapping`; no silent-wrap plain name. | 12 Atomics, memory model and statics |
| SH29 | `static`, `Share`/`Transfer` and `InteriorMut` move from R8 to H4. | 12 Atomics, memory model and statics; 12 Staging; 4 `static` |
| SH30 | Conditions: nested `any`/`all`/`not`, block-statement attachment; fields and variants deferred. | 16 Build conditions; 20 `target_pred` |
| SH31 | `@build::profile` allowed; package features enforced additive. | 16 Build conditions |
| SH32 | `Library.open` and `symbol` are unsafe; `Symbol` borrows `Library`; no current-directory search. | 14 Dynamic libraries (`std::dylib`) |
| SH33 | COM and Objective-C as libraries + binding generators with explicit refcounts; no new syntax. | 14 COM (Windows); 14 Objective-C (macOS) |
| SH34 | Varargs are import-only, and arguments must be explicitly promoted. | 14 C variadic imports |
| SH35 | Placement: H1 before R1d; H2-H7 between R4 and P2; H8-H9 between R6 and G. | 18 Format bumps, security review points, roadmap mapping |
| SH36 | Codes E0801-E0872, P0008, PKG0011. | 19 Systems and hardware diagnostics (E08xx) |
