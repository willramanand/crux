# asset_cache: lookup-or-load returning `&mut Texture`

- Natural: yes. Workarounds: 0. unsafe: no. Lines crux / rust / c: 40 / 19 / 24.
- Crux accepts the conditional return of a borrow (`if let found = self.find(id) { return
  move found; }` then mutate `self` and return a new borrow). Rust's NLL rejects this shape
  ("problem case 3", E0499; only Polonius accepts), so the Rust twin re-looks-up by index.
  This is a Crux win over Rust.
- Friction (minor): returning the found `&mut` binding needs `move found` (E0205 "an existing
  noncopyable value requires explicit move"); Rust reborrows implicitly.
- Fix row: friction-log entry (implicit move of a `&mut` local in `return`, lane A).
