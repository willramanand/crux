# Optionals, enums and `match`

Crux has no null pointers in ordinary types. "Maybe a value" is spelled `T?`; "one of several shapes" is an
`enum` whose variants may carry fields, taken apart with an exhaustive `match`.

## Optionals: `T?`

```crux run expect-exit=42
module optionals::basics;

struct Score {
    points: i32;
}

fn find_score(found: bool): Score? {
    if (found) {
        return { points: 42 };
    }
    return null;
}

fn main(): i32 {
    let missing: i32? = null;
    let default_points = missing ?? 0;
    if let score = find_score(true) {
        return score.points + default_points;
    }
    return 1;
}
```

- `T?` holds a `T` or `null`. A plain `T` converts to `T?` where one is expected (`return { points: 42 };`).
- `a ?? b` is `a`'s payload, or `b` when `a` is `null`.
- `if let name = expr { ... }` runs the block with the payload bound to `name` when `expr` is not `null`.
  `if let v = &o` / `&mut o` binds a reference to the payload in place instead of a copy.
- A `T?` is never used as a `T` by accident: that is a type error (`E0102`).

```crux expect-error=E0102
module optionals::unwrap;

fn main(): i32 {
    let maybe: i32? = 5;
    return maybe;
}
```

Not yet: `match` on optionals, `==` between optionals and optional constants (IMPLEMENTATION.md "Not
implemented").

## Enums

```crux run expect-exit=42
module enums::basics;

enum Event {
    quit,
    resize { width: i32, height: i32 },
}

fn main(): i32 {
    let event = Event.resize { width: 20, height: 22 };
    return match event {
        .quit => 0,
        .resize { width, height } => width + height,
    };
}
```

- Variants are separated by `,`. A variant is a bare name or carries named fields in `{ ... }`.
- `Event.resize { ... }` names the variant fully; `.resize { ... }` works where an `Event` is expected
  (a typed `let`, an argument, a return).
- An enum with an owning payload (`own T`) is a move type (chapter 5).

## `match`

`match value { pattern => expression, ... }` is an expression. Each arm names a variant; `{ field }` binds a
payload field by value, `{ field: name }` binds it under another name, and leaving a field out ignores it.
Bindings are immutable. `_` matches anything left.

```crux run expect-exit=3
module enums::matching;

enum Shape {
    point,
    line { length: i32 },
    rect { width: i32, height: i32 },
}

fn area(shape: Shape): i32 {
    return match shape {
        .rect { width: w, height: h } => w * h,
        .line { length } => 0,
        _ => 0,
    };
}

fn main(): i32 {
    let small: Shape = .rect { width: 1, height: 3 };
    return area(small) + area(.point);
}
```

Every variant must be covered. A missing arm is `E0310`; an arm that can never run (a duplicate, or one after
`_`) is `E0311`:

```crux expect-error=E0310
module enums::exhaustive;

enum Light {
    red,
    yellow,
    green,
}

fn main(): i32 {
    let light: Light = .red;
    return match light {
        .red => 1,
        .green => 2,
    };
}
```

Variant patterns nest anywhere a pattern goes: `(true, .ping)`, `(.flag { on: true, n }, k)`,
`.wrap { inner: .ping }`, `ok(.pong)`; `E0310` names the missing combination (`(false, .pong)`). `let` / `for`
reject them (use `if let`).

A non-copyable enum must be matched with `match move value`: the whole value is consumed and each arm owns
the fields it binds.

A block arm of a value-producing `match` yields no value, so it must leave with `return` or a panic:
`err(e) => { discard retire(move tex); return err(e); },`. `break` / `continue` there are not yet supported
(use a `match` statement).

Not yet: methods and destructors on enums; matching through a
reference (`E0902`).

## Matching values

`match` also takes an integer or a `char`. A pattern is a literal (`3`, `-1`, `'x'`), an inclusive range
`low..=high`, a half-open range `low..high` (stops before `high`), or several of those joined by `|`:

```crux run expect-exit=16
module enums::values;

fn class(c: char): i32 {
    return match c {
        'a'..='z' | 'A'..='Z' => 1,
        '0'..='9' | '_' => 2,
        ' ' | '\t' | '\n' => 3,
        _ => 0,
    };
}

fn sign(x: i8): i32 {
    return match x {
        -128..=-1 => -1,
        0 => 0,
        1..=127 => 1,
    };
}

fn size(n: u8): i32 {
    return match n {
        0..10 => 1,
        10..100 => 2,
        100..=255 => 3,
    };
}

fn main(): i32 {
    return class('q') + class('7') * 2 + class(' ') * 3 + sign(-5) + sign(100) + size(99) - 2 + 2;
}
```

`a..=b` includes `b`, `a..b` does not (`0..10` is `0..=9`, so `a..a` matches nothing: `E0312`). Without `_`, the patterns must cover every value of
the type, as `sign` does for `i8`; for `char` that is `'\u{0}'..='\u{D7FF}'` and `'\u{E000}'..='\u{10FFFF}'`.
A gap is `E0310`, naming the first value left out:

```crux expect-error=E0310
module enums::value_gap;

fn digit(d: u8): i32 {
    return match d {
        0..=8 => 1,
        10..=255 => 2,
    };
}

fn main(): i32 {
    return digit(3);
}
```

Arms are tested in no particular order, so two patterns that share a value (also two alternatives of one
`|`) are `E0311`, and a range whose low end is above its high end (`5..=3`) is `E0312`:

```crux expect-error=E0311
module enums::value_overlap;

fn bucket(x: i32): i32 {
    return match x {
        0..=10 => 1,
        5..=20 => 2,
        _ => 0,
    };
}

fn main(): i32 {
    return bucket(7);
}
```

```crux expect-error=E0312
module enums::value_empty;

fn pick(x: i32): i32 {
    return match x {
        5..=3 => 1,
        _ => 0,
    };
}

fn main(): i32 {
    return pick(4);
}
```

## `if let` with a pattern

`if let PATTERN = value { ... } else { ... }` takes any `match` pattern: the block runs (with the
pattern's bindings) when `value` matches, the `else` otherwise. It is `match value { PATTERN => { ... }
_ => { ... } }`, so every `match` rule holds; `else if let` chains:

```crux run expect-exit=13
module enums::if_let;

enum Event { quit, damage { amount: i32 } }

fn score(e: Event): i32 {
    if let .damage { amount } = e {
        return amount;
    } else if let .quit = e {
        return 1;
    }
    return 0;
}

fn main(): i32 {
    var total = score(Event.damage { amount: 12 }) + score(Event.quit);
    if let 0..10 = total {
        total = 0;
    }
    return total;
}
```

The bindings live only inside the block (`E0100` after it). `if let name = optional` keeps its optional
meaning.

## Guards

`PATTERN if condition => ...` takes the arm only when `condition` is true; it runs after the pattern
binds, so it can test the bindings. A false guard moves on to the next arms in order:

```crux run expect-exit=42
module enums::guards;

enum Event { quit, damage { amount: i32 } }

fn score(e: Event): i32 {
    return match e {
        .damage { amount } if amount > 10 => 30,
        .damage { amount } => amount,
        _ => 0,
    };
}

fn main(): i32 {
    return score(Event.damage { amount: 12 }) + score(Event.damage { amount: 6 }) + score(Event.quit) + 6;
}
```

A guarded arm never counts toward exhaustiveness (`E0310`: still write the unguarded arm or `_`), and an
arm with a guard after an unguarded arm for the same variant is unreachable (`E0311`). The guard must
be `bool` and may read or borrow the bindings but never `move` (`E0313`), and it may read but not write
or `&mut`-borrow a `&mut` value being matched (`E0202`): when it fails, the next arm still sees the whole
value.

Not yet: named constants as bounds, `|` between enum variants, slice patterns.
