# frame_pipeline: input -> camera -> render

- Natural: yes. Workarounds: 0. unsafe: no. Lines crux / rust / c: 51 / 23 / 18.
- Each stage takes `&mut` of its own field and `&` of the previous stage's field; field
  disjointness covers it. Same in Rust.
- Line gap vs Rust / C is layout only (one field per line, `while` loops); no borrow cost.
- Fix row: none.
