# Structs and methods

A Crux struct is a plain value type, like a C struct: named fields, no hidden header, no inheritance. Methods
are ordinary functions whose first parameter is the receiver, declared with `fn Type.name`.

## Declaring and initializing

```crux run expect-exit=41
module structs::basics;

struct Position {
    x: i32;
    y: i32;
}

struct Player {
    position: Position;
    health: u8;
}

fn new_player(): Player {
    return { position: { x: 20, y: 21 }, health: 100 };
}

fn main(): i32 {
    var player = new_player();
    let saved = player;
    player.position.x += 1;
    return saved.position.x + saved.position.y;
}
```

- Fields end with `;` and always carry a type.
- `{ field: value, ... }` is a *contextual initializer*: its type comes from what is expected (the declared
  type, the return type, the enclosing field). The compiler never guesses a struct from the field names.
- `Player { ... }` names the type explicitly, for places with no expected type: `let p = Player { ... };`.
- Every field must be given exactly once. There is no zero initialization and no partially built value.
- `let saved = player;` copies here, because every field of `Player` is a copyable scalar. Structs that own
  resources move instead (chapter 5).

A missing field is an error (`E0103`); a field given twice is `E0101`:

```crux expect-error=E0103
module structs::missing;

struct Size {
    width: i32;
    height: i32;
}

fn main(): i32 {
    let size: Size = { width: 3 };
    return size.width;
}
```

## Methods

```crux run expect-exit=11
module structs::methods;

struct Counter {
    value: i32;
    step: i32;
}

fn Counter.create(step: i32): Counter {
    return { value: 0, step: step };
}

fn Counter.advance(self: &mut Counter) {
    self.value += self.step;
}

fn Counter.current(self: &Counter): i32 {
    return self.value;
}

fn main(): i32 {
    var counter = Counter.create(5);
    counter.advance();
    counter.advance();
    let other = Counter { value: 1, step: 2 };
    return counter.current() + other.value;
}
```

- `fn Counter.create(...)` has no `self`: it is a factory, called as `Counter.create(5)`. There are no
  constructors, overloads or implicit conversions; a factory is an ordinary function that returns the value.
- The receiver's type says how the method sees the value: `self: &Counter` reads it, `self: &mut Counter`
  may change it, `self: Counter` takes a copy (or the value itself, for move types).
- `counter.advance()` borrows `counter` automatically to match the receiver. Other arguments that are
  references need an explicit `&` or `&mut` (chapter 6).
- Method names are unique per type; there is no overloading.

A `&mut` receiver needs a mutable place, so calling `advance` on a `let` binding is an error:

```crux expect-error=E0104
module structs::receiver;

struct Counter {
    value: i32;
}

fn Counter.advance(self: &mut Counter) {
    self.value += 1;
}

fn main(): i32 {
    let counter: Counter = { value: 1 };
    counter.advance();
    return counter.value;
}
```

## Visibility

Structs, fields and methods are private to their module unless marked `pub`, and `pub struct` does not make
its fields public. Outside the module, a struct with a private field can only be built by a factory in its
own module:

```crux file=shapes/circle.cx
module shapes::circle;

pub struct Circle {
    pub radius: i32;
    id: i32;
}

pub fn Circle.create(radius: i32): Circle {
    return { radius: radius, id: 7 };
}

pub fn Circle.diameter(self: &Circle): i32 {
    return self.radius * 2;
}
```

```crux run expect-exit=10 file=main.cx
module structs::visibility;

import shapes::circle;

fn main(): i32 {
    let ring = circle::Circle.create(5);
    return ring.diameter();
}
```

Not yet: `=> expression` bodies for short methods (spec §4; ROADMAP R4). Not yet: interfaces (spec §11;
ROADMAP R4).

## Generics

Functions, structs, enums and `type` aliases take generic parameters after their name: type
parameters with optional `+`-joined interface bounds, and `const` parameters with an integer type.
Type arguments follow a type name (`Pair<u8, i32>`, `Mat<3, -4>`: a type, or an integer / char
literal for a `const` parameter). In an expression, `name<...>` reads as type arguments only when
the matching `>` is followed by `(`, `.`, `::` or `{` (`size_of<i32>()`); otherwise `<` is a
comparison.

Each argument set of a generic struct or enum is its own type (`Pair<u8, u16>`). A method
`fn Pair.make(..)` takes the struct's parameters; `Self` in its signature and body is
`Pair<A, B>`, and a call names the instance on the type (`Pair<u8, u16>.make(..)`) or through a
generic alias (`Twin<u8>.make(..)`).

```crux run expect-exit=7
module structs::generic_pair;

struct Pair<A, B> {
    first: A;
    second: B;
}

type Twin<T> = Pair<T, T>;

fn Pair.make(first: A, second: B): Self {
    return Self { first: move first, second: move second };
}

fn main(): i32 {
    let p = Pair<u8, u16>.make(1, 2);
    let t = Twin<i32>.make(3, 4);
    return (p.first as i32) + t.second - (p.second as i32) + 4;
}
```

An instance nests at most 256 levels of generic type arguments: a generic fn or destructor that
instantiates itself with ever larger arguments (`f<T>` calling `f<Holder<T>>`) stops with `E0002`.

A literal or variant payload that names the template bare (`Pair { .. }`, `Opt.some { .. }`)
with no expected instance infers the arguments from its field values, like a generic call
infers from its arguments (`2` alone is `i32`); a parameter no field determines is `E0102`.

A `const N: usize` parameter (any integer type) on a struct or enum takes an integer literal,
optionally negative, range-checked against its type, or an enclosing const parameter
(`Buf<T, N>` inside a template's own fields). It sizes array fields (`T[N]`), and each value is
its own instance with its own layout: `Buf<u8, 4>` and `Buf<u8, 5>` are different types. A type
where a constant belongs (or the reverse) is `E0102`.

```crux run expect-exit=26
module structs::generic_const;

import std::memory;

struct Buf<T, const N: usize> {
    items: T[N];
    used: usize;
}

struct Pair<A, B> {
    first: A;
    second: B;
}

fn main(): i32 {
    let b = Buf<u8, 4> { items: [1, 2, 3, 4], used: 2 };
    let p = Pair { first: 3 as u8, second: 5 };
    let size = memory::size_of<Buf<u8, 9>>() as i32;
    return (b.items[3] as i32) + (p.first as i32) + p.second + size - 10;
}
```

Not yet: `const` parameters on generic aliases and functions, and methods / impls /
destructors on a type with `const` parameters (`E0901`); inference of `const` arguments from
field values.

## `unsafe` blocks

An `unsafe fn` declares a contract the compiler cannot check; every call to it sits inside an
`unsafe { }` block, where the caller takes responsibility for that contract. A call outside one is
`E0830`. The block is an ordinary block otherwise (its own scope, no value).

```crux run expect-exit=7
module structs::unsafe_call;

unsafe fn trusted(): i32 {
    return 7;
}

fn main(): i32 {
    var value = 0;
    unsafe {
        value = trusted();
    }
    return value;
}
```

Making a raw pointer is safe: `&raw place` gives a `const T*`, `&raw mut place` a `T*` (the place
must be mutable). No reference is made, so it works while the place is borrowed; a moved place is
refused like any use. A `T*` passes where a `const T*` is expected; pointers compare as addresses.

```crux run expect-exit=1
module structs::raw_address;

fn main(): i32 {
    var x: i32 = 5;
    let view = &mut x;
    let p = &raw mut x;
    let q: const i32* = &raw x;
    *view = 6;
    let widened: const i32* = p;
    if (q == widened) {
        return 1;
    }
    return 0;
}
```

The operand must be a place (a variable, field, element or `*reference`), else `E0836`:

```crux expect-error=E0836
module structs::raw_value;

fn main() {
    let p = &raw 5;
}
```

Reading or writing through a pointer, `*p`, is an unsafe operation: outside an `unsafe { }` block it
is `E0830` (the pointer must be valid, aligned and point to a live value). Writing through a
`const T*` is `E0104`. `&raw *p` only computes an address and stays safe. An interface or impl
method can be an `unsafe fn` too; the impl must match the requirement's `unsafe`.

```crux run expect-exit=8
module structs::raw_deref;

fn bump(p: i32*) {
    unsafe {
        *p = *p + 1;
    }
}

fn main(): i32 {
    var x: i32 = 7;
    bump(&raw mut x);
    return x;
}
```

```crux expect-error=E0830
module structs::raw_deref_safe;

fn read(p: const i32*): i32 {
    return *p;
}

fn main() {
}
```

```crux expect-error=E0104
module structs::raw_const_write;

fn clear(p: const i32*) {
    unsafe {
        *p = 0;
    }
}

fn main() {
}
```

Pointer arithmetic is a method, never an operator: `p.add(n)` / `p.sub(n)` (`usize`) and
`p.offset(n)` (`isize`) move by whole elements and are unsafe (the result must stay inside one
allocation, or one past its end); `q.diff(p)` counts the elements between two pointers into one
allocation, also unsafe. The `wrapping_add` / `wrapping_sub` / `wrapping_offset` forms are safe and
return `T*?`: none when the address wraps to 0. `p.addr()` reads the address without exposing it,
`p.with_addr(a)` (safe, `T*?`) builds a pointer at address `a` that keeps `p`'s allocation, and
`p.expose_provenance()` gives the address and lets integer code reach the allocation later.
`p.cast<U>()`, `p.cast_mut()` (on `const T*`) and `p.cast_const()` (on `T*`) change only the type.

```crux run expect-exit=100
module structs::raw_walk;

fn sum(first: const i32*, count: usize): i32 {
    var total: i32 = 0;
    var i: usize = 0;
    while (i < count) {
        unsafe {
            total = total + *(first.add(i));
        }
        i = i + 1;
    }
    return total;
}

fn main(): i32 {
    let values: i32[4] = [10, 20, 30, 40];
    return sum(&raw values[0], 4);
}
```

```crux expect-error=E0830
module structs::raw_add_safe;

fn next(p: i32*): i32* {
    return p.add(1);
}

fn main() {
}
```

An `unsafe fn` requirement and its impl method both say `unsafe`; calls go in `unsafe { }`, and
the method body is not an `unsafe` block itself:

```crux run expect-exit=9
module structs::unsafe_member;

interface Poke {
    unsafe fn poke(self: &Self, p: i32*);
}

struct Nine {
}

impl Poke for Nine {
    unsafe fn poke(self: &Self, p: i32*) {
        unsafe {
            *p = 9;
        }
    }
}

fn main(): i32 {
    var x: i32 = 0;
    let n = Nine {};
    unsafe {
        n.poke(&raw mut x);
    }
    return x;
}
```

Reads and writes by method are unsafe: `p.read()` / `p.write(v)` (the old value is not
dropped), `read_unaligned` / `write_unaligned` (any address), `read_volatile` / `write_volatile`
(one access each, never merged or removed) and `p.drop_in_place()` (runs the pointee's
destructor). `import std::memory;` adds `memory::copy(src, dst, count)` (memmove),
`memory::copy_nonoverlapping` (memcpy), `memory::set_bytes(dst, byte, count)`,
`memory::with_exposed_provenance<T>(address)` (integer to pointer, for exposed allocations and
device memory), `memory::without_provenance<T>(address)` (a sentinel pointer that never reads
or writes) and the safe `memory::forget(move v)` (ends a value without its destructor).
Reads and writes take any sized pointee: a struct, enum, array or owner is copied bitwise, so
after `let v = p.read();` of an owner the program must end one of the two copies (`p.write`
over it, or `memory::forget`), and `p.write(v)` never drops what it overwrites.

```crux run expect-exit=42
module structs::raw_access;

import std::memory;

fn main(): i32 {
    var x: u32 = 40;
    let p = &raw mut x;
    var ys: u32[2] = [0, 0];
    unsafe {
        let q = memory::with_exposed_provenance<u32>(p.expose_provenance());
        q.write(q.read() + 1);
        q.write_volatile(q.read_volatile() + 1);
        memory::copy_nonoverlapping(q.cast_const(), &raw mut ys[0], 1);
    }
    return ys[0] as i32;
}
```

Unsafe checks catch some broken contracts at run time. `cruxc build|run --unsafe-checks=on|off`
(default `on`, `off` with `--release`) checks, before each access through a raw pointer (`*p`,
`read` / `write`, the volatile forms, `drop_in_place`, `memory::copy*`, `memory::set_bytes`,
`from_raw_parts`), that the address is aligned for the pointee, and that
`memory::with_exposed_provenance` / `without_provenance` / `transmute` into a `T*` do not make
address 0. It also checks that `add` / `sub` / `offset` do not move the address past either end
of the address space (or by more than `isize::MAX` bytes), that `memory::copy_nonoverlapping`
regions do not overlap, and that `from_raw_parts` gets a non-null pointer and a length of at most
`isize::MAX` bytes. A failure stops the program with `P0008: unsafe precondition violated:` and
the check (`alignment`, `zero address`, `address overflow`, `overlap`, `slice length`) and its
location. The `_unaligned` forms and `&raw *p` are never alignment-checked, `wrapping_add` /
`wrapping_sub` / `wrapping_offset` are never overflow-checked, and a maker into `T*?` gives `null`
at address 0 instead. Other undefined behavior (use after free, out-of-allocation offsets,
uninitialized reads) is not checked; see the debug sanitizers.

```crux run expect-panic="unsafe precondition violated: alignment"
module structs::raw_misaligned;

fn main(): i32 {
    var xs: u32[2] = [0, 0];
    let base = &raw mut xs[0];
    unsafe {
        let odd = base.cast<u8>().add(1).cast<u32>();
        return odd.read() as i32;
    }
}
```

```crux run expect-panic="unsafe precondition violated: overlap"
module structs::raw_overlap;
import std::memory;

fn main(): i32 {
    var xs: u32[4] = [1, 2, 3, 4];
    let base = &raw mut xs[0];
    unsafe {
        // Copies 2 elements from xs[0..2] to xs[1..3]: the regions share xs[1].
        memory::copy_nonoverlapping(base.cast_const(), base.add(1), 2);
    }
    return xs[1] as i32;
}
```

```crux run expect-exit=42
module structs::raw_aggregate;

struct Pair {
    a: u32;
    b: u32;
}

struct Item {
    value: i32;
}

fn main(): i32 {
    var pair = Pair { a: 1, b: 2 };
    var item = new Item { value: 30 };
    let p = &raw mut pair;
    let q = &raw mut item;
    var total: i32 = 0;
    unsafe {
        p.write(Pair { a: p.read().b, b: 10 });
        let old = q.read();
        q.write(new Item { value: old.value });
    }
    total = (pair.a + pair.b) as i32 + item.value;
    return total;
}
```

```crux expect-error=E0830
module structs::raw_write_safe;

fn put(p: u32*) {
    p.write(1);
}

fn main() {
}
```

A view over raw memory: `Slice.from_raw_parts(p, len)` / `SliceMut.from_raw_parts_mut(p, len)`
are unsafe (p non-null, aligned, `len` initialized values in one allocation, no other access while
a `SliceMut` lives). Without an anchor the view borrows the pointer variable, so it cannot be
returned or outlive it; `from_raw_parts(anchor, p, len)` borrows `anchor` instead, which lets a
method return the view `from self`. `s.as_ptr()` / `s.as_mut_ptr()` give the data pointer back
(safe). `&*p` and `&raw (*p).f` work in `unsafe` too; the reference borrows the pointer variable.

```crux run expect-exit=42
module structs::raw_view;

struct Buf {
    data: u32[4];
}

fn Buf.view(self: &mut Buf): SliceMut<u32> from self {
    let p = &raw mut self.data[0];
    unsafe {
        return SliceMut.from_raw_parts_mut(self, p, 4);
    }
}

fn main(): i32 {
    var b = Buf { data: [1, 2, 3, 4] };
    let v = b.view();
    v[3] = 36;
    var total: u32 = 0;
    unsafe {
        let p = v.as_ptr();
        let s = Slice.from_raw_parts(p, 4);
        total = s[0] + s[1] + s[2] + s[3];
    }
    return total as i32;
}
```

```crux expect-error=E0204
module structs::raw_view_escape;

fn first(p: const u32*): Slice<u32> {
    unsafe {
        return Slice.from_raw_parts(p, 1);
    }
}

fn main() {
}
```

### Layout queries and `static_assert`

`memory::size_of<T>()` and `memory::align_of<T>()` give a type's size and alignment as `usize`
constants (no `unsafe` needed). `memory::offset_of<T>(.field.path)` gives the byte offset of a
field, nested paths included (`.inner.length`); the path only steps through fields held by
value, so a pointer, view, enum or array on the way is E0834, like an unknown field.
`static_assert(condition, "message");` checks a constant `bool` at compile time, as a module
item or a statement (never inside an expression); a false or non-constant condition is E0835
with the message. The queries work in `const` items and in array lengths inside bodies (a
struct field's array length cannot use them yet). Inside a generic function `size_of<T>()` is
a run-time value (one per instance), so it cannot feed a `static_assert` there.

```crux run expect-exit=42
module structs::layout;

import std::memory;

struct Header {
    tag: u8;
    length: u32;
}

static_assert(memory::size_of<Header>() == 8, "Header is the on-disk layout");
static_assert(memory::align_of<Header>() == 4, "Header aligns to u32");
static_assert(memory::offset_of<Header>(.length) == 4, "length after padding");

const HEADER_BYTES: usize = memory::size_of<Header>();

fn bytes<T>(): usize {
    return memory::size_of<T>();
}

fn main(): i32 {
    static_assert(memory::size_of<u8*>() == 8, "64-bit pointers");
    var raw: u8[HEADER_BYTES / 4] = [1, 2];
    return (bytes<Header>() + memory::size_of<u32[8]>()) as i32 + raw[1] as i32;
}
```

```crux expect-error=E0835
module structs::layout_wrong;

import std::memory;

struct Header {
    tag: u8;
    length: u32;
}

static_assert(memory::size_of<Header>() == 5, "Header is packed");

fn main() {
}
```

```crux expect-error=E0834
module structs::offset_wrong;

import std::memory;

struct Node {
    value: u32;
    next: Node*;
}

fn main() {
    let at = memory::offset_of<Node>(.next.value);
}
```

### `Plain` types and byte operations

A type is `Plain` when every bit pattern is a valid value: integers, floats, sized arrays of
Plain, and structs whose fields are all Plain with no padding bytes and no destructor. The
compiler infers it; `impl Plain` is E0832. `bool`, `char`, enums, pointers, references, owners,
optionals and views are not Plain. Plain types get safe byte-level operations from
`std::memory`:

- `bitcast<U>(v)` rereads `v`'s bytes as `U` (both Plain, same size);
- `bytes_of(&v)` / `bytes_of_mut(&mut v)` view `v` as `Slice<u8>` / `SliceMut<u8>` (the view
  borrows `v`);
- `zeroed<T>()` is an all-zero `T`;
- `read_from<T>(bytes, offset)` copies a `T` out of a byte view at any offset, bounds-checked
  (past the end panics P0006).

A byte operation on a non-Plain type is E0832; a size mismatch is E0831. `transmute<U>(v)` is
the unchecked form for any equal-sized types and needs `unsafe { }` (E0830). A generic
parameter bounded `T: Plain` works with `zeroed`, `bytes_of` and `read_from`; each instance
checks the bound (E0832).

```crux run expect-exit=42
module structs::plain_bytes;

import std::memory;

struct Pixel {
    r: u8;
    g: u8;
    b: u8;
    a: u8;
}

fn load<T: Plain>(bytes: Slice<u8>, at: usize): T {
    return memory::read_from<T>(bytes, at);
}

fn main(): i32 {
    let word: u32 = 0x2a000000;
    let px = memory::bitcast<Pixel>(word);
    let raw: u8[6] = [0, 0, 7, 0, 0, 0];
    let n = load<u32>(raw.slice(0, 6), 2);
    let empty = memory::zeroed<Pixel>();
    if (n != 7 || empty.a != 0 || px.a != 42) {
        return 1;
    }
    return 42;
}
```

```crux expect-error=E0832
module structs::plain_padding;

import std::memory;

struct Padded {
    tag: u8;
    value: u32;
}

fn main() {
    let p = Padded { tag: 1, value: 2 };
    let bytes = memory::bytes_of(&p);
}
```

### `Uninit<T>`: memory before its value

`memory::Uninit<T>` is a slot with the size and alignment of `T` that holds no value yet.
`Uninit<T>.new()` stores nothing; `write(v)` stores a value without dropping the old
contents; `as_ptr()` / `as_mut_ptr()` point at the contents (out-parameters, element-by-
element array init); `assume_init()` takes the value out and needs `unsafe { }` (E0830):
the contents must be fully written first. An `Uninit` is never dropped, so a value written
into it only runs its destructor after `assume_init` takes it out. The contents are
private (E0111); a `T: Linear` value needs `unsafe { }` to `write`.

```crux run expect-exit=42
module structs::uninit_fill;

import std::memory;

fn fill(out: u32*, n: u32): i32 {
    unsafe {
        out.write(n);
    }
    return 0;
}

fn main(): i32 {
    var table = memory::Uninit<u32[8]>.new();
    var i: usize = 0;
    while (i < 8) {
        let p = table.as_mut_ptr();
        unsafe {
            p.cast<u32>().add(i).write(i as u32 * 6);
        }
        i = i + 1;
    }
    var slot = memory::Uninit<u32>.new();
    var got: u32 = 0;
    unsafe {
        if (fill(slot.as_mut_ptr(), 1) != 0) {
            return 1;
        }
        got = slot.assume_init();
        let values = table.assume_init();
        got = got + values[7];
    }
    return got as i32 - 1;
}
```

```crux expect-error=E0830
module structs::uninit_read;

import std::memory;

fn main() {
    var slot = memory::Uninit<u32>.new();
    let v = slot.assume_init();
}
```

Not yet: layout queries in struct field and signature array lengths, `bitcast` inside generic
bodies (E0831: sizes unknown there), and the manual's own unsafe chapter (ROADMAP H2).
