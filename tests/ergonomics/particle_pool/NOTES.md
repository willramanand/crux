# particle_pool: fixed pool with `Uninit` slots

- Natural: yes (as written with `std::memory::Uninit`). Workarounds: 0.
- unsafe: yes, 1 block (in-place edit of a live slot through `as_mut_ptr()`), with a SAFETY
  comment; the live mask is the invariant. Lines crux / rust / c: 67 / 36 / 38.
- Rust: same `unsafe` with `MaybeUninit::assume_init_mut`; idiomatic Rust uses
  `[Option<Particle>; N]` instead and needs none. Crux optional slots (`Particle?[N]`) would be the
  safe twin (not scored in GE.0).
- Friction (minor): `Uninit` has no `assume_init_mut` / `assume_init_ref`, so the edit goes
  through a raw pointer and `(*p).field`; `spawn` is a reserved word (method had to be `emit`).
- Fix row: std `Uninit.assume_init_mut(): &mut T` (unsafe; lane B), friction-log entry.
