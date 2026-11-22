# double_buffer: read `buffers[cur]`, write `buffers[1 - cur]`, flip

- Natural: no. Workarounds: 1, kind = two named fields + a direction flag, each direction spelled
  out once (the step call is duplicated).
- unsafe: no. Lines natural / crux / rust / c: 23 / 47 / 17 / 15.
- Rust: same error (E0502); idiomatic Rust uses two fields + `std::mem::swap`. Crux has no
  `swap` for places yet, so the flag version is used.
- Fix row: GE.1 `get_two_mut` / `split_at_mut` (index form) and a std `swap(&mut a, &mut b)`.

natural-fails: E0202

```
natural.cx:23:33: error E0202: access conflicts with shared loan at 23:14
natural.cx:23:14: note: shared loan taken here
```
