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

`cruxc build|run FILE.cx --sanitize=address` (Windows for now) builds with AddressSanitizer; its runtime
DLL is copied beside the executable. A sanitizer this compiler or target cannot build is `E0816`.
`--unsafe-checks=on|off` turns the raw pointer run-time checks (`P0008`, [chapter 14](14-unsafe-raw-memory.md#unsafe-checks))
on or off; they are on by default and off with `--release`. The setting is part of the build cache key.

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
| `crux build [--release]` | build to `.crux/build/dev/` (or `.crux/build/release/`) |
| `crux run [--release]` | build, then run the entry program |
| `crux test [--release]` | build and run every `tests/*.cx` as its own program; exit 0 = pass |
| `crux add ALIAS --path DIR` | add a local path dependency, imported as `ALIAS` |
| `crux fetch`, `--locked`, `--offline` | prepare / freeze the lock; never fetch silently |

A test is a plain program with `fn main(): i32`; returning non-zero fails it. A minimal `tests/smoke.cx`:

```crux run
module smoke;

fn main(): i32 {
    return 0;
}
```

Not yet: a test framework with assertions and test functions (needs the standard library, ROADMAP R5).
Not yet: registry packages; dependencies are local paths today.

## `crux fmt`

`crux fmt` formats every `.cx` file of the package in place. One style, few options; it never changes
what a program means (it re-parses and checks its own output before writing).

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
