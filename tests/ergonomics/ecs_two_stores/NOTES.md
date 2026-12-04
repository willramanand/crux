# ecs_two_stores: pos += vel over two component stores

- Natural: yes (GE.2 promoted: `world.position_edit()` and `world.velocity_view()` now build naturally via field-scoped method receivers, D-C118).
- Workarounds: 0.
- unsafe: no. Lines (code only) natural / crux / rust / c: 35 / 35 / 19 / 20.
- Rust: rejects `world.positions_mut()` + `world.velocities()` (E0502); Clynx accepts same-module accessor methods and cross-module `.{...}` receiver views without workarounds.
- Fix row: GE.2 (D-C118 field-scoped method receivers) landed.
