# C interop

Crux calls C and C calls Crux through plain C functions. This chapter covers what the compiler
accepts today (R6a.1 + R6a.6 slice 1, capability M3a "partial"): C function declarations and
definitions with C scalars, raw pointers, 128-bit integers and, on x86_64 Windows, `c struct` /
`c union` by value. Callbacks, foreign storage, link inputs and the `crux bind-c` header importer
follow (spec section 14 is the full surface).

## Calling C: `extern C fn`

`extern C fn` declares a function another object or library defines. It has no body, its name is
the linker symbol (no module prefix), and every call sits inside an `unsafe { }` block: the
compiler cannot see what the C side does, so the caller vouches for it (`E0830` otherwise).

```crux run expect-exit=7
module interop::abs;

extern C fn abs(x: c_int): c_int;

fn main(): i32 {
    var r: c_int = 0;
    // SAFETY: C's abs is defined for every int but INT_MIN.
    unsafe {
        r = abs(-7);
    }
    return r;
}
```

The program links against the C runtime, so `abs` resolves there. Libraries of your own reach
the link line with `crux.toml` `libraries` (R6a.8, not landed yet).

```crux expect-error=E0830
module interop::needs_unsafe;

extern C fn abs(x: c_int): c_int;

fn main() {
    let r = abs(-7);
}
```

## Called from C: `export C fn`

`export C fn` defines a function C code calls by its plain name, with the target's C calling
convention. Use `export C unsafe fn` when the function trusts pointers its foreign caller passes.

```crux run expect-exit=0
module interop::api;

export C fn api_version(): u32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

A C function's name must be a plain ASCII C identifier (`E0603`); `main` and `crux_*` belong to
the runtime, and one symbol may be declared once in the whole program (`E0611`).

## C function pointers: `extern C fn(T): R`

A C callback is a code pointer with the C calling convention: `extern C fn(T): R`. Naming an
`export C fn` (or an `extern C fn`) in value position gives that type, so it can be handed to C
(a sort comparator, a message handler, a window procedure) or kept in a local. C can hand
pointers back the same way. The parts follow the C signature rules above (`E0609` for a native
type such as `bool`), and only `extern C` exists as a convention (`E0608`).

A call through a C function pointer needs an `unsafe { }` block (`E0830`): the pointer may come
from C, and the compiler cannot see what it points at. Records travel by value with the same
rules as direct C calls. A C pointer never converts to a native `fn(A): R` or back (`E0102`).
A `void*` parameter carries the caller's context through C back into the callback:

```crux run expect-exit=0
module interop::callbacks;

export C fn bump(context: void*, by: c_int): c_int {
    let counter = context.cast<i32>();
    unsafe { counter.write(counter.read() + by); }
    return 0;
}

fn notify(handler: extern C fn(void*, c_int): c_int, context: void*) {
    unsafe { handler(context, 2); }
}

fn main(): i32 {
    var count: i32 = 40;
    notify(bump, (&raw mut count).cast<void>());
    if (count != 42) {
        return 1;
    }
    return 0;
}
```

A `c struct` or `c union` field may be an `extern C fn(T): R` (an ops table, a window class's
procedure); call it as `(ops.f)(x)` in `unsafe`. A part may be `c_bool`, never native `bool`.

## Nullable pointers at the C boundary: `T*?`

A C pointer that may be `NULL` is `T*?` in Crux (a const one `(const T*)?`, a callback that
may be missing `(extern C fn(T): R)?`). In a C signature or a C function pointer type it
crosses as one plain C pointer: `null` goes to C as `NULL`, and a `NULL` from C arrives as
`null`, so an `if let` checks it before use. A plain `T*` promises C it is never `NULL`. Other optionals
(`i32?`, a `c struct?`) have no C form (`E0609`); neither does a `T*?` field of a `c struct`
yet (`E0609`: it is still the 16-byte Crux optional there).

```crux run expect-exit=0
module interop::nullable;

export C fn first_or(values: (const c_int*)?, fallback: c_int): c_int {
    if let p = values {
        unsafe { return p.read(); }
    }
    return fallback;
}

fn main(): i32 {
    let f: extern C fn((const c_int*)?, c_int): c_int = first_or;
    let seven: c_int = 7;
    var got: c_int = 0;
    unsafe { got = f(null, 35) + f(&raw seven, 0); }
    if (got != 42) {
        return 1;
    }
    return 0;
}
```

## C scalar types

| Crux | C | Width |
|---|---|---|
| `c_char`, `c_schar`, `c_uchar` | `char`, `signed char`, `unsigned char` | 8 (plain `char` signed on x86_64) |
| `c_short`, `c_ushort` | `short`, `unsigned short` | 16 |
| `c_int`, `c_uint` | `int`, `unsigned int` | 32 |
| `c_long`, `c_ulong` | `long`, `unsigned long` | 32 on Windows, 64 on Linux / macOS |
| `c_longlong`, `c_ulonglong` | `long long`, `unsigned long long` | 64 |
| `c_size`, `c_ptrdiff` | `size_t`, `ptrdiff_t` | pointer width |
| `c_bool` | `_Bool` | 0 / 1 |

Each is the fixed-width type of the target (`c_long` is `i32` on Windows), so arithmetic and
literals work as on that type. Fixed-width numbers (`i8` .. `u64`, `f32`, `f64`) and raw pointers
(`T*`, `const T*`) are C elements too.

`i128` / `u128` are C's `__int128` / `unsigned __int128` (16-byte aligned). On x86_64 Windows
a 128-bit parameter passes as a pointer to a caller copy and a 128-bit result comes back in XMM0,
as clang does; on x86_64 Linux / macOS both travel in a pair of integer registers.

Native types with no C meaning are refused in a C signature (`E0609`): `bool` (use `c_bool`),
`char`, enums, native structs (use a `c struct`), views, references, optionals (`T*?` lands
later), arrays by value and `fails` results. Wrap them: a status result plus an out pointer, a
`c_bool`, a raw pointer.

```crux expect-error=E0609
module interop::native_bool;

export C fn ready(): bool {
    return true;
}

fn main() {}
```

## Records by value: `c struct` and `c union`

A `c struct` or `c union` (target C layout, including `@layout::packed`, `@layout::bits` and
`@layout::align` records) passes and returns by value exactly as the C compiler does it.
On x86_64 Windows (MSVC x64 convention) a record of 1, 2, 4 or 8 bytes travels in one integer
register; any other size passes as a pointer to a copy the caller makes, and such a result is
written through a hidden pointer the caller supplies. Float-only records also use the integer
registers there.

On x86_64 Linux and macOS (System V convention) a record of at most 16 bytes is split into
eightbytes: one holding only `f32` / `f64` goes in an SSE register, any other in an integer
register, so `{ x: f32, n: i32 }` is one integer register and `{ a: f64, b: i64 }` is one of
each. Larger records, records with a misaligned field, and records that no longer fit in the
free registers (six integer, eight SSE) are copied onto the stack; a large result is written
through a hidden pointer. Every shape is checked against clang-compiled C in both directions
on Windows and Linux.

```crux ignore
module interop::point;

c struct Point {
    x: i32;
    y: i32;
}

extern C fn point_add(a: Point, b: Point): Point;

export C fn point_flip(p: Point): Point {
    return { x: p.y, y: p.x };
}
```

ARM64 targets refuse records by value for now (`E0609`, "pass a pointer"); their rule (AAPCS64)
follows in R6a.6 slice 3. The compiler never
guesses a convention it does not implement.
