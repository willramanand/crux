# Coval ownership refinements

Approved from the user's 16 November 2026 instructions. This amendment supersedes the earlier ban on user-written functions returning borrows. It preserves the ownership foundation, canonical module/member syntax and compiler/project-tool separation.

## Ownership transfers

Existing noncopyable values transfer explicitly: `consume(move image)`. Reading and exclusive access use `inspect(&image)` and `update(&mut image)`. Fresh values transfer directly, including `return Image { width: 100, height: 100 };`. Preserve unique ownership, deterministic cleanup and normal copy/move rules.

## Returned-borrow contracts

Functions may safely return references tied to their borrowed inputs. With exactly one borrowed input, a returned borrow depends on that input. A method with a borrowed receiver defaults to depending on `self`, even if other borrowed inputs exist. Use an explicit `from NAME` clause when the source is ambiguous or a different input is intended:

~~~c
fn find(items: &Array<Item>, id: u32): &Item?;

fn find_named(items: &Array<Item>, name: StringView): &Item? from items;

fn Inventory.selected(self: &mut Inventory): &mut Item?;
~~~

These illustrate contracts, not a claim that arrays, text, or bodyless ordinary declarations are implemented. Method definitions retain the existing `Type.member` form. `&Item?` remains an optional reference; `&(Item?)` refers to optional storage.

The compiler verifies the body against the declared or default dependency. A returned reference cannot point to a local variable, a destroyed temporary, or unrelated input storage. Initially reject a return whose dependency can involve several independent inputs; never guess from implementation details or silently select the first parameter. An explicit `from` source must be a valid borrowed input. A mutable returned reference retains the relevant exclusive capability and cannot manufacture mutable access from a shared input.

The result cannot outlive the selected source storage. Caller analysis uses the published contract, including through wrappers and calls across modules. This is a readable dependency contract rather than user-written lifetime parameters.

## Last use and reborrowing

Loans end after their last dependent use. After `let item = find(&items, 42); inspect(item);`, a later `items.clear();` is allowed if no other dependent loan remains. Clearing the collection before a later use of `item` is an error.

Account for references retained by other values, deferred calls and eventual closures. A reference's last syntactic mention alone is insufficient when a dependent value still retains it. Short reborrows through existing mutable references do not unnecessarily consume the original reference.

Borrowed enum matching uses explicit borrowed scrutinees. Named payloads in `match &event` bind `&T`; named payloads in `match &mut event` bind `&mut T`. Copyable scalar payloads are still references and read through `*value`. Keep variant loans valid only while the matched storage remains valid; a live payload loan prevents conflicting mutation or replacement.

## Borrowed aggregates are a later design step

Views such as `struct MeshView { vertices: Slice<Vertex>; indices: Slice<u32>; }` need an explicit design for dependencies, storage and function-boundary contracts. Begin later with one shared borrowing scope and documented conservative restrictions. Arbitrary independent lifetimes, self-referential structures and references stored inside their own owners remain deferred.

Use checked handles for persistent entity, scene-graph and resource-registry relationships. Test returned borrows against the asset packer and a small Rhift API before extending user-defined borrowed aggregates. This amendment does not authorize premature annotation/closure generation.
