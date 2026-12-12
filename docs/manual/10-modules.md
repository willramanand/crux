# Modules, `pub` and imports

Every Crux file is one module. A module's path is its place below the module root: `shapes::geometry` lives in
`shapes/geometry.cx`. There are no header files and no textual includes (unlike C), and no `mod` tree to
declare (unlike Rust): an `import` finds the file, and only items marked `pub` are visible outside it.

## A module and its importer

```crux file=shapes/geometry.cx
module shapes::geometry;

pub const unit: i32 = 1;

pub struct Size {
    pub width: i32;
    pub height: i32;
    id: i32;
}

pub fn square(side: i32): Size {
    return { width: side, height: side, id: unit };
}

pub fn area(size: &Size): i32 {
    return size.width * size.height;
}

fn checksum(size: &Size): i32 {
    return size.id;
}
```

```crux run expect-exit=14 file=main.cx
module modules::app;

import shapes::geometry;
import shapes::geometry::Size;
import shapes::geometry::area as measure;
import shapes::geometry as geo;

fn main(): i32 {
    let size: Size = geometry::square(3);
    let other = geo::square(2);
    return measure(&size) + geo::area(&other) + geometry::unit;
}
```

- `module a::b;` is the first line of every file. The importer's own name is free; an imported file must
  declare the path it was found at.
- `import shapes::geometry;` binds the last segment, `geometry`, as a module name: its items are
  `geometry::square`, `geometry::unit`.
- `import shapes::geometry::Size;` imports one item (a type, function or constant) under its own name.
- `as` renames either form: `import shapes::geometry as geo;`, `import shapes::geometry::area as measure;`.
- Imports are explicit. A full path that was never imported (`shapes::geometry::unit` with no `import`) is
  `E0110`, and so is an import with no file behind it.
- Here `main.cx` sits at the module root. `cruxc run main.cx` uses the entry file's directory as the root;
  `--module-root DIR` names another one (chapter 2).

### Grouped imports

Several imports that share a path prefix can be written once, with the names in braces (Rust's `use a::{..}`):

```crux file=shapes/geometry.cx
module shapes::geometry;

pub const unit: i32 = 1;

pub struct Size {
    pub width: i32;
    pub height: i32;
}

pub fn square(side: i32): Size {
    return { width: side, height: side };
}

pub fn area(size: &Size): i32 {
    return size.width * size.height;
}
```

```crux run expect-exit=10 file=main.cx
module modules::grouped;

import shapes::{geometry, geometry::{Size, area as measure, unit}};

fn main(): i32 {
    let size: Size = geometry::square(3);
    return measure(&size) + unit;
}
```

- `import a::{X, b::Y as Z};` means exactly `import a::X; import a::b::Y as Z;`: each name in the group is
  one ordinary import (module or item, `as` allowed), groups nest, and a trailing comma is fine. `pub import`
  and `@target::..` apply to every name in the group.
- An empty group (`a::{}`) and a glob (`a::*`) are `E0003`; a name listed twice is the `E0101` of any two
  imports binding one name.
- `crux fmt` keeps the group as written (no sorting): on one line when it fits, else one item per line.

### Unused imports

`cruxc check --lint` and the editor warn `W0922` on an `import` whose name the module never uses; the
editor's quick fix deletes a flat one (for one name of a group, delete that name). Builds never run the
lint, so it costs nothing there.

- A `pub import` is a re-export, never unused.
- An import counts as used when its name appears anywhere after the imports, including comments, doc links
  and inactive `@target` blocks, so code for another target keeps its imports.
- An import that a method call resolves through (a `T impl I;` statement and its methods in that module)
  counts as used, and so does a module import of a module with `export` functions (the import links them).

## Visibility

`pub` works per item and per field. Without it, a function, type, constant or field is private to its module.
Struct fields are private by default even in a `pub struct`, so a module can hand out values whose insides
only it can touch: `Size.id` above is readable inside `shapes::geometry`, never outside.

Using a private item from another module is `E0111`:

```crux file=shapes/geometry.cx
module shapes::geometry;

pub struct Size {
    pub width: i32;
    id: i32;
}

pub fn square(side: i32): Size {
    return { width: side, id: 7 };
}
```

```crux expect-error=E0111 file=main.cx
module modules::private_field;

import shapes::geometry;

fn main(): i32 {
    let size = geometry::square(3);
    return size.id;
}
```

A private field also means other modules cannot build the struct with `{ ... }` (also `E0111`): they call a
`pub fn` the owning module provides (`square` here), the way a Rust module hides fields behind a constructor.

### Package visibility

`pub(pkg)` sits between private and `pub`: the item, method or struct field is visible to every module of
its own package and to no other package (like Rust's `pub(crate)` or C#'s `internal`). Helpers that several
modules of a library share stay out of its public API without one giant module.

```crux file=shapes/parts.cx
module shapes::parts;

pub(pkg) fn double(x: i32): i32 {
    return x * 2;
}

pub struct Box {
    pub(pkg) raw: i32;
}
```

```crux run expect-exit=6 file=main.cx
module modules::package_items;

import shapes::parts::double;
import shapes::parts;

fn main(): i32 {
    let b = parts::Box { raw: 3 };
    return double(b.raw);
}
```

- From another package, naming a `pub(pkg)` item (import or qualified path), field or method is `E0111`.
- A `pub import` cannot re-export a `pub(pkg)` item (`E0111`): it would leak it to other packages.
- `pub(pkg)` works on top-level declarations, methods and struct fields; on an enum payload field it is
  `E0003`. A program built without a source plan is one package.

## Re-exports

A plain `import` is private to the importing module: its importers never see the name. `pub import` makes a
module a facade that re-exports another module's `pub` item:

```crux file=shapes/geometry.cx
module shapes::geometry;

pub struct Size {
    pub width: i32;
}

pub fn square(side: i32): Size {
    return { width: side };
}
```

```crux file=shapes.cx
module shapes;

pub import shapes::geometry::Size;
pub import shapes::geometry::square;
```

```crux run expect-exit=5 file=main.cx
module modules::facade;

import shapes;
import shapes::square;
import shapes::geometry;

fn width(size: geometry::Size): i32 {
    return size.width;
}

fn main(): i32 {
    let size: shapes::Size = square(2);
    return width(size) + shapes::square(3).width;
}
```

- A re-export is the original declaration, never a copy: `shapes::Size` and `geometry::Size` are one type,
  and go-to-definition, hover and rename land on `shapes/geometry.cx`.
- Only `pub` items re-export (`E0111` otherwise). Importing through a facade a name it imported without
  `pub` is `E0110`. `pub import` of a whole module is not implemented yet (`E0901`): re-export its items.
- The build cache keys an importer on the module that defines each item it imports, not on the facade, so
  editing an item it never uses does not rebuild it.
- `std::memory` is such a facade: `Heap`, `Layout`, `Allocator` and the rest live in `std::memory::core`,
  `AllocRef` in `std::memory::alloc_ref`, and `import std::memory::AllocRef;` names them all.

## The path must match the file

An imported file that declares a different module than its path says is `E0112`:

```crux file=shapes/geometry.cx
module shapes::geometric;

pub fn side(): i32 {
    return 2;
}
```

```crux expect-error=E0112 file=main.cx
module modules::mismatch;

import shapes::geometry;

fn main(): i32 {
    return geometry::side();
}
```

The first module component `std` belongs to the shipped standard library. Declaring
`module std;` or `module std::tools;` in a local file produces `E0116`, even in a
standalone entry file. Use a project root such as `module app::tools;` and keep
imports aligned with the file layout. A path such as `app::std` is valid.
The `--std-root` option chooses documentation checks only. Explicit source plans
must also avoid `std` as a package ID or dependency alias (`E0005`).
Package manifests and `clynx add` reject the dependency alias `std` with
`PKG0004`. Other aliases such as `stdlib` remain valid.

The compiler reports `E0113` for a dependency alias that clashes with a local
module and `E0114` when a module resolves outside the declared root. See chapter 13
for the full list.

## Packages

A `clynx` project (chapter 2) uses `clynx.toml` and `clynx.lock` (legacy `crux` / `crux.toml` / `crux.lock`
projects remain supported). A project can depend on another package; dependencies are declared in
`clynx.toml` and imported by alias like a module, exposing the entry file's `pub` items:

```text
# vortex-packer/crux.toml
[package]
name = "vortex-packer"
version = "0.1.0"
entry = "src/main.cx"

[dependencies]
vortex_common = { path = "../vortex-common", version = "0.1.0" }
```

```crux ignore
module main;
import vortex_common;

fn main(): i32 {
    if (vortex_common::value() == 42) {
        return 0;
    }
    return 1;
}
```

The block above is not run here because it needs the second package: the full example is
`examples/packages/` (`clynx run --manifest-path examples/packages/vortex-packer/crux.toml --offline`).
`clynx fetch` writes the lockfile (`clynx.lock` or `crux.lock`) and `--locked` refuses to change it.

A dependency can also come from git, selected by commit hash, tag, branch, or SemVer requirement:

```toml
[dependencies]
rhift = { git = "https://example.com/rhift.git", rev = "0123456789abcdef0123456789abcdef01234567" }
weft = { git = "git@github.com:org/clynx-packages.git", tag = "weft-v0.1.0", package = "weft" }
kit = { git = "https://example.com/kit.git", version = "^1.2" }
bleed = { git = "ssh://git@example.com/org/bleed.git", branch = "main", subdir = "packages/bleed" }
```

- **Ref selectors (mutually exclusive: exactly one required with `git`)**:
  - `rev`: a full 40- or 64-digit lower-case commit hash, or a short 7..63-digit lower-case hex
    prefix (ambiguous commit prefixes fail with an explicit ambiguous-prefix diagnostic rather than
    silently resolving a ref).
  - `tag`: an exact git tag name (`refs/tags/<tag>`; annotated tags are peeled to their target
    commit OID).
  - `branch`: a git branch name (`refs/heads/<branch>`).
  - `version`: a SemVer 2.0.0 requirement (`^`, `~`, `>=`, `<=`, `>`, `<`, `=`, exact `X.Y.Z`, `*`,
    comma-separated AND, and explicit pre-release comparators), picking the highest matching tag.
    With `package = "<pkg>"`, `<pkg>-vX.Y.Z` / `<pkg>-X.Y.Z` tags take priority when present; with
    `subdir = ".../<name>"`, `<name>-vX.Y.Z` / `<name>-X.Y.Z` tags match first and fall back cleanly
    to bare `vX.Y.Z` / `X.Y.Z` tags. If multiple packages in the graph depend on the same git
    target, compatible constraints resolve to a single shared commit and incompatible constraints
    fail with `PKG0001` naming both requirers.
- **Monorepo selectors (at most one optional)**:
  - `subdir`: a safe package-relative subdirectory inside the repository checkout (`/`-separated, no
    `..`, `\`, `:`, or symlink escapes).
  - `package`: locates the workspace member or nested package inside the repository whose
    `[package].name` matches (fails `PKG0001` if missing or ambiguous).

The manifest keeps your human selector (`tag`, `branch`, `version`, or short `rev`), while the
lockfile always pins the resolved full commit OID and the BLAKE3 checksum of its checkout tree (plus
`subdir` when nested). `clynx fetch` (or the first plain build) checks the commit out into a shared
cache (`CLYNX_HOME` / `CRUX_HOME`, else your user cache directory); subsequent plain builds (`build`,
`run`, `test`, `check`) reuse the locked commit and **never** silently re-resolve `branch`, `tag`,
`version`, or short `rev`.

- `--locked`: verifies against the pinned lock and refuses (`PKG0007`) if the lock is missing or
  stale, a cached checkout's checksum drifted, or (when online) a `tag` selector (or
  `version`-selected tag) moved upstream or vanished.
- `--offline`: resolves strictly from the warm cache and lockfile with zero network calls; a cold
  cache or uncached ref resolution is `PKG0002`.
- Security: accepts `https://`, `ssh://`, `file://`, and SCP-style `user@host:path` private SSH
  URLs (brackets, backslashes, leading `-` in host/user/path, and `..` traversal are rejected).
  Manifests loaded from non-`file://` remote git checkouts cannot declare `file://` git
  dependencies, `protocol.file.allow` is enabled only for direct `file://` URLs (`never` for
  remote URLs), `--` separates options from URLs, selector strings are strictly validated, and git
  runs without system/global config, hooks, filters, submodules, or terminal prompts (private SSH
  uses your configured SSH agent/keys).

```text
clynx add <alias> --git <url> (--rev <hash> | --tag <tag> | --branch <branch> | --version <req>) [--subdir <dir> | --package <pkg>]
clynx update [alias]
```

`clynx add` updates `[dependencies]` in `clynx.toml` cleanly while preserving comments and formatting
elsewhere in the file (rejecting `[dependencies.<alias>]` subtables or dotted keys with `PKG0001`),
then resolves and updates the lockfile (`--locked` still permits an identical no-op `add` and
refuses changes). `clynx update [alias]` re-resolves `branch`, `tag`, `version`, and short `rev`
selectors from the remote (refusing `--offline` when remote lookup is needed), emits a clear warning
if a previously locked `tag` moved to a different commit SHA, and fails `PKG0007` if an unchanged
commit's cached checksum drifted.

Several packages in one repository share one lock through a workspace: the root `clynx.toml` lists
them (it may also hold a `[package]` of its own).

```toml
[workspace]
members = ["engine", "tools/packer"]
```

`clynx fetch` at the root writes one lockfile there for every member; `clynx build` inside a member
uses that lock and builds only that member and what it depends on.

Not yet: module re-exports (`pub import a::b;`), glob imports, import
cycles (`E0901`: two modules cannot import each other). `std::...` paths always resolve to the shipped
standard library; a local `std/` tree is `E0116` (`examples/imports/` uses a local `kit/` tree).
