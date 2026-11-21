# Borrowing and `from`

A reference lets code use a value without owning it. Crux checks every reference at compile time, like Rust,
but with fewer annotations: there are no lifetime parameters, and a returned reference names at most one
input with `from`.

## Shared and exclusive references

- `&x` makes a shared reference `&T`: read-only, any number may exist at once.
- `&mut x` makes an exclusive reference `&mut T`: may write, and nothing else may touch `x` while it is live.
  `x` must be a `var`.
- `*r` reads through a reference; `*r = v` and `*r += v` write through a `&mut`. Field access and method calls
  look through references automatically (`r.value`, `r.get()`).

```crux run expect-exit=43
module borrowing::basics;

fn bump(target: &mut i32) {
    *target += 1;
}

fn read(source: &i32): i32 {
    return *source;
}

fn main(): i32 {
    var score = 41;
    bump(&mut score);
    bump(&mut score);
    return read(&score);
}
```

Arguments that are references need the explicit `&` / `&mut`; only a method receiver is borrowed
automatically (chapter 4).

## Loans end at the last use

Taking a reference creates a *loan* on the place. The loan lasts until the reference's last use, not until the
end of the scope, so this is fine:

```crux run expect-exit=42
module borrowing::last_use;

struct Counter {
    value: i32;
}

fn Counter.add(self: &mut Counter, amount: i32) {
    self.value += amount;
}

fn Counter.get(self: &Counter): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter { value: 40 };
    let reader = &counter;
    let before = reader.get();
    counter.add(2);
    return counter.get();
}
```

Using the place while a conflicting loan is still live is `E0202`. Here `reader` is read after the write, so
its shared loan is still live at `counter.add(2)`:

```crux expect-error=E0202
module borrowing::conflict;

struct Counter {
    value: i32;
}

fn Counter.add(self: &mut Counter, amount: i32) {
    self.value += amount;
}

fn Counter.get(self: &Counter): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter { value: 40 };
    let reader = &counter;
    counter.add(2);
    return reader.get();
}
```

The diagnostic says "conflicts with ... loan at L:C" when the loan is certainly live, "may conflict" when it is
live on only some paths, and carries a `note:` at the loan. Distinct fields of one struct are separate places,
so `&mut s.a` and `&s.b` may coexist.

## A reference may not outlive its source

A reference to a local cannot leave the local's scope. Returning one is `E0204`:

```crux expect-error=E0204
module borrowing::dangling;

fn broken(): &i32 {
    let local = 5;
    return &local;
}

fn main(): i32 {
    return *broken();
}
```

## Borrowed returns and `from`

A function may return a reference into one of its inputs. With one reference input (or a borrowed receiver),
the result borrows from it by default. With several, `from NAME` says which one the result comes from, and
callers keep only that input borrowed:

```crux run expect-exit=42
module borrowing::from_input;

struct Inventory {
    selected: i32;
}

fn Inventory.item(self: &Inventory): &i32 {
    return &self.selected;
}

fn Inventory.edit(self: &mut Inventory): &mut i32 {
    return &mut self.selected;
}

fn choose(first: &i32, second: &i32): &i32 from second {
    return second;
}

fn main(): i32 {
    var inventory = Inventory { selected: 40 };
    let item = inventory.edit();
    *item += 1;
    *inventory.edit() += 1;
    let unused = 0;
    return *choose(&unused, inventory.item());
}
```

- `inventory.edit()` returns `&mut i32` borrowed from `inventory`. The loan ends at `item`'s last use, so the
  second `edit()` call is allowed.
- `from second` is part of the signature: the body may only return something borrowed from `second`.
  Returning `first` is `E0204`.

```crux expect-error=E0204
module borrowing::wrong_source;

fn choose(first: &i32, second: &i32): &i32 from second {
    return first;
}

fn main(): i32 {
    let a = 1;
    let b = 2;
    return *choose(&a, &b);
}
```

References cannot be stored in struct fields or globals. Not yet: borrowed `match` on enums (`E0902`) and
references to reference-containing storage (`E0902`). Patterns the analysis cannot prove safe report `E0902`
("unsupported") rather than guessing.
