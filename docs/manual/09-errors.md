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

Deferred calls and destructors cannot fail: deferring a fallible call is `E0303`. `T fails E` is the same type as
`Result<T, E>`, the spelling to use inside other types: `Result<i32, ReadError>?` is an optional result, and
`fn read(): Result<i32, ReadError>? fails ReadError` nests one result in another. Each layer carries its own
must-handle rule.
