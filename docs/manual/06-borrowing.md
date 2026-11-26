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

A result that may come from several inputs lists them all: `from a, b`. The caller keeps every listed
input borrowed while the result lives, and the body may return from any listed input (an unlisted one,
a duplicate or a non-borrowed name is `E0204`, in an interface requirement too). Nothing is inferred:
two borrowed inputs and no `from` stay `E0204`. A list takes whole inputs: a field path (`from p.f`)
names one source only, so `from p.f, q` is `E0204`.

```crux run expect-exit=4
module borrowing::two_sources;

struct Item { n: i32; }

fn pick(a: &Item, b: &Item, first: bool): &Item from a, b {
    if (first) {
        return a;
    }
    return b;
}

fn main(): i32 {
    let x = Item { n: 3 };
    let y = Item { n: 4 };
    let r = pick(&x, &y, false);
    return r.n;
}
```

Changing `y` while `r` is still used is `E0202`, even when `r` came from `x`: the signature is the contract.

A `&mut` result needs an exclusive input (with `from a, b`, any listed one): `fn A.get(self: &A): &mut i32` is `E0204`. The one exception
is a sealed list in std (spec section 6 "audited APIs"): `Arena.create` and `Arena.try_create` take the
arena by `&` and return `&mut T`. Each result is a fresh place of its own, so several can be mutated
together, and each holds a shared loan on the arena while it is used:

```crux run expect-exit=13
module borrowing::arena;

import std::memory::arena::Arena;
import std::memory::AllocRef;

fn main(): i32 {
    var arena = Arena.new(AllocRef.heap());
    let x = arena.create(1);
    let y = arena.create(2);
    *x += 10;
    *y += *x;
    let total = *y;
    arena.reset();
    return total;
}
```

`create` also takes a value that borrows (a closure env): the result then carries the value's
loans, so the captured places stay borrowed while the result lives. `ArenaList.get(i)` returns a
`&T?` view that carries every loan the list holds, so stored `&Fn` passes run in order and stay
in the list for the next frame (a frame graph):

```crux run expect-exit=42
module borrowing::frames;

import std::memory::arena::Arena;
import std::memory::arena::ArenaList;
import std::memory::AllocRef;

type Step = &Fn(i32): i32;

fn main(): i32 {
    let arena = Arena.new(AllocRef.heap());
    let bias: i32 = 20;
    var steps = ArenaList<Step>.new(&arena);
    let add = arena.create(fn(x: i32): i32 { return x + bias; });
    steps.push(&*add);
    var total: i32 = 2;
    var frame = 0;
    while (frame < 2) {
        var i: usize = 0;
        while (i < steps.len()) {
            if let step = steps.get(i) {
                total = (*step)(total);
            }
            i += 1;
        }
        frame += 1;
    }
    return total;
}
```

Changing `bias` while `steps` is still used is `E0202`; keeping a pass past the block that owns a
captured local is `E0204`. Iterating the list with `iter` is not available yet (use `get` + `len`).

Resetting, moving or dropping the arena while a result is still used later is `E0202`; a result kept past
the arena's scope is `E0204`. Users cannot add functions to the list (no annotation exists for it).

```crux expect-error=E0202
module borrowing::arena_reset;

import std::memory::arena::Arena;
import std::memory::AllocRef;

fn main(): i32 {
    var arena = Arena.new(AllocRef.heap());
    let x = arena.create(1);
    arena.reset();
    return *x;
}
```

`ArenaList<ref T>` keeps borrowed values (references, closures behind `&mut FnMut(..)`) in a list whose
block lives in an arena. The list holds a shared loan on the arena, and each `push` adds the pushed
value's loans to the list's own, so every borrow stays valid while the list lives. `pop_front` takes
the values back in push order. Push onto the list as a local (`E0204` through a parameter or a field):

```crux run expect-exit=34
module borrowing::arena_list;

import std::memory::arena::Arena;
import std::memory::arena::ArenaList;
import std::memory::AllocRef;

struct Scene { base: i32; }
struct Pass { log: i32; }
type PassFn = &mut FnMut(&mut Pass);

fn main(): i32 {
    let arena = Arena.new(AllocRef.heap());
    let scene = Scene { base: 3 };
    var p = Pass { log: 0 };
    var passes = ArenaList<PassFn>.new(&arena);
    var geometry = fn(p: &mut Pass) { p.log = p.log * 10 + scene.base; };
    passes.push(&mut geometry);
    var tonemap = fn(p: &mut Pass) { p.log = p.log * 10 + scene.base + 1; };
    passes.push(&mut tonemap);
    while (true) {
        if let f = passes.pop_front() {
            f(&mut p);
        } else {
            break;
        }
    }
    return p.log;
}
```

References cannot be stored in struct fields or globals. A parameter may be a reference to a value that itself
borrows (`& &u32`, `&Slice<u8>`, `&mut &u32`): the reference carries the inner loans, and a borrow stored
through `&mut` must carry only the loans the referent already holds (`E0204`):

```crux expect-error=E0204
module borrowing::ref_to_ref;

fn put(slot: &mut &u32, value: &u32) {
    *slot = value; // value's loan may end before *slot's referent does
}

fn main() {}
```

A local may hold such a reference too. Each use of `rr`, and each read through it, also uses `r`, so the loans
`r` holds last while `rr` does:

```crux expect-error=E0202
module borrowing::local_ref_to_ref;

ref struct View { at: &i32; }

fn read(v: &View): i32 { return *v.at; }

fn main(): i32 {
    var x: i32 = 1;
    let v = View { at: &x };
    let rv = &v;
    x = 2; // v still holds its loan on x: rv reads through it below
    return read(rv);
}
```

Not yet: borrowed `match` on enums (`E0902`), a reference to a ref struct nested in a local's type (`(&R)?`,
`E0902`) and `&mut StringView` (`E0901`). Patterns the analysis cannot prove safe report `E0902` ("unsupported") rather than
guessing.

## Borrowed structs (`ref struct`)

A plain struct cannot hold a reference (`E0204`). A `ref struct` can: its fields may be `&T`, `&mut T`, views,
`StringView` or other ref structs. The value keeps every loan stored into it, at construction or by a later
field assignment, until its last use:

```crux run expect-exit=42
module borrowing::ref_struct;

ref struct Window {
    data: &i32;
    offset: i32;
}

fn Window.read(self: Window): i32 {
    return *self.data + self.offset;
}

fn main(): i32 {
    var value = 40;
    let window = Window { data: &value, offset: 2 };
    let result = window.read();
    value = 0; // fine: `window` is not used after this
    return result + value;
}
```

Writing `value` while `window` is still used later is `E0202`, like any live loan. A ref struct with only
shared borrows and copyable fields is copyable; a `&mut` field makes it move-only.

Ref structs live only in locals, parameters, return values and other ref structs. A field of a plain struct, an
enum payload, `new`, `own` and globals are `E0207`:

```crux expect-error=E0207
module borrowing::ref_struct_storage;

ref struct Window {
    data: &i32;
}

struct Holder {
    window: Window;
}

fn main(): i32 {
    return 0;
}
```

Methods take a ref struct by reference: `self: &mut Tokens` borrows the struct, and the loans it carries stay
live as long as that borrow does. `from self.field` says a result borrows what that field borrows, not the
struct itself, so it outlives the next call:

```crux run expect-exit=5
module borrowing::tokens;

ref struct Tokens {
    text: Slice<u8>;
    pos: usize;
}

fn Tokens.next(self: &mut Tokens): Slice<u8>? from self.text {
    if (self.pos >= self.text.len()) {
        return null;
    }
    var end = self.pos;
    while (end < self.text.len() && self.text[end] != 32) {
        end += 1;
    }
    let start = self.pos;
    self.pos = end + 1;
    return self.text[start..end];
}

fn main(): i32 {
    let text: u8[6] = [97, 98, 32, 99, 100, 101];
    var tokens = Tokens { text: &text, pos: 0 };
    let first = tokens.next(); // borrows `text`, not `tokens`
    let second = tokens.next();
    var n: usize = 0;
    if let a = first { n += a.len(); }
    if let b = second { n += b.len(); }
    return n as i32;
}
```

Through `&mut self` a borrowed field may take only a value carrying the loans that field already holds: re-slicing
it in place is fine, because the caller's view of the loans never grows. That is the core of a slice iterator:

```crux run expect-exit=6
module borrowing::items;

ref struct Items {
    rest: Slice<u32>;
}

fn Items.next(self: &mut Items): u32? {
    if (self.rest.len() == 0) {
        return null;
    }
    let first = self.rest[0];
    self.rest = self.rest[1..self.rest.len()]; // same loans
    return first;
}

fn main(): i32 {
    let values: u32[3] = [1, 2, 3];
    var items = Items { rest: &values };
    var sum: u32 = 0;
    while (true) {
        if let v = items.next() { sum += v; } else { break; }
    }
    return sum as i32;
}
```

Any other loan stored through the reference is `E0204`: another parameter (`self.rest = other`), a local's view,
another field's loans (`self.a = self.b`), a fresh reborrow of an exclusive `SliceMut` field
(`self.rest = self.rest[1..n]`), or a whole new value (`*self = w`).

```crux expect-error=E0204
module borrowing::store_other;

ref struct Items {
    rest: Slice<u32>;
}

fn Items.reset(self: &mut Items, other: Slice<u32>) {
    self.rest = other;
}
```

An exclusive view field re-slices by moving out and back in one statement: `self.rest = (move self.rest)[1..n]`.
The moved field is unreadable until the store restores it, so the value names `self` only inside the `move`
(read what you need first: `E0201` otherwise), and a reborrow through the field may not live across it (`E0202`).
A field that needs cleanup is `E0206`.

A field of a `&mut` parameter's referent may also stay moved out across statements, so the view can be split and
one part handed out (an `IterMut`). The hole is unreadable (`E0201`) and `self` as a whole unusable (`E0206`) until
a store of the whole field fills it; the store may carry the moved view or a part split from it, not a reborrow of
the field (`E0204`). Every exit with the hole still open, `return`, `try` or the end, is `E0206`. Any other `move`
through a reference (a local `&mut`, two references deep) stays `E0902`.

```crux run expect-exit=42
module borrowing::items_mut_split;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.next(self: &mut ItemsMut): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    let s = slice::split_first_mut<u32>(move self.rest); // a hole in *self
    self.rest = move s.rest; // filled before the exit
    return move s.first;
}

fn main(): i32 {
    var values: u32[2] = [1, 2];
    {
        var items = ItemsMut { rest: &mut values };
        while (true) {
            if let v = items.next() { *v += 20; } else { break; }
        }
    }
    return (values[0] + values[1] - 1) as i32;
}
```

```crux expect-error=E0206
module borrowing::move_out_exit;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.next(self: &mut ItemsMut, stop: bool): &mut u32? from self.rest {
    let s = slice::split_first_mut<u32>(move self.rest);
    if (stop) {
        return null; // the hole is still open here
    }
    self.rest = move s.rest;
    return move s.first;
}
```

```crux run expect-exit=9
module borrowing::items_mut;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.next(self: &mut ItemsMut): u32? {
    let n = self.rest.len();
    if (n == 0) {
        return null;
    }
    let first = self.rest[0];
    self.rest[0] = 0;
    self.rest = (move self.rest)[1..n]; // moved out, restored by the store
    return first;
}

fn main(): i32 {
    var values: u32[3] = [2, 3, 4];
    var sum: u32 = 0;
    {
        var items = ItemsMut { rest: &mut values };
        while (true) {
            if let v = items.next() { sum += v; } else { break; }
        }
    }
    return (sum + values[0]) as i32;
}
```

```crux expect-error=E0201
module borrowing::move_restore_read;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.skip(self: &mut ItemsMut) {
    self.rest = (move self.rest)[1..self.rest.len()];
}
```

Because `next` hands out a part split off the moved view, the item is no longer reachable from `self`, so the
items of different calls never overlap: several live at once. Each still borrows the array the iterator borrows
(writing `values` while one lives is `E0202`).

```crux run expect-exit=42
module borrowing::items_mut_pair;

import std::slice;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.next(self: &mut ItemsMut): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    let s = slice::split_first_mut<u32>(move self.rest);
    self.rest = move s.rest;
    return move s.first;
}

fn main(): i32 {
    var values: u32[2] = [1, 2];
    var items = ItemsMut { rest: &mut values };
    let a = items.next();
    let b = items.next(); // a is still live
    if let x = move a {
        if let y = move b {
            *x += *y + 37; // 40
            *y = 2;
        }
    }
    return (values[0] + values[1]) as i32;
}
```

That is why such a result may not be a borrow of the field: `&mut self.rest[0]` (or a shared `&self.rest[0]`,
also through `&ItemsMut`) stays reachable from `self`, so the next call could hand out the same element. With an
exclusive field, `from self.rest` through a reference takes only the moved view or a part split from it (`E0204`).

```crux expect-error=E0204
module borrowing::items_mut_reborrow;

ref struct ItemsMut {
    rest: SliceMut<u32>;
}

fn ItemsMut.next(self: &mut ItemsMut): &mut u32? from self.rest {
    if (self.rest.len() == 0) {
        return null;
    }
    return &mut self.rest[0];
}
```

A field reached through `&Window` is read-only even when it is `&mut` (`E0104`). Binding `&window` to a local,
returning `&Window` and a field of type `&Window` (including a self-referential one, `E0207`) are rejected; pass
`&window` straight to a call.

A `StringView` field carries the loans of the text it views, like a `Slice<u8>` field. Not yet: arrays of ref
structs (`E0901`).

A ref struct with a destructor uses its loans when it is dropped, so they last to the end of its scope (or to
a `return` / `break` that leaves it), not to its last use. Moving the value out ends them. The same holds for
an `if let` binding (to the end of its body), a `match` arm binding (to the end of the arm), a loop's init
binding (to the loop's exit), a `[move g]` closure capture (with the closure) and a call temporary such as
`make(&buf).len()` (to the end of the enclosing block). In a generic body a
value that may run a destructor in some instance (a `ref T` value, a ref struct over `T`) counts too:

```crux expect-error=E0202
module borrowing::dropck;

struct Buf {
    n: u32;
}

ref struct Guard {
    b: &Buf;
}

drop fn Guard(self: &mut Guard) {
    let seen = self.b.n;
}

fn main() {
    var buf = Buf { n: 1 };
    let guard = Guard { b: &buf };
    buf.n = 2; // guard's destructor still reads buf at the end of main
}
```

Moving a value while a loan on it is live is `E0202` whatever its type. In a generic body that includes a
plain `T`, since an instance may give it a destructor:

```crux expect-error=E0202
module borrowing::move_generic;

fn sink<T>(t: T) {
}

fn look<T>(r: &T): i32 {
    return 1;
}

fn d<T>(t: T): i32 {
    let r = &t;
    sink(move t); // r still reads t below
    return look(r);
}

fn main() {
}
```

### Borrowed type arguments: `<ref T>`

A plain type parameter `T` never holds a borrow: `id(&a)` with `fn id<T>(x: T): T` is `E0204`, and the message
says to declare `<ref T>`. A `ref` parameter admits references, views and ref structs. Its values live where a
ref struct may (locals, parameters, results, ref struct fields), move rather than copy (a `&mut` may hide
inside), and a result typed `T` borrows from the `T` inputs like any returned borrow:

```crux run expect-exit=42
module borrowing::ref_param;

ref struct Wrap<ref T> {
    t: T;
}

fn id<ref T>(x: T): T {
    return move x;
}

fn main(): i32 {
    let a: u32 = 40;
    var m: u32 = 1;
    let r = id(&a);
    let q = id(&mut m);
    *q += 1;
    let w = Wrap<&u32> { t: r };
    return (*w.t + m) as i32;
}
```

```crux expect-error=E0204
module borrowing::plain_param;

fn id<T>(x: T): T {
    return move x;
}

fn main(): i32 {
    let a: u32 = 3;
    let r = id(&a);
    return (*r) as i32;
}
```

`memory::replace` and `memory::swap` are `<ref T>`. Any function with a `ref` type parameter `T` and a
`d: &mut T` parameter may store the `T`s it receives into `*d`, so for a `T` that borrows each call is
checked as that store (`*dest = value`): a local `dest` takes `value`'s loans, like an assignment, while
through a parameter's reference `value` may carry only loans `*dest` already holds (`null` takes an item
out). The old value holds the loans `*dest` held:

```crux run expect-exit=42
module borrowing::replace_ref;

import std::memory;

ref struct It {
    rest: &u32;
}

ref struct Holder {
    it: It?;
}

fn Holder.take(self: &mut Holder): It? from self.it {
    let old = memory::replace(&mut self.it, null);
    return move old;
}

fn main(): i32 {
    let a: u32 = 42;
    var h = Holder { it: It { rest: &a } };
    if let it = h.take() {
        return (*it.rest) as i32;
    }
    return 1;
}
```

A local takes the new loans, so it must not outlive them:

```crux run expect-exit=42
module borrowing::swap_views;

import std::memory;

fn main(): i32 {
    let a: u32 = 30;
    let b: u32 = 12;
    var r = &a;
    var s = &b;
    memory::swap(&mut r, &mut s);
    let old = memory::replace(&mut r, &a);
    return (*r + *old) as i32;
}
```

```crux expect-error=E0204
module borrowing::replace_new_loan;

import std::memory;

ref struct It {
    rest: &u32;
}

fn main(): i32 {
    let a: u32 = 30;
    var it = It { rest: &a };
    {
        let b: u32 = 12;
        let old = memory::replace(&mut it, It { rest: &b });
    }
    return (*it.rest) as i32;
}
```

### Borrowing associated types: `ref type`

An interface's associated type is owned unless it says `ref type`. Only then may a conformance give it a
borrowed type, and a method result typed `Self.Item` must come from the loans the value already holds
(`from self.s`), never from the `&mut self` borrow itself, so items outlive the `next` call:

```crux run expect-exit=6
module borrowing::ref_type;

interface Iter {
    ref type Item;
    fn next(self: &mut Self): Self.Item?;
}

ref struct Items impl Iter {
    s: Slice<u32>;
    at: usize;
}

type Items.Item = &u32;

fn Items.next(self: &mut Items): &u32? from self.s {
    if (self.at >= self.s.len()) {
        return null;
    }
    self.at += 1;
    return &self.s[self.at - 1];
}

fn main(): i32 {
    let a: u32[3] = [1, 2, 3];
    var it = Items { s: a[0..3], at: 0 };
    var sum: u32 = 0;
    while (true) {
        if let x = it.next() {
            sum += *x;
        } else {
            break;
        }
    }
    return sum as i32;
}
```

A plain `type Item;` given `&u32` is `E0204` ("declare `ref type Item;`"), and so is a lending `next` that
returns from `self` instead of a field.

A generic body sees the same rule: `it.next()` on a `<ref I: Iter>` gives an `I.Item` that lies in the loans `it`
holds, not in the `&mut it` borrow, so it may be returned with the default `from it`. Two items alive at once stay
`E0202` there: the body does not know whether `I.Item` is `&mut` (a `next` that reborrows the same `&mut u32` twice
would alias).

```crux run expect-exit=3
module borrowing::ref_type_generic;

interface Iter {
    ref type Item;
    fn next(self: &mut Self): Self.Item?;
}

ref struct Items impl Iter {
    s: Slice<u32>;
    at: usize;
}

type Items.Item = &u32;

fn Items.next(self: &mut Items): &u32? from self.s {
    if (self.at >= self.s.len()) {
        return null;
    }
    self.at += 1;
    return &self.s[self.at - 1];
}

fn first<ref I: Iter>(var it: I): I.Item? {
    return it.next();
}

fn main(): i32 {
    let a: u32[2] = [3, 4];
    if let x = first(Items { s: a[0..2], at: 0 }) {
        let v: u32 = *x;
        return v as i32;
    }
    return 0;
}
```

An element of an array of noncopyable values is borrowed like a field: `&a[i]` is a loan on `a`, and
`&mut a[i]` an exclusive one. Moving it out (`move a[i]`) is `E0206` (chapter 11).

## Borrowed enums (`ref enum`)

A plain enum payload cannot hold a reference either (`E0204`, with the hint "declare `ref enum`"). A `ref enum`
is the tagged-union form of a ref struct: each payload may borrow, and the value keeps the loans of the variant
it holds. A `match` by value moves them into the bindings:

```crux run expect-exit=42
module borrowing::ref_enum;

ref enum Pick {
    none,
    one { r: &i32 },
}

fn pick(x: &i32, take: bool): Pick {
    if (take) {
        return Pick.one { r: x };
    }
    return Pick.none;
}

fn main(): i32 {
    var value = 42;
    let p = pick(&value, true);
    var result = 0;
    match p {
        .one { r } => { result = *r; },
        .none => {},
    }
    value = 0; // fine: `p` and `r` are not used after this
    return result + value;
}
```

All ref struct rules apply: the value lives in locals, parameters, results, ref struct fields and other
ref enum payloads only (`E0207` in a plain struct field), and writing `value` while `p` is used later is
`E0202`:

```crux expect-error=E0202
module borrowing::ref_enum_live;

ref enum Pick {
    none,
    one { r: &i32 },
}

fn main(): i32 {
    var value = 42;
    let p = Pick.one { r: &value };
    value = 0;
    match p {
        .one { r } => { return *r; },
        .none => { return 0; },
    }
}
```

`linear enum` and `linear ref enum` declare an enum that must be consumed (chapter 5): a by-value `match`
whose arms each consume their linear bindings ends it.
