# User annotations and `const for`

Crux lets libraries and applications attach typed compile-time metadata (`@module::Type`) to declarations, fields, variants, and functions, and unroll checked loops over fields or enum variants with `const for` and `std::meta`. Unlike token macros, every annotation struct and `const for` body is type-checked and borrow-checked once under ordinary module visibility rules.

## Declaring and attaching annotations

Declare an annotation by placing `@meta::annotation(...)` on any non-generic `Copy` struct (including a `ref struct` holding `StringView` literals). List the permitted attachment targets from `"struct"`, `"enum"`, `"field"`, `"variant"`, and `"fn"`.

```crux file=net.cx
module net;

import std::string::StringView;

@meta::annotation("field")
pub struct Bits {
    pub bits: u8;
}

@meta::annotation("field")
pub struct Skip {}

@meta::annotation("struct", "enum", "variant", "fn")
pub ref struct Tag {
    pub label: StringView = "default";
}
```

```crux file=main.cx run expect-exit=0
module manual::ua_basics;

import net;
import std::meta;

@net::Tag { label: "player" }
pub struct Player {
    @net::Bits { bits: 5 }
    pub team: u32;
    @net::Skip
    pub cached_id: u32;
}

@net::Tag
pub enum Packet {
    @net::Tag { label: "ping" }
    Ping { pub seq: u16 },
    Pong,
}

fn main(): i32 {
    var annotated_fields: usize = 0;
    const for (f in meta::fields<Player>()) {
        if (f.has<net::Bits>()) {
            annotated_fields += 1;
        }
        if (f.has<net::Skip>()) {
            annotated_fields += 1;
        }
    }
    var variants: usize = 0;
    const for (v in meta::variants<Packet>()) {
        discard v.tag();
        variants += 1;
    }
    if (annotated_fields != 2 || variants != 2) {
        return 1;
    }
    return 0;
}
```

- Every user annotation use is module-qualified (`@module::Name`). Bare `@module::Name` uses the struct's field defaults (`E0801` if a required field has no default or target does not match; `E0803` if repeated on the same item).
- Initializers evaluate at compile time under the constant evaluation budget (`E0802` for non-constant values or type mismatches).
- Invalid `@meta::annotation` declarations (non-`Copy` types, non-const-representable fields, `c union`, `distinct`) report `E0807`.

## Compile-time iteration and derivation

A `const for` loop iterates `meta::fields<T>()` (requiring `T: meta::Record`, implemented by every `struct` and `c struct`), `meta::variants<E>()` (`E: meta::Enum`), or `v.fields()` over a variant's payload fields. Putting bounds on `<F: Bound>` type-checks the loop body once against `F`, then specializes each copy per field at instantiation:

```crux run expect-exit=0
module manual::ua_derive;

import std::meta;

pub interface Checksum {
    fn checksum(self: &Self): u32 {
        var acc: u32 = 0;
        const for <F: Checksum>(f in meta::fields<Self>()) {
            acc = acc +% f.get(self).checksum();
        }
        return acc;
    }
}

u32 impl Checksum;
pub fn u32.checksum(self: &Self): u32 {
    return *self;
}

pub struct Header impl Checksum {
    pub magic: u32;
    pub flags: u32;
}

pub struct Custom impl Checksum {
    pub raw: u32;
}
pub fn Custom.checksum(self: &Self): u32 {
    return self.raw + 100;
}

fn main(): i32 {
    let h = Header { magic: 10, flags: 5 };
    let c = Custom { raw: 7 };
    if (h.checksum() != 15 || c.checksum() != 107) {
        return 1;
    }
    return 0;
}
```

- Hand-written interface implementations (`Custom`) override interface default bodies automatically.
- Constant conditions (`if (f.has<Skip>())`, `if let b = f.annotation<Bits>()`, `f.is<T>()`) fold away untaken branches at every optimization level, emitting straight-line code with zero reflection tables when runtime `reflect` is unused.

## `const fn`, visibility, and runtime `reflect`

`const for` also runs inside `const fn` at compile time (used for arrays, lookup tables, and `static_assert`). External `meta::fields<T>()` skips non-`pub` fields by default (`meta::has_hidden<T>()` reports true) unless `T` explicitly opts in with `@meta::fields("all")`. Types marked `reflect` emit read-only runtime descriptor tables queried through `std::reflect`:

```crux file=model.cx
module model;

import std::string::StringView;

@meta::annotation("struct", "field", "variant", "fn")
pub ref struct Label {
    pub text: StringView;
}

@meta::fields("all")
pub struct SecretPair {
    pub shown: u32;
    hidden: u32;
}

pub fn make_pair(a: u32, b: u32): SecretPair {
    return SecretPair { shown: a, hidden: b };
}

@model::Label { text: "Audio" }
pub reflect struct Audio {
    @model::Label { text: "Volume" }
    pub volume: f32;
}
```

```crux file=main.cx run expect-exit=0
module manual::ua_const_and_reflect;

import model;
import std::meta;
import std::reflect;
import std::string::StringView;

const fn u32_field_count<T: meta::Record>(): usize {
    var count: usize = 0;
    const for <F>(f in meta::fields<T>()) {
        if (f.is<u32>()) {
            count += 1;
        }
    }
    return count;
}

fn same_sv(a: StringView, b: StringView): bool {
    if (a.byte_len() != b.byte_len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.byte_len()) {
        if (a.bytes()[i] != b.bytes()[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn main(): i32 {
    if (meta::has_hidden<model::SecretPair>()) {
        return 1;
    }
    let pair = model::make_pair(10, 32);
    if (pair.shown != 10) {
        return 2;
    }
    if (u32_field_count<model::SecretPair>() != 2) {
        return 2;
    }
    let info = reflect::info<model::Audio>();
    if let top = info.annotation<model::Label>() {
        if (!same_sv(top.text, "Audio")) {
            return 3;
        }
    } else {
        return 4;
    }
    var fields = reflect::fields<model::Audio>();
    if let f = fields.next() {
        if let lbl = f.annotation<model::Label>() {
            if (!same_sv(lbl.text, "Volume")) {
                return 5;
            }
        } else {
            return 6;
        }
    } else {
        return 7;
    }
    return 0;
}
```

- `meta::of<T>().annotation<A>()` and `meta::annotation<A>(path::f)` inspect struct/enum and function annotations directly at compile time.

## Common diagnostics

Mismatched annotation targets or unqualified uses fail with `E0801`; invalid annotation struct declarations fail with `E0807`:

```crux expect-error=E0801
module manual::ua_bad_target;

@meta::annotation("struct")
pub struct OnlyStruct {}

struct Holder {
    @manual::ua_bad_target::OnlyStruct
    pub x: i32;
}

fn main(): i32 {
    return 0;
}
```

```crux expect-error=E0807
module manual::ua_bad_decl;

@meta::annotation("field")
pub struct NotAllowed {
    pub cb: fn(): i32;
}

fn main(): i32 {
    return 0;
}
```

Calling `meta::fields<T>()` outside `const for` (or returning a field handle from `const for`) reports `E0805`, and a field missing a `<F: Bound>` requirement reports `E0806`:

```crux expect-error=E0805
module manual::ua_bad_meta;

import std::meta;

struct S {
    pub x: i32;
}

fn main(): i32 {
    discard meta::fields<S>();
    return 0;
}
```

```crux expect-error=E0806
module manual::ua_bad_bound;

import std::meta;

interface Marker {}
struct Missing { pub x: i32; }
struct Boxed { pub m: Missing; }

fn check_all<T: meta::Record>() {
    const for <F: Marker>(f in meta::fields<T>()) {
        discard f.name();
    }
}

fn main(): i32 {
    check_all<Boxed>();
    return 0;
}
```

See `docs/Crux_Language_Spec.md` §13 and [chapter 13](13-diagnostics.md) for exact grammar, constant-representation, diagnostic codes, and caching rules.
