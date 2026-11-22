# scene_graph: nodes in `Store<T>`, parents as `Handle<T>`

- Natural: no (no std `Store<T>` / `Handle<T>` yet). Workarounds: 1, kind = hand-written
  generational store for one node type (index + generation, checked per access).
- unsafe: no. Lines natural / crux / rust / c: 14 / 75 / 47 / 44.
- Rust: std has none either (crates: slotmap, generational-arena); twin hand-writes it too.
- The borrow side is fine once a store exists: `update` reads a parent slot then writes the child
  slot through indices, no conflicting loans. The cost is the 60-line store per node type.
- Diagnostic nit: an unknown generic type reports E0901 "generic type arguments are parsed but
  not checked yet" before E0100 "unknown type" (misleading first error).
- Fix row: std `Store<T>` / `Handle<T>` (spec section 6 Handles; R5 collections, lane B/A),
  GE.1 disjoint-handle pair access.

natural-fails: E0901

```
natural.cx:6:20: error E0901: generic type arguments are parsed but not checked yet
natural.cx:12:17: error E0901: explicit type arguments are parsed but not checked yet
```
