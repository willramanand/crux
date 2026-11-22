# double_buffer: read `buffers[cur]`, write `buffers[1 - cur]`, flip

- Natural: yes (GE.1a). The natural form is the Rust idiom: two named states, one `step` call,
  then `memory::swap(&mut front, &mut back)`. Workarounds: 0.
- unsafe: no (the swap's raw read / write lives inside std). Lines crux / rust / c: 31 / 23 / 20.
- History (GE.0): the index form `step(&buffers[current], &mut buffers[1 - current])` failed
  E0202 (as in Rust, E0502); the workaround was two fields + a direction flag with the step call
  duplicated (47 lines). The index form itself still waits for GE.1a slice 2 `get_two_mut` /
  `split_at_mut` (needs `ref struct`, R4b b6-b7).
