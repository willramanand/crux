# pairwise_collision: `a[i]` / `a[j]` both mutable in one array

- Natural: no. Workarounds: 1, kind = copy both out, edit locals, write both back.
- unsafe: no. Lines natural / crux / rust / c: 25 / 32 / 18 / 14.
- Rust: same error (E0499); Rust's fix is `split_at_mut` / `get_many_mut`, which Crux lacks.
- Copy-out only works for Copy bodies and costs two copies per pair; non-Copy bodies have no safe
  workaround today.
- Fix row: GE.1 `get_two_mut(i, j)` (checked i != j) / `split_at_mut` on arrays + slices.

natural-fails: E0202

```
natural.cx:24:42: error E0202: access conflicts with exclusive loan at 24:21
natural.cx:24:21: note: exclusive loan taken here
```

Spec section 6: dynamic indices overlap unless a checked library operation splits them.
