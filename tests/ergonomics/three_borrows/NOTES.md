# three_borrows: a system holding three borrows of one world

- Natural: yes (GE.3 promoted: `ref struct Ctx` + `&mut` field reborrow through `ctx.events.push(1)` now builds).
- Workarounds: 0.
- unsafe: no. Lines natural / crux / rust / c: 54 / 54 / 28 / 25.
- Rust: needs `struct Ctx<'a>` + `-> Ctx<'_>`; Clynx's `ref struct` needs no lifetime syntax, so it is lighter than Rust.
- GE.3 one-scope measurement (`natural_split.cx`): reading `world.events.len` between two `movement(&mut ctx)` calls while `ctx` is live fails `E0202` (`world.events` is held `&mut` by `ctx.events` until `ctx`'s last use). Rust (`struct Ctx<'a>`) has the same `E0502` limit unless the context is re-created after the read; no multi-lifetime syntax is justified (D-C121).
- Fix row: `ref struct` + `&mut` field reborrow through `&mut RefStruct` landed (`three_borrows` promoted).
