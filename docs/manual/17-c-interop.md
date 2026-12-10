# C interop

Crux calls C and C calls Crux through plain C functions. This chapter covers what the compiler
accepts today: C function declarations and definitions with C scalars, raw pointers, 128-bit
integers, `c struct` / `c union` (by value too), C callbacks, `c enum` / `c opaque`
and imported C globals; system libraries and your own prebuilt libraries on the link line;
libraries built from Crux for a C host; libraries loaded at run time (`std::dylib`); and the
`clynx bind-c` header importer with its `[c-import]` manifest tables. Exported C storage follows
(spec section 14 is the full surface). A prebuilt library inside your package (a static library
or a DLL's import library) links by name from `library-dirs`; C / C++ sources under
`[c-source.*]` are compiled and linked into the program.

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

A C string argument is a [`c"..."` literal](03-types.md#c-string-literals-c-and-w) passed with
`.ptr()`: `strlen(c"crux".ptr())`, `CreateWindowExW(0, w"Class".ptr(), ...)`. The literal carries
its NUL; there is no implicit conversion from `StringView` or `CStr` to a pointer.

```crux run expect-exit=4
module interop::strlen;

extern C fn strlen(s: const c_char*): usize;

fn main(): usize {
    var n: usize = 0;
    // SAFETY: a c"..." literal is NUL-terminated static data.
    unsafe {
        n = strlen(c"crux".ptr());
    }
    return n;
}
```

Text built at run time goes through an owned `std::ffi::CString` (or `WString`, UTF-16, for
Windows `*W` calls): `CString.from(text)` copies the text and appends the NUL, or fails with a
`NulError` (its `position` is the first NUL) when the text holds one; `try_from_in(text, allocator)`
also reports allocator failure. `.ptr()` is valid while the `CString` lives unchanged; the memory
is freed on drop.

```crux run expect-exit=5
module interop::owned;

import std::ffi::CString;
import std::ffi::NulError;
import std::string::StringView;

extern C fn strlen(s: const c_char*): usize;

fn length(text: StringView): usize fails NulError {
    let owned = try CString.from(text);
    var n: usize = 0;
    // SAFETY: a CString is NUL-terminated and outlives the call.
    unsafe {
        n = strlen(owned.ptr());
    }
    return ok(n);
}

fn main(): i32 {
    return match length("hello") { ok(n) => n as i32, err(e) => 1, };
}
```

`text.to_cstring()` (`to_wstring()`) is the same copy as a `StringView` method. An API that takes
a `CStr` (the type of `c"..."`) also takes an owned string through `.as_cstr()` (`.as_wstr()`): a
view that borrows the owner, so it cannot outlive it and the owner cannot move while it is used.

```crux run expect-exit=3
module interop::views;

import std::ffi::CStr;
import std::ffi::NulError;

fn width(name: CStr): usize {
    return name.len();
}

fn run(): usize fails NulError {
    let owned = try "abc".to_cstring();
    return ok(width(owned.as_cstr()));
}

fn main(): i32 {
    return match run() { ok(n) => n as i32, err(e) => 1, };
}
```

Both programs link against the C runtime, so `abs` and `strlen` resolve there. A system library
joins the link line through `[target.<name>] libraries` in `clynx.toml` (bare names, see
[Symbol names and system libraries](#symbol-names-and-system-libraries)). A prebuilt library
inside your package (a Rust `staticlib`, a C archive, a DLL's import library) is named in
`libraries` and found in `library-dirs`; the manifest never takes a file path (see
[Your own prebuilt libraries](#your-own-prebuilt-libraries-library-dirs)); a library you load
while the program runs goes through [`std::dylib`](#loading-libraries-at-run-time-stddylib).
C / C++ sources declared under `[c-source.*]` are compiled and linked into the program.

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

### Proving an entry never panics: `--deny-panic-from`

A panic ends the whole process, the C host included. A library can prove its C entries never
reach one:

```text
clynxc check lib.cx --deny-panic-from=api_version,api_hash --panic-allowlist=panics.txt
```

The check (also on `build` and `run`) follows every call from each named `export C fn` through
the program, generic instances and other modules included. A path to a panic is `E0613`, with the
shortest call chain: `api_hash -> lib::mix -> crux_panic (P0001)`. Panics are every run-time check
(`P0001` overflow, `P0002` division, `P0003` shift count, bounds, ...), `panic`, `crux_allocate` (allocation failure,
`P0005`) and any call through a function pointer, which could reach anything. Use the wrapping
operators (`+%`, `*%`, ...) and checked lookups to remove them, or accept one in the allowlist:

```text
# panics.txt: `name: reason`, one per line
lib::grow: n is a small count, never near u64 max
crux_allocate: the host gives the process enough memory
```

Names are `module::function` (`module::Type.method`), or the symbol for a C function. An allowlisted
function is not followed. A line without a reason, or a name that is no function of the program,
is `E0005`, so a stale allowlist fails instead of hiding a panic. The check reads the code before
LLVM optimization: a check that the optimizer would remove still counts.

### Building a C library: `[lib]`

A package with a `[lib]` table builds a shared or static library a C (or C++) host links, instead
of an executable. Its root defines no `fn main`; its `export C fn`s are the library's interface.

```toml
[lib]
kind = "shared"   # or "static"
name = "cmath"    # optional; default: the package name
```

`clynx build` writes `.clynx/build/<profile>/` `cmath.dll` + import library `cmath.lib` on Windows,
`libcmath.so` on Linux (`kind = "shared"`), or the archive `cmath.lib` / `libcmath.a`
(`kind = "static"`). A shared library exports exactly the `export C fn`s; everything else stays
local. The dev profile adds debug info (a PDB beside the DLL; DWARF inside the `.so`, and inside the
archive's objects). An unchanged rebuild is a no-op; deleting the import library relinks it.
Single files build the same with `clynxc build lib.cx --lib shared|static`.

Things a host must know:

- A panic still ends the whole process, the host included (prove entries panic-free with
  `--deny-panic-from` above).
- `std::env::args` is empty: the host owns the command line.
- A static library carries the Crux runtime: link at most one Crux static library into one host.
- `clynx run` refuses a `[lib]` package; test it with `clynx test` or a C host.

### The generated C header

`[lib] header = "include/cmath.h"` (or `clynxc build --lib .. --emit-header include/cmath.h`)
writes one C11 header for the library, next to each build; never edit it by hand. It holds:

- one prototype per `export C fn`, with its `///` doc comment as `//` lines and its parameter
  names (a name C reserves gets a trailing `_`: `default_`);
- every `c struct` / `c union` an exported signature reaches, field for field, followed by
  `_Static_assert`s on its size, alignment and field offsets: a C compiler that lays a record out
  differently from Crux fails the host build instead of corrupting memory at run time;
- a `c enum` as its integer typedef plus `Name_member` constants; a `distinct` as its typedef;
- `Simd` fields as clang vector types (`crux_f32x4`), with an aligned-array struct elsewhere;
- `c opaque` types and native structs reached only through a pointer as opaque handles
  (`typedef struct Counter Counter;`);
- `CMATH_API`, `__declspec(dllimport)` for a Windows DLL, empty otherwise;
- an ABI check: `CMATH_CRUX_ABI_<hash>` names a hash of the declarations above, the library
  built with the header defines it, and the header references it. A host compiled with a header
  from another build fails to link with `undefined symbol CMATH_CRUX_ABI_...`: regenerate the
  header with the library.

The header compiles as C11 and C++17 (`extern "C"`). It is written for the build's target
(`c_long`, sizes). An export the header cannot spell is `E0614`: bitfield and packed records
(for now), a type with no C form, or two types that would share one C name.

The header round-trips: `clynx bind-c` over it gives back the library's declarations (same
signatures, record layouts and enum values; a `c enum` / `distinct` comes back as its integer
type, since C keeps no more). So a second Crux package can bind a Crux library like any C one.
The `_Static_assert`s are the guard against drift: a host compiled with `-fpack-struct`, or a
hand-edited copy whose records no longer match, fails to compile. Rebuilding the library
rewrites the header, so ship the header from the same build as the library.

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
procedure); call it as `ops.f(x)` (or `(ops.f)(x)`) in `unsafe`. A field and a method of one
type never share a name (`E0101`), so `ops.f(x)` calls the field when the type has no method `f`.
An optional pointer, `(extern C fn(T): R)?`, may be null: unwrap it first
(`if let f = ops.f { f(x) }`); calling it directly is `E0102`, as is calling a field that is no
function pointer. A part may be `c_bool`, never native `bool`.

## C callbacks with user data

C APIs that call back (a window procedure's `GWLP_USERDATA`, Vulkan's `pUserData`) carry one
`void*` of your state. `new` is the box: the `own T` it returns never moves its allocation, so
`&raw mut *owner` is a stable address for as long as the owner lives. The callback casts the
pointer back in `unsafe`. Keep the owner alive (and unmoved-from) until C stops calling.

Other pieces for the same code:

- A C out-array (`VkExtensionProperties[count]`): `list.try_resize_zeroed(count)` on an
  `ArrayList<T>` of a Plain `T`, then pass `list.as_mut_slice().as_mut_ptr()`.
- A C string coming back (`char name[256]`, a `const char*` in callback data):
  `CStr.from_ptr_bounded(&owner, ptr, max)` (unsafe, reads at most `max` bytes, null when no NUL),
  then `.eq(c"..")` or `.to_ascii_lossy(&mut buf)` for logs.
- A function table loaded at run time that a callback must reach: a `static` of
  `Atomic<(extern C fn(..): R)?>` per entry, or `static TABLE: Once<Table>` (`TABLE.set(t)` once,
  `TABLE.get()` in the callback; `std::sync::Once` is Rust's `OnceLock`).

```crux run expect-exit=0
module c_interop::user_data;

import std::atomic::Atomic;

struct Counter {
    hits: i32;
}

static HOOK: Atomic<(extern C fn(void*))?> = Atomic.new(null);

export C fn on_event(user: void*) {
    unsafe {
        let counter: Counter* = user.cast<Counter>();
        (*counter).hits += 1;
    }
}

// Stands in for the C library that stores `user` and calls back later.
fn fire(user: void*) {
    if let f = HOOK.load() {
        unsafe {
            f(user);
        }
    }
}

fn main(): i32 {
    HOOK.store(on_event);
    var counter = new Counter { hits: 0 };
    let user: Counter* = &raw mut *counter;
    fire(user.cast<void>());
    fire(user.cast<void>());
    return counter.hits - 2;
}
```

## Other calling conventions: `extern <abi> fn`

`C` is the target's own C convention. The other names pick a fixed x86-64 convention on any
host, for declarations, `export` definitions and pointer types alike:

| Name | Meaning |
|---|---|
| `C` | the target's C convention |
| `sysv64` | System V x86-64 (`__attribute__((sysv_abi))`), x86-64 only |
| `win64` | Microsoft x64 (`__attribute__((ms_abi))`), x86-64 only |
| `efiapi` | UEFI: `win64` on x86-64, `C` on aarch64 |
| `vectorcall` | Microsoft `__vectorcall`, windows-x64 only; HFA / HVA records (1-4 members of one float / vector type) go in free XMM registers, other records and `i128` follow `win64` |

```crux
module app;
extern win64 fn ms_entry(a: c_int): c_int;          // a Windows-convention symbol on Linux
export sysv64 fn sysv_entry(a: c_int): c_int { return a + 1; }
extern sysv64 fn on_event(code: c_int): c_int { return code * 2; }   // body form
```

The body form `extern <abi> fn f(..) { .. }` is a Crux-local function (no C symbol, so no
`@link::name`: `E0603`) that is safe to call and whose address is an `extern <abi> fn(..)`
pointer: a callback for C without exporting a name. Write `extern <abi> unsafe fn` to make
calling it unsafe (its address is still an `extern <abi> fn(..)` pointer). The convention is part of the pointer type: `extern C fn(c_int): c_int` and
`extern win64 fn(c_int): c_int` never convert, even on Windows where both use the same
registers (`E0102`). An unknown name, a 32-bit-only convention (`stdcall`, `fastcall`,
`thiscall`, `cdecl`: write `C` on x86-64), or a name the target lacks is `E0608`; `...` needs
`extern C` (`E0871`). Generic body-form functions are not implemented yet (`E0901`).
`clynx bind-c` binds `ms_abi` / `sysv_abi` / `__vectorcall` declarations and pointers under
these names.

## C variadics: `...`

An `extern C fn` import may end its parameters with `...` (`printf`, `snprintf`, `open`). A call
passes the fixed arguments as usual, then any number of extra ones; LLVM applies each target's
variadic convention. Crux never promotes an extra argument implicitly: it must already have a C
default-promoted type, which is `c_int` / `c_uint` or a wider integer, `f64`, a raw or nullable
pointer, or an `extern C fn(..)` pointer (`E0870` names the fix otherwise). An integer literal
there is a `c_int`.

```crux
module interop::variadic;

extern C fn printf(format: const c_char*, ...): c_int;

fn report(count: u8, ratio: f32, total: u64) {
    unsafe {
        printf(c"%d %f %llu\n".ptr(), count as c_int, ratio as f64, total);
    }
}
```

```crux expect-error=E0870
module interop::variadic_float;

extern C fn printf(format: const c_char*, ...): c_int;

fn report(ratio: f32) {
    unsafe { printf(c"%f\n".ptr(), ratio); }
}
```

`f32` needs `as f64`; `bool`, `c_char` and 8 / 16-bit integers need `as c_int`; a `c enum` or
`distinct` needs `.repr()`; a `StringView`, slice or reference needs an explicit pointer
(`.ptr()`, `&raw x`); untyped `null` needs a type (`let none: void*? = null;`). `...` is refused
on a Crux definition or `export C fn` (`E0871`): Crux defines no C variadic functions. An
`extern C fn(const c_char*, ...): c_int` pointer type (a variadic looked up at run time) is
allowed and called with the same rules.

## Nullable pointers at the C boundary: `T*?`

A C pointer that may be `NULL` is `T*?` in Crux (a const one `(const T*)?`, a callback that
may be missing `(extern C fn(T): R)?`). In a C signature or a C function pointer type it
crosses as one plain C pointer: `null` goes to C as `NULL`, and a `NULL` from C arrives as
`null`, so an `if let` checks it before use. A plain `T*` promises C it is never `NULL`. A
`T*?` is one pointer word everywhere (`null` is the null pointer), so it is also a valid
`c struct` field: `c struct Node { next: Node*?; id: u32; }` has C's layout. Other optionals
(`i32?`, a `c struct?`, a native `(fn(T): R)?`) have no C form (`E0609`).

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

## C enums and opaque types

A C enum is open: C may hand over any value of its integer type, named or not. `c enum`
declares one: named constants over an integer representation (`c_int` unless written after
`:`, like the C default). It is a distinct type, so it never mixes with plain integers or
another enum: build one with `E.from_raw(v)` or a constant `E.name` (`.name` where the type is
known), read the integer with `e.raw()`. `==`, `!=` and the flag operators `&`, `|`, `^` work
within one enum; arithmetic goes through `raw()`. An `as` conversion into or out of a c enum is
refused (`E0605`). It crosses a C signature as its integer, by value both ways.

A `match` on a c enum takes its constants as `.name` arms and always needs `_` (`E0604`): an
unnamed value is still a valid value.

```crux run expect-exit=0
module interop::status;

c enum Status: u32 { ok = 0, failed = 1, busy = 7 }
c enum Access { read = 1, write = 2 }

export C fn retry(s: Status): Status {
    match s {
        .busy => { return Status.ok; }
        _ => { return s; }
    }
}

fn main(): i32 {
    let both = Access.read | Access.write;
    if (both.raw() != 3 || retry(.busy) != Status.ok) { return 1; }
    if (retry(Status.from_raw(42)).raw() != 42) { return 2; }
    return 0;
}
```

```crux expect-error=E0604
module interop::status_match;

c enum Status { ok = 0, failed = 1 }

fn code(s: Status): i32 {
    match s {
        .ok => { return 0; }
        .failed => { return 1; }
    }
}
```

`c opaque Name;` declares a C type whose layout only its library knows (a `FILE`, a vendor
context). It has no size, fields or value: it appears only behind a pointer (`Name*`,
`const Name*`, `Name*?`), and the library's functions create, use and free it. A by-value use,
a field read, or a pointer read / write / step through it is `E0607`. A type alias
(`type Fd = c_int;`) is the same C type as what it names, in C signatures too.

```crux expect-error=E0607
module interop::handle;

c opaque Context;

fn copy(p: Context*): Context { unsafe { return p.read(); } }
```

## C globals: `extern C let` and `extern C var`

`extern C let name: T;` names a global variable that C code defines; `extern C var` names one
Crux may also write. The name is the C symbol, there is no initializer (`E0603`) and the type
must exist in C: a C scalar, `c_bool`, a raw / C fn / nullable pointer, a `c enum`,
`c struct` or `c union`, `i128`, or a fixed array of those (`E0609`). A C `const` object is an
`extern C let`.

Every read and write is `unsafe` (`E0601`): C code may change the value or synchronize on it
behind the compiler's back, and a `let` is never folded to a constant. Assigning to an
`extern C let` (or taking `&raw mut` of it) is `E0602`. No safe reference `&g` / `&mut g` can
point at C storage (`E0601`); use `&raw g` / `&raw mut g` in the `unsafe` block.

```crux
module interop::globals;

c struct Pair { a: i32; b: i32; }

extern C let lib_version: u32;
extern C var lib_counter: c_int;
extern C var lib_pair: Pair;

fn bump(): c_int {
    unsafe {
        lib_counter += 1;
        lib_pair.b = lib_pair.a;
        if (lib_version < 2) { return 0; }
        let at = &raw mut lib_counter;
        return at.read();
    }
}

fn main() {}
```

```crux expect-error=E0602
module interop::globals_ro;

extern C let lib_version: u32;

fn main() { unsafe { lib_version = 2; } }
```

Data in a DLL on Windows is reached through the DLL's import table (`__imp_name`), not by its
plain symbol: mark the declaration `@link::dllimport`. Data from a static library or an object
file stays unmarked. Other targets ignore the annotation (their linker resolves either kind).

```crux
module interop::dll_data;

@link::dllimport
extern C var dll_state: i32;

fn main() {}
```

## Symbol names and system libraries

A C declaration's name is its linker symbol. When the C name does not suit Crux (a keyword, a
clash, a better spelling), `@link::name("symbol")` names the symbol and the declaration keeps its
Crux name. It attaches to `extern C fn`, `export C fn` and `extern C let / var`; the symbol is an
ASCII C identifier (`E0603`), and two declarations of one symbol, or `main` / `crux_*`, are
`E0611`. On a plain `fn` or `let` it is `E0801`.

```crux
module interop::renamed;

@link::name("abs")
extern C fn c_absolute(x: c_int): c_int;

fn main(): i32 {
    var k: c_int = 0;
    unsafe {
        k = c_absolute(-3);
    }
    return k - 3;
}
```

A system library joins the link through the project manifest, per target name:

```toml
[target.windows-x64]
libraries = ["user32"]

[target.linux-x64]
libraries = ["m"]
```

Each entry is a bare library name: ASCII letters, digits, `_`, `.`, `+` or `-`, 1 to 128 bytes,
not starting with `-` or `.`, at most 256 per target, no repeats. The compiler links `user32.lib`
on Windows and `-lm` elsewhere, found on the SDK / toolchain search paths, unless the package's
`library-dirs` holds it (below); a linker flag or a path is refused (`PKG0001`), so a manifest
cannot smuggle options onto the link line. Only the selected target's list is used, every
package in the graph contributes, and an edit rebuilds. Only a package that names `libraries`
or `library-dirs` changes its `clynx.lock` digest. `clynxc build` takes the same
names as `--link-lib=NAME` (`E0005` otherwise).

### Your own prebuilt libraries: `library-dirs`

A library your package builds or ships itself links by name too. `library-dirs` lists
directories inside the package; each name in `libraries` is looked up there first:

```toml
[target.windows-x64]
library-dirs = ["native/target/release"]
libraries = ["thoth_native", "ntdll", "userenv", "ws2_32", "dbghelp"]

[target.linux-x64]
library-dirs = ["native/target/release"]
libraries = ["thoth_native"]
```

- **What is found.** Windows: `<name>.lib`, a static library or a DLL's import library (ship the
  `.dll` beside the executable). Linux / macOS: `lib<name>.a`. The first directory holding the
  file wins; a name no directory holds stays a system library (`ntdll` above). A `lib<name>.so` /
  `.dylib` alone in a directory is refused: load a shared library with `std::dylib`, or build a
  static archive.
- **Inside the package only.** An entry is a relative path of `/`-separated segments
  (ASCII letters, digits, `_`, `.`, `+`, `-`; no `.` or `..` segment, no leading `-`), at most
  256 bytes, at most 16 per target, no repeats. At build time the directory and the file are
  resolved through every symbolic link and junction and must still lie inside the package;
  otherwise, or when the directory does not exist yet, the build stops with `PKG0001` before
  compiling. The file must be a regular file of at most 1 GiB. `check` reads none of this, so it
  passes before the library is built. One program links at most 64 library files, counting
  the archives built from `[c-source]` too; more is `PKG0001`.
- **Each package its own.** A dependency's `library-dirs` resolve against the dependency's root,
  and its libraries link into every program that uses it. A name two packages both list must
  mean the same library in each: the same file, or a system library in both. Two different
  files, or one package's own file and another's system library, stop the build with `PKG0001`
  naming both packages; rename one library.
- **Rebuilds and the lock.** The library's bytes key the link: a rebuilt library relinks the
  program (without recompiling it), and going back to the old bytes gives the old program. A
  build records each library's digest in `clynx.lock` (`[[link_library]]` rows); `--locked`
  with a library that changed since is `PKG0007` (`... libraries thoth_native drifted ...`), and
  so is one the lock holds that no directory has any more (`... is locked to a library-dirs
  file ...`): it never quietly becomes a system library. Commit the lock with the library you
  ship. A CI that builds the library itself produces other bytes: run that build without
  `--locked`, or commit the built library. Because `--locked` compares the library's exact BLAKE3
  byte digest, building a staticlib across machines or directories under `--locked` requires
  byte-reproducible builds (Rust `--remap-path-prefix`, C/Clang `-ffile-prefix-map`, MSVC
  `/pathmap`, and deterministic archives). Each row names the package that links the file, so
  in a workspace (one shared lock) building one member replaces only the rows of the packages
  it builds: the other members' rows stay, a library a member stopped shipping (now a system
  library) loses its row, and a member removed from the workspace takes its rows along. An unchanged
  library is not re-read on each build: its digest is cached by file size, time and identity.
- **The C runtime (Windows).** Programs link the static C runtime (`libcmt`, the `/MT` flavour),
  so build your library for it too. A library built `/MD` (dynamic runtime) still links, but the
  executable then carries both runtimes (it imports `VCRUNTIME140.dll`); the build warns
  (`warning: ... was built for the dynamic C runtime`). The scan checks Windows/COFF `.lib`
  archives for both `/DEFAULTLIB:MSVCRT` directives and COFF object-member undefined
  (`IMAGE_SYM_UNDEFINED`) `__imp_` symbol table references to UCRT / vcruntime runtime imports
  (such as `_calloc_base`, `malloc`, `free`, `__acrt_*`, `__stdio_common_*`,
  `__C_specific_handler`, `_CxxFrameHandler3`), while ignoring Win32 DLL import libraries and
  non-CRT `__imp_` Win32/user imports (`__imp_CreateFileW`, `__imp_GetLastError`). Allocate and
  free on one side either way.

A Rust library builds as a `staticlib` with the static runtime; the names
`cargo rustc --release -- --print native-static-libs` prints, other than the C runtime ones
(`msvcrt`, `libcmt`, `/defaultlib:...`), go into `libraries` after it:

```text
# native/Cargo.toml
[lib]
crate-type = ["staticlib"]

# Windows, shell-neutral: native/.cargo/config.toml, read when cargo runs in native/
# (cargo looks for it from the current directory, not from --manifest-path)
[build]
rustflags = ["-C", "target-feature=+crt-static"]

# or, in PowerShell
$env:RUSTFLAGS = "-C target-feature=+crt-static"
cargo build --release --manifest-path native/Cargo.toml
# or, in a POSIX shell (Git Bash, MSYS2)
RUSTFLAGS="-C target-feature=+crt-static" cargo build --release --manifest-path native/Cargo.toml
```

The exports are ordinary `#[no_mangle] pub extern "C" fn`s, declared on the Crux side with
`extern C fn` (or bound with `clynx bind-c` from a header); the boundary rules of
[Calling a runtime-loaded library safely](#calling-a-runtime-loaded-library-safely) apply the
same way, minus the run-time lookup.

## Loading libraries at run time: `std::dylib`

`std::dylib` loads a shared library while the program runs (plugins, optional system libraries,
loaders such as Vulkan's) and looks up its symbols. Both steps are `unsafe`: loading runs the
library's initializers, and nothing checks that a symbol has the type you name.

```crux
module interop::plugin;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

fn add_with(path: PathView): i32 fails DylibError {
    var sum: c_int = 0;
    // SAFETY: the plugin exports `int plugin_add(int, int)`.
    unsafe {
        let lib = try Library.open(path);
        let add = try lib.symbol<extern C fn(c_int, c_int): c_int>("plugin_add");
        sum = add.get()(40, 2);
    }
    return ok(sum);
}
```

`symbol<F>` takes an `extern C fn(..)` pointer type (variadic too) or a raw pointer for a data
symbol (`c_int*`); any other `F` is `E0872`. The `Symbol` borrows its `Library`, so using it after
the library is moved or dropped is a borrow error; `get()` copies the pointer out, and keeping the
library loaded from then on is your obligation. Dropping the `Library` unloads it.

Where a library is found is fixed, so a planted file cannot be picked up by accident:

- A name with a separator must be an absolute path (`./x.so`, `lib/x.dll`, `C:x.dll` fail with
  `DylibErrorKind.relative_path`). On Windows its dependencies load from its own directory and
  System32 only.
- A bare name (`"vulkan-1.dll"`, `"libvulkan.so.1"`) loads from the system directories: Windows
  System32 only (never the current directory or `PATH`); Linux the dynamic loader's search, refused
  with `unsafe_search_path` while `LD_LIBRARY_PATH` holds an empty or relative element (glibc reads
  those as the current directory); macOS `/usr/lib` and the system frameworks.
- `Library.open_beside_exe("plugin.dll")` loads a library shipped next to the executable.

On Windows a library's own dependencies also load only from its directory and System32, for
`open` with an absolute path and for `open_beside_exe` alike (there the directory is the
executable's). Never `PATH`, the current directory or the application directory of a different
executable. A DLL built against the dynamic MSVC runtime (`vcruntime140.dll`, `msvcp140.dll`)
therefore fails to load on a machine without the Visual C++ redistributable. Build such a library
with the static C runtime (Rust `-C target-feature=+crt-static`, MSVC `/MT`) or ship its
dependencies beside it. On Linux `open` with an absolute path and `open_beside_exe` both pass an
absolute path to `dlopen`, so the library's dependencies come from the loader's search (its
`RUNPATH`, for example `$ORIGIN`, then `LD_LIBRARY_PATH`, the cache and the system directories).

When the library exists but a dependency is missing, the `missing` error names the library you
opened, not the dependency. Windows reports only "module not found" and no documented API names the
dependent DLL. To find it, list the library's imports and check each one against its directory and
System32: `dumpbin /dependents x.dll` (Visual Studio), `llvm-readobj --coff-imports x.dll` or
`llvm-objdump -p x.dll` (LLVM). On Linux `ldd ./libx.so` prints `not found` beside the missing
dependency, and `os_message` usually names it already (dlerror text).

A failure is a `DylibError`: its `kind` (`relative_path`, `unsafe_search_path`, `invalid_name` for an
empty name or one holding a NUL, `missing`, `out_of_memory`, `abi_mismatch`), the `name` asked
for, for `missing` the OS text in `os_message` and for `abi_mismatch` the two versions in
`expected` and `found`.

### Symbol tables

A library with many entry points fills a whole table at once. The table is a `reflect c struct`
whose fields are all `pub` and each an `extern C fn(..)` pointer, a raw pointer, or an optional of
either; std reads the field list from the type's `std::reflect` descriptor. Each field resolves
the symbol of its name, or the one `@link::name("sym")` names. `(move lib).load_table<T>()` keeps
the library and the table together in a `Loaded<T>`; `fns()` borrows it, so the table cannot
outlive the library. A missing optional field is null; a missing required one fails with
`missing` naming the symbol. Any other field type, a private field or a table that is not a
`reflect c struct` is `E0872`, naming the field.

```crux
module interop::table;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

reflect c struct Plugin {
    @link::name("plugin_add")
    pub add: extern C fn(c_int, c_int): c_int;
    pub plugin_trace: (extern C fn(const c_char*): void)?;
}

fn add_with(path: PathView): i32 fails DylibError {
    // SAFETY: the plugin exports these with exactly these C types.
    unsafe {
        let lib = try Library.open(path);
        let loaded = try (move lib).load_table<Plugin>();
        let add = loaded.fns().add;
        return ok(add(40, 2));
    }
}
```

A table does not have to be written by hand. `clynx bind-c --dylib-table Plugin` (or
`dylib_table = "Plugin"` in a `[c-import]` table) adds one to the generated module, with a
field of the C function's type for each function bind-c binds and `@link::name` where the Crux
name differs from the symbol:

```crux
module plugin;

pub extern C fn plugin_add(a: c_int, b: c_int): c_int;
@link::name("type")
pub extern C fn type_(match_: c_int): c_int;

/// The bound functions as a dynamic-load table: ..
pub reflect c struct Plugin {
    pub plugin_add: extern C fn(c_int, c_int): c_int;
    @link::name("type")
    pub type_: extern C fn(c_int): c_int;
}
```

Every field is required, so `load_table<plugin::Plugin>()` fails with `missing` naming the first
symbol the library lacks. For an optional entry point, copy the generated struct and make that
field optional. The functions are still bound as `extern C fn` declarations too: calling one of
those links the library at build time; the table never does. The name must be an identifier
that is not a Crux keyword or built-in type name, given once, and no other bound declaration
may take it (`E0611`). A header binds at most 65,536 functions into the table, and a symbol
longer than 1,024 bytes is left out and listed in the skip report.

`dylib::resolve_table<T>(&mut lookup)` fills the same kind of table from any resolver closure
(`fn(name: const c_char*): void*?`), such as Vulkan's `vkGetInstanceProcAddr`; keeping whatever
owns those addresses alive is the caller's obligation.

### Calling a runtime-loaded library safely

`std::dylib` finds symbols by name only: it checks no types, no sizes and no layouts. Everything
past the lookup is a contract between the two sides that the compiler cannot see, so write it
down and keep it narrow:

- **Allocate and free on the same side.** Memory the library allocates is freed by the library,
  through a function it exports for that (`buf_free`); memory the caller allocates is passed in
  and freed by the caller. The two sides may use different allocators (a Rust DLL its own, Crux
  its own), so freeing across them corrupts the heap.
- **Bound every length on both sides.** Before reading `len` bytes the library handed back, check
  `len <= cap` and `len` against a limit you chose; the library checks the lengths you pass in the
  same way. A wrong length is an out-of-bounds read, not an error.
- **No unwinding across the boundary.** A Rust export wraps its body in
  `std::panic::catch_unwind` and returns a status code; a C++ export catches every exception. A
  Rust panic that reaches an `extern "C"` boundary aborts the process (Rust 1.81 and later;
  undefined behaviour before), and a C++ exception that crosses into Crux is undefined behaviour.
- **A native abort still ends the process.** Out of memory, a segfault or `abort()` inside the
  library kill the whole program; run untrusted or crash-prone code in a separate process.
- **Handshake first.** The library exports an ABI version function and the caller checks it before
  any other call, so a stale DLL is refused instead of misread. `lib.require_abi("x_abi_version",
  3)` calls `x_abi_version` as `extern C fn(): u32` and fails with `abi_mismatch` (`expected` 3,
  `found` what the library said) on any other number, or `missing` when the library has no such
  function. Bump the number on every change to a signature or a shared record's layout.

A worked example: a library renders into a buffer it owns, `ThothBuf { ptr, len, cap }`, and
exports `thoth_buf_free` to release it.

```crux
module interop::thoth;

import std::dylib::DylibError;
import std::dylib::Library;
import std::path::PathView;

/// A byte buffer the library allocated; only `thoth_buf_free` releases it.
c struct ThothBuf {
    ptr: u8*?;
    len: usize;
    cap: usize;
}

reflect c struct Thoth {
    pub thoth_render: extern C fn(u32, ThothBuf*): c_int;
    pub thoth_buf_free: extern C fn(ThothBuf*): void;
}

const THOTH_ABI: u32 = 3;
const MAX_LEN: usize = 16 * 1024 * 1024;

/// Sums the bytes the library renders for `page`; 0 when it refuses.
fn checksum(path: PathView, page: u32): u64 fails DylibError {
    var sum: u64 = 0;
    // SAFETY: the library exports these symbols with exactly these C types and ThothBuf's
    // layout, and no export unwinds or panics across the boundary (each returns a status).
    unsafe {
        let lib = try Library.open(path);
        try lib.require_abi("thoth_abi_version", THOTH_ABI);
        let loaded = try (move lib).load_table<Thoth>();
        let thoth = loaded.fns();
        var buf = ThothBuf { ptr: null, len: 0, cap: 0 };
        if (thoth.thoth_render(page, &raw mut buf) != 0) {
            return ok(0);
        }
        if let p = buf.ptr {
            if (buf.len <= buf.cap && buf.len <= MAX_LEN) {
                var i: usize = 0;
                while (i < buf.len) {
                    sum = sum + (p.add(i).read() as u64);
                    i = i + 1;
                }
            }
        }
        thoth.thoth_buf_free(&raw mut buf);
    }
    return ok(sum);
}
```

`require_abi` runs before the table is loaded, so a library from another release fails with
`abi_mismatch` (both numbers in the error) before any record crosses. Table fields are called in
place (`thoth.thoth_render(..)`). `loaded` stays in scope until the last call, so the library
stays loaded; the buffer is freed by the library whether or not its contents passed the bounds
check.

On the Rust side the matching exports look like this (sketch):

```text
#[repr(C)] pub struct ThothBuf { ptr: *mut u8, len: usize, cap: usize }

#[no_mangle] pub extern "C" fn thoth_abi_version() -> u32 { 3 }

#[no_mangle] pub extern "C" fn thoth_render(page: u32, out: *mut ThothBuf) -> c_int {
    std::panic::catch_unwind(|| { /* fill a Vec<u8>, leak it into *out */ 0 }).unwrap_or(-1)
}

#[no_mangle] pub extern "C" fn thoth_buf_free(buf: *mut ThothBuf) {
    /* rebuild the Vec from ptr / len / cap and drop it; null ptr = nothing to do */
}
```

### Wrapping a C API behind a safe one

The rules above hold for a linked C library (`extern C fn`, `library-dirs`, `[c-import]`) as much
as for a loaded one. Keep every `unsafe` block inside one small wrapper module and give the rest
of the program a safe API whose types carry the contract:

- **One owner per C resource.** A struct holds the handle; its `drop fn` calls the library's free
  function, so the resource is released exactly once and never used after. Do not hand the raw
  handle out.
- **Check inputs before the call, outputs after.** Pass a slice as its pointer and its own length,
  never a length from elsewhere; check ranges the C side does not (`level` below). Treat every
  length, count and index the library returns as untrusted: compare it with the buffer you gave
  it before using it.
- **Status codes become errors.** Turn each C status into a `fails E` result with a Crux error
  type; never return a C status or a null pointer to safe code.
- **Copy out what C owns.** A pointer into the library's memory is valid only as long as the
  library says; copy the bytes into a Crux value (or return a view tied to the owner with
  `from self`) before the owner can free them.
- **No panic across the boundary.** An `export C fn` handed to C as a callback must not panic:
  prove it with `--deny-panic-from` and return a status instead.
- **Write the threading rule down.** Whether a handle may be used from two threads is the
  library's rule, not the compiler's; state it on the wrapper type.

```crux
module interop::codec;

/// The library's encoder state; only `codec_free` releases it.
c opaque Codec;

extern C fn codec_new(level: c_int): Codec*?;
extern C fn codec_free(codec: Codec*);
// Writes at most `cap` bytes to `out`; returns the count written, or < 0 on bad input.
extern C fn codec_encode(codec: Codec*, input: const u8*, len: usize, out: u8*, cap: usize): isize;

/// Why the codec failed.
pub enum CodecError {
    bad_level,
    create_failed,
    rejected,
    broken_contract,
}

/// One C codec, freed exactly once when dropped. Not for use from two threads at once
/// (the library's rule).
pub struct Encoder {
    raw: Codec*;
}

drop fn Encoder(self: &mut Encoder) {
    // SAFETY: `raw` came from codec_new and is freed only here.
    unsafe {
        codec_free(self.raw);
    }
}

/// A new encoder at `level` (0 to 9).
pub fn Encoder.new(level: i32): Encoder fails CodecError {
    if (level < 0 || level > 9) {
        return err(CodecError.bad_level);
    }
    // SAFETY: codec_new takes any level in 0..=9 and returns null on failure.
    unsafe {
        if let raw = codec_new(level as c_int) {
            return ok(Encoder { raw: raw });
        }
    }
    return err(CodecError.create_failed);
}

/// Encodes `input` into `out`; returns how many bytes of `out` hold the result.
pub fn Encoder.encode(self: &mut Self, input: Slice<u8>, out: SliceMut<u8>): usize fails CodecError {
    var written: isize = 0;
    // SAFETY: each pointer travels with its own slice's length; `raw` is live (owned by self).
    unsafe {
        written = codec_encode(self.raw, input.as_ptr(), input.len(), out.as_mut_ptr(), out.len());
    }
    if (written < 0) {
        return err(CodecError.rejected);
    }
    if (written as usize > out.len()) {
        return err(CodecError.broken_contract); // never trust a returned length
    }
    return ok(written as usize);
}
```

## Binding a C header: `clynx bind-c`

`clynx bind-c` reads a C header through libclang and writes a Crux module of bindings:

```text
clynx bind-c --header include/shapes.h --module shapes --target windows-x64 --out src/shapes.cx
```

Functions become `pub extern C fn`, structs `pub c struct` (fields `pub`), typedefs `pub type`, and
C scalars the `c_*` types below (`size_t` -> `c_size`, `uint32_t` -> `u32`). A pointer in a function
signature is nullable (`c_int*?`, `(const c_char*)?`) because C may pass or return `NULL`; a struct
field keeps `T*`. A C name that is a Crux keyword gets a trailing `_` and keeps its symbol:
`int type(int);` becomes `@link::name("type") pub extern C fn type_(..)`.

The other C kinds map as follows:

| C | Crux |
|---|---|
| `enum E { A, B = 7 };` | `pub c enum E: c_int { A = 0, B = 7 }` (the target's enum integer type) |
| `enum { N = 4 };` (no name) | `pub const N: c_int = 4;` |
| `union U { .. };` | `pub c union U { .. }` |
| `struct T;` used only through `T*` | `pub c opaque T;` (pointer-only) |
| `typedef int (*cb)(int);` | `pub type cb = extern C fn(c_int): c_int;` (`cb?` in signatures) |
| `unsigned a : 3;` | `@layout::bits(3) pub a: c_uint;` |
| `float __attribute__((ext_vector_type(4)))` | `f32x4` (a vector of 64-512 bits; others not bound) |
| `VK_DEFINE_NON_DISPATCHABLE_HANDLE(VkBuffer)` | `pub distinct VkBuffer: u64;` |
| `#define MAX 64` / `#define SCALE 2.5` | `pub const MAX: c_int = 64;` / `pub const SCALE: f64 = 2.5;` |

A `distinct` over an integer crosses a C signature as that integer: build a handle with
`VkBuffer.from_repr(v)`, read it with `h.repr()`. A macro is bound when clang evaluates its body to
an integer or a finite floating constant, with the C type of that value; function-like macros and
macros that expand to strings, types or anything else are listed with `E0606`; empty macros (include
guards, flags) are ignored. What cannot be bound (variadic functions, `long double`, globals,
unnamed padding bit-fields, packed unions) is listed in a `// Not bound:` comment at the
end of the file.

The header is untrusted input. No default include path is searched: every file it opens must lie
under the header's own directory, an `--include DIR` or the `--sysroot DIR`, else nothing is
written. `--define NAME[=VALUE]` sets macros. Two C names that land on one Crux name (a
`struct stat` beside a function `stat`) are `E0611`. The file named by `--out` and its manifest are
the only writes. libclang is loaded only by this command (`CLYNX_LIBCLANG` overrides the path the
build found; the older `CRUX_LIBCLANG` is read when `CLYNX_LIBCLANG` is unset); every other
`clynx` command runs without it.

### Manifest, skip report and cache

Beside `shapes.cx` bind-c writes `shapes.bind-c.toml` (`schema_version = 1`). It lists every header
the parse opened (include root index, relative path, BLAKE3 digest), the cache key, a digest of the
output and one `[[item]]` per bound item: where it came from (`origin`), `linkage` / `conv` /
`ownership = "unknown"` for functions, `size` / `align` / field `offset_bits` for records, and the
`nullability` of each C pointer (`nonnull` / `nullable` from `_Nonnull` / `_Nullable`, else
`unspecified`). Every declaration not bound is a `[[skipped]]` entry and a
`warning: bind-c: not bound: <kind> <name>: <reason>` line on stderr (macros: `E0606`).

Running the same command again re-reads the listed headers; when the key (generator version,
target, module, include roots, defines, the libclang file and every header's bytes) and the output
are unchanged it prints `bind-c: shapes.cx is up to date`, repeats the skip report and does not load
libclang. Any change regenerates. The manifest is treated as untrusted: a malformed one is reported
(`warning: bind-c: ignoring shapes.bind-c.toml: <reason>`) and rewritten.

### Binding a real SDK

SDK and C runtime directories that a header includes but that you do not want bound go in
`--system-include DIR`: they are searched like the sysroot and trusted, yet nothing in them becomes
a binding unless the bound header uses one of its types.

bind-c runs clang with `-nostdinc`, so clang's own headers (`<stddef.h>`, `<stdint.h>`, which
`vulkan_core.h` includes through `vk_platform.h`) must be named too: pass
`--system-include "<clang resource dir>/include"`, where the resource dir is the output of
`clang -print-resource-dir`. Without it the bind fails with a file-not-found error.

```text
clynx bind-c --header "%VULKAN_SDK%/Include/vulkan/vulkan_core.h" --module vk ^
    --include "%VULKAN_SDK%/Include" ^
    --system-include "<clang resource dir>/include" --target windows-x64 --out src/vk.cx
clynx bind-c --header "<Windows Kits>/Include/<ver>/um/Windows.h" --module win ^
    --define WIN32_LEAN_AND_MEAN --define UNICODE ^
    --include "<Windows Kits>/Include/<ver>/um" --include "<Windows Kits>/Include/<ver>/shared" ^
    --system-include "<Windows Kits>/Include/<ver>/ucrt" --system-include "<MSVC>/include" ^
    --system-include "<clang resource dir>/include" --target windows-x64 --out src/win.cx
```

`vulkan_core.h` gives about 5,000 items in 1 s; lean `Windows.h` about 24,000 in 7 s, with ~4,000
skips (function-like and string macros, non-const globals). A `static const`
global with a constant initializer (Vulkan's 64-bit flag bits) becomes a `pub const`. An array
parameter (`const float blendConstants[4]`) is a nullable pointer to its element, as in C. A
record whose clang layout needs `__declspec(align)` / `#pragma pack` gets `@layout::align(N)` /
`@layout::packed(N)`; a C11 anonymous member (`union { .. };`) becomes a field
`anonymous` (`anonymous1`, ..) of a generated record `Outer_0` (`Outer_1`, ..), and a field of an
unnamed record type (`struct { .. } inner;`) a record `Outer_inner`; a record bind-c cannot reproduce byte for
byte (a hidden aligned member, a packed union) is skipped, never bound with a wrong layout. Each binding module owns its copy of a
shared C type: `vk::HWND__` and `win::HWND__` are different Crux types.

### From `clynx.toml`: `[c-import.<name>]`

A project can name its headers in `clynx.toml` instead of committing bind-c output:

```toml
[c-import.vk]
header = "c/vk.h"                      # inside the package
include = ["${VULKAN_SDK}/Include"]    # bound roots
system_include = []                    # trusted, not bound
define = ["VK_NO_PROTOTYPES"]
clang_builtins = true                  # libclang's own stddef.h / stdint.h
```

Source imports it as `import c::vk;` (`module = "vk::raw"` picks another path). `clynx build` /
`run` / `test` run bind-c into `.clynx/c-import/` when an input changed and leave libclang unloaded
otherwise; `clynx check` and the editor only read that cache and report `PKG0002` (run a build)
when it is empty. An `include` or `system_include` entry is a package path, `${NAME}` or `${NAME}/sub`: the
environment variable must hold an absolute path, `sub` may not contain `..`, and the resolved
directory (links followed) must stay inside the variable's value.

Each build records the table in `clynx.lock` (`[[c_import]]`: generator version, digest of the
package's own headers, digest of the generated `.cx`, per target). `clynx build --locked` fails
with `PKG0007 [c-import.vk] drifted from clynx.lock (headers)` (or `generator` / `output`) instead of
updating it, so CI catches a header edit nobody rebuilt. Any byte change counts, a comment too
(line ends do not: CRLF and LF checkouts digest the same). `clynx check --locked` holds the cache
to the same rows without running bind-c.

`clynx bind-c --vendor` generates every table and copies each `.cx` and its manifest under
`vendor/c-import/`. From then on that module root is read from `vendor/`: builds, checks and the
editor never run bind-c and need no libclang. Re-run `clynx bind-c --vendor` after a header change.
The headers are still compared with the digests the vendored manifest recorded: after an edit,
`clynx build --locked` and `clynx check --locked` fail with
`PKG0007 [c-import.vk] drifted from clynx.lock (headers): a header changed since it was vendored`,
and a build without `--locked` warns and keeps using the vendored output as it is. The table's
options are compared too: the vendored manifest records a digest of the `bind-c` options (target,
module, header and include paths relative to the package or to their `${NAME}` root, `define`s,
`clang_builtins`, `dylib_table`), so a
`define` added or a `header` switched in `clynx.toml` after vendoring fails the same way with
`(options)` (a define can change a struct's layout without touching a header byte). A vendored
manifest written before this check existed has no options digest and is held to its headers only
(a build without `--locked` warns; re-run `clynx bind-c --vendor`). Header bytes outside the
package (an SDK or other `${NAME}` root) are not checked for vendored tables: they differ per
machine. For a table built into the cache, `clynx check --locked` compares the options too and
fails with `(options)` and the hint `run clynx build` after a `clynx.toml` edit not yet built.
`--locked` reports an edited vendored `.cx` as drifted output.

Names: a project whose manifest is `clynx.toml` uses `clynx.lock` and the `.clynx/` state
directory (`.clynx/c-import/`, `.clynx/build/`). A project still on `crux.toml` keeps `crux.lock`
and `.crux/` until `clynx migrate`; a directory holding both manifests is `PKG0001`. Environment
variables are read as `CLYNX_<NAME>` first, then the older `CRUX_<NAME>`.

bind-c gives libclang 600 s per header (`--timeout SECONDS` on the command line); a header that
never finishes parsing is an error, not a hang.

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

On ARM64 (Linux, macOS and Windows, the AAPCS64 convention) a record of one to four members of
the same floating-point type (`f16`, `bf16`, `f32`, `f64`, mixing `f16` and `bf16` is allowed)
or the same 8- or 16-byte `Simd` size, with no padding, travels in that many vector registers
(`v0`-`v7`). Any other record of at most 16 bytes uses one or two integer registers (a
16-byte-aligned one an even pair, like `i128`); a larger record passes as a pointer to a caller
copy and comes back through a hidden pointer (`x8`). The IR of every shape is checked against
clang on all three ARM64 targets.

On x86_64 a record holding `f16` / `bf16` (and on Linux / macOS one holding a `Simd`) is refused
by value for now (`E0609`, "pass a pointer"). The compiler never guesses a convention it does
not implement.
