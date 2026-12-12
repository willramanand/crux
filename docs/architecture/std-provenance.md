# Standard library declaration provenance

## Problem

A local source file could declare `module std::memory::core;` and introduce its
own `Uninit`. The compiler recognized the name and suppressed cleanup. Resolving
imports under the shipped standard library root prevented shadowing through
an import but left entry files and package identity construction exposed.

## Design

Reserve the first module component `std` at the loader boundary. Check the
declared name before qualifying it with a package ID. Exclude `std` as an
internal source plan ID so qualification cannot create a privileged name.
Accept shipped modules only when the canonical file is under the configured
standard library and its declared module is in that namespace. Apply the
same checks to editor overlays and incremental builds.

Bind compiler roles to declarations. A sealed built-in annotation marks the
declaration in standard library source. The registry validates its origin,
kind and identity. Generic instances refer to their defining templates.
Reconstruct the same bindings when hydrating checked declarations from the
verified standard library snapshot. No pointer value crosses process boundaries.
Ordinary user declarations with matching names and signatures keep the usual
ownership, layout and call rules.

## File map and checks

The parser records the module root location. The loader and source plan
reader enforce the namespace boundary. The annotation registry and checker
handle sealed declarations. The language server and lowering must agree with
the checker. Keep the migration guide, manual and specification in sync.

Use the two ownership probes, direct entry and import tests, and package and
editor cases. Check a real standard library entry and similarly named user
modules. Test positive and negative declarations for each role. Compare cold,
warm and snapshot results. Check the compiler source for name-only shortcuts.

## Implementation notes

The first change reserves the module root. A parsed module keeps the location
of a written `std` root even when target selection empties the module or a
package prefix changes its name. A loader request carries a separate origin
flag set only by resolution under the configured library. Source plan IDs
and dependency aliases cannot claim `std`. The package manager checks aliases
when adding and reading dependencies, before the editor builds its in-memory
plan. Test programs use the same rule to decide whether to expose the package
under its own name. Documentation checks have their own root and never set
that flag.

Both ownership probes now stop with E0116. The ordinary control still reports
E0208 for its unconsumed linear value. Tests cover imported and entry modules,
an identical copy of a shipped file, source plans, editor and daemon edits,
and a warm standard library snapshot.

## Struct and enum roles

`src/lang_items.hpp` lists each role, its defining path, the declaration kind
and the number of generic parameters. The same rows supply the parser's choices
and the list returned by `capabilities`. The declaration pass checks the marker
and origin before binding the role to the declaration in the current program.
It repeats the binding on root rechecks. A verified snapshot already contains
the annotations and the links from instances to templates, so the reader can
rebuild the same table without serializing pointers.

The literal types are `StringView`, `CStr` and `WStr`. The compiler consults the
template for `Uninit` when deciding which values need cleanup, for `InteriorMut`
when deriving sharing rules and for `Atomic` when selecting atomic operations.
The editor uses the same identity when offering atomic methods or suggesting a
`Caller` argument. The panic hook requires `PanicInfo`. The poll method of an
async function uses the task module's `Context` and `Poll`. Atomic operations
use `MemoryOrder` and fallible allocation uses `AllocError`.

The borrow checker resolves four [local task methods](local-task-results.md)
from the shipped unit that defines both `Task` and `LocalExecutor`. It compares
each direct call with the corresponding declaration before tracking a
fallible output across spawn, completion and take.

The declaration pass assigns a literal role to the shared type traits of the
bound `StringView`, `CStr` and `WStr` declarations. Borrow checking and lowering
consult those traits. A bare type path carries no role. An incomplete editor
overlay that removes a required declaration reports E0801 at the use site.

Snapshot format 6 introduced enum annotations alongside user annotations.
Format 7 adds the literal role to the encoded traits and the key used to share
traits across hydrated uses. The reader rejects older versions and rebuilds
from source. The cache and public interface hashes include the enum directives.

The `lang-item-inventory` test compares the registry with shipped declarations
and rejects name comparisons for those roles. It counts the remaining module
checks for other families by source file. Remove the corresponding inventory
entries as those families migrate. The compiler tests require a local twin for
each advertised role and exercise real and local declarations in one program
with a cold cache, a warm snapshot and snapshots disabled.

## Interface roles

The compiler binds the sixteen operator interfaces in `std::ops` and the
`Iterator`, `Operation` and `Hash` interfaces to their declarations. It uses
these bindings for operator selection, scalar conformance, generator and async
methods, and the equality and hash methods of integer-backed enums. User
interfaces with the same names remain available for ordinary calls.

For example, `f32 impl Times<V>` can implement multiplication when `Times`
re-exports `std::ops::Mul`. The checker resolves each statement in the
declaring module. A local `Mul` with the same method signature leaves
`k * v` unavailable. Snapshot format 8 stores interface annotations. The
checker binds each role again after reading the snapshot. The public interface
hash includes the annotation.

## Reflection

The checker infers the `Record` and `Enum` bounds only for the registered
interfaces in `std::meta`. A local interface with either name still requires
an explicit implementation. Field visibility follows the existing reflection
rules. A struct with private fields can satisfy `Record`.

The compiler instantiates the registered `Type`, `Field`, `Variant` and
`Method` templates for `meta::of` and `const for`. The `type_id` and
`layout_id` queries return the registered `TypeId` and `LayoutId` types.
An incomplete editor buffer that omits a required descriptor reports E0801.
These bindings reuse the struct and interface annotations in snapshot format 8.

## Range values and flag sets

The parser imports the registered paths for `Range` and `RangeInclusive` under
private aliases when a range appears as a value. The checker verifies the
resolved template before constructing the value. Iterating over a stored
range selects the counting loop and its end condition by template identity.
A loop written directly over two bounds needs no range value.

Only the registered `std::flags::Flags` template gives a variant literal its
one-bit meaning. Aliasing the import preserves that behavior. Declaring a
local struct with the same fields leaves it subject to ordinary type checking.
Snapshot format 8 already carries these struct annotations.

## C layout roles

Benchmark signatures require a mutable reference to the registered
`std::test::Bencher`. A local declaration with the same eight fields fails
with E0880. Both initial checking and body rechecks use this rule.

The GPU layout checker recognizes the padded `Vec3A` and `Mat3` declarations
from `std::math::linalg` and suggests compatible alternatives in E0841.
It checks local types by their fields, so a local copy of a padded SIMD field
still fails the general GPU vector rule.

These three roles require a public `c struct`. Snapshot format 9 preserves
that declaration kind and its annotation. Reading a snapshot rebinds the
roles before checking benchmark signatures or GPU fields.

## Builtin functions

The parser records `@runtime::builtin` on a bodiless function. The checker
matches it against `src/builtin_roles.hpp` and checks the defining unit before
binding a slot to the declaration. It rebuilds these bindings when loading a
verified snapshot. Only the selected declaration gets compiler-provided
semantics. A program can import a fence directly, through a facade or under
an alias. The editor follows the same declarations in `std::atomic` and
`std::memory::core` for completion and hover.

The inventory test compares the registered modules and names with the shipped
definitions. The compiler tests copy each signature into a user module and
check that the marker is rejected there. Ordinary local implementations of
the same functions run their own bodies.

## Generated architecture intrinsics

The x86-64 and AArch64 tables contain generated rows without individual
function declarations. The NEON module has no declarations beyond its header.
`src/arch_intrinsics.hpp` names the shipped module for each table. The checker
binds that module when building the unit index for a full check or a recheck,
including units restored from a snapshot. It keeps the binding only for that
check.

A call selects a row through the resolved module. A local module with the
same short name keeps its own functions. A function written into an editor
buffer also takes precedence over a generated row. The x86 rows take their
nominal vector types from the bound module. A missing declaration or a
mismatched vector representation reports E0801 at the call.

`Simd<T, N>` is a primitive with no source declaration. Its short form and
aliases such as `f32x4` apply only when lookup finds no binding for that
name. A module imported as `simd` owns the lookup of `simd::Simd`. The full
path `std::simd::Simd` selects the primitive even in a scope with a local
type named `Simd`. The types in generated intrinsic rows are independent
of names in the caller.
