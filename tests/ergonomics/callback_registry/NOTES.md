# callback_registry: table of systems run on the world

- Natural: no (function-pointer types do not parse yet; closures and `&mut FnMut` wait for
  R4d). Workarounds: 1, kind = closed enum of system ids + one `match` dispatcher (every new
  system edits the enum and the dispatcher).
- unsafe: no. Lines natural / crux / rust / c: 33 / 47 / 19 / 18.
- Borrow side: once the entry is copied out (`let system = self.systems[i];`) the call may borrow
  all of `self`; Rust needs the same copy-out (`self.systems[i](self)` is E0502).
- Open check for R4d: whether `self.systems[i](self)` is accepted (two-phase / copy of the callee
  before the argument borrow) once fn types exist.
- Fix row: R4d function pointers / closures (lane A); re-score natural.cx then.

natural-fails: E0003

```
natural.cx:7:14: error E0003: expected identifier
natural.cx:7:16: error E0003: expected identifier
natural.cx:23:45: error E0003: expected identifier
```
