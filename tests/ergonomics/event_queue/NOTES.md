# event_queue: several systems push events

- Natural: yes (GE.2 promoted: `world.emit(..)` helper while a `body` ref is live now builds via field-scoped receiver inference on `World.emit` -> `.{events}`).
- Workarounds: 0.
- unsafe: no. Lines natural / crux / rust / c: 61 / 61 / 26 / 32.
- Rust: rejects `world.emit(..)` while `body` is live (E0499), requiring `RefCell` or direct field push; Clynx compiles the natural `world.emit(..)` helper at zero runtime cost.
- Fix row: GE.2 (D-C118 field-scoped method receivers) landed.
