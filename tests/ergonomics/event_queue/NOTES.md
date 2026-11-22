# event_queue: several systems push events

- Natural: no (`world.emit(..)` helper while a body reference is live). Workarounds: 1, kind =
  push through the disjoint `world.events` field instead of a world method.
- unsafe: no. Lines natural / crux / rust / c: 48 / 58 / 26 / 32.
- Rust: same error (E0499), same workaround; Rust games also use `RefCell<Vec<Event>>` or a
  deferred command buffer.
- The second system (`ai(&world.bodies, &mut world.events)`) is natural and builds.
- Fix row: D-C118 [L] (field-scoped receivers: `emit` only touches `events`), GE.2 (shared
  single-threaded queue, `Cell` / checked `RefCell`-like).
- Planned shared-queue shape (R5 `Shared` + `ArrayList`; X16, D-C215; not built): each system holds a
  clone of one queue and pushes by take / set, no flag:

  ```crux
  let events: Shared<Cell<ArrayList<Event>>> = Shared.new(Cell.new(ArrayList<Event>.create(alloc)));
  fn emit(q: &Shared<Cell<ArrayList<Event>>>, e: Event) {
      var list = q.take();          // R5 `take`; until then `q.replace(ArrayList<Event>.create(alloc))`
      list.push(e);
      q.set(move list);
  }
  ```

  Sound (no reference into the cell), but an `emit` nested between `take` and `set` pushes to the empty
  stand-in and is lost at `set`: a logic bug, not UB. GE.2 field-scoped receivers stay the zero-cost fix here.

natural-fails: E0202

```
natural.cx:45:13: error E0202: access conflicts with exclusive loan at 42:20
natural.cx:42:20: note: exclusive loan taken here
```
