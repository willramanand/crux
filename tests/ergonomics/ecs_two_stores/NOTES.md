# ecs_two_stores: pos += vel over two component stores

- Natural: no (accessor form). Field form (`crux.cx`) is natural and builds.
- Workarounds: 1, kind = reach stores as fields, not through methods.
- unsafe: no. Lines (code only) natural / crux / rust / c: 32 / 30 / 19 / 20.
- Rust: same. Field borrows are fine; `world.positions_mut()` + `world.velocities()` is E0502.
- Fix row: GE.1 (Store pair / disjoint access), D-C118 [L] (method borrows of named fields).

natural-fails: E0202

```
natural.cx:39:38: error E0202: access conflicts with exclusive loan at 39:15
natural.cx:39:15: note: exclusive loan taken here
```

`world.position_edit()` borrows all of `world` exclusively; the second accessor conflicts. A
generic `world.store<Pos>()` ECS API hits the same wall, so real ECS code needs a "borrow two
stores at once" library op (`world.stores_mut<Pos, Vel>()`-style, GE.1) or field-scoped method
receivers (D-C118).
