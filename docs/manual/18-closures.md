# Functions as values: `fn(A): R` and closures

A function pointer `fn(A, B): R` is a one-pointer, copyable value that calls a function with that
signature. Named functions and non-capturing closure literals become one (R4d d2). Closures that
borrow or move their surroundings, `Fn` / `FnMut` / `FnOnce` bounds and `own Fn..` callbacks
follow in later stages (spec section 13 "Closure implementation staging").

## Function pointer types

`fn(i32): i32` takes an `i32` and returns one; `fn(&mut World)` returns nothing. A named,
non-generic function used as a value has its exact pointer type, so it coerces where that type is
expected. Call a pointer held in a local or parameter as `f(x)`, one in a field as `s.f(x)` or
`(s.f)(x)` and one in an array as `t[i](x)`. A field and a method of one type never share a name
(`E0101`), so `s.f(x)` is never ambiguous: it calls the method `f` when there is one, else the
field. A field that is not a function pointer (an optional one included: unwrap it first) is
`E0102`.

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
    return table[1](2, 3) + op.f(4, 2);
}
```

## Closure literals

`fn(parameters): R { body }` is a function written where it is used; `fn(parameters): R =>
expression` is the same as `{ return expression; }`. Neither form implicitly returns the last
expression of a block. A literal that names nothing from its surroundings is a plain function
pointer: pass it, store it in a field or an array, or bind it to a local.

For an expression body, you can leave out the result type. The compiler uses
the expression and any immediate callable type. For example, `let byte: fn(): u8 = fn() => 42;`
checks the literal as a byte. A later call cannot change the signature. If the
expression needs more context, give the closure a result type. Keep parameter
types explicit.

```crux run expect-exit=30
module closures::literals;

fn apply(f: fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn main(): i32 {
    let twice = fn(v: i32) => v * 2;
    let square = fn(v: i32): i32 {
        let n = v * v;
        return n;
    };
    return apply(twice, 3) + apply(square, 4) + apply(fn(v: i32): i32 => v - 2, 10);
}
```

Closures cannot declare type parameters (use a named generic fn) and cannot be called where they
are written (`fn() { .. }()` is `E0003`; bind it first).

## Borrowing closures

A literal that uses a parameter or local of the function around it captures it by borrow: the
closure is an anonymous `ref struct` whose fields are `&x` (the body only reads x) or `&mut x`
(the body assigns x, takes `&mut x`, or calls a `self: &mut` method on it). A closure that reads
only is `Fn` and can be called through a `let`; one that mutates is `FnMut` and needs a `var`
(calling it takes `&mut` of the closure, `E0104` otherwise). Its loans last until its last call,
like any ref struct ([chapter 6](06-borrowing.md)): touching a mutably captured variable while the
closure is still used later is `E0202`.

```crux run expect-exit=42
module closures::borrowing;

fn main(): i32 {
    let base = 10;
    let add = fn(v: i32): i32 => base + v;
    var total = 0;
    var bump = fn(v: i32) { total = total + v; };
    bump(add(1));
    bump(add(9));
    return total + 12;
}
```

A capturing closure never becomes a `fn(A): R` pointer (it carries borrows): `E0423`.

```crux expect-error=E0423
module closures::capture;

fn adder(k: i32): fn(i32): i32 {
    return fn(x: i32): i32 => x + k;
}

fn main(): i32 {
    return 0;
}
```

## Closure bounds

A generic fn takes any closure through a bound `F: Fn(A): R` (calls through `&f`) or
`F: FnMut(A): R` (calls through `&mut f`, so the parameter is `var f: F`). Each closure type gets
its own instance and the call inside is a direct call of the closure's fn (static dispatch; it can
inline). A `fn(A): R` pointer, a named fn or a non-capturing literal meets the bound too. The
bound's signature may name the fn's other type parameters (`F: Fn(T): T`).

If a callback can fail, write `F: FnMut(i32): void fails E`. This means the
same thing as `F: FnMut(i32): Result<void, E>`. The same spelling works for
borrowed callbacks such as `&mut FnMut(i32): void fails E`, owned callbacks
and function pointers. Include `: void` when success carries no value.

When a function returns another function, put parentheses around the returned
function's type to give it its own error type. In `fn make(): fn(): i32 fails E`
only `make` can fail. In `fn make(): (fn(): i32 fails E) fails Other`, `make`
can fail with `Other` and the function it returns can fail with `E`.

```crux run expect-exit=42
module closures::bounds;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn repeat<F: FnMut()>(var f: F, n: i32) {
    var i = 0;
    while (i < n) {
        f();
        i += 1;
    }
}

fn main(): i32 {
    let base = 30;
    var count = 0;
    var tick = fn() { count += 1; };
    repeat(move tick, 2);
    return apply(fn(v: i32): i32 => v + base, count) + 10;
}
```

The closure keeps its loans for the whole call (`E0202` when a captured variable is mutated
meanwhile). A closure type parameter may only be a whole parameter type (`F`, `&F`, `&mut F`):
returning it or putting it inside another type is `E0204`, so it never outlives the call. A
closure whose signature or Fn-ness does not match is `E0414` (an `FnMut` closure does not meet
`Fn`).

```crux expect-error=E0204
module closures::escape;

fn keep<F: Fn(): i32>(f: F): F {
    return f;
}

fn main(): i32 {
    return 0;
}
```

A bounded closure may also come in by reference: `f: &F` calls it for `Fn`, `f: &mut F` for
`FnMut` (`E0423` when an `FnMut` is called through `&F`).

An `Fn..` bound implies `ref` (a closure may borrow its captures, see `<ref T>` in
[6](06-borrowing.md)), so F's loans are tracked like any `ref T` value: it may pass to a
`<ref T>` fn or sit in a `ref struct` local, and a closure inside the generic fn captures `f`
by reference (two exclusive reborrows of an `FnMut` at once are `E0202`):

```crux run expect-exit=42
module closures::bound_ref;

fn look<G: Fn(): i32>(a: &G, b: &G): i32 { return a() + b(); }

fn shared<F: Fn(): i32>(f: F): i32 {
    let g = fn(): i32 => look(&f, &f);
    return g() + f();
}

fn main(): i32 {
    let k = 14;
    return shared(fn(): i32 => k);
}
```

`F: FnOnce(A): R` takes any closure, also one that moves a capture out (`Fn` implies `FnMut`
implies `FnOnce`), and any `fn(A): R`. The call `f(x)` takes `f` by value, so a second call is
`E0201`; an `FnOnce` cannot be called through `&F` (`E0423`), and an `FnOnce`-bounded parameter
does not meet an `Fn` / `FnMut` bound (`E0414`). Each capture is dropped once: by the consuming
call for an `FnOnce` closure, at the end of the generic fn for an `Fn` / `FnMut` one.

```crux run expect-exit=42
module closures::once_bound;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn run<F: FnOnce(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn main(): i32 {
    let a = Job { id: 30 };
    let once = fn [move a](k: i32): i32 => finish(move a) + k;
    let b = Job { id: 1 };
    let reads = fn [move b](k: i32): i32 => b.id + k;
    return run(move once, 2) + run(move reads, 9);
}
```

## Closures in generic fns

A closure written inside a generic fn may capture its parameters and locals, also values of a
type parameter, and may name the type parameters in its signature (`fn(): T => x`). It is
generic over the enclosing fn's parameters: each instance of the fn gets its own closure fn and
env, so a call is direct and a bound `F: Fn(A): R` or an `&Fn(A): R` takes it as usual. Capture
rules are those of any closure: an unbounded `T` is move-only, so read a captured `T` through a
`T: Copy` bound or move it in with `[move x]`.

```crux run expect-exit=42
module closures::generic;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn pick<T: Copy>(x: T, y: T, first: bool): T {
    let f = fn(): T {
        if (first) {
            return x;
        }
        return y;
    };
    return f();
}

fn scaled<T>(tag: T, k: i32): i32 {
    let f = fn(v: i32): i32 => v * k;
    return apply(f, 6);
}

fn main(): i32 {
    return pick(scaled(true, 5), 0, true) + pick(1, 12, false);
}
```

A non-capturing closure that names a type parameter is a generic fn, which cannot become a `fn(..)`
pointer yet (`E0901`). A generic fn's closure boxes as `own Fn(..)` like any other (each instance
builds its vtable), and a closure may call a captured `F`-bounded parameter: an `FnMut` one needs
the closure in a `var` (`E0104` otherwise), an `FnOnce` one must be moved in (`fn [move f]`).

```crux run expect-exit=42
module closures::captured_bound;

fn twice<F: FnMut(): i32>(f: F): i32 {
    var both = fn [move f](): i32 => f() + f();
    return both();
}

fn main(): i32 {
    var n = 18;
    return twice(fn(): i32 { n += 2; return n; });
}
```

## Closure references

`Fn`, `FnMut` and `FnOnce` are interfaces, so `&Fn(A): R` and `&mut FnMut(A): R` are no new
concept: they are `&I` from [chapter 4](04-structs-methods.md#interface-references) for a call
interface. A closure conforms by its body, a `fn(A): R` pointer conforms to `Fn(A): R`. The
reference erases the type: one function takes anything conforming to that signature through a fat
reference {env, vtable} and calls it through the vtable (dynamic dispatch). Write `&c` (or `&mut c`
for an `FnMut`) to make one;
the closure stays borrowed while the reference lives (`E0202`). A closure reads its shared-borrow
captures as they are: a method's `self: &S`, a slice, a `&T` or a `&Fn` parameter.

```crux run expect-exit=42
module closures::references;

fn run(f: &Fn(i32): i32): i32 {
    return f(1) + f(2);
}

fn feed(f: &mut FnMut(i32)) {
    f(10);
}

fn scale(xs: Slice<i32>, k: &i32): i32 {
    let at = fn(i: usize): i32 => xs[i] * *k;
    return at(0) + at(1);
}

fn main(): i32 {
    let base = 5;
    let add = fn(v: i32): i32 => base + v;
    var total = 0;
    var bump = fn(v: i32) { total = total + v; };
    feed(&mut bump);
    let xs: i32[2] = [1, 1];
    return run(&add) + total + scale(&xs, &base) + 9;
}
```

A `&Fn(A): R` also meets an `F: Fn(A): R` or `FnMut(A): R` bound (a `&mut FnMut(A): R` meets
`FnMut`), so a type-erased closure can go on into a generic helper. That instance calls through
the vtable. A shared `&FnMut` lacks exclusive access to the captures. It cannot be called directly
or passed as a callable to a generic helper, even one that calls it only once.

```crux run expect-exit=42
module closures::erased_bound;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn erased(f: &Fn(i32): i32): i32 {
    return apply(f, 1) + apply(f, 2);
}

fn main(): i32 {
    let k = 18;
    let add = fn(v: i32): i32 => v + k;
    return erased(&add) + 3;
}
```

An `FnMut` closure does not become `&Fn` (`E0423`), nor does a value that conforms to no call
interface (an integer, a struct).

```crux expect-error=E0423
module closures::fnmut_ref;

fn main(): i32 {
    var t = 0;
    var b = fn() { t += 1; };
    let r: &Fn() = &b;
    return 0;
}
```

## Capturing `&mut` borrows

A closure can capture a `&mut T` binding such as a method's `self: &mut S`. When the body only
reads through it, the closure holds a shared reborrow (`Fn`); when it writes through it (`*p = v`,
`self.n = v`, a `self: &mut` method) it holds the exclusive reborrow and is an `FnMut`. Either way
the original reference is borrowed while the closure lives (`E0202`). A closure nested in another
closure captures that closure's own parameters and locals, and names from further out too: the
enclosing closure then captures them as well, and the inner one borrows through it (a write makes
both `FnMut`).

```crux run expect-exit=42
module closures::mut_capture;

struct Counter { n: i32; }

fn Counter.add_twice(self: &mut Counter, v: i32): i32 {
    let peek = fn(): i32 => self.n;
    let before = peek();
    var add = fn() { self.n = self.n + v; };
    add();
    add();
    return before + self.n;
}

fn main(): i32 {
    var c = Counter { n: 1 };
    let base = 1;
    let scale = fn(k: i32): i32 {
        let twice = fn(x: i32): i32 => x * k + base;
        return twice(2);
    };
    return c.add_twice(10) + scale(10) - base;
}
```

## Move captures

`fn [move x, move y](..)` moves each listed binding into the closure (a copyable one is copied).
The closure owns each captured value and drops any it still holds when the closure is dropped.
Using `x` after the closure took it is `E0201`. A
closure whose captures are all moved borrows nothing, so it is an ordinary struct rather than a
ref struct. Unlisted names still borrow. A body that moves an owned capture out (`move x`) makes
the closure `FnOnce`: the call takes the closure by value, so a second call is `E0201`, and it is
neither an `Fn` / `FnMut` bound argument (`E0414`, an `FnOnce` bound takes it) nor a `&Fn`
(`E0423`); moving a copyable
capture out copies it, so only noncopyable ones make `FnOnce`. Moving out a capture that was
only borrowed is `E0205` (list it with `move`).

For a pair with an owned `left` field, `fn [move pair]() => pair.left` returns that owner.
The call consumes the closure (`FnOnce`) and drops the remaining fields. If `left.size` is
an `i32`, then `fn [move pair]() => pair.left.size` copies the size and can run repeatedly.

```crux run expect-exit=42
module closures::move_capture;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn main(): i32 {
    let a = Job { id: 10 };
    var tick = fn [move a](): i32 { a.id = a.id + 1; return a.id; };
    tick();
    let b = Job { id: 30 };
    let once = fn [move b](): i32 => finish(move b);
    return tick() + once();
}
```

```crux expect-error=E0201
module closures::move_once;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(j: Job): i32 { return j.id; }

fn main(): i32 {
    let b = Job { id: 20 };
    let once = fn [move b](): i32 => finish(move b);
    return once() + once();
}
```

A closure nested in a closure may list an enclosing closure's capture too (`fn [move x]` inside
`fn [move x]`): the enclosing closure then gives it away, so it becomes `FnOnce`. If the
enclosing closure only borrows `x`, that is `E0205` (list it with `move` there first).

## Owned closures

`new fn [move x](..) { .. }` boxes a closure on the heap; where an `own Fn(A): R`,
`own FnMut(A): R` or `own FnOnce(A): R` is expected, the box becomes that owned closure, which a
struct field can hold, a function can return and a caller can drop at any time. The box must own
everything it uses (the all-owned rule): a closure that still borrows a name is `E0207` (list it
with `move`). A closure that captures nothing is a `fn(A): R` pointer and needs no box
(`E0423`). Calling `own Fn` borrows it; calling `own FnMut` needs a `var` binding (`E0104`
otherwise); calling `own FnOnce` consumes it (a second call is `E0201`) and frees the box. Each
capture is dropped once, when the owner is dropped or the `FnOnce` call ends. A closure that moves
a capture out (`FnOnce` by its body) boxes only as `own FnOnce` (`E0423` as `own Fn` / `own
FnMut`). A closure calling a captured `own FnMut` is itself `FnMut`; calling a captured `own FnOnce`
moves it out, so list it as `[move f]` (`E0205` otherwise) and the closure becomes `FnOnce`.

Pass `&f` for an `own Fn` where a matching `&Fn` is expected. Pass `&mut f`
for an `own FnMut` where a matching `&mut FnMut` is expected. The owner keeps
its captures and must stay in place until the last use of the borrow.
Borrow the owner directly. The erased closure has no separate value to read
with `*f`. An `own FnOnce` still needs a consuming call.

An owned callback can hide a suspended operation in its captures. Every
`own Fn`, `own FnMut` and `own FnOnce` therefore keeps its cleanup, including a
callback with trivial captures. Move it, call it or let it drop. Passing it to
`memory::forget` gives E0102 and a safe `Uninit.write` gives E0830. Borrowed
callbacks and function pointers own no captures.

```crux run expect-exit=42
module closures::owned;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

struct Handler { on_event: own Fn(i32): i32; }

fn make(base: i32): own Fn(i32): i32 {
    let job = Job { id: base };
    return new fn [move job](k: i32): i32 => job.id + k;
}

fn main(): i32 {
    let h = Handler { on_event: make(30) };
    let n = Job { id: 0 };
    var count: own FnMut(): i32 = new fn [move n](): i32 { n.id += 1; return n.id; };
    count();
    let f = move h.on_event;
    let last: own FnOnce(): i32 = new fn [move f](): i32 => f(10);
    return last() + count();
}
```

```crux run expect-exit=42
module closures::owned_once;

struct Job { id: i32; }

drop fn Job(self: &mut Job) { }

fn finish(job: Job): i32 {
    return job.id;
}

fn later(job: Job): own FnOnce(i32): i32 {
    return new fn [move job](k: i32): i32 => finish(move job) + k;
}

fn main(): i32 {
    let done = later(Job { id: 40 });
    return done(2);
}
```

```crux expect-error=E0207
module closures::owned_borrow;

fn main() {
    let limit = 3;
    let check: own Fn(i32): bool = new fn(v: i32): bool => v < limit;
}
```

A plain `fn(A): R` pointer conforms to `Fn(A): R` (so to `FnMut` and `FnOnce` too): it meets
every closure bound, and `&p` is an `&Fn(A): R` like `&c` (the vtable's call loads the pointer
and calls through it). An `extern C fn` pointer conforms to nothing (`E0423`). Inside a generic fn a
bounded `f: &F` (or `&mut F` for `FnMut`) passes on as `&Fn` (or `&mut FnMut`); each instance
builds the vtable for its F. An `F: FnMut` parameter cannot become a shared `&Fn` (`E0423`).

```crux run expect-exit=42
module closures::erased_pointer;

fn double(v: i32): i32 {
    return v * 2;
}

fn run(f: &Fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn erase<F: Fn(i32): i32>(f: &F, x: i32): i32 {
    return run(f, x);
}

fn main(): i32 {
    let p: fn(i32): i32 = double;
    let k = 10;
    let add = fn(v: i32): i32 => v + k;
    return run(&p, 5) + erase(&p, 6) + erase(&add, 10);
}
```

## What does not work yet

A closure bound on a struct or enum parameter, combined with other bounds and `&FnOnce` are
`E0901`. Capturing a noncopyable ref struct (a borrowing `FnMut` closure included) without
`move`, assigning a captured borrow itself and a body that rebinds a captured name are `E0901`.

A generic function cannot become a pointer yet (wrap one instance in a non-generic fn), nor can a
function returning a borrow (`E0901`). An `export C fn` uses the C calling convention, so it does
not coerce to a native `fn(A): R` either: C callbacks get their own `extern C fn(T): R` type
(R6a.7, [chapter 17](17-c-interop.md)).
