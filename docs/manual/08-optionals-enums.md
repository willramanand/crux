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

A non-copyable enum must be matched with `match move value`: the whole value is consumed and each arm owns
the fields it binds.

Not yet: methods and destructors on enums; block-bodied arms that produce a value; matching through a
reference (`E0902`).

## Matching values

`match` also takes an integer or a `char`. A pattern is a literal (`3`, `-1`, `'x'`), an inclusive range
`low..=high`, or several of those joined by `|`:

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

fn main(): i32 {
    return class('q') + class('7') * 2 + class(' ') * 3 + sign(-5) + sign(100) + 2;
}
```

Ranges are inclusive only (`a..b` is a syntax error). Without `_`, the patterns must cover every value of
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

Not yet: named constants as bounds, `|` between enum variants, guards (`if` on an arm).
