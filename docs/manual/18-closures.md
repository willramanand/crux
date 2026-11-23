# Functions as values: `fn(A): R` and closures

A function pointer `fn(A, B): R` is a one-pointer, copyable value that calls a function with that
signature. Named functions and non-capturing closure literals become one (R4d d2). Closures that
borrow or move their surroundings, `Fn` / `FnMut` / `FnOnce` bounds and `own Fn..` callbacks
follow in later stages (spec section 13 "Closure implementation staging").

## Function pointer types

`fn(i32): i32` takes an `i32` and returns one; `fn(&mut World)` returns nothing. A named,
non-generic function used as a value has its exact pointer type, so it coerces where that type is
expected. Call a pointer held in a local or parameter as `f(x)`, one in a field as `(s.f)(x)`
(`s.f(x)` stays a method call) and one in an array as `t[i](x)`.

A `?`, `[N]` or `*` suffix after the type belongs to the result (`fn(): i32[2]` returns an array).
Parenthesize to apply it to the pointer: an array of pointers is `(fn(i32): i32)[4]`, and
`fn(&mut World)[4]` without the parentheses is `E0003` (D743).

```crux run expect-exit=12
module closures::table;

struct Op {
    f: fn(i32, i32): i32;
}

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn mul(a: i32, b: i32): i32 {
    return a * b;
}

fn main(): i32 {
    let table: (fn(i32, i32): i32)[2] = [add, mul];
    let op = Op { f: add };
    return table[1](2, 3) + (op.f)(4, 2);
}
```

## Closure literals

`fn(parameters): R { body }` is a function written where it is used; `fn(parameters): R =>
expression` is the same as `{ return expression; }`. Neither form implicitly returns the last
expression of a block. A literal that names nothing from its surroundings is a plain function
pointer: pass it, store it in a field or an array, or bind it to a local.

```crux run expect-exit=30
module closures::literals;

fn apply(f: fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn main(): i32 {
    let twice = fn(v: i32): i32 => v * 2;
    let square = fn(v: i32): i32 {
        let n = v * v;
        return n;
    };
    return apply(twice, 3) + apply(square, 4) + apply(fn(v: i32): i32 => v - 2, 10);
}
```

Closures cannot declare type parameters (use a named generic fn) and cannot be called where they
are written (`fn() { .. }()` is `E0003`; bind it first).

## What does not work yet

A literal that uses a parameter or local of the function around it captures it. Capturing
closures are the next stage (R4d d3: borrowing closures, `Fn` / `FnMut` / `FnOnce`), so today the
compiler reports `E0901` and names the capture; pass the value as a parameter instead. Capture
lists (`fn [move x]() { .. }`) are R4d d4.

```crux expect-error=E0901
module closures::capture;

fn adder(k: i32): fn(i32): i32 {
    return fn(x: i32): i32 => x + k;
}

fn main(): i32 {
    return adder(1)(2);
}
```

A generic function cannot become a pointer yet (wrap one instance in a non-generic fn), nor can a
function returning a borrow (`E0901`). An `export C fn` uses the C calling convention, so it does
not coerce to a native `fn(A): R` either: C callbacks get their own `extern C fn(T): R` type
(R6a.7, [chapter 17](17-c-interop.md)).
