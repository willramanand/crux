# Reading diagnostics

Codes have a letter and four digits. Compile errors use `E`, warnings use `W`, runtime traps use `P`
and formatter safety checks use `F`. Match on the code because message text can change between versions.

## The human format

```text
main.cx:14:16: error E0202: access conflicts with exclusive loan at 13:16
main.cx:13:16: note: exclusive loan taken here
```

- `file:line:col` is 1-based; columns count characters, not bytes (`é` is one column). Editors that understand
  the GCC / Clang `file:line:col:` shape jump to it.
- `error CODE: message` is the diagnostic itself. `note:` lines that follow belong to it and point at a related
  place: the loan, the other definition, the earlier move.
- `cruxc check` exits 0 with no output on success and 1 on any error. Host and tool failures (a missing file,
  a failed link) use the `E9xxx` codes and the same shape.
- Spellings from other languages keep their usual code and add one `note:` naming the Crux form:
  `unsafe impl I for T`, postfix `?`, `let mut`, `fn f() -> T`, `S::new()`, `name!(..)`, `|x|` closures, a
  block ending in a bare expression, a `'a` lifetime, and `Vec` / `str` / `Box` / `Option` as type names.
  The full Rust / C / Zig table (doc-tested examples) is `docs/agents/crux-for-agents.md`.

## How many errors you see

```crux expect-error=E0108
module diagnostics::several;

fn half(value: i32): i32 {
    if (value > 0) {
        return value / 2;
    }
}

fn main(): i32 {
    let flag: i32 = true;
    return flag;
}
```

This file reports two errors: `E0108` (`half` does not return on every path) and `E0102` (`bool` where `i32`
was declared). The parser recovers at statement and declaration boundaries, so several syntax errors in one
file are all reported; the type checker reports the first error in a function and continues with the next
declaration. Ownership checking (moves, loans) runs only when types check, so fix type errors first.

`--error-limit N` caps parser errors per file (default 32, `0` = unlimited); hitting the cap adds an `E0002`
line saying so.

## Doc checks

`cruxc check FILE --doc-check` also checks `///` doc comments: tags against the signature (`@param`,
`@returns`, `@fails`), unknown tags, `{@link path}` / `@see path` targets, and missing docs on `pub`
items, and an `@example` with no `crux` code fence after it (`W0711`: no doc-test runs). Names that
point at nothing are errors (`E0702`, `E0704`, `E0705`); the rest are warnings
(`W07xx`), printed as `file:line:col: warning W0700: ...` after the errors. Warnings never change the
exit code. In the std tree (source files under `--std-root DIR`) a missing doc and an unknown tag are
errors instead (`E0700`, `E0707`: same check, `E` letter). Without the flag no doc comment is read. `cruxc doc FILE [--out PATH.json]` runs the same
checks and writes the API docs as JSON (`schema_version` `"1.1"`; minor bumps only add keys).

## JSON

`cruxc check FILE --format json` (also `build`) prints one JSON object instead (`schema_version` `"1.1"`,
schema `docs/diagnostics.schema.json`):

```text
{"schema_version":"1.1","command":"check","status":"error","target":"windows-x64",
 "checks":{"syntax":"passed","types":"passed","ownership":"failed"},
 "diagnostics":[{"code":"E0202","severity":"error","message":"access conflicts with exclusive loan at 13:16",
   "primary_span":{"file":"main.cx","start_line":14,"start_column":16,"end_line":14,"end_column":28,...},
   "related":[{"message":"exclusive loan taken here","span":{...}}],"notes":[],"fixes":[]}]}
```

(wrapped here; the real output is one line, and spans also carry byte offsets.) `checks` says which stages
ran: a stage after a failed one is `not_run`. When the parser recovered from syntax errors, `types` is `partial`
(types were checked on what parsed; a type error there makes it `failed`) and `ownership` is `not_run`. `related` holds the `note:` lines. `fixes` is empty: the
compiler offers no automatic fixes yet. `cruxc run` has no JSON mode; use `check` or `build`.

## Runtime traps

A failed runtime check prints `file:line:col: PXXXX: category` to stderr and the process exits with code 3:

```text
main.cx:4:18: P0001: integer overflow
```

The path is relative to the module root, so binaries embed no absolute source path. Traps fire in debug and
release builds alike (chapter 3).

## Interface and conformance errors

An `interface` lists requirements (`fn` signatures, associated `type` names). A type promises them in its
declaration head, `struct T impl I, J { ... }` (or `enum E impl I { ... }`), and meets them with ordinary
module-scope members: `fn T.m` for a method, `type T.Name = X;` for an associated type. Outside T's module a
conformance is a statement `T impl I;` in a module that defines I or a type in I's arguments (a primitive such as
`u32 impl Hash;` lives in the interface's module). `Self` is the conforming type inside every `fn T.m`. This is the
shape that compiles:

```crux run expect-exit=9
module diagnostics::shapes;

interface Shape {
    type Unit;
    fn area(self: &Self): Self.Unit;
}

struct Square impl Shape {
    side: i32;
}

type Square.Unit = i32;

fn Square.area(self: &Square): i32 {
    return self.side * self.side;
}

fn main(): i32 {
    let square = Square { side: 3 };
    return square.area();
}
```

The rules below carry the block `E0412`-`E0418` (D568; `E0411` retired, D706: the head
list `struct T impl I` is the conformance form, a legacy `struct T: I` is a syntax error).

**`E0412`, missing requirement.** A declared conformance has no `fn T.m` or `type T.Name` for one of the
interface's requirements. Add it.

```crux expect-error=E0412
module diagnostics::missing_method;

interface Shape {
    type Unit;
    fn area(self: &Self): i32;
}

struct Square impl Shape {
    side: i32;
}

type Square.Unit = i32;

fn main(): i32 {
    return 0;
}
```

**`E0413`, mismatch.** The `fn T.m` (or `type T.Name`) that meets a requirement differs from it: another parameter
or result type, receiver mode, `from` source, `unsafe`; or a `type T.Name` / foreign `fn q::T.m` names something
no conformance requires. Make the signature equal to the requirement, with `Self` replaced by the type.

```crux expect-error=E0413
module diagnostics::mismatch;

interface Shape {
    fn area(self: &Self): i32;
}

struct Square impl Shape {
    side: i32;
}

fn Square.area(self: &Square): i64 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

**`E0414`, undeclared conformance.** A generic bound `T: Shape` is met only by a type that declares `impl Shape`;
structure alone never counts. Add `impl Shape` to the declaration. A `Copy` bound is no conformance, so an unmet
`Copy` stays `E0102`.

```crux expect-error=E0414
module diagnostics::undeclared;

interface Shape {
    fn area(self: &Self): i32;
}

struct Square {
    side: i32;
}

fn total<T: Shape>(shape: &T): i32 {
    return shape.area();
}

fn main(): i32 {
    let square = Square { side: 3 };
    return total(&square);
}
```

**`E0415`, coherence.** A conformance lives in a module that defines one of its parts: the type (the head list),
the interface, or a type named in the interface's arguments (a statement `T impl I;`). A third module may not
declare it; a statement in the type's own module is refused too (list it on the declaration). Move the
statement into the interface's module. The method below is written `pub` (see `E0417`), so only the coherence
rule fires.

```crux file=shapes/geometry.cx
module shapes::geometry;

pub interface Shape {
    fn area(self: &Self): i32;
}
```

```crux file=shapes/square.cx
module shapes::square;

pub struct Square {
    pub side: i32;
}
```

```crux expect-error=E0415 file=main.cx
module diagnostics::coherence;

import shapes::geometry;
import shapes::square;

square::Square impl geometry::Shape;

pub fn square::Square.area(self: &square::Square): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

**`E0416`, shared name.** One `fn T.m` meets every requirement named `m` of T's conformances, so same-named
requirements must agree. Two interfaces that require `area` with different signatures need one qualified method
per conformance (`fn Square.Land.area`, called `Square.Land.area(&s)`), and an associated type named in two
conformances needs the qualified `type T.I<A>.Name = X;` (chapter 4, Interfaces). Otherwise rename one
requirement or drop one conformance. In generic code, `T.make(..)` on a type parameter whose bounds both
declare `make` is `E0416` too: name the interface, `T.Maker.make(..)` (chapter 4, Interface functions
without `self`). A value call `x.get()` with two such bounds is the same error; call `T.Maker.get(x)`.

```crux expect-error=E0416
module diagnostics::shared_name;

interface Shape {
    fn area(self: &Self): i32;
}

interface Land {
    fn area(self: &Self): u8;
}

struct Square impl Shape, Land {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

**`E0417`, visibility.** When the interface and the type are both `pub`, the methods that meet its requirements
must be `pub` too, or callers elsewhere could not use what the conformance promises. Add `pub` to the method.

```crux expect-error=E0417
module diagnostics::visibility;

pub interface Shape {
    fn area(self: &Self): i32;
}

pub struct Square impl Shape {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

**`E0418`, duplicate.** One interface is declared once per type (per type argument list for a generic
interface), across all modules. Delete the second one.

```crux expect-error=E0418
module diagnostics::duplicate;

interface Shape {
    fn area(self: &Self): i32;
}

struct Square impl Shape, Shape {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

**`E0422`, unsafe interface without `unsafe`.** Callers of an `unsafe interface` trust its
contract (an `Allocator` block really has `layout.size()` bytes), so a conformance must write
`impl unsafe I` and keep that contract ([chapter 14](14-unsafe-raw-memory.md#unsafe-blocks-and-functions),
D840). `impl unsafe` on a safe interface is `E0102`.

```crux expect-error=E0422
module diagnostics::unsafe_conformance;

unsafe interface Narrow {
    fn width(self: &Self): usize;
}

struct Wide impl Narrow {}

fn Wide.width(self: &Self): usize {
    return 9;
}

fn main(): i32 {
    return 0;
}
```

**`E0421`, not callable through `&I`.** A requirement without a `self` receiver, with `self` by
value, generic, or mentioning `Self` in a parameter or the result has no slot an interface
reference can call (spec §11 Object safety, checked per method). Call it on the concrete type
(`T.m(..)`, or through a generic bound `T: I`); the other methods of `&I` still work.

```crux expect-error=E0421
module diagnostics::dispatch;

interface Shape {
    fn area(self: &Self): i32;
    fn unit(): i32;
}

struct Square impl Shape {
    side: i32;
}

fn Square.area(self: &Square): i32 {
    return self.side;
}

fn Square.unit(): i32 {
    return 1;
}

fn pick(shape: &Shape): i32 {
    return shape.unit();
}

fn main(): i32 {
    let s = Square { side: 2 };
    return pick(&s);
}
```

**`E0423`, call-interface conformance.** A closure conforms to `Fn` / `FnMut` / `FnOnce` by its
body and a `fn(A): R` pointer conforms to `Fn(A): R` ([chapter 18](18-closures.md)); a value used where
one of them (or a `fn(A): R` pointer) is expected must conform with the same signature. Typical cases: an
`FnMut` closure as `&Fn`, a capturing closure as a `fn(A): R` pointer, an `extern C fn` pointer as
`&Fn`, an `FnOnce`-bounded `F` called through `&F`.

```crux expect-error=E0423
module diagnostics::call_conformance;

fn main(): i32 {
    var t = 0;
    var bump = fn() { t += 1; };
    let r: &Fn() = &bump;
    return 0;
}
```

The language spec's table (section 11) names these rules `E0701`-`E0708`; D568 moves them to the block above
because `E07xx` belongs to the doc check, which uses `E0700`, `E0702`, `E0704`, `E0705`, `E0707` and never
promotes `W0701` (D723). `E0701` (the old `impl I for T { .. }` block) is retired (SA.11): that spelling is
a syntax error with a note naming `struct T impl I`.

## Code index

The diagnostic registry supplies this table and the explanations in the editor and project tool.
A reserved code identifies a planned check. The compiler does not yet issue that diagnostic.

| Code | Meaning | Chapter |
|---|---|---|
| `E0001` | source is not valid UTF-8 | |
| `E0002` | implementation limit hit (error cutoff, borrow-check work budget, value over 1 MiB, ...) | 13 |
| `E0003` | syntax error | 13 |
| `E0004` | chained comparison (`a < b < c`) | [3](03-types.md) |
| `E0005` | invalid command-line arguments or formatter configuration | [2](02-toolchain.md) |
| `E0006` | unterminated block comment | |
| `E0007` | malformed text literal (unterminated, raw newline) | |
| `E0008` | malformed char or byte literal (empty, more than one scalar, bad escape, non-scalar `\u{..}`) | [3](03-types.md) |
| `E0009` | byte literal or byte string outside ASCII (write other bytes as `\xNN`) | [3](03-types.md) |
| `E0010` | C string literal (`c"..."` / `w"..."`) contains a NUL | [3](03-types.md) |
| `E0100` | unknown name (or invalid character) | [12](12-targets.md) |
| `E0101` | duplicate name | [4](04-structs-methods.md) |
| `E0102` | type mismatch (also: an operator on a type without its `std::ops` conformance) | [3](03-types.md), [9](09-errors.md), [16](16-operators.md), [18](18-closures.md) |
| `E0103` | missing initializer field or enum payload field | [4](04-structs-methods.md) |
| `E0104` | assignment to an immutable place (`let`, `&`, `Slice<T>`; also `a[i] = v` on a type without `ops::IndexMut`; calling an `FnMut` closure or `own FnMut(..)` bound with `let`, also a closure calling an `FnMut` capture) | [1](01-tour.md), [11](11-arrays-views.md), [16](16-operators.md), [18](18-closures.md) |
| `E0105` | `break` / `continue` outside a loop | |
| `E0106` | borrow or move of something that is not a place | |
| `E0107` | bad entry point: needs `fn main()` or `fn main(): i32`, no parameters | |
| `E0108` | non-void function does not return on every path | 13 |
| `E0110` | unknown or unimported module path | [10](10-modules.md) |
| `E0111` | private item, field or type used from another module | [10](10-modules.md) |
| `E0112` | imported file declares a different module identity | [10](10-modules.md) |
| `E0113` | dependency alias conflicts with a local module | [10](10-modules.md) |
| `E0114` | module resolves outside the declared module root | [10](10-modules.md) |
| `E0116` | local module under the reserved root `std` | [10](10-modules.md) |
| `E0120` | unknown `@target` predicate | [12](12-targets.md) |
| `E0121` | invalid `@target` value | [12](12-targets.md) |
| `E0122` | `@target` on an unsupported place, or a non-literal argument | [12](12-targets.md) |
| `E0123` | several active definitions for one target | [12](12-targets.md) |
| `E0124` | invalid `params` parameter: not the last parameter (or a second one), type not `Slice<T>` (`SliceMut<T>` included), or on a closure | [11](11-arrays-views.md) |
| `E0125` | invalid interpolation hole format: unknown specifier (integers take `D X x B`), minimum digits not 0 to 999999999, alignment not an integer literal, or a specifier on a `bool` / `char` / text hole | [3](03-types.md) |
| `E0126` | generic parameter does not admit linear arguments (declare `<linear T>`) | [7](07-cleanup.md), [14](14-unsafe-raw-memory.md) |
| `E0127` | wrong number of value or type arguments to a builtin | [14](14-unsafe-raw-memory.md) |
| `E0201` | use of a moved value (also: a name moved into a closure by `[move x]`, an `FnOnce` closure or `FnOnce`-bounded `f` called twice) | [5](05-ownership.md), [18](18-closures.md) |
| `E0202` | access conflicts with a live loan (also through `a[i]` on a user type; a `push` while a view of the list lives; an arena reset / move under a live `create` result) | [6](06-borrowing.md), [7](07-cleanup.md), [16](16-operators.md), [19](19-collections.md) |
| `E0203` | use of a value moved on some paths | [5](05-ownership.md) |
| `E0204` | reference outlives its source, or returned borrow not from the declared input(s) (`from a, b`: from a listed input; duplicate / non-borrowed name, requirements too; field path in a list; `&mut` from a `&` input: only the sealed `Arena.create` list) | [6](06-borrowing.md) |
| `E0205` | overlapping move / reassignment (also: a closure moving out a capture it only borrows; list it as `[move x]`) | [5](05-ownership.md), [18](18-closures.md) |
| `E0206` | use of a partly moved value, or partial move out of a type with a destructor | [5](05-ownership.md) |
| `E0207` | `ref struct` stored outside locals, parameters, results and other ref structs, or a ref struct field referencing a ref struct (self-reference); a `new fn ..` closure that borrows a capture (all-owned rule, list it as `[move x]`) | [6](06-borrowing.md), [18](18-closures.md) |
| `E0208` | a linear value leaves its scope, is overwritten, discarded or dropped before consumption, or it lacks a rollback destructor at a cancellation point | [7](07-cleanup.md), [26](26-async.md) |
| `E0209` | a borrow of an async operation's own frame (a local, a by-value parameter, a loop view) is live across an `await`; the operation may move once suspended | [26](26-async.md) |
| `E0210` | invalid destructor result or effect | [7](07-cleanup.md) |
| `E0211` | reserved for pinning violations | |
| `E0212` | ambiguous returned borrow (name the source with `from a` or list sources with `from a, b`) | [6](06-borrowing.md) |
| `E0213` | generic parameter does not admit borrowed arguments (declare `<ref T>`) | [6](06-borrowing.md), [14](14-unsafe-raw-memory.md) |
| `E0301` | unhandled result | [9](09-errors.md) |
| `E0302` | `try` outside a matching fallible function | [9](09-errors.md) |
| `E0303` | fallible deferred call | [7](07-cleanup.md) |
| `E0304` | two `wraps` variants for one type, or a type-parameter wrap that is not the sole one | [9](09-errors.md) |
| `E0305` | wrap of an optional / reference / result, or a wrap chain (one step only) | [9](09-errors.md) |
| `E0310` | non-exhaustive `match` (enum variants, integer / char values) | [8](08-optionals-enums.md) |
| `E0311` | duplicate, overlapping or unreachable `match` arm | [8](08-optionals-enums.md) |
| `E0312` | empty range pattern (`5..=3`, half-open `3..3`) | [8](08-optionals-enums.md) |
| `E0313` | a `match` guard moves a value | [8](08-optionals-enums.md) |
| `E0412` | interface: a declared conformance misses a required method or associated type | 13 |
| `E0413` | interface: a conformance method or type does not match the requirement, or is not a requirement (also: an operator method declaring `fails`) | 13, [16](16-operators.md) |
| `E0414` | interface: bound met by a type that does not declare the conformance (with its args: `T: ops::Mul<f32>`); a closure type that does not meet `F: Fn(A): R` / `FnMut(A): R`, e.g. an `FnOnce` closure or `FnOnce`-bounded parameter ([18](18-closures.md)) | 13, [16](16-operators.md) |
| `E0415` | interface: conformance declared in a module owning none of its parts | 13 |
| `E0416` | interface: same-named requirements disagree, an ambiguous associated type, or a `T.name(..)` two bounds declare ([4](04-structs-methods.md)) | 13 |
| `E0417` | interface: conformance method of a `pub` interface on a `pub` type is not `pub` | 13 |
| `E0418` | interface: same interface declared twice for one type | 13 |
| `E0419` | interface: a member definition repeats its generic owner's parameters (`fn Holder<T>.I<A>.m`) | [4](04-structs-methods.md) |
| `E0420` | interface: a type stands for `T` under an operator bound (`T: ops::Add`, which means `Output = T`) but its conformance's `Output` is another type | [16](16-operators.md) |
| `E0421` | interface: a method called through `&I` has no `self` receiver, takes `self` by value, is generic, or mentions `Self` | 13, [4](04-structs-methods.md) |
| `E0422` | interface: a conformance to an `unsafe interface` misses `impl unsafe` | 13, [14](14-unsafe-raw-memory.md) |
| `E0423` | call interface: a closure / `fn(A): R` pointer does not conform where `&Fn` / `&mut FnMut` / `own Fn..` / a `fn(A): R` pointer is expected (kind, signature, `extern C fn`, `new fn` of a non-capturing literal), or an `FnMut` / `FnOnce`-bounded `F` called through a shared `&F` | 13, [18](18-closures.md) |
| `E0501` | bad constant arithmetic (overflow, constant index) | [3](03-types.md), [11](11-arrays-views.md) |
| `E0601` | C storage (`extern C let` / `var`) read or written outside `unsafe { }`, or a safe reference `&g` / `&mut g` to it (use `&raw`) | [17](17-c-interop.md) |
| `E0602` | write to read-only C storage: assignment to an `extern C let` or `&raw mut` of it | [17](17-c-interop.md) |
| `E0603` | invalid foreign declaration: an `extern C fn` with a body, an `extern C let` / `var` with an initializer or without its C type, a C name or `@link::name` symbol that is no plain ASCII C identifier | [17](17-c-interop.md) |
| `E0604` | a `match` on a `c enum` without a `_` arm (any value of its integer type is valid) | [17](17-c-interop.md) |
| `E0605` | an `as` conversion into or out of a `c enum` (use `E.from_raw(v)` / `e.raw()`) | [17](17-c-interop.md) |
| `E0606` | `crux bind-c` report line (not an error): a macro that clang does not evaluate to an integer or floating constant is not bound | [17](17-c-interop.md) |
| `E0607` | a `c opaque` type used by value: a local, parameter, field, array element, or a pointer read / write / step through it | [17](17-c-interop.md) |
| `E0608` | unsupported calling convention (`extern Rust fn`: only `C`) | [17](17-c-interop.md) |
| `E0609` | type has no C layout here: `c struct` field of a non-C type (`bool`, `char`, `i32?`, view, ...), generic `c struct`, `drop fn` on a `c struct`; or a native type in a C function signature; or a `c struct` / `c union` by value on a target without its C rule yet (an `f16` / `bf16` record on x86_64, a `Simd` record on x86_64 Linux / macOS) or of size zero | 13, [17](17-c-interop.md) |
| `E0610` | C binding feature not implemented yet (`export C let` / `var`: Crux-defined storage C reads) | [17](17-c-interop.md) |
| `E0611` | duplicate C symbol across the program (`@link::name` symbols included), or one reserved by the runtime (`main`, `crux_*`) | [17](17-c-interop.md) |
| `E0612` | `c union` member read / write / borrow outside an `unsafe { }` block (no active member is tracked) | 13 |
| `E0613` | an `export C fn` named by `--deny-panic-from` can reach a panic (run-time check, `panic`, allocation failure, or a call through a function pointer); the message names the call chain | [17](17-c-interop.md) |
| `E0614` | `--emit-header` cannot spell an export in C: a bitfield or packed record, a non-C calling convention, a type with no C form, or two types with one C name | [17](17-c-interop.md) |
| `E0801` | unknown built-in or user annotation, unqualified `@Name`, non-annotation struct, or invalid attachment target | 13, [27](27-annotations.md) |
| `E0802` | bad annotation argument or initializer (wrong type, non-constant expression, or evaluation limit exceeded) | 13, [27](27-annotations.md) |
| `E0803` | directive or user annotation repeated on one declaration, field, or variant | 13, [27](27-annotations.md) |
| `E0804` | `@build::feature` names a feature the package does not declare, or a `pub` item hides behind `not(feature)` | [12](12-targets.md) |
| `E0805` | invalid `const for` iterable, non-compile-time `std::meta` query, or `meta::Field` / `meta::Variant` handle escaping `const for` | [27](27-annotations.md) |
| `E0806` | field type misses a `const for` header bound (names the field, aggregate type, and loop or conformance) | [27](27-annotations.md) |
| `E0807` | invalid `@meta::annotation` struct declaration (non-`Copy`, non-const-representable field, or unsupported record kind) | [27](27-annotations.md) |
| `E0810` | invalid `@runtime::panic` declaration: allowed at most once per executable program (never in libraries) on a plain non-generic free function with signature `fn(&std::panic::PanicInfo): never` | 13 |
| `E0815` | a `never` function can reach its end or a `return` | [1](01-tour.md) |
| `E0816` | sanitizer set not available for this compiler or target | [2](02-toolchain.md) |
| `E0830` | call to an `unsafe fn` (or unsafe operation) outside an `unsafe { }` block | [14](14-unsafe-raw-memory.md) |
| `E0831` | `bitcast` / `transmute` source and target sizes differ (or are not known here) | [14](14-unsafe-raw-memory.md) |
| `E0832` | byte-level operation or `T: Plain` bound on a non-`Plain` type | [14](14-unsafe-raw-memory.md) |
| `E0833` | reference (`&`, `&mut`, method `self`) to a `@layout::packed` field below its type's alignment, or a packed field / struct that needs cleanup (copy the field out: `let v = s.f;`, or `&raw`); any `&` / `&mut` / `&raw` of a `@layout::bits` field | [14](14-unsafe-raw-memory.md) |
| `E0834` | `offset_of` path names an unknown field or steps through a pointer, view, enum or array | [14](14-unsafe-raw-memory.md) |
| `E0835` | `static_assert` failed or its condition is not a constant; a `const fn` evaluation failed (step / depth budget, overflow) | [14](14-unsafe-raw-memory.md) |
| `E0836` | `&raw` operand is not a place | [14](14-unsafe-raw-memory.md) |
| `E0841` | a `@layout::gpu` field whose CPU offset, array stride or type breaks the GPU rule (std140 / std430 / scalar): misaligned offset, std140 array stride 4 vs 16, a member inside the padding after a struct / array, `bool`, a pointer or bitfield; the text names the CPU and GPU values and the fix | [14](14-unsafe-raw-memory.md) |
| `E0842` | `@layout::bits(W)` on a non-integer field, or W is 0 or wider than the field type; a constant written to a bitfield that does not fit W bits | [14](14-unsafe-raw-memory.md) |
| `E0850` | `Simd<T, N>` with a lane type that is not an integer, float, `f16` or `bf16`, or a lane count outside 1..64 | [24](24-simd.md) |
| `E0851` | call to (or address of) a `@codegen::target_feature` fn where its features are not known (no `has_feature` guard, superset fn, profile or `unsafe`) | [24](24-simd.md) |
| `E0852` | `shuffle` indices not an array literal of 1..64 constant lane numbers, or an index past the input lanes | [24](24-simd.md) |
| `E0844` | `memory::alloc` / `free` / `realloc` with a constant alignment that is not a power of two | [14](14-unsafe-raw-memory.md) |
| `E0860` | `Atomic<T>` with a `T` that has no lock-free atomic on the target (not bool / integer / raw pointer, or 128-bit on x86-64 without `cx16`); the text names the target and the missing feature | [22](22-atomics.md) |
| `E0861` | invalid memory order for the operation (load releasing, store acquiring, compare_exchange failure order releasing, relaxed fence) or an order that is not a `MemoryOrder` case written at the call | [22](22-atomics.md) |
| `E0862` | `static` type not `Share`, its initializer not constant, or an assignment to a static | [22](22-atomics.md) |
| `E0863` | `Share` / `Transfer` bound not met (the text names the failing field path), `impl unsafe Share` / `impl unsafe Transfer` without a `///` invariant comment directly above the declaration, or the safe spelling `impl Share` | [15](15-interior-mutability.md) |
| `E0864` | `ReloadSafe` bound not met (the text names the failing field path; required for hot-reload state across `std::dylib::reload`) | [17](17-c-interop.md) |
| `E0865` | an operation keeps an incompatible local or child across `await`. End its scope before suspension, suppress `Share` with `@task::no_share`, or suppress both `Transfer` and `Share` with `@task::local` | [26](26-async.md) |
| `E0870` | argument to a C variadic (`...`) not of a C default-promoted type: `f32` (`as f64`), `bool` / 8 / 16-bit integers (`as c_int`), aggregates, `c enum` / `distinct` (`.repr()`), slices / `StringView` / references, untyped `null`, an integer literal over `c_int` | [17](17-c-interop.md) |
| `E0871` | `...` outside an `extern C fn` import or an `extern C fn(..)` pointer type (a Crux definition or `export C fn`), or not the last parameter | [17](17-c-interop.md) |
| `E0872` | `std::dylib` `Library.symbol<F>` with an `F` that is not an `extern C fn(..)` pointer type or a raw pointer; `load_table<T>` / `resolve_table<T>` with a `T` that is not a `reflect c struct` of `pub` such fields (or their optionals), naming the field | [17](17-c-interop.md) |
| `E0880` | bad `test` declaration: empty name or control characters in it, duplicate name in the module, malformed `panics` code | [2](02-toolchain.md) |
| `E0881` | an `extern` or `export C` function cannot take `std::source::Caller` | [17](17-c-interop.md) |
| `E0890` | `@build::embed` path refused: absolute, `\`, `:`, device name, or it resolves outside the package root (`..`, symlink, junction) | [11](11-arrays-views.md) |
| `E0891` | `@build::embed` file missing, not a regular file (directory, device) or unreadable | [11](11-arrays-views.md) |
| `E0892` | `@build::embed` file over the embed bound (4 GiB - 1 bytes) | [11](11-arrays-views.md) |
| `E0894` | `@build::embed_text` file is not valid UTF-8 | [11](11-arrays-views.md) |
| `E0901` | unsupported feature or target route. Examples include moving a field out through an owning handle, borrowing a noncopyable reference struct in a closure, `&FnOnce` and certain nested `if` expressions. For an unsupported nested expression, bind the result with `let` first. | [12](12-targets.md), [4](04-structs-methods.md), [18](18-closures.md), [5](05-ownership.md) |
| `E0902` | analysis cannot prove a pattern safe (conservative ownership limit) | [6](06-borrowing.md), [14](14-unsafe-raw-memory.md) |
| `E0910` | `break label` / `continue label` names no enclosing loop | [1](01-tour.md) |
| `E0911` | loop label shadows the label of an enclosing loop | [1](01-tour.md) |
| `E0912` | loop label never named by a `break` / `continue` | [1](01-tour.md) |
| `E0913` | label on something other than a `while` / `for` loop | [1](01-tour.md) |
| `E0920` | `await` outside an `async fn` | [26](26-async.md) |
| `E0921` | `await` on a value that is not an operation (an `async fn` call or a `std::task::Operation`) | [26](26-async.md) |
| `E0922` | reserved for invalid asynchronous destructors | |
| `E0923` | reserved for a value that cannot be held across `await` | |
| `F0001` | formatter could not verify its output and left the source unchanged | [2](02-toolchain.md) |
| `W0920` | lint (`--lint`, editor): counting C-style `for` that a range `for (i in a..b)` says the same way | [11](11-arrays-views.md) |
| `W0921` | lint (`--lint`, editor): `x as T` passed to a `T` parameter or returned as `T` when `x` already is `T` or widens to it losslessly; the fix drops `as T` | [3](03-types.md) |
| `W0922` | lint (`--lint`, editor): an `import` whose name the module never uses (not `pub import`; an import a method resolves through counts as used); the fix removes a flat import | [10](10-modules.md) |
| `W0923` | lint (`--lint`, editor): unused local variable without an intentionality comment or `_` prefix; the fix prefixes `_` | 13 |
| `W0924` | lint (`--lint`, editor): unused parameter without an intentionality comment or `_` prefix; the fix prefixes `_` | 13 |
| `W0925` | lint (`--lint`, editor): lossy, narrowing, sign-changing, float-to-int, or pointer/integer `as` cast without an intentionality comment | [3](03-types.md) |
| `W0926` | lint (`--lint`, editor): unreachable code after a diverging statement (`return`, `break`, `continue`, `never` call) without an intentionality comment | 13 |
| `W0927` | lint (`--lint`, editor): unused private function, constant, or global without an intentionality comment | 13 |
| `W0928` | lint (`--lint`, editor): typed error payload discarded via `err(_)` or unused `_`-prefixed binding without an intentionality comment | 13 |
| `W0929` | lint (`--lint`, editor): written `pub fn` field-scoped receiver view `.{...}` is wider than the method body uses without an intentionality comment; the fix narrows it | 13 |
| `W0700` | doc check: `pub` item without a `///` doc comment | 13 |
| `E0700` | doc check: `W0700` in a `std` module (an error there) | 13 |
| `W0701` | doc check: `///` block not directly above an item (blank line, `import`, after code) | 13 |
| `E0702` | doc check: `@param` names no parameter, or repeats one | 13 |
| `W0703` | doc check: `@returns` on a function that returns nothing | 13 |
| `E0704` | doc check: `@fails` names no `fails` case, repeats one, or the function has no `fails` | 13 |
| `E0705` | doc check: a `{@link}` / `@see` target names nothing in the module's scope | 13 |
| `W0706` | doc check: a `fails` case without `@fails` | 13 |
| `W0707` | doc check: unknown doc tag | 13 |
| `E0707` | doc check: `W0707` in a `std` module (an error there) | 13 |
| `W0709` | doc check: `@since` is not a dotted version | 13 |
| `W0711` | doc check: `@example` without a `crux` code fence (nothing runs) | 13 |
| `E9000` | file / tool error, or internal compiler error | 13 |
| `E9001` | object generation failed | |
| `E9002` | linking failed | |
| `P0001` | runtime: integer overflow | [3](03-types.md) |
| `P0002` | runtime: division by zero | [3](03-types.md) |
| `P0003` | runtime: shift count out of range | [3](03-types.md) |
| `P0004` | runtime: conversion out of range | [3](03-types.md) |
| `P0005` | runtime: allocation failed | [5](05-ownership.md) |
| `P0006` | runtime: index out of bounds | [11](11-arrays-views.md), [19](19-collections.md) |
| `P0007` | runtime: stack overflow (`std::crash` guard / alternate signal stack) | [2](02-toolchain.md) |
| `P0008` | runtime: unsafe precondition violated (`--unsafe-checks`: alignment, zero address, address overflow, overlap, slice length) | [14](14-unsafe-raw-memory.md) |
| `P0009` | runtime: assertion failed (`assert`; also a failed `ArrayList` / `String` allocation, a full `push_within_capacity`, an index past the end of `insert` / `remove`) | [2](02-toolchain.md), [19](19-collections.md), [3](03-types.md) |
| `P0010` | runtime: allocation alignment is not a power of two (`memory::alloc` / `free` / `realloc` with a runtime align) | [14](14-unsafe-raw-memory.md) |
| `P0011` | runtime: invalid argument (`clamp(lo, hi)` with `lo > hi` or a NaN bound) | [3](03-types.md) |
| `P0012` | runtime: an async operation polled again after it completed | [26](26-async.md) |

An `E9000` that says "internal compiler error" is a compiler bug: the message names the saved IR file to
attach to a report. `crux` project commands add their own `PKG` codes (for example `PKG0901` for an
unsupported native route); `crux fmt` uses `FMT` codes.
