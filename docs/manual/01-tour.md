# A tour of Crux

This chapter walks through one small program end to end. If you know C, C++ or Rust, most of it will look
familiar; the differences that matter are called out as they come up.

## A whole program

```crux run expect-exit=30
module tour::sum;

// Sum of the even numbers below a limit.
fn sum_even(limit: i32): i32 {
    var total = 0;
    for (var i = 0; i < limit; i += 1) {
        if (i % 2 == 0) {
            total += i;
        }
    }
    return total;
}

fn main(): i32 {
    return sum_even(11);
}
```

Line by line:

- `module tour::sum;` names the module. Every file starts with one. Paths use `::`, and `.` is only member
  access (chapter 10 covers modules).
- `fn name(param: Type): Result { ... }` declares a function. Parameter and return types are always written;
  leaving out the return type means `void`, never "inferred".
- `var total = 0;` declares a mutable local. The type comes from the initializer (`i32` for an integer
  literal with nothing else to go on).
- `for (init; condition; step) { ... }` is the C loop. The parentheses are required, and so are the braces.
- `main(): i32` returns the process exit code; any integer type works (`main(): i64`, `main(): u8`), the
  OS keeps the low bits. A `fn main()` with no result exits with 0.
- `//` starts a line comment.

Build and run it with `cruxc run sum.cx`, or put it in a project and use `crux run` (chapter 2). The exit
code is 30 here, which is also how this manual checks the example.

## `let` and `var`

`let` binds a value once. `var` allows reassignment. Assigning to a `let` binding is an error:

```crux expect-error=E0104
module tour::immutable;

fn main(): i32 {
    let count = 1;
    count = 2;
    return count;
}
```

`E0104` is the diagnostic code. Every compiler error has a stable code like this; chapter 13 lists them.
Types on locals are optional when there is an initializer (`let count: i32 = 1;` is the explicit form).
There is no uninitialized local and no implicit zero value.

## Control flow

`if` / `else if` / `else`, `while`, `for`, `break`, `continue` and `return` work as in C, with two rules:
the condition sits in parentheses, and every body is a braced block.

```crux run expect-exit=3
module tour::control;

fn sign(value: i32): i32 {
    if (value < 0) {
        return -1;
    } else if (value == 0) {
        return 0;
    } else {
        return 1;
    }
}

fn main(): i32 {
    var steps = 0;
    while (true) {
        steps += 1;
        if (steps == 2) {
            continue;
        }
        if (steps >= 4) {
            break;
        }
    }
    return steps + sign(-7);
}
```

Where a value is expected, `if` is an expression: `if condition { a } else { b }`. Each arm is a
block that ends in its value, written without a `;`. Straight-line statements may come first, and an
arm may also leave with `return`. The `else` is required, `else if` chains, and both arms need one
type. Only `if` expression arms end in a value like this. Function bodies still `return`, and an
`if` at the start of a statement is the statement form above:

```crux run expect-exit=8
module tour::if_value;

fn sign(value: i32): i32 {
    return if value < 0 { -1 } else if value == 0 { 0 } else { 1 };
}

fn cost(items: i32, member: bool): i32 {
    let base = if member {
        let discount = items / 2;
        items - discount
    } else {
        items
    };
    return base + if items > 5 { 0 } else { 2 };
}

fn main(): i32 {
    return cost(6, true) + cost(4, false) + sign(-7) + sign(0);
}
```

`if let name = optional { a } else { b }` is an expression too, binding the payload in the first
arm. An arm may also run loops or `if` statements before its value, or leave with `break` /
`continue`. Such an `if` (and every `if let name =` one) runs before the rest of its statement, so
inside a larger expression only constants and immutable locals may come before it (`f(n, if ..)`,
`1 + if ..`); otherwise bind it with `let` first:

```crux run expect-exit=9
module tour::if_flow;

fn first_even(values: Slice<i32>): i32 {
    for (v in values) {
        let even = if *v % 2 == 0 { *v } else { continue; };
        return even;
    }
    return -1;
}

fn doubled(score: i32?): i32 {
    return if let s = score { s * 2 } else { 0 };
}

fn main(): i32 {
    let values: i32[3] = [3, 4, 5];
    return first_even(&values) + doubled(2) + doubled(null) + 1;
}
```

A label names a loop, so a nested loop can leave it or start its next iteration directly:
`name: while (...)` or `name: for (...)`, then `break name;` / `continue name;`. Every scope the jump
leaves is cleaned up on the way out (`defer`s and destructors, innermost first), as for a plain
`break`:

```crux run expect-exit=7
module tour::labels;

fn main(): i32 {
    var found = 0;
    rows: for (var row = 0; row < 4; row += 1) {
        for (var column = 0; column < 4; column += 1) {
            if (column > row) {
                continue rows;
            }
            if (row * column == 6) {
                found = row + column + 2;
                break rows;
            }
        }
    }
    return found;
}
```

Labels go on `while` and `for` only (`E0913`). A `break` / `continue` naming no enclosing loop is
`E0910`, a label reusing an enclosing loop's label is `E0911`, and a label nothing names is
`E0912`:

```crux expect-error=E0912
module tour::unused_label;

fn main() {
    outer: while (false) {
    }
}
```

A condition must be a `bool`. There is no integer truthiness, so `if (count)` is rejected; write
`if (count != 0)`:

```crux expect-error=E0102
module tour::truthiness;

fn main(): i32 {
    let count = 1;
    if (count) {
        return 1;
    }
    return 0;
}
```

A function whose result is `never` does not return. A call to it ends the path like a
`while (true)` without `break`, so a function needing a value has no missing `return` after it,
and nothing after the call (cleanup included) runs:

```crux
module tour::never_result;

fn stop(): never {
    while (true) {
    }
}

fn checked(value: i32): i32 {
    if (value >= 0) {
        return value;
    }
    stop();
}

fn main(): i32 {
    return checked(0);
}
```

`never` is only a result type (not a parameter, field or local). A `never` body that can reach
its end or a `return` is `E0815`:

```crux expect-error=E0815
module tour::never_returns;

fn stop(flag: bool): never {
    if (flag) {
        while (true) {
        }
    }
}

fn main() {
}
```

Not yet: a range `for` over collections (spec §7; the syntax is still open, ROADMAP "Open design questions").

## Constants

Module-level constants need a type and a constant initializer. They are private to the module unless marked
`pub`.

```crux run expect-exit=12
module tour::constants;

const WIDTH: i32 = 4;
const HEIGHT: i32 = 3;

fn main(): i32 {
    return WIDTH * HEIGHT;
}
```

A constant can also be an array or struct literal whose elements are constants (`[0.0; 4]`,
`Vec2 { x: 1.0, y: HALF }`) or the `null` of an optional type (`target: Key? = null`), and so can
a field default. Each use is a fresh copy of the value, so
a constant can be named before its declaration and cannot be written to:

```crux run expect-exit=7
module tour::composite;

struct Vec2 {
    x: f32;
    y: f32;
}
struct Brush {
    color: f32[4] = [1.0; 4];
    tip: Vec2 = TIP;
    size: i32 = 3;
}
const HALF: f32 = 0.5;
const TIP: Vec2 = Vec2 { x: 1.0, y: HALF };
const STEPS: i32[3] = [1, 2, 4];

fn main(): i32 {
    let brush = Brush {};
    if (brush.color[3] != 1.0 || brush.tip.y != 0.5) {
        return 1;
    }
    return brush.size + STEPS[2];
}
```

Elements are checked like any constant: a function call inside one is `E0901`.

## Arithmetic is checked

Integer arithmetic never wraps silently. An overflow, a division by zero, an out-of-range shift or a cast
that does not fit stops the program with a panic line on stderr (`file:line:col: P0001: integer overflow`)
and exit code 3:

```crux run expect-panic="integer overflow"
module tour::overflow;

fn next(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = next(255);
}
```

When the compiler can see the overflow, it is an error at compile time instead (`E0501`). Chapter 3 has the
full rules.

## Where to go next

- Chapter 2 sets up a `crux` project.
- Chapter 3 covers the scalar types and conversions.
- Structs, ownership and borrowing (chapters 4-6) are where Crux differs most from C.
