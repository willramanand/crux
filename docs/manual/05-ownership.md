# Ownership and moves

Crux has no garbage collector and no hidden reference counting. An owner cleans up its value at scope
exit unless it transfers ownership first. Write `move` to pass an existing owner to a function.
When returning the owner itself, you can omit `move`.

## Copy types and move types

A type is *copyable* when copying its bytes is enough. Examples include integers, floats, `bool`, shared
references, fixed arrays of copyable elements and structs with copyable fields and no destructor (chapter 4).
Assignment and argument passing copy them, and the original stays usable.

A type that owns a resource is a *move type*. The basic owner is `own T`: a heap-allocated `T` made with
`new`, freed when its owner goes away. A struct with an `own` field, or with a destructor (chapter 7), is a
move type too.

```crux run expect-exit=42
module ownership::basics;

struct Counter {
    value: i32;
}

fn Counter.create(): own Counter {
    return new Counter { value: 40 };
}

fn Counter.add(self: &mut Counter, amount: i32) {
    self.value += amount;
}

fn main(): i32 {
    var counter = Counter.create();
    counter.add(2);
    let transferred = move counter;
    return transferred.value;
}
```

- `new Counter { ... }` allocates and returns `own Counter`. Allocation failure is a runtime trap (`P0005`),
  never a null owner.
- Fields and methods reach through the owner: `counter.add(2)` and `transferred.value` work on the `Counter`
  inside.
- `move counter` hands ownership to `transferred`. The heap value is freed once, when `transferred` goes out of
  scope at the end of `main`.

## Moves at calls and returns

Use `move` to assign an existing noncopyable value or pass it by value. In `return consume(move buffer);`,
the function returns the result of `consume`. The ordinary call still needs an explicit transfer of `buffer`.

```crux run expect-exit=7
module ownership::explicit;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    return consume(move buffer);
}
```

Leaving out `move` on that call argument gives `E0205`.

```crux expect-error=E0205
module ownership::implicit;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    return consume(buffer);
}
```

A fresh value needs no `move`. For example, `consume(new Buffer { size: 7 })` passes a temporary.

When you return a noncopyable local, a by-value parameter or a field you own, the return can transfer it
directly. In this example, `take_left` owns its receiver. The caller gets `left`, and `right` is cleaned up
when the method returns. Writing `return move self.left;` has the same effect.

```crux run expect-exit=7
module ownership::return_field;

struct Buffer {
    size: i32;
}

struct Pair {
    left: own Buffer;
    right: own Buffer;
}

fn Pair.take_left(self: Pair): own Buffer {
    return self.left;
}

fn main(): i32 {
    let pair = Pair { left: new Buffer { size: 7 }, right: new Buffer { size: 9 } };
    let buffer = (move pair).take_left();
    return buffer.size;
}
```

The same rule applies to the result of a function or closure written with `=>`, to the selected value
of a returned `if` or `match`, and to built-in result payloads such as `return ok(buffer);` and
`return err(problem);`. Parentheses and an implicit conversion to an optional preserve the rule.
An ordinary block still needs `return` to deliver a value. If a closure returns an owner captured
from outside its body, transfer it into the closure explicitly with `[move name]`. Returning that
owner consumes the closure. See [Move captures](18-closures.md#move-captures).

Omit `move` only where the explicit move would be legal. A borrowed receiver cannot give away its
owned field. A pending `defer` that reads the field can also prevent the move. Rules for statics,
indexed elements and types with destructors still apply. Returning a value keeps the usual rules for
copying, borrowing and cleanup. The last use of a value elsewhere never implies a move.

## Use after move

After `move x`, `x` holds nothing. Reading it is `E0201`:

```crux expect-error=E0201
module ownership::after_move;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    let first = consume(move buffer);
    return first + buffer.size;
}
```

When the move happens on only some paths (inside an `if`, say), a later use is `E0203`: the compiler cannot
know whether the value is still there.

```crux expect-error=E0203
module ownership::maybe_moved;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let buffer = new Buffer { size: 7 };
    var total = 0;
    if (total == 0) {
        total = consume(move buffer);
    }
    return total + buffer.size;
}
```

A `var` that was moved from can be given a new value and is usable again afterwards:

```crux run expect-exit=8
module ownership::reassigned;

struct Buffer {
    size: i32;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    var buffer = new Buffer { size: 7 };
    let first = consume(move buffer);
    buffer = new Buffer { size: 1 };
    return first + buffer.size;
}
```

## Moving one field

`move x.field` moves a single field out of a struct (one without a custom destructor). The other fields stay
usable and are cleaned up at scope end; using the whole struct afterwards is `E0206`.

```crux run expect-exit=5
module ownership::partial;

struct Buffer {
    size: i32;
}

struct Pair {
    left: own Buffer;
    right: own Buffer;
}

fn consume(buffer: own Buffer): i32 {
    return buffer.size;
}

fn main(): i32 {
    let pair: Pair = { left: new Buffer { size: 2 }, right: new Buffer { size: 3 } };
    let left = consume(move pair.left);
    return left + pair.right.size;
}
```

Moving a field out through an owning handle and arrays of owners are unsupported (`E0901`).
For moves through a reference, see the [borrowing rules](06-borrowing.md).

## Destructuring a struct

`let T { a, b: x, .. } = move v;` takes a struct apart in one statement: each listed field moves into its own
binding (`b: x` renames it, `var` makes the bindings mutable), and `..` drops the fields you leave out, at the
end of the statement. Without `..` every field must be listed. The struct itself is gone afterwards: its
destructor does not run, and a linear value counts as consumed. That is why destructuring a linear struct or one
with a destructor is allowed only in the type's own module (`E0208` / `E0206` elsewhere); other structs can be
destructured wherever their fields are visible.

```crux run expect-exit=42
module ownership::destructure;

struct Buffer {
    size: i32;
}

struct Frame {
    pixels: own Buffer;
    width: i32;
    height: i32;
}

fn main(): i32 {
    let frame: Frame = { pixels: new Buffer { size: 40 }, width: 2, height: 1 };
    let Frame { pixels, width: w, .. } = move frame;
    return pixels.size + w;
}
```

`..` cannot hide a linear field (it would drop it unconsumed):

```crux expect-error=E0208
module ownership::destructure_rest;

linear struct Token {
    id: u32;
}

fn Token.redeem(self: Token) {
}

struct Ticket {
    token: Token;
    seat: u32;
}

fn main() {
    let ticket = Ticket { token: Token { id: 1 }, seat: 4 };
    let Ticket { seat, .. } = move ticket;
}
```
