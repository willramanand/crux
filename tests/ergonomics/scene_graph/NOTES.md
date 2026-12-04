# scene_graph: nodes in `Store<T>`, parents as `Handle<T>`

- Natural: yes (R5.11 promoted: uses std `std::collection::{Store, Handle}` and `Store.get_two_mut`).
- Workarounds: 0 (replaced the 60-line hand-written generational slot table).
- unsafe: no. Lines natural / crux / rust / c: 30 / 30 / 47 / 44.
- Rust: std has none (crates: `slotmap`, `generational-arena`); Clynx ships `Store<T>` / `Handle<T>` with checked store-id + index + generation + slot retirement in std.
- Fix row: `Store<T>` / `Handle<T>` (spec section 6 Handles; R5.11) landed.
