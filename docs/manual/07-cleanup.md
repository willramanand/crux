# Cleanup: `defer` and destructors

Crux cleans up deterministically, at scope exit, in reverse order: the C++ / Rust RAII model, plus Go-style
`defer` for one-off actions. There is no `finally` and no garbage collector.

## `defer`

`defer call(...);` registers a call that runs when the enclosing block exits, however it exits (falling off
the end, `return`, `break`, `continue`, or an error propagated by `try`). Deferred calls run in reverse
registration order.

```crux run expect-exit=12
module cleanup::order;

struct Log {
    digits: i32;
}

fn Log.push(self: &mut Log, digit: i32) {
    self.digits = self.digits * 10 + digit;
}

fn main(): i32 {
    var log = Log { digits: 1 };
    {
        defer log.push(2);
    }
    return log.digits;
}
```

- The arguments (and the receiver borrow) are evaluated when `defer` runs; only the call waits for the block
  exit. `digits` is 1 inside the block and 12 after it.
- The captured borrow stays live until the block exits, even past the binding's last use. While a deferred
  call holds `&mut log`, any other use of `log` in that block (a field write, a second `defer log.push(...)`)
  is `E0202`. Defer on disjoint places, or open a nested block per action.
- A deferred call may not fail: deferring a call that returns `T fails E` is `E0303` (chapter 9).

## Destructors: `drop fn`

A struct gets a destructor with `drop fn Type(self: &mut Type)`. It runs once, when the owner's scope ends
(or when a `var` holding it is overwritten), after which the struct's own fields are cleaned up in reverse
declaration order.

```crux run expect-exit=42
module cleanup::destructor;

struct Counter {
    value: i32;
}

struct Resource {
    counter: own Counter;
    finished: bool;
}

drop fn Resource(self: &mut Resource) {
    self.finished = true;
}

fn Resource.add(self: &mut Resource, amount: i32) {
    self.counter.value += amount;
}

fn main(): i32 {
    var resource: Resource = {
        counter: new Counter { value: 40 },
        finished: false
    };
    {
        defer resource.add(2);
    }
    return resource.counter.value;
}
```

- `Resource` has a destructor, so it is a move type (chapter 5) and cannot be copied.
- The `own Counter` field is freed automatically after the destructor body; the destructor never frees fields
  by hand.
- A destructor may change fields but may not replace `self` as a whole, and it may not fail (`E0210`).
- A struct with a destructor cannot be partly moved: `move resource.counter` is `E0206`.
- An enum takes a destructor the same way (`drop fn Handle(self: &mut Handle)`, `Self` on a generic
  enum); it runs before the payload drops. A variant arm of an owned match (`match (move h)`) would take
  the value apart and skip it, so it is `E0206`: match a borrow (`match (&h)`) instead.

```crux expect-error=E0206
module cleanup::no_partial;

struct Counter {
    value: i32;
}

struct Resource {
    counter: own Counter;
}

drop fn Resource(self: &mut Resource) {
}

fn take(counter: own Counter): i32 {
    return counter.value;
}

fn main(): i32 {
    let resource: Resource = { counter: new Counter { value: 1 } };
    return take(move resource.counter);
}
```

## Scope-exit order

At the end of a block, locals and deferred calls are undone in one sequence: the reverse of the order they
were declared or registered. A moved-out local is skipped (its new owner cleans it up). `cruxc run
--trace-resources` prints each cleanup step on stderr, which helps when the order matters.
