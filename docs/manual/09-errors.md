# Errors: `fails` and `try`

Recoverable errors are values, as in Rust: a function that can fail says so in its signature, callers must
handle the result, and `try` passes an error up. There are no exceptions. Bugs (overflow, bad index) are
traps instead (chapter 3).

## Fallible functions

```crux run expect-exit=42
module errors::basics;

enum ReadError {
    invalid,
    too_large { limit: i32 },
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn answer(): i32 fails ReadError {
    let value = try read_value(true);
    return ok(value + 2);
}

fn main(): i32 {
    return match answer() {
        ok(value) => value,
        err(error) => 1,
    };
}
```

- `T fails E` is the result type: success `T` or error `E`. `E` is usually an enum. `void fails E` is a
  fallible function with no success value.
- A fallible body returns `ok(value)` (`ok()` for `void`) or `err(error)`; a plain `return value;` is a type
  error (`E0102`, "expected Result<i32,...>").
- `try expr` yields the success value, or returns the error from the current function at once (running its
  deferred calls and cleanup first). The enclosing function must fail with the same error type: `try` in a
  function that cannot fail is `E0302`.
- `match` with `ok(name)` and `err(name)` arms handles both sides.

## Results must be handled

Ignoring a result is an error, not a warning. A result left unhandled at scope exit (or overwritten) is
`E0301`:

```crux expect-error=E0301
module errors::unhandled;

enum ReadError {
    invalid,
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn main(): i32 {
    let result = read_value(true);
    return 0;
}
```

To drop a result on purpose, say so with `discard result;`.

```crux run expect-exit=0
module errors::discarded;

enum ReadError {
    invalid,
}

fn read_value(valid: bool): i32 fails ReadError {
    if (valid) {
        return ok(40);
    }
    return err(.invalid);
}

fn main(): i32 {
    let result = read_value(false);
    discard result;
    return 0;
}
```

## `try` needs a fallible caller

```crux expect-error=E0302
module errors::try_outside;

enum ReadError {
    invalid,
}

fn read_value(): i32 fails ReadError {
    return ok(1);
}

fn main(): i32 {
    return try read_value();
}
```

## Mapping errors

There is no implicit conversion between error types. Map one explicitly by matching and returning
`err(...)` of the outer type:

```crux run expect-exit=2
module errors::mapping;

enum ParseError {
    empty,
}

enum LoadError {
    bad_input,
}

fn parse(text_length: i32): i32 fails ParseError {
    if (text_length == 0) {
        return err(.empty);
    }
    return ok(text_length);
}

fn load(text_length: i32): i32 fails LoadError {
    return match parse(text_length) {
        ok(value) => ok(value),
        err(error) => err(.bad_input),
    };
}

fn main(): i32 {
    return match load(0) {
        ok(value) => value,
        err(error) => 2,
    };
}
```

## Wrapping errors

An error enum can declare `name wraps E`: a variant with one field `cause: E`. Inside a function that
`fails` that enum, `try`, `return` and an `=>` body wrap any `Result<_, E>` into it, so no mapping
code is needed. `match` binds the original error as `.io { cause }`:

```crux run expect-exit=7
module errors::wrapping;

enum IoError {
    eof,
}

enum ParseError {
    bad { at: i32 },
}

enum LoadError {
    not_found,
    io wraps IoError,
    parse wraps ParseError,
}

fn read(n: i32): i32 fails IoError {
    if (n < 0) {
        return err(.eof);
    }
    return ok(n);
}

fn parse(n: i32): i32 fails ParseError {
    if (n > 100) {
        return err(.bad { at: n });
    }
    return ok(n);
}

fn load(n: i32): i32 fails LoadError {
    let value = try read(n);
    return parse(value);
}

fn main(): i32 {
    return match load(107) {
        ok(value) => value,
        err(error) => match error {
            .not_found => 1,
            .io { cause } => 2,
            .parse { cause } => match cause {
                .bad { at } => at - 100,
            },
        },
    };
}
```

Wrapping is one step: if `LoadError` wraps `Inner` and `Inner` wraps `IoError`, a `fails LoadError`
function cannot `try` an `IoError` (`E0305`; map it explicitly). The wrapped type is an exact nominal
type: optionals, references and results cannot be wrapped (`E0305`), and two variants cannot wrap the
same type (`E0304`). A generic enum may wrap one of its type parameters only in its sole `wraps`
variant (`E0304`), so no instance can wrap one type twice. An explicit `err(...)` never wraps.

```crux expect-error=E0304
module errors::wrap_twice;

enum IoError {
    eof,
}

enum LoadError {
    first wraps IoError,
    second wraps IoError,
}

fn main() {}
```

### C handles and std errors

`wraps` is the one way an error changes type (there is no `map_err`): a C wrapper declares its
own enum, wraps the std errors it can meet (`alloc wraps AllocError`) and `try`s them; a null C
handle becomes its own variant through `ok_or` (`import std::option;`, the one `T?` to
`T fails E` step), and `try new` is the `new` that fails `AllocError` instead of stopping the
program:

```crux run expect-exit=0
module errors::ffi;

import std::collection::ArrayList;
import std::memory::AllocError;
import std::option;

struct Device {
    handle: u32*;
}

enum DeviceError {
    no_device,
    alloc wraps AllocError,
}

fn find_device(slot: u32*, present: bool): u32*? {
    if (present) {
        return slot;
    }
    return null;
}

fn open(present: bool): usize fails DeviceError {
    var names = ArrayList<u8>.new();
    try names.try_reserve(64); // AllocError -> DeviceError.alloc
    var slot: u32 = 0;
    let handle = try find_device(&raw mut slot, present).ok_or(DeviceError.no_device);
    let device = try new Device { handle: handle }; // out of memory -> DeviceError.alloc
    return ok(names.capacity());
}

fn main(): i32 {
    return match open(false) {
        ok(n) => 1,
        err(e) => match e {
            .no_device => 0,
            .alloc { cause } => 2,
        },
    };
}
```

Deferred calls and destructors cannot fail: deferring a fallible call is `E0303`. `T fails E` is the same type as
`Result<T, E>`, the spelling to use inside other types: `Result<i32, ReadError>?` is an optional result, and
`fn read(): Result<i32, ReadError>? fails ReadError` nests one result in another. Each layer carries its own
must-handle rule.
