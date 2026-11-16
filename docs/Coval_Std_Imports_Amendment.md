# Coval std namespace and explicit imports

Approved user amendment, 16 November 2026. This supersedes separate public `core`/`alloc` roots in the active specification; original attached artifacts remain unchanged.

## Public standard-library paths

Use `std` as the public root. Allocation-free, allocating and OS-dependent facilities remain architectural layers with their original requirements. Allocation-free facilities must not require an allocator, OS, scheduler or unrelated OS modules.

Planned public paths:

- `std::option` and `std::result`
- `std::collection::Array`, `std::collection::Map`, `std::collection::Set`
- `std::string::String` and `std::string::StringView`
- `std::memory::Allocator`
- `std::io`, `std::fs`, `std::path`

Expose containers directly through `std::collection`; avoid redundant public paths such as `std::collection::array::Array`. Internal implementation files may be organized independently of the public API. This amendment does not require implementing all those facilities before import resolution can be tested, nor add implicit allocator acquisition or OS linkage.

## Explicit imports

```c
import std::collection::Array;
import std::string::String;
import graphics::Array as GraphicsArray;

fn inspect(cpu: &Array<u8>, gpu: &GraphicsArray, label: &String) {
}
```

Importing a public symbol introduces its short name or explicit alias. Importing a module introduces only its module binding and retains qualification:

```c
import std::collection;

fn inspect(values: &collection::Array<u8>) {
}
```

Fully qualified `std::collection::Array<u8>` remains supported under normal dependency/import and visibility rules. Import resolution selects exact modules or declarations; it never searches imported modules for a uniquely matching unqualified name and never fetches dependencies.

Two distinct imports introducing the same name into one scope are errors even when unused. Same-scope declarations also conflict. Diagnostics identify both origins and suggest aliases or qualification. The current implementation also rejects redundant duplicate imports of the same binding, consistent with its existing module-import behavior. Nested scopes preserve existing lexical shadowing. Import aliases retain defining-symbol identity, including nominal type identity, function signatures, ownership/borrow contracts and privacy. An import does not automatically re-export the imported symbol; expose only ordinary approved public declarations.

```c
import std::collection::Array;
import graphics::Array; // Error: conflicting Array imports; use an alias.
```

## Implementation and tooling boundaries

The current compiler supports public struct, enum, function and constant imports, optional aliases, module qualification and imported type members. Non-generic scalar-backed fixtures exercise `Array`/`String`-shaped names; these are not implementations of the planned collection or string APIs. General generics, the standard library, arbitrary module re-export/forwarding declarations and installed sysroot discovery remain unfinished. A prepared package aliased `std` or a local fixture can supply these paths; there is no hidden built-in standard-library download.

Shared frontend import records identify defining units and declarations, alias bindings and source spans. The shared formatter now preserves explicit imports, aliases and their order for supported syntax; editor grammars must do the same. Future completion, hover, navigation and rename must resolve through those records and normal scopes, with no independent semantic implementation. The language server and editor packages remain unfinished; their requirements are recorded in `Coval_Editor_Tooling_Requirements.md`. `FORMATTING.md` documents the subsequent formatter checkpoint's actual support and syntax limits.

Validation covers all implemented import kinds, aliases, module/full qualification, unused collisions, declaration conflicts, visibility, private members, non-re-export, nested shadowing, returned-borrow contracts, package alias identity, cache invalidation, missing sources, cycles and no-fetch checking. Original supplied fixtures keep their original bytes and historical names.
