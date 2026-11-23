# C interop

Crux calls C and C calls Crux through plain C functions. This chapter covers what the compiler
accepts today (R6a.1, capability M3a "partial"): C function declarations and definitions with C
scalars and raw pointers. `c struct` by value, callbacks, foreign storage, link inputs and the
`crux bind-c` header importer follow (spec section 14 is the full surface).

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

Native types with no C meaning are refused in a C signature (`E0609`): `bool` (use `c_bool`),
`char`, enums, structs, views, references, optionals (`T*?` lands later), 128-bit integers and
`fails` results. Wrap them: a status result plus an out pointer, a `c_bool`, a raw pointer.

```crux expect-error=E0609
module interop::native_bool;

export C fn ready(): bool {
    return true;
}

fn main() {}
```
