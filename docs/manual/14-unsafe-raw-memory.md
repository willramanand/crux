# Unsafe and raw memory

Safe Crux never reads freed memory, misaligned addresses or bytes that are not a valid value. Code
that talks to C, hardware or an allocator needs to, so Crux has a small `unsafe` surface: raw
pointers, unchecked reads and writes, byte-level reinterpretation and uninitialized storage. Each
unsafe operation states a contract the compiler cannot check; it is allowed only inside an
`unsafe { }` block, where the programmer vouches for that contract. Everything else on this page
(making pointers, layout queries, `Plain` byte operations) is safe.

Convention: put a `// SAFETY:` comment above each `unsafe { }` block that says why its contract
holds (std does, see `std::string::utf8::view`).

## `unsafe` blocks and functions

An `unsafe fn` declares a contract the compiler cannot check; every call to it sits inside an
`unsafe { }` block, where the caller takes responsibility for that contract. A call outside one is
`E0830`. The block is an ordinary block otherwise (its own scope, no value).

```crux run expect-exit=7
module raw::unsafe_call;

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

An `unsafe interface` moves the contract to the other side: its callers trust what every
implementation returns (an `Allocator` block really is `layout.size()` bytes), so implementing it is
the unsafe act. Each conformance writes `impl unsafe I` (list or statement form), with a `///` line
saying why it keeps the contract; a plain `impl I` is `E0422`, and `impl unsafe` on a safe interface
is `E0102`. Calling the methods, and bounds such as `T: I`, stay safe.

This is the one "unsafe conformance" rule: `impl unsafe I` is how a type promises a contract the
compiler cannot check. The thread markers use it too: `impl unsafe Share` / `impl unsafe Transfer`
([chapter 15](15-interior-mutability.md)) are conformances to compiler-known unsafe interfaces, with
the same `///` invariant line.

```crux run expect-exit=3
module raw::unsafe_interface;

/// `width` is at most 4 (callers index a `[u8; 4]` with it unchecked).
unsafe interface Narrow {
    fn width(self: &Self): usize;
}

/// Unsafe impl: always 3.
struct Three impl unsafe Narrow {}

fn Three.width(self: &Self): usize {
    return 3;
}

fn count<T: Narrow>(n: &T): i32 {
    return n.width() as i32;
}

fn main(): i32 {
    let t = Three {};
    return count(&t);
}
```

## Raw pointers

Making a raw pointer is safe: `&raw place` gives a `const T*`, `&raw mut place` a `T*` (the place
must be mutable). No reference is made, so it works while the place is borrowed; a moved place is
refused like any use. A `T*` passes where a `const T*` is expected; pointers compare as addresses.

```crux run expect-exit=1
module raw::raw_address;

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
module raw::raw_value;

fn main() {
    let p = &raw 5;
}
```

Reading or writing through a pointer, `*p`, is an unsafe operation: outside an `unsafe { }` block it
is `E0830` (the pointer must be valid, aligned and point to a live value). Writing through a
`const T*` is `E0104`. `&raw *p` only computes an address and stays safe. An interface requirement
or the `fn T.m` meeting it can be an `unsafe fn` too; the two must agree on `unsafe`.

```crux run expect-exit=8
module raw::raw_deref;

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
module raw::raw_deref_safe;

fn read(p: const i32*): i32 {
    return *p;
}

fn main() {
}
```

```crux expect-error=E0104
module raw::raw_const_write;

fn clear(p: const i32*) {
    unsafe {
        *p = 0;
    }
}

fn main() {
}
```

An `unsafe fn` requirement and the `fn T.m` meeting it both say `unsafe`; calls go in `unsafe { }`, and
the method body is not an `unsafe` block itself:

```crux run expect-exit=9
module raw::unsafe_member;

interface Poke {
    unsafe fn poke(self: &Self, p: i32*);
}

struct Nine impl Poke {
}

unsafe fn Nine.poke(self: &Self, p: i32*) {
    unsafe {
        *p = 9;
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

## Pointer arithmetic and provenance

Pointer arithmetic is a method, never an operator: `p.add(n)` / `p.sub(n)` (`usize`) and
`p.offset(n)` (`isize`) move by whole elements and are unsafe (the result must stay inside one
allocation, or one past its end); `q.diff(p)` counts the elements between two pointers into one
allocation, also unsafe. The `wrapping_add` / `wrapping_sub` / `wrapping_offset` forms are safe and
return `T*?`: none when the address wraps to 0. `p.addr()` reads the address without exposing it,
`p.with_addr(a)` (safe, `T*?`) builds a pointer at address `a` that keeps `p`'s allocation, and
`p.expose_provenance()` gives the address and lets integer code reach the allocation later.
`p.cast<U>()`, `p.cast_mut()` (on `const T*`) and `p.cast_const()` (on `T*`) change only the type.

```crux run expect-exit=100
module raw::raw_walk;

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
module raw::raw_add_safe;

fn next(p: i32*): i32* {
    return p.add(1);
}

fn main() {
}
```

## Reads, writes and copies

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
module raw::raw_access;

import std::memory;

fn main(): u32 {
    var x: u32 = 40;
    let p = &raw mut x;
    var ys: u32[2] = [0, 0];
    unsafe {
        let q = memory::with_exposed_provenance<u32>(p.expose_provenance());
        q.write(q.read() + 1);
        q.write_volatile(q.read_volatile() + 1);
        memory::copy_nonoverlapping(q.cast_const(), &raw mut ys[0], 1);
    }
    return ys[0];
}
```

```crux run expect-exit=42
module raw::raw_aggregate;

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
module raw::raw_write_safe;

fn put(p: u32*) {
    p.write(1);
}

fn main() {
}
```

## Raw allocation

`import std::memory;` also adds the raw heap: the safe `memory::alloc(size, align): u8*?`
(None when the heap is out of memory or `size` passes `isize::MAX`; size 0 still gives a
unique block), `unsafe memory::free(p, size, align)` and `unsafe memory::realloc(p,
old_size, align, new_size): u8*?` (bytes up to the smaller size are kept; on None `p` stays
live). `p` must come from this trio with the same `size` and `align`. `align` is a power of
two: a constant that is not is `E0844`, a runtime one panics `P0010`. `new` uses the same
aligned runtime, so `@layout::align(64)` types heap-allocate too.

```crux run expect-exit=42
module raw::raw_alloc;

import std::memory;

fn main(): i32 {
    var spare: u8 = 0;
    let fallback = &raw mut spare;
    let p = memory::alloc(16, 64) ?? fallback;
    if (p == fallback || p.addr() % 64 != 0) {
        return 1;
    }
    unsafe {
        p.write(40);
        let q = memory::realloc(p, 16, 64, 4096) ?? fallback;
        if (q == fallback) {
            memory::free(p, 16, 64);
            return 2;
        }
        let kept = q.read();
        memory::free(q, 4096, 64);
        return (kept as i32) + 2;
    }
}
```

| Function | Safe | Result |
| --- | --- | --- |
| `memory::alloc(size, align)` | yes | `u8*?`: a block of `size` bytes aligned to `align`, None on failure |
| `memory::free(p, size, align)` | `unsafe` | frees a block from `alloc` / `realloc` |
| `memory::realloc(p, old_size, align, new_size)` | `unsafe` | `u8*?`: the moved block, None leaves `p` live |

`realloc` follows C: it may move the block, so only the returned pointer is used after success.
A growing-in-place `resize` (never moves, fails instead) is a separate, future operation.

## Allocators

Code that allocates for someone else (containers, arenas) takes an allocator instead of calling
the raw trio. `std::memory` defines the pieces:

- `Layout` = size + alignment of one request, always valid. `Layout.of<T>()` is one `T`;
  `Layout.array<T>(n) fails AllocError` checks `n * size_of<T>()` for overflow;
  `Layout.from_size_align(size, align) fails AllocError` rejects an align that is not a power
  of two and a size that, rounded up to `align`, passes `isize::MAX`. A bad request fails
  here (`AllocError.invalid_layout`), never as a wrapped size or a panic.
- `AllocError` = `out_of_memory` | `invalid_layout`.
- `unsafe interface Allocator` = `alloc(self: &Self, layout): u8* fails AllocError`, `unsafe
  free(self: &Self, block, layout)`, `unsafe realloc(self: &Self, block, old,
  new_size): u8* fails AllocError` (same alignment; on failure `block` stays live). Receivers
  are `&Self`: an allocator with state keeps it in `Cell`. All three are required until
  interface default bodies land (L7). Containers write `layout.size()` bytes into each block
  unchecked, so a conformance is `struct Mine impl unsafe Allocator` (plain `impl` = `E0422`,
  D840): it promises live, unshared blocks of at least the requested size and alignment.
- `Heap` = the system heap (zero-sized; the raw trio above).

`std::memory::testing` has two wrappers for tests. `Failing.new(inner, k)` fails request `k`
(0-based, `alloc` and `realloc` counted together) and forwards the rest; sweeping `k`
reaches every error path. `Counting.new(inner)` tracks `live_blocks()`, `live_bytes()`,
`peak_bytes()` and `allocations()`, so a test can check nothing leaked.

```crux run expect-exit=42
module raw::allocators;

import std::memory::Layout;
import std::memory::AllocError;
import std::memory::Allocator;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::memory::testing::Failing;

fn release<A: Allocator>(a: &A, block: u8*, layout: Layout) {
    unsafe {
        a.free(block, layout);
    }
}

// Two blocks; the first is freed on every exit, including when the second fails.
fn pair<A: Allocator>(a: &A): u32 fails AllocError {
    let layout = try Layout.array<u32>(8);
    let first = try a.alloc(layout);
    defer release(a, first, layout);
    let second = try a.alloc(layout);
    defer release(a, second, layout);
    return ok(40);
}

fn main(): i32 {
    var k: usize = 0;
    while (k < 2) {
        let counting = Counting.new(Failing.new(Heap {}, k));
        let failed = match pair(&counting) { ok(v) => false, err(e) => true, };
        if (!failed || counting.live_blocks() != 0) {
            return 1;
        }
        k = k + 1;
    }
    let counting = Counting.new(Heap {});
    let value = match pair(&counting) { ok(v) => v, err(e) => 0, };
    if (counting.live_blocks() != 0 || counting.peak_bytes() != 64) {
        return 2;
    }
    return (value as i32) + 2;
}
```

## Shared ownership

`std::shared::Shared<T>` is a reference-counted owner (single thread): `Shared.new(v)` moves `v`
into one heap block {strong, weak, value}; `s.clone()` adds a strong reference; the last strong
drop drops the value. `s.get()` borrows the value (`&T`, no count change, no auto-deref).
Mutation goes through a cell: `Shared<Cell<T>>`. `s.downgrade()` gives a `Weak<T>` that keeps
the block but not the value; `w.upgrade()` is a new `Shared<T>` while a strong reference lives,
else `null`. Counts change only in `clone`, `downgrade`, `upgrade` and the drops.

A cycle of `Shared` values is never freed (a safe leak); point back with `Weak` instead. A count
that would pass `usize::MAX` (only reachable by `memory::forget`-ing clones) stops the program
with `P0009` "reference count overflow"; a failed block allocation is `P0009` "allocation
failed". `T` follows the generic rules: a `<linear T>` value or a borrow cannot go in (E0126,
E0213).

```crux run expect-exit=42
module raw::shared_counts;

import std::cell::Cell;
import std::shared::Shared;

fn main(): i32 {
    let total = Shared.new(Cell.new(40));
    let alias = total.clone();
    alias.get().set(alias.get().get() + 2);
    let watch = total.downgrade();
    {
        let gone = move alias;
    }
    if (total.strong_count() != 1) {
        return 1;
    }
    let value = total.get().get();
    {
        let last = move total;
    }
    if let back = watch.upgrade() {
        return 2;
    }
    return value;
}
```

## Allocator handles: `AllocRef`

A container that keeps an allocator for its whole life stores an owned one, never a borrowed
`&A`. `std::memory::AllocRef` is that owner, erased to one type so a container has
one instance per element type whatever allocator it uses. It is itself an `Allocator`:

- `AllocRef.heap()` = the system heap. No state; each request tests one word and calls `Heap`
  directly, so an optimized Heap-only path holds no indirect call.
- `AllocRef.shared(s)` takes an `AtomicShared<A>` (`A: Allocator + Share + Transfer`, so a list
  over it may cross threads) and keeps that strong reference:
  requests go to the shared `A` through its `&Allocator` vtable. Dropping the `AllocRef` gives
  the reference back (the vtable's drop slot), so the count returns to what it was. Pass
  `s.clone()` to keep using the allocator yourself.

```crux run expect-exit=42
module raw::alloc_refs;

import std::memory::Layout;
import std::memory::AllocError;
import std::memory::Heap;
import std::memory::AllocRef;
import std::memory::testing::Counting;
import std::shared::Shared;
import std::sync::AtomicShared;

fn round_trip(a: &AllocRef): i32 fails AllocError {
    let layout = try Layout.array<u32>(4);
    let block = try a.alloc(layout);
    unsafe {
        a.free(block, layout);
    }
    return ok(1);
}

fn main(): i32 {
    let heap = AllocRef.heap();
    let counting = AtomicShared.new(Counting.new(Heap {}));
    {
        let handle = AllocRef.shared(counting.clone());
        if (counting.strong_count() != 2) {
            return 1;
        }
        let first = match round_trip(&heap) { ok(v) => v, err(e) => 0, };
        let second = match round_trip(&handle) { ok(v) => v, err(e) => 0, };
        if (first + second != 2 || counting.get().allocations() != 1) {
            return 2;
        }
    }
    if (counting.strong_count() != 1 || counting.get().live_blocks() != 0) {
        return 3;
    }
    return 42;
}
```

Under the hood an `&I` is two words, data then vtable, and the vtable ends with the type's drop
glue, size and align after the requirement slots. `AllocRef` keeps the `Shared` block pointer
plus that vtable and rebuilds the `&Allocator` per request; its one unsafe invariant is written
on the type in `stdlib/std/memory/alloc_ref.cx`.

## Views from raw parts

A view over raw memory: `Slice.from_raw_parts(p, len)` / `SliceMut.from_raw_parts_mut(p, len)`
are unsafe (p non-null, aligned, `len` initialized values in one allocation, no other access while
a `SliceMut` lives). Without an anchor the view borrows the pointer variable, so it cannot be
returned or outlive it; `from_raw_parts(anchor, p, len)` borrows `anchor` instead, which lets a
method return the view `from self`. `s.as_ptr()` / `s.as_mut_ptr()` give the data pointer back
(safe). `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor (how `slice::split_at_mut`
is written): the view holds the named `anchor`'s own loans instead of a new reborrow, so several views
cut from one anchor can all be written at once. You promise they are disjoint and that `anchor` is not
used while one lives; the checker still blocks the owner and stops a view outliving the anchor's loan. `&*p` and `&raw (*p).f` work in `unsafe` too; the reference borrows the pointer variable.

```crux run expect-exit=42
module raw::raw_view;

struct Buf {
    data: u32[4];
}

fn Buf.view(self: &mut Buf): SliceMut<u32> from self {
    let p = &raw mut self.data[0];
    unsafe {
        return SliceMut.from_raw_parts_mut(self, p, 4);
    }
}

fn main(): u32 {
    var b = Buf { data: [1, 2, 3, 4] };
    let v = b.view();
    v[3] = 36;
    var total: u32 = 0;
    unsafe {
        let p = v.as_ptr();
        let s = Slice.from_raw_parts(p, 4);
        total = s[0] + s[1] + s[2] + s[3];
    }
    return total;
}
```

```crux expect-error=E0204
module raw::raw_view_escape;

fn first(p: const u32*): Slice<u32> {
    unsafe {
        return Slice.from_raw_parts(p, 1);
    }
}

fn main() {
}
```

Text has one raw constructor: `StringView.from_utf8_unchecked(bytes)` (with `import
std::string::StringView;`) views a `Slice<u8>` as text without validating it, so it is unsafe
(`E0830` outside `unsafe { }`): the bytes must be well-formed UTF-8. `std::string::utf8::view`
is the safe form; it validates first. The view shares the bytes' storage and carries their
loans, like a `utf8::view` result: it can be bound and returned with the bytes' lifetime, and a
view of a local array cannot escape its function.

```crux run expect-exit=2
module raw::utf8_unchecked;

import std::string::StringView;

fn count(text: StringView): usize {
    return text.byte_len();
}

fn main(): usize {
    var bytes: u8[2] = [72, 105];
    let view = bytes[0..2];
    // SAFETY: "Hi" is ASCII, so the bytes are well-formed UTF-8.
    unsafe {
        return count(StringView.from_utf8_unchecked(view));
    }
}
```

## Layout queries and `static_assert`

`memory::size_of<T>()` and `memory::align_of<T>()` give a type's size and alignment as `usize`
constants (no `unsafe` needed). `memory::offset_of<T>(.field.path)` gives the byte offset of a
field, nested paths included (`.inner.length`); the path only steps through fields held by
value, so a pointer, view, enum or array on the way is E0834, like an unknown field.
`static_assert(condition, "message");` checks a constant `bool` at compile time, as a module
item or a statement (never inside an expression); a false or non-constant condition is E0835
with the message. Passing the wrong number of arguments to a builtin raises `E0127`.
For example, `static_assert(true)` lacks the message. Passing a number in place of the
message raises `E0102`. The queries work in `const` items and in array lengths inside bodies (a
struct field's array length cannot use them yet). Inside a generic function `size_of<T>()` is
a run-time value (one per instance), so it cannot feed a `static_assert` there.

```crux run expect-exit=42
module raw::layout;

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

fn main(): i64 {
    static_assert(memory::size_of<u8*>() == 8, "64-bit pointers");
    var raw: u8[HEADER_BYTES / 4] = [1, 2];
    return (bytes<Header>() + memory::size_of<u32[8]>()) as i32 + raw[1];
}
```

```crux expect-error=E0835
module raw::layout_wrong;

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
module raw::offset_wrong;

import std::memory;

struct Node {
    value: u32;
    next: Node*;
}

fn main() {
    let at = memory::offset_of<Node>(.next.value);
}
```

## Packed records

`@layout::packed` on a `struct` drops the padding: every field's alignment is capped at 1, so
the fields sit back to back (clang `__attribute__((packed))`). `@layout::packed(N)` caps it
at N instead (`#pragma pack(N)`): a field keeps `min(its alignment, N)` and the record aligns
to the largest of those. Reading or writing a packed field is ordinary code (the compiler emits
unaligned loads and stores). A reference promises its type's alignment, so `&s.f`, `&mut s.f`
or a method call that borrows `s.f` as `self` is E0833 when the field's alignment is above
the cap; copy the field out (`let v = s.f;`) or take `&raw s.f`. A field inside a packed
record (a nested struct, an array element) has the same limit. Packed fields are
cleanup-free: an `own T`, a type with `drop fn`, or a `drop fn` on the packed struct is E0833.

```crux run expect-exit=42
module raw::packed;

import std::memory;

@layout::packed
struct Wire {
    tag: u8;
    length: u32;
    id: u16;
}

@layout::packed(2)
struct Half {
    tag: u8;
    length: u32;
}

static_assert(memory::size_of<Wire>() == 7, "no padding");
static_assert(memory::offset_of<Wire>(.id) == 5, "id right after length");
static_assert(memory::size_of<Half>() == 6, "length at 2");

fn main(): i64 {
    var wire = Wire { tag: 1, length: 30, id: 9 };
    wire.length = wire.length + 2;
    let length = wire.length;
    let half = Half { tag: 0, length: 1 };
    return (length + half.length) as i32 + wire.id;
}
```

```crux expect-error=E0833
module raw::packed_borrow;

@layout::packed
struct Wire {
    tag: u8;
    length: u32;
}

fn main() {
    let wire = Wire { tag: 1, length: 30 };
    let length = &wire.length;
}
```

### Packed `c struct`

On a `c struct` the same directives follow the target's C compiler, byte for byte:
`@layout::packed` is `__attribute__((packed))` and `@layout::packed(N)` is `#pragma pack(N)`.
The rules above match C except one corner: a field `@layout::align(M)` (C `_Alignas`) inside a
`packed(N)` record. On Linux and macOS (GCC / clang) the pack caps that field at N too; on
Windows (MSVC) the field keeps M. So `@layout::packed(2) c struct S { a: u8;
@layout::align(8) b: u64; }` puts `b` at offset 2 on Linux and at 8 on Windows, exactly as the
C twin does there. A bare `@layout::packed` keeps the raise on every target. E0833 follows
the target's answer: `&s.b` is refused only where `b` sits below its alignment.

```crux run expect-exit=42
module raw::packed_c;

import std::memory;

@layout::packed(2)
c struct Header {
    tag: u8;
    length: u32;
    stamp: u64;
}

@layout::packed
c struct Record {
    kind: u8;
    @layout::align(8) value: u64;
}

static_assert(memory::size_of<Header>() == 14, "#pragma pack(2)");
static_assert(memory::offset_of<Header>(.stamp) == 6, "stamp at 6");
static_assert(memory::offset_of<Record>(.value) == 8, "the raise survives a bare packed");

fn main(): u64 {
    var header = Header { tag: 1, length: 30, stamp: 9 };
    header.stamp = header.stamp + 2;
    let record = Record { kind: 0, value: 1 };
    return header.length as u64 + header.stamp + record.value;
}
```

## Bitfields

`@layout::bits(W)` on an integer field of a `c struct` makes it a W-bit bitfield laid out the
way the target's C compiler does it. Linux and macOS (GCC / clang) keep packing bits into the
current unit of the declared type while the field fits, so differently typed bitfields share a
unit; Windows (MSVC) opens a new unit whenever the declared type's size changes and never lets
a field straddle one. `c struct S { @layout::bits(4) a: u8; @layout::bits(4) b: u32; }` is 4
bytes on Linux and 8 on Windows, exactly like its C twin there. `memory::size_of`,
`align_of` and `offset_of` of the other fields answer per target.

Bitfields read and write like other fields: a read shifts and masks the field out of its
bytes and zero- or sign-extends it to the declared type (an `i8` `bits(3)` holds -4 to 3); a
write (`=`, `+=`, an initializer) changes only the field's own bits. A value that does not fit
W bits panics P0004 at run time; a constant that does not fit is E0842 at compile time.
Initializers start from zero bytes, so the padding bits of a fresh record are zero.

A bitfield has no address: `&`, `&mut`, `&raw` (and a method call borrowing it) are E0833,
`offset_of(.flags)` is E0834; copy the field out instead. W must be 1 to the type's width
(`bool` 1), on an integer type (E0842). A bitfield record that covers every bit is `Plain`, so
`memory::bitcast` moves it to and from its integer.

A native `struct` takes `@layout::bits(W)` too and uses the same target C rule (the exact bit
layout of a native struct stays implementation-defined, so a later native rule may change it;
use a `c struct` when the bits cross an ABI). In a packed record (`@layout::packed`,
`packed(N)`) Linux and macOS never pad before a bitfield, so fields straddle units; Windows
still opens a unit per declared size, at the packed alignment. The spec's x86-64 page table
entry and Vulkan's `VkAccelerationStructureInstanceKHR` (24-bit + 8-bit fields) match their C
twins: bit places equal clang's record layout on all six target profiles, and the byte image
equals clang's on the Windows x64 host.

```crux run expect-exit=42
module raw::native_bits;

import std::memory;

struct Pixel {
    @layout::bits(5) red: u16;
    @layout::bits(6) green: u16;
    @layout::bits(5) blue: u16;
}

c struct PageEntry {
    @layout::bits(1) present: u64;
    @layout::bits(1) writable: u64;
    @layout::bits(10) flags: u64;
    @layout::bits(40) frame: u64;
    @layout::bits(12) high: u64;
}

static_assert(memory::size_of<Pixel>() == 2, "RGB565 in one u16");
static_assert(memory::size_of<PageEntry>() == 8, "x86-64 page table entry");

fn main(): i32 {
    var pixel = Pixel { red: 31, green: 0, blue: 1 };
    pixel.green = 63;
    let entry = PageEntry { present: 1, writable: 1, flags: 0, frame: 0x1234, high: 0 };
    if (memory::bitcast<u16>(pixel) != 0x0FFF || entry.frame != 0x1234) {
        return 1;
    }
    return 42;
}
```

```crux run expect-exit=42
module raw::bits;

import std::memory;

c struct Flags {
    @layout::bits(8) kind: u32;
    @layout::bits(24) length: u32;
}

c struct Mixed {
    tag: u8;
    @layout::bits(3) level: u8;
    @layout::bits(5) mode: u8;
    count: u16;
}

static_assert(memory::size_of<Flags>() == 4, "one u32 unit");
static_assert(memory::offset_of<Mixed>(.count) == 2, "after one bitfield byte");

fn main(): u32 {
    var flags = Flags { kind: 0x2A, length: 0 };
    flags.length += 7;
    let bits: u32 = memory::bitcast<u32>(flags);
    var mixed = Mixed { tag: 1, level: 7, mode: 31, count: 4 };
    mixed.level = 2; // mode keeps its bits
    if (bits != 0x72A || mixed.mode != 31 || mixed.level != 2) {
        return 1;
    }
    return flags.kind;
}
```

## GPU layouts

`@layout::gpu("std140" | "std430" | "scalar")` on a `c struct` checks that its C layout is
already valid for that shader buffer rule; it never moves a field. Each field's offset must be
a multiple of its GPU base alignment, an array's stride must equal the GPU stride (std140
rounds array and struct alignment up to 16), a vector must not straddle a 16-byte boundary
(std140 / std430), and no field may sit in the padding after a struct or array. A field mapped
to a GPU vector spells `@layout::vec` on a scalar array `T[2..4]` (`T` = `i16 u16 i32 u32 f32
i64 u64 f64`); a plain `T[N]` is always a GPU array. A `vec3` aligns to 16 bytes (4 scalars)
in std140 / std430 and to its scalar in `scalar`. Fields named with a leading `_` whose type is an unsigned integer or an array of
them (`_pad: u32[3]`) are CPU-only padding: they take bytes and have no shader member; other
`_` names (`_w: f32[4]`) are checked like any field (a shader member of unsigned-integer type
named `_x` is the sharp edge: it gets no check). A nested `c struct` must have the same size on
the CPU and the GPU. Any mismatch is E0841, which names the
field, the CPU value, the rule's value and a fix: `xs: f32[8]` in std140 is "array stride 4 on
the CPU, std140 needs 16". `bool` (1 byte in Crux, 4 in GLSL / HLSL), pointers and bitfields
are E0841 too. `hlsl_cbuffer` lands later (E0901). Pin the offsets your shader reflects with
`static_assert(memory::offset_of<..>(..) == N)`, so a shader change shows up as E0835.

```crux run expect-exit=42
module raw::gpu;

import std::memory;

@layout::gpu("std140")
c struct Light {
    @layout::vec position: f32[4];
    @layout::vec color: f32[4];
}

@layout::gpu("std140")
c struct Frame {
    @layout::vec eye: f32[3]; // vec3 at 0, a scalar may follow at 12
    time: f32;
    count: u32;
    _pad: u32[3];
    lights: Light[2]; // struct array: base alignment 16, stride 32
}

@layout::gpu("scalar")
c struct Vertex {
    weight: f32;
    @layout::vec normal: f32[3]; // scalar layout: vec3 aligns to 4
}

static_assert(memory::offset_of<Frame>(.time) == 12, "shares the vec3's 16 bytes");
static_assert(memory::offset_of<Frame>(.lights) == 32, "after the padding");
static_assert(memory::offset_of<Vertex>(.normal) == 4, "scalar vec3");

fn main(): i32 {
    let frame = Frame {
        eye: [0.0, 1.0, 2.0],
        time: 0.5,
        count: 2,
        _pad: [0, 0, 0],
        lights: [
            Light { position: [0.0, 0.0, 0.0, 1.0], color: [1.0, 1.0, 1.0, 1.0] },
            Light { position: [1.0, 0.0, 0.0, 1.0], color: [1.0, 0.0, 0.0, 1.0] },
        ],
    };
    if (memory::size_of<Frame>() != 96 || frame.count != 2) {
        return 1;
    }
    return 42;
}
```

## `Plain` types and byte operations

A type is `Plain` when every bit pattern is a valid value: integers, floats, sized arrays of
Plain, and structs whose fields are all Plain with no padding bytes and no destructor. The
compiler infers it; declaring `impl Plain` is E0832. `bool`, `char`, enums, pointers, references, owners,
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

C out-structs often have padding or nullable pointers, so they are not Plain. For those,
`memory::c_zeroed<T>()` gives an all-zero `T` whenever zero bytes are a valid value: numbers,
bool / char, nullable pointers (`T*?`), c enums, c unions and records of them, padding
anywhere. A non-null pointer, reference or native enum field is E0832 (it names the field).

```crux run expect-exit=42
module raw::plain_bytes;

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
    let n = load<u32>(raw[0..6], 2);
    let empty = memory::zeroed<Pixel>();
    if (n != 7 || empty.a != 0 || px.a != 42) {
        return 1;
    }
    return 42;
}
```

```crux expect-error=E0832
module raw::plain_padding;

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

## `Uninit<T>`: memory before its value

`memory::Uninit<T>` is a slot with the size and alignment of `T` that holds no value yet.
`Uninit<T>.new()` stores nothing; `write(v)` stores a value without dropping the old
contents; `as_ptr()` / `as_mut_ptr()` point at the contents (out-parameters, element-by-
element array init); `assume_init()` takes the value out and needs `unsafe { }` (E0830):
the contents must be fully written first. An `Uninit` is never dropped, so a value written
into it only runs its destructor after `assume_init` takes it out. The contents are
private (E0111); a `<linear T>` value needs `unsafe { }` to `write`.

```crux run expect-exit=42
module raw::uninit_fill;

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
module raw::uninit_read;

import std::memory;

fn main() {
    var slot = memory::Uninit<u32>.new();
    let v = slot.assume_init();
}
```

## Unsafe checks

Unsafe checks catch some broken contracts at run time. `cruxc build|run --unsafe-checks=on|off`
(default `on`, `off` with `--release`; see [the toolchain](02-toolchain.md)) inserts a check before
each operation in the table below. A failure stops the program with `P0008` and the check name
and location. The `_unaligned` forms and `&raw *p` are never alignment-checked, `wrapping_add` /
`wrapping_sub` / `wrapping_offset` are never overflow-checked, and a maker into `T*?` gives `null`
at address 0 instead. Other undefined behavior (use after free, out-of-allocation offsets,
uninitialized reads) is not checked; see the debug sanitizers.

Checked contracts (`P0008: unsafe precondition violated: <check>`):

| Check | Operations | Fires when |
|---|---|---|
| `alignment` | `*p`, `read` / `write`, volatile forms, `drop_in_place`, `memory::copy*`, `memory::set_bytes`, `from_raw_parts` | the address is not a multiple of the pointee's `align_of` |
| `zero address` | `memory::with_exposed_provenance` / `without_provenance` / `transmute` into a `T*`, `from_raw_parts` | the pointer would be address 0 (a `T*` is never null) |
| `address overflow` | `add` / `sub` / `offset`, `memory::copy*` / `memory::set_bytes` count | the result passes either end of the address space, or moves (or copies / fills) more than `isize::MAX` bytes |
| `overlap` | `memory::copy_nonoverlapping` | the source and destination regions overlap |
| `slice length` | `Slice.from_raw_parts` / `SliceMut.from_raw_parts_mut` | `len * size_of<T>()` exceeds `isize::MAX` bytes |

```crux run expect-panic="unsafe precondition violated: alignment"
module raw::raw_misaligned;

fn main(): u32 {
    var xs: u32[2] = [0, 0];
    let base = &raw mut xs[0];
    unsafe {
        let odd = base.cast<u8>().add(1).cast<u32>();
        return odd.read();
    }
}
```

```crux run expect-panic="unsafe precondition violated: overlap"
module raw::raw_overlap;
import std::memory;

fn main(): u32 {
    var xs: u32[4] = [1, 2, 3, 4];
    let base = &raw mut xs[0];
    unsafe {
        // Copies 2 elements from xs[0..2] to xs[1..3]: the regions share xs[1].
        memory::copy_nonoverlapping(base.cast_const(), base.add(1), 2);
    }
    return xs[1];
}
```

## Diagnostics

| Code | Meaning |
|---|---|
| `E0830` | unsafe operation (unsafe call, `*p`, pointer method, `transmute`, `assume_init`, raw view) outside `unsafe { }` |
| `E0831` | `bitcast` / `transmute` sizes differ or are unknown |
| `E0832` | byte operation or `T: Plain` bound on a non-`Plain` type |
| `E0833` | reference to a packed field below its type's alignment, or a packed field that needs cleanup |
| `E0834` | `offset_of` path names an unknown field or steps through a pointer, view, enum or array |
| `E0835` | `static_assert` failed or its condition is not a constant |
| `E0836` | `&raw` operand is not a place |
| `E0842` | `@layout::bits(W)` on a non-integer field, or W is 0 or wider than the type |
| `P0008` | run-time unsafe precondition check failed (table above) |

The full code list is the [code index](13-diagnostics.md#code-index).

Not yet: layout queries in struct field and signature array lengths, `bitcast` inside generic
bodies (`E0831`: sizes unknown there), inline `asm`.
