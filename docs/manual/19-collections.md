# Collections: `ArrayList`

`std::collection` holds the owned containers. This chapter covers `ArrayList<T>`, the growable contiguous
list; owned text (`std::string::String`, a list of bytes that stays UTF-8) is in [chapter 3](03-types.md#owned-text-string).
A list owns its elements and its heap block, keeps the allocator that made the block as an `AllocRef`
([chapter 14](14-unsafe-raw-memory.md)), and frees both when it goes out of scope. A list writes into
its block without checking what the allocator returned, which is why your own allocator is
`impl unsafe Allocator` (`Allocator` is an `unsafe interface`, [chapter 14](14-unsafe-raw-memory.md#allocators)).

| Job | `ArrayList<T>` |
|---|---|
| make one | `ArrayList<T>.new()` (global heap), `ArrayList<T>.using(alloc)` (any `AllocRef`) |
| size | `len()`, `capacity()`, `is_empty()`, `allocator()` |
| add | `push(v)`, `try_push(v)`, `push_within_capacity(v)`, `insert(i, v)`, `try_insert(i, v)` |
| make room | `reserve(n)`, `try_reserve(n)`, `shrink_to_fit()` |
| take out | `pop(): T?`, `remove(i): T`, `swap_remove(i): T`, `truncate(n)`, `clear()` |
| read / write | `list[i]`, `list[i] = v`, `&mut list[i]` (bounds-checked, `P0006`) |
| views, bulk | `list.as_slice()`, `list.as_mut_slice()` (any `T`), `extend_from_slice(&mut list, view)` (`T: Copy`) |
| compare | `a == b`, `a != b` (`T: ops::Eq`) |

The operations that grow the block come in pairs: the plain form stops the program when the allocator
fails, the `try_` form returns the `AllocError` and leaves the list as it was ([When allocation
fails](#when-allocation-fails)). Nothing is allocated until the first push, and a zero-sized `T` never
allocates at all.

## Growing, indexing, popping

`std::collection::ArrayList<T>` is a contiguous list that grows. It owns its elements and keeps its
allocator as an `AllocRef` (chapter 14): `ArrayList.new()` uses the system heap,
`ArrayList.using(a)` any allocator. Nothing is allocated until the first push.

- `push(v)` grows the block when full; allocation failure stops the program (`P0009`).
  `try_push(v)` returns the `AllocError` instead (the list is unchanged, `v` is dropped).
  `push_within_capacity(v)` never allocates: on a full list it stops the program.
- `reserve(n)` / `try_reserve(n)` make room for `n` more, so a loop of pushes after it allocates
  nothing. `pop()` gives the last element back, or `null`.
- `list[i]` / `list[i] = v` / `&mut list[i]` are bounds-checked (`P0006`). `list.as_slice()` /
  `list.as_mut_slice()` give a view of all of them, for any element type.
- A view or element borrow borrows the list, so a push while one lives is `E0202` (the push may
  move the block).
- Dropping the list drops each element once, first to last, then frees the block. A zero-sized
  `T` never allocates.

```crux run expect-exit=42
module arrays::lists;

import std::collection;
import std::collection::ArrayList;

fn total(s: Slice<i32>): i32 {
    var t: i32 = 0;
    var i: usize = 0;
    while (i < s.len()) {
        t = t + s[i];
        i = i + 1;
    }
    return t;
}

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    xs.reserve(8);
    var i: i32 = 1;
    while (i <= 8) {
        xs.push(i);
        i = i + 1;
    }
    xs[0] = 10;
    let last = xs.pop() ?? 0;
    if (xs.len() != 7 || last != 8) {
        return 1;
    }
    return total(xs.as_slice()) + 5;
}
```

## Changing the middle


- `insert(i, v)` shifts the elements from `i` on one place right (`i <= len()`); `try_insert`
  returns the `AllocError` instead of stopping the program.
- `remove(i)` gives the element at `i` back and shifts the rest left (order kept, O(len));
  `swap_remove(i)` moves the last element into the hole instead (O(1), order not kept). An index
  past the end stops the program (`P0009`).
- `truncate(n)` drops every element from `n` on, first to last; `clear()` drops them all. Both keep
  the capacity; `shrink_to_fit()` then gives the unused part back (an empty list frees its block).
- For `Copy` elements, `collection::extend_from_slice(&mut list, view)` appends a copy of a whole
  view with one copy (`try_extend_from_slice` too). `a == b` compares two lists element by element
  when the element type is `ops::Eq` (a list of such lists too).

```crux run expect-exit=42
module arrays::edits;

import std::collection;
import std::collection::ArrayList;

fn main(): i32 {
    var xs = ArrayList<i32>.new();
    let start: i32[4] = [1, 2, 4, 5];
    collection::extend_from_slice(&mut xs, &start);
    xs.insert(2, 3);
    let first = xs.remove(0);
    let moved = xs.swap_remove(0);
    xs.truncate(2);
    xs.shrink_to_fit();
    var want = ArrayList<i32>.new();
    want.push(5);
    want.push(3);
    if (xs != want || xs.capacity() != 2) {
        return 1;
    }
    return first + moved * 10 + 21;
}
```

## Elements that own things

The element type can be any type, owners included. The list moves a value in on `push` and hands it
back on `pop` / `remove`; indexing borrows. Dropping the list drops each element once, first to last,
and then frees the block, so a list of `String`s or a list of lists needs no cleanup code:

```crux run expect-exit=42
module collections::owners;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::shared::Shared;
import std::sync::AtomicShared;
import std::string::String;

fn main(): i32 {
    let counting = AtomicShared.new(Counting.new(Heap {}));
    {
        var names = ArrayList<String>.using(AllocRef.shared(counting.clone()));
        names.push(String.from("alpha"));
        names.push(String.from("be"));
        names.push(String.from("gamma"));
        names[1].push('t');          // `list[i]` borrows the element mutably
        names[1].push('a');
        let last = names.pop() ?? String.new();   // moved out; the caller owns it now
        if (last != "gamma" || names.len() != 2 || names[1] != "beta") {
            return 1;
        }
        var grid = ArrayList<ArrayList<i32>>.new();
        var row = ArrayList<i32>.new();
        row.push(7);
        grid.push(move row);
        if (grid[0][0] != 7) {
            return 2;
        }
    }
    if (counting.get().live_blocks() != 0) {   // every block the strings used was freed
        return 3;
    }
    return 42;
}
```

## When allocation fails

`push`, `insert`, `reserve` and `extend_from_slice` allocate. When the allocator cannot give the block
the program stops with `P0009` "ArrayList: allocation failed". A program that has to survive that (a
server, a game with a memory budget) calls the `try_` twin: it returns `fails AllocError`, the list is
unchanged, and the value that did not fit is dropped.

`push_within_capacity(v)` never allocates: on a full list it stops the program, the way an assert would.
`reserve(n)` first, then pushes, is the way to know a loop cannot fail half way:

```crux run expect-exit=42
module collections::failing;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Failing;
import std::shared::Shared;
import std::sync::AtomicShared;

fn main(): i32 {
    // `Failing` makes allocation request 0 fail, like an out-of-memory machine.
    let broken = AtomicShared.new(Failing.new(Heap {}, 0));
    var xs = ArrayList<i32>.using(AllocRef.shared(broken.clone()));
    let failed = match xs.try_push(1) {
        ok() => false,
        err(e) => true,
    };
    if (!failed || xs.len() != 0) {
        return 1;
    }
    var ys = ArrayList<i32>.new();
    let reserved = match ys.try_reserve(4) {   // the heap does not fail here
        ok() => true,
        err(e) => false,
    };
    if (!reserved) {
        return 2;
    }
    ys.push_within_capacity(40);
    ys.push_within_capacity(2);
    return ys[0] + ys[1];
}
```

```crux run expect-panic="assertion failed: ArrayList: allocation failed (grown)"
module collections::oom;

import std::collection::ArrayList;
import std::memory::AllocRef;
import std::memory::Heap;
import std::memory::testing::Failing;
import std::shared::Shared;
import std::sync::AtomicShared;

fn main(): i32 {
    let broken = AtomicShared.new(Failing.new(Heap {}, 0));
    var xs = ArrayList<i32>.using(AllocRef.shared(broken.clone()));
    xs.push(1);
    return 0;
}
```

## Views, equality and the free functions

`list.as_slice()` / `list.as_mut_slice()` are methods for any `T`. `extend_from_slice` is a function
in `std::collection`, not a method, because it needs more of `T` than the list itself does (`T: Copy`).
Equality is a conditional conformance instead: `ArrayList<T: ops::Eq> impl ops::Eq;` says a list is
`ops::Eq` exactly when its element is, so `a == b` works on `ArrayList<i32>` and on a list of lists,
and an `ArrayList<P>` whose `P` has no `eq` is `E0414` where it is compared. Your own generic type
writes the same statement in its module, with a bounded member as the method:

```crux run expect-exit=42
module arrays::pairs;

import std::ops;

struct Pair<T> {
    a: T;
    b: T;
}

Pair<T: ops::Eq> impl ops::Eq;

fn Pair<T: ops::Eq>.eq(self: &Self, other: &Self): bool {
    return self.a == other.a && self.b == other.b;
}

fn main(): i32 {
    let p = Pair<i32> { a: 1, b: 2 };
    let q = Pair<i32> { a: 1, b: 2 };
    if (p != q) {
        return 1;
    }
    return 42;
}
```

A view borrows the list (see the `E0202` rule above), so it must be gone before the next push or
insert. A view of owners (`Slice<String>`) follows the array element rules of chapter 11: an element is
borrowed, stored through a `SliceMut` (`view[i] = v` drops the old one) or taken with
`memory::replace(&mut view[i], v)`, never moved out:

```crux expect-error=E0206
module collections::no_move_out;

import std::collection::ArrayList;
import std::string::String;

fn main(): i32 {
    var names = ArrayList<String>.new();
    names.push(String.from("a"));
    let all = names.as_mut_slice();
    let first = move all[0];   // E0206: use memory::replace(&mut all[0], v)
    return first.len() as i32;
}
```

## Arenas: `Arena`

`std::memory::arena::Arena` hands out many small values that all die together. It takes an `AllocRef`, carves
values out of chunks (1024 bytes first, each new chunk twice the last; a value too big for the next chunk
gets a chunk of its own), and `reset()` drops every value at once while keeping the first chunk for the
next round. Dropping the arena gives every chunk back. `create(v)` takes the arena by `&` and returns
`&mut T` ([chapter 6](06-borrowing.md) has the borrow rules); `try_create(v)` returns `fails AllocError`
where `create` stops the program with `P0009` "Arena: allocation failed".

```crux run expect-exit=42
module collections::arena;

import std::memory::arena::Arena;
import std::memory::AllocRef;

struct Point { x: i32; y: i32; }

fn main(): i32 {
    var arena = Arena.new(AllocRef.heap());
    var round = 0;
    var total = 0;
    while (round < 3) {
        let a = arena.create(Point { x: 1, y: 2 });
        let b = arena.create(Point { x: 3, y: 4 });
        a.x += b.y;
        total = total + a.x + a.y + b.x;
        arena.reset();
        round = round + 1;
    }
    return total + 12;
}
```

The arena never runs destructors, so a type with one (or holding one, like `String`) is `E0102` at the
call; so is a linear type and an unbounded generic `T` (`T: Copy` is fine):

```crux expect-error=E0102
module collections::arena_owner;

import std::memory::arena::Arena;
import std::memory::AllocRef;
import std::string::String;

fn main(): i32 {
    let arena = Arena.new(AllocRef.heap());
    let name = arena.create(String.from("a"));   // E0102: String has a destructor
    return 0;
}
```

## Hashing: `std::hash`

`Map` and `Set` (R5.10b / c) find keys by hash. `std::hash` has the pieces: the `Hash` interface (a
value feeds its bytes into a hasher), the `Hasher` interface (`write` bytes, `finish` to a `u64`) and
`SipHash13`, keyed SipHash-1-3 like Rust's `HashMap` default. Every integer type, `bool` and `char`
implement `Hash`. A struct implements it field by field (Crux has no derive); keep it in step with `==`:
equal values must feed equal bytes. `hash::hash_one(k0, k1, &v)` hashes one value under a 128-bit key.

```crux run expect-exit=0
module collections::hashing;

import std::hash;
import std::hash::Hash;
import std::hash::SipHash13;

struct Point impl Hash {
    x: i32;
    y: i32;
}

fn Point.hash(self: &Self, state: &mut SipHash13) {
    self.x.hash(state);
    self.y.hash(state);
}

fn main(): i32 {
    let a = Point { x: 3, y: -4 };
    let b = Point { x: 3, y: -4 };
    if (hash::hash_one(1, 2, &a) != hash::hash_one(1, 2, &b)) {
        return 1;
    }
    var state = SipHash13.with_keys(1, 2);   // streaming: any split of the same bytes agrees
    state.write_str("key");
    if (state.finish() == hash::hash_one(1, 2, &a)) {
        return 2;
    }
    return 0;
}
```

Text and byte views have no `Hash` conformance yet: feed them with `state.write_str(text)` /
`state.write(bytes)`. `Hash.hash` takes `&mut SipHash13` itself, not any `Hasher`, until interfaces can
declare generic methods (Rust: `fn hash<H: Hasher>`).

## Hash maps: `Map`

`Map<K, V>` maps keys to values by hash (Rust `HashMap`, C# `Dictionary`). The key type implements
`Hash` and `ops::Eq` (integers, `bool`, or your struct with both; `char` has no `ops::Eq` yet). `insert` returns the
old value (`V?`), `get` / `get_mut` return `null` for a missing key, `get_or_insert` is the "add or
update" entry point, and `for (kv in map)` walks the entries (`kv.key`, `kv.value`) in an unspecified
order; `keys()` / `values()` walk one side.

```crux run expect-exit=0
module collections::maps;

import std::collection::Map;

fn main(): i32 {
    var ages = Map<u32, i32>.new();
    let old = ages.insert(7, 30);       // null: 7 was new
    if (old != null) {
        return 1;
    }
    if ((ages.insert(7, 31) ?? 0) != 30) {   // the replaced value comes back
        return 2;
    }
    let key: u32 = 7;
    if let age = ages.get(&key) {
        if (*age != 31) {
            return 3;
        }
    }
    var counts = Map<u8, i32>.new();
    for (c in "hello".bytes()) {
        *counts.get_or_insert(*c, 0) += 1;   // count each byte
    }
    var total = 0;
    for (kv in counts) {
        total += kv.value;
    }
    let l: u8 = 'l' as u8;
    if (total != 5 || counts.len() != 4) {
        return 4;
    }
    let gone = counts.remove(&l);
    if (counts.contains_key(&l)) {
        return 5;
    }
    return 0;
}
```

Like `ArrayList`, growth is visible: `insert` / `get_or_insert` / `reserve` stop the program when the
allocator fails, `try_insert` / `try_reserve` return the `AllocError` and leave the map unchanged.
Holding a `get` result or looping over the map while inserting is a borrow error (E0202). `Map.new()`
hashes with a fixed SipHash key for now (OS randomness comes with R6a), so a map that holds keys an
attacker picks should take a secret key: `Map<K, V>.with_seed(k0, k1)`.

`entry(key)` probes once and remembers the slot: `or_insert` / `or_insert_with` add the value only
when the key is missing, `and_modify` changes a stored value, `insert` / `remove` replace or take it
(Rust's entry API). An entry's `&mut V` result borrows the entry: to keep it past one statement,
name the entry (`var e = m.entry(k); let v = e.or_insert(0);`). `retain` keeps the entries a function accepts, and `values_mut()` /
`iter_mut()` write values in place.

```crux run expect-exit=0
module collections::map_entries;

import std::collection::Map;

fn main(): i32 {
    var counts = Map<u8, i32>.new();
    for (c in "banana".bytes()) {
        *counts.entry(*c).or_insert(0) += 1;
    }
    var a = counts.entry('a' as u8);
    a.and_modify(fn(n: &mut i32) { *n *= 10; });   // only runs when 'a' is stored
    if (*a.or_insert(0) != 30) {
        return 1;
    }
    counts.retain(fn(c: &u8, n: &mut i32): bool => *n > 1);   // drops 'b'
    var vs = counts.values_mut();
    for (n in move vs) {
        *n += 1;
    }
    let n: u8 = 'n' as u8;
    if (counts.len() != 2) {
        return 2;
    }
    if let got = counts.get(&n) {
        if (*got != 3) {
            return 3;
        }
    }
    return 0;
}
```

The Rust chain `entry(k).and_modify(f).or_insert(v)` is two statements for now, and a `for` over
`values_mut()` names the iterator and moves it in (`for (n in move vs)`).

`drain()` takes every entry out as an owned `KeyValue` and leaves the map empty (even when the loop
stops early; the table stays allocated for reuse). `extend(other)` moves another map's entries in, the
incoming value winning for a key both hold; `try_extend` reserves room first, so on failure the map is
unchanged. `Set` has the same three.

```crux run expect-exit=0
module collections::map_drain;

import std::collection::Map;

fn main(): i32 {
    var stock = Map<u32, u32>.new();
    let a = stock.insert(1, 10);
    let b = stock.insert(2, 20);
    var delivery = Map<u32, u32>.new();
    let c = delivery.insert(2, 25);   // replaces 20
    let d = delivery.insert(3, 30);
    stock.extend(move delivery);
    var total: u32 = 0;
    var out = stock.drain();
    for (kv in move out) {            // kv: KeyValue<u32, u32>, owned
        total += kv.value;
    }
    if (total != 65 || !stock.is_empty()) {
        return 1;
    }
    return 0;
}
```

A `for` over `drain()` names the drain and moves it in, like `values_mut()`. `extend` takes a whole
`Map` (or `Set`), not any iterator: a bound such as `I: Iterator` with `I.Item = KeyValue<K, V>` cannot
be written yet.

## Hash sets: `Set`

`Set<T>` holds each value once (Rust `HashSet`, C# `HashSet`). It is a `Map<T, ..>` underneath, so the
value type needs `Hash` and `ops::Eq`, and hashing, growth and allocator rules are the map's. `insert`
returns `true` when the value was new (a duplicate is dropped), `remove` returns `true` when it was
there, `take` hands the stored value back and `get` borrows it. `for (v in set)` yields `&T`;
`is_subset` / `is_superset` / `is_disjoint` compare two sets, and `intersection` / `difference` walk
the values of one set that are (or are not) in another, borrowing both.

```crux run expect-exit=0
module collections::sets;

import std::collection::Set;

fn main(): i32 {
    var seen = Set<u8>.new();
    var repeats = 0;
    for (c in "mississippi".bytes()) {
        if (!seen.insert(*c)) {   // false: already in the set
            repeats += 1;
        }
    }
    if (seen.len() != 4 || repeats != 7) {
        return 1;
    }
    var vowels = Set<u8>.new();
    for (c in "aeiou".bytes()) {
        let fresh = vowels.insert(*c);
    }
    var shared = 0;
    for (c in seen.intersection(&vowels)) {   // i
        shared += 1;
    }
    var others = 0;
    for (c in seen.difference(&vowels)) {     // m, s, p
        others += 1;
    }
    if (shared != 1 || others != 3 || seen.is_subset(&vowels)) {
        return 2;
    }
    let s: u8 = 's' as u8;
    if (!seen.remove(&s) || seen.contains(&s)) {
        return 3;
    }
    return 0;
}
```

`try_insert(v): bool fails AllocError` / `try_reserve` are the fallible forms (the set is unchanged on
failure). Owned `union` / `intersection` sets wait for a `Clone` interface (the borrowing iterators work
today).

Not yet: `a == b` on whole lists (it waits for conditional conformance, so `equal` is the way today),
`sort`, `map` / `filter`, and `try_insert` returning the old value (a generic `V? fails E` result is E9000).
