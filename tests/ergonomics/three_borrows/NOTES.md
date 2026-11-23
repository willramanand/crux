# three_borrows: a system holding three borrows of one world

- Natural: no (`ref struct` is specified, spec section 6, but not parsed yet). Workarounds: 1,
  kind = pass the three borrows as separate parameters and spell all three at every call.
- unsafe: no. Lines natural / crux / rust / c: 54 / 46 / 28 / 25.
- Rust: needs `struct Ctx<'a>` + `-> Ctx<'_>`; Crux's `ref struct` needs no lifetime syntax, so
  once it lands this pattern is lighter than Rust.
- One-scope limit (spec :365) is not measurable until `ref struct` builds: reading
  `world.events` between two `movement(&mut ctx)` calls while `ctx` is used later will conflict
  (Rust: same). GE.3 re-scores this after `ref struct` lands.
- Fix row: `ref struct` implementation (lane A, R4 borrowed aggregates), then GE.3.

natural-fails: E0205

R4b b7 accepts `fn movement(ctx: &mut Ctx)` (two-level loans); the next wall is passing the `&mut`
field on as a method receiver, `ctx.events.push(1)` (a `&mut` field of a `&mut` ref struct
parameter is moved, not reborrowed):

```
natural.cx:46:13: error E0205: noncopyable fields/payloads require move; partial moves are not implemented
```
