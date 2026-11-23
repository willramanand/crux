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

natural-fails: E0902

R4b b6 parses `ref struct` and accepts its borrowed fields; `fn movement(ctx: &mut Ctx)` needs a
reference to a ref struct (two-level loans, R4b b7):

```
natural.cx:41:13: error E0902: references to reference-containing storage are not yet supported
```
