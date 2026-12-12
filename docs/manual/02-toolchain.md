# The toolchain

Crux ships two programs:

- `cruxc`, the compiler. It takes one entry file and compiles it plus the modules it imports.
- `crux`, the project tool. It reads a `crux.toml` package, resolves dependencies, and drives `cruxc`. It also
  hosts the formatter (`crux fmt`) and the language server (`crux lsp`).

`cruxc --help` and `crux --help` print the full option lists; this chapter covers the everyday ones.

## `cruxc`: one file in

| Command | What it does |
|---|---|
| `cruxc check FILE.cx` | parse, type-check and borrow-check; no code generated |
| `cruxc build FILE.cx [-o PATH] [--release]` | build a native executable |
| `cruxc run FILE.cx [--release]` | build, then run it; the exit code is the program's |
| `cruxc capabilities [--format json]` | what this compiler supports (features, targets) |

`cruxc build|run FILE.cx --sanitize=address` builds with AddressSanitizer (Windows and Linux); on
Windows its runtime DLL is copied beside the executable. `--sanitize=thread` (Linux only) builds with ThreadSanitizer
([chapter 23](23-threads.md#finding-data-races---sanitizethread)). A sanitizer this compiler or
target cannot build is `E0816`.
`--unsafe-checks=on|off` turns the raw pointer run-time checks (`P0008`, [chapter 14](14-unsafe-raw-memory.md#unsafe-checks))
on or off; they are on by default and off with `--release`. The setting is part of the build cache key.
`--deny-panic-from=SYM,..` (with an optional `--panic-allowlist=FILE`) on `check`, `build` and `run`
proves the named `export C fn`s reach no panic (`E0613`, [chapter 17](17-c-interop.md#proving-an-entry-never-panics---deny-panic-from)).

Every example in this manual is checked with exactly these commands. Take a file:

```crux run expect-exit=7
module toolchain::hello;

fn main(): i32 {
    return 7;
}
```

- `cruxc check hello.cx` prints nothing and exits 0 when the program is valid.
- `cruxc build hello.cx` writes `.crux/build/toolchain.hello.exe` under the current directory: the binary is
  named after the module, not the file (`-o PATH` picks the path). Debug builds are the default; `--release`
  turns on optimization. Arithmetic stays checked in both.
- `cruxc run hello.cx` builds and runs it; here the exit code is 7.

Useful options:

- `--format json` (check / build): diagnostics as one JSON document on stdout, for tools and editors. Each
  entry has `code`, `severity`, `message` and a `primary_span` (file, line, column, byte range).
- `--module-root DIR`: where imported modules are found (below).
- `--cache-root DIR`: where the build cache lives (default `.crux/compiler` under the current directory).
- `--target NAME`: check for another target (chapter 12). Only the host target generates code today.
- `-j N`: codegen threads (default one per hardware thread).
- `--progress=auto|always|never`: live stage progress on stderr (see Progress below).

### More than one file

`import a::b;` looks for `a/b.cx` below the module root. With `--module-root DIR` the root is explicit:

```crux file=geometry/area.cx
module geometry::area;

pub fn rectangle(width: i32, height: i32): i32 {
    return width * height;
}
```

```crux run expect-exit=24 file=main.cx
module toolchain::shapes;

import geometry::area;

fn main(): i32 {
    return area::rectangle(4, 6);
}
```

`cruxc run main.cx --module-root .` builds both. Only `pub` items are visible from other modules; chapter 10
covers imports, aliases and visibility.

## `crux`: projects

`crux new hello` creates a package:

```text
hello/
  crux.toml      package manifest
  crux.lock      resolved dependency graph (commit it)
  .gitignore     ignores /.crux/
  src/main.cx    entry file
```

`crux.toml` names the package and its entry file:

```text
[package]
entry = 'src/main.cx'
name = 'hello'
version = '0.1.0'
```

`crux new mylib --lib` makes a library instead (`src/lib.cx`, no `main`).

Inside the package directory:

| Command | What it does |
|---|---|
| `crux check` | check the package and its dependencies |
| `crux build [--release]` | build to `.crux/build/dev/` (or `.crux/build/release/`); a library (`src/lib.cx`) is checked, no executable |
| `crux run [--release]` | build, then run the entry program |
| `crux test [FILTER] [--fail-fast] [--release]` | run the package's `test` declarations, then every `tests/*.cx` program. Programs can import the package by name when it makes a valid alias. Use `import my_lib;` for `my-lib`. Reserved names such as `std` get no alias. Use `--fail-fast` to stop at the first failure |
| `crux add ALIAS --path DIR` | add a local path dependency, imported as `ALIAS` |
| `crux add ALIAS --git URL --rev HASH` | add a git dependency pinned to a full commit hash |
| `crux update [ALIAS]` | rewrite `crux.lock` from the manifests; `ALIAS` fetches that git dependency again |
| `crux fetch`, `--locked`, `--offline` | prepare / freeze the lock; never fetch silently |

### Progress

On a terminal, `crux build`, `crux run`, `crux test` and `cruxc` keep one stderr line updated with the stage,
its count and the unit being worked on:

```text
[ 37/412] checking std.hash
[ 12/140] testing app::parse_header  3 failed  4.1s
```

The stages are loading, checking, borrow-checking, codegen (cached code units counted apart) and linking;
`crux test` adds a testing stage and a summary line (passed / failed / skipped, wall time, the slowest
tests). The line is cleared before any diagnostic or test result is printed and at exit.

`--progress=auto` (the default) shows it only when stderr is a terminal, `TERM` is not `dumb`, `CI` is not
set and the output is not `--format json`; anywhere else nothing changes. `--progress=always` forces it:
off a terminal it prints one plain line per finished stage instead (`progress: check 412/412 31 ms`).
`--progress=never` turns it off. The `CRUX_PROGRESS` environment variable takes the same values when the
flag is not given.

### Tests

A `test` declaration is a module item with a string name and a body. It sits next to the code it tests
(it can call private functions) and is compiled only by `crux test`: `crux build` checks it but leaves it
out of the program, so tests cost nothing in a normal build.

```crux
module main;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

test "adds two numbers" {
    assert(add(1, 2) == 3);
    assert(add(-1, 1) == 0, "adding a negative");
}

test "overflow is caught" panics P0001 {
    let big: i32 = 2147483647;
    discard add(big, 1);
}

fn main(): i32 {
    return 0;
}
```

`assert(cond)` and `assert(cond, "message")` work in every build, inside tests and out. A false condition
stops the program with `P0009` at the `assert` call; the panic text holds the message, then the condition
as written:

```crux run expect-panic="assertion failed: sizes match (1 + 1 == 3)"
module main;

fn main(): i32 {
    assert(1 + 1 == 3, "sizes match");
    return 0;
}
```

A test passes when its body returns. `panics P0001` turns it around: the test passes only when the body
stops with that panic code, and fails if it returns or panics with another code. Test names are unique per
module (`E0880`).

`crux test` builds the package with `cruxc --test`, runs the tests in source order and prints one line
each, then a summary. It runs the tests of every module under `src/`, including modules nothing imports:
a test build loads them all.

```text
test main::adds two numbers ... ok
test main::overflow is caught ... ok
test result: ok. 2 passed; 0 failed; 0 skipped; 0 filtered out
```

A panic stops the test program (there is no unwinding), so after a failed test `crux test` starts the
program again at the next test; one failure never hides the rest. `crux test NAME` runs only the tests
whose `module::name` contains `NAME`, and only the test programs whose file stem contains it (`smoke` for
`tests/smoke.cx`); `--exclude NAME` (repeatable) leaves out both by the same rule, and `--tag TAG` runs
only tagged tests, so no test program (programs have no tags). `--format json` adds `test_cases` (module, name, expected panic,
status, message, the test's own stdout / stderr) and `test_summary` to the JSON report. Any failure exits
1 (`PKG0010`).

A test that cannot run here (no GPU, no network) calls `std::test::skip("reason")`: the test ends at once and
is reported as `skipped: reason`, counted apart from passes and failures (`"status": "skipped"`, summary
`skipped`). A skip never fails the run. Outside `crux test` the call prints the reason line and exits 77.

### Test programs

A test program is a plain file in `tests/` with `fn main(): i32`; returning non-zero fails it. `crux test`
runs them after the `test` declarations, several at once, and shows each one's output in file order,
followed by a status line (`program tests/smoke.cx ... ok`, or `FAILED (exit 3)`). A failure (a unit test
or a program) never stops the run: every program runs, then `program result:` counts them and lists each
failed one with its exit code. The run exits 1 when a unit test failed, else with the first failed
program's exit code (`PKG0010`). `--fail-fast` stops at the first failure instead: after failed unit
tests no program runs, and no program after a failed one starts or is shown. A minimal `tests/smoke.cx`:

```crux run
module smoke;

fn main(): i32 {
    return 0;
}
```

Not yet: registry packages; dependencies are local paths today.

## `crux fmt`

`crux fmt` formats every `.cx` file of the package in place. One style, few options; it never changes
what a program means (it re-parses and checks its own output before writing). If this check
fails, the formatter reports `F0001` and leaves the file unchanged.

- `crux fmt FILE|DIR|@LIST`: format the named files instead.
- `crux fmt --check`: report files that need formatting, exit 1, change nothing (for CI).
- `crux fmt --stdin --stdin-filepath PATH`: format stdin to stdout (editors use this).

Every block in this manual is in `crux fmt` style.

## `crux doc`

`crux doc` builds an API doc site for the package from its `///` doc comments into `build/doc/`.
The site is plain files: open `build/doc/index.html` in a browser, no server or network needed.

- `crux doc --out DIR`: write the site to `DIR` instead.
- `crux doc --open`: open `index.html` in the default browser when done.

Pages: an overview (package name, version from `crux.toml`, module list), one page per module and per
struct / enum, an A-Z list of all items (`all.html`), a search box (hidden when JavaScript is off) and
a copy of each source file with line anchors. A doc heading whose id equals an item on the same page
(`## get` beside the method `get`) gets the id `doc-get`: `[x](#get)` links the item, `[x](#doc-get)` the
heading. `cruxc doc FILE --format html --out DIR` is the same for
one file; `cruxc doc FILE --format json` prints the data the site is built from.

## `crux lsp`

`crux lsp` is a language server over stdio. The Zed and VS Code extensions in `editors/` start it for you.
It gives diagnostics as you type, hover, go-to-definition, references, rename, completion, semantic
highlighting, inlay hints, code actions and formatting.

## The `.crux/` directory

Build output and caches live in `.crux/` (inside the package for `crux`, under the current directory for
`cruxc`): `.crux/build/` holds executables, `.crux/compiler/` the per-module cache that makes rebuilds fast.
It is safe to delete; the next build recreates it. Keep it out of version control.
