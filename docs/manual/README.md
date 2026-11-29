# The Crux Programmer's Manual

A guide to Crux for C, C++ and Rust programmers. It covers what the prototype compiler (`cruxc`) accepts today;
the language spec (`docs/Crux_Language_Spec.md`) stays the authority on edge rules.

Design + authoring rules: `docs/architecture/manual.md`. Chapters land in ROADMAP `## M` step "M1 chapters".
Static site: `python scripts/build_manual.py` (output `build/manual-site/`, offline, no JS).

## Chapters

| # | Chapter | Status |
|---|---|---|
| 01 | [Tour](01-tour.md) | written |
| 02 | [Toolchain: `cruxc`, `crux` projects, `crux fmt`](02-toolchain.md) | written |
| 03 | [Types and numeric checks](03-types.md) | written |
| 04 | [Structs and methods](04-structs-methods.md) | written |
| 05 | [Ownership and moves](05-ownership.md) | written |
| 06 | [Borrowing and `from`](06-borrowing.md) | written |
| 07 | [Cleanup: `defer` and destructors](07-cleanup.md) | written |
| 08 | [Optionals, enums and `match`](08-optionals-enums.md) | written |
| 09 | [Errors: `fails` and `try`](09-errors.md) | written |
| 10 | [Modules, `pub` and imports](10-modules.md) | written |
| 11 | [Arrays and views](11-arrays-views.md) | written |
| 12 | [Targets and `@target`](12-targets.md) | written |
| 13 | [Reading diagnostics](13-diagnostics.md) (error code index) | written |
| 14 | [Unsafe and raw memory](14-unsafe-raw-memory.md) | written |
| 15 | [Interior mutability: `InteriorMut`, `Cell`](15-interior-mutability.md) | written |
| 16 | [Operators on your own types (`std::ops`)](16-operators.md) | written |
| 17 | [C interop: `extern C` / `export C`](17-c-interop.md) | started (R6a.1) |
| 18 | [Functions as values: `fn(A): R` and closures](18-closures.md) | started (R4d d2) |
| 19 | [Collections: `ArrayList`, hashing](19-collections.md) | started (R5.4c, R5.10a) |
| 20 | [Input, output and exit: `std::io`, `std::process`](20-io.md) | started (R6a.2a) |
| 21 | [OS and files: `std::env`, `std::path`, `std::fs`](21-os-files.md) | written (R6a.5) |
| 22 | [Atomics and statics: `std::atomic`, `static`](22-atomics.md) | written (H4.5) |
| 23 | [Threads: `std::thread`](23-threads.md) | started (R8.1) |
| 24 | [SIMD: `Simd<T, N>`](24-simd.md) | started (H7.3) |
| 25 | [Native interop: COM, `BSTR`, binding overlays](25-native-interop.md) | written (H9.6) |
| 26 | [Async: `std::task`, `async fn`, `await`](26-async.md) | started (R9) |
| 27 | [User annotations and `const for`](27-annotations.md) | written (UA) |
| 28 | [Networking, cryptography, and compression](28-net-crypto-compress.md) | written (NC) |
| 29 | [Formatting text: `$".."` holes and `std::fmt`](29-formatting.md) | started (R5.9b) |

## "Which one" tables (simplicity-review.md D-C222)

Where Crux keeps more than one tool for a job, the owning chapter carries one decision table (job -> tool -> why):

- Cleanup (ch 07, with R4b b4 / b5): destructor `drop T { }` / `defer` / `linear` must-finish (`errdefer` cut, SA.8).
- Interior mutability (ch 15): `InteriorMut` / `Cell` / `Atomic` / `Mutex` / `Once` / `MainThread` / `Shared` +
  `Weak` / `Store` + `Handle`. Ch 15 has the GE.1b table; later rows join it as each type lands.
- Calls (functions chapter, with V0 / L): plain parameters / options struct with field defaults + contextual
  initializer (L6 cut, D-C200) / `params` variadics / `$"..."` handlers.

## Authoring rules (short)

- Every ` ```crux ` block is compiled by the `manual-doctest` ctest. Mark the mode in the fence:
  `compile` (default), `run`, `run expect-exit=N`, `run expect-output` (followed by an ` ```output ` block),
  `expect-error=E0204`, `run expect-panic="integer overflow"`, or `ignore`.
- A block is a whole file. Show only syntax `cruxc` accepts today; planned features get one "Not yet" line
  that points at the ROADMAP phase.
- Change a chapter in the same commit as the feature it describes.
- `expect-output` works in the runner but no chapter uses it until a print / stdout builtin exists (the runtime
  writes only stderr today); until then chapters use `expect-exit`, `expect-error` and `expect-panic`.
- Multi-file example: back-to-back blocks with `file=path/x.cx` (only blank lines between) form one module tree;
  the last one is the entry file and carries the mode. Any prose between two `file=` blocks starts a new example.

## Live examples

These blocks are run by `manual-doctest`, so they double as a check of the runner against the real compiler.

A program that only has to type-check (`crux`, `crux compile`):

```crux
module manual::check;

fn double(value: i32): i32 {
    return value * 2;
}

fn main(): i32 {
    return double(21);
}
```

`main(): i32` is the process exit code today, so `run expect-exit=N` is the output check:

```crux run expect-exit=42
module manual::exit;

fn main(): i32 {
    return 42;
}
```

A rejected program names its diagnostic code, never its message:

```crux expect-error=E0102
module manual::mismatch;

fn main(): i32 {
    let flag: i32 = true;
    return flag;
}
```

A runtime trap names its category:

```crux run expect-panic="integer overflow"
module manual::overflow;

fn increment(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = increment(255);
}
```
