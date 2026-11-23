# callback_registry: table of systems run on the world

- Natural: yes (R4d d2 slice 1). `systems: (fn(&mut World))[4]` (D743 parens), named fns coerce to the pointer
  type, `self.systems[i](self)` calls through it. Workarounds: 0.
- unsafe: no. Lines crux / rust / c: 42 / 19 / 18.
- Borrow side: `self.systems[i](self)` is accepted: the fn pointer is Copy, so the callee is a
  value read before the `&mut` argument borrow (Rust: E0502, needs the copy-out
  `let system = self.systems[i];`). Crux is looser than Rust on this shape.
- History (GE.0): function-pointer types did not parse (E0003); the workaround was a closed enum
  of system ids + one `match` dispatcher (47 lines, every new system edited both).
