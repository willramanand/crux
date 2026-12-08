# Targets and `@target`

Platform-specific code in Crux is chosen by declaration, not by a preprocessor. A declaration can carry
`@target::...` conditions; the compiler keeps the ones that match the target it is checking for and drops the
rest before name lookup and type checking. This is Rust's `#[cfg(target_os = "...")]`, not C's `#ifdef`:
every alternative is still parsed, so a syntax error in Linux-only code fails a Windows build too.

## Choosing a definition

```crux run expect-exit=0
module targets::select;

@target::os("windows")
fn platform(): i32 {
    return 1;
}

@target::os("linux")
fn platform(): i32 {
    return 2;
}

@target::os("macos")
fn platform(): i32 {
    return 3;
}

@target::family("posix")
@target::arch("aarch64")
fn arm_posix(): bool {
    return true;
}

fn main(): i32 {
    if (platform() > 0) {
        return 0;
    }
    return 1;
}
```

- The predicates are exactly `os`, `arch` and `family`, each with one string literal:
  - `os`: `"windows"`, `"linux"`, `"macos"`.
  - `arch`: `"x86_64"`, `"aarch64"` (`"arm64"` is `E0121`, even though profile names say `arm64`).
  - `family`: `"windows"`, `"posix"` (Linux + macOS). `posix` is a family, not a promise of identical APIs:
    Linux-only code should test `os("linux")`.
- Stacked conditions are AND: `arm_posix` exists only on Linux or macOS on ARM64.
- Conditions attach to functions, methods, structs, enums, constants, imports, block statements, enum
  variants and match arms (next section). Struct fields and expressions cannot carry them.
- A target where no alternative is active has no definition at all: calling `platform()` there is an unknown
  name (`E0100`), so cover every target you build for.

## Combining conditions, blocks, variants and arms

`any`, `all` and `not` combine predicates; `abi`, `env`, `endian` and `pointer_width` test the rest of the
target model. A condition on a block statement keeps or drops that block; on an enum variant it keeps or drops
the variant, and a `match` arm naming a gated variant repeats the variant's condition:

```crux run expect-exit=0
module targets::blocks;

enum Backend {
    @target::os("windows") d3d12 { adapter: i32 },
    @target::not(os("windows")) vulkan { version: i32 },
    headless,
}

fn pick(): Backend {
    @target::os("windows") {
        return .d3d12 { adapter: 0 };
    }
    @target::all(family("posix"), pointer_width("64")) {
        return .vulkan { version: 13 };
    }
    return .headless;
}

fn main(): i32 {
    return match pick() {
        @target::os("windows") .d3d12 { adapter } => adapter,
        @target::not(os("windows")) .vulkan { version } => version - 13,
        .headless => 0,
    };
}
```

- The `match` has no catch-all and is exhaustive on every target: inactive variants are gone before the
  check. Implicit discriminants still count inactive variants, so a `c enum` keeps one C ABI everywhere.
- An arm whose condition does not repeat its variant's condition is `E0122`; using an inactive variant is an
  unknown name with a note naming the condition it needs.

## Conditional imports

An import behind an inactive condition is never opened, so a module that exists only on one platform can be
imported conditionally:

```crux run expect-exit=0
module targets::imports;

@target::os("macos")
import platform::darwin as backend;

fn main(): i32 {
    return 0;
}
```

There is no `platform/darwin.cx` beside this file. Checking it with `--target macos-arm64` would report the
missing module (`E0110`); every other target never looks.

## Errors

Two definitions active for the same target is `E0123`. Conditions have no precedence, so an unconditional
definition next to a conditional one overlaps on every target the condition matches:

```crux expect-error=E0123
module targets::overlap;

fn platform(): i32 {
    return 0;
}

@target::os("windows")
fn platform(): i32 {
    return 1;
}

@target::os("linux")
fn platform(): i32 {
    return 2;
}

fn main(): i32 {
    return platform();
}
```

An unknown predicate is `E0120`, an unknown value `E0121`:

```crux expect-error=E0120
module targets::unknown_predicate;

@target::cpu("x86_64")
fn fast(): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

```crux expect-error=E0121
module targets::unknown_value;

@target::os("win64")
fn fast(): i32 {
    return 1;
}

fn main(): i32 {
    return 0;
}
```

`E0122` is a condition in a place that cannot carry one, or with an argument that is not a string literal.
`E0804` is a `@build::feature("name")` whose name the package's `[features]` table does not declare, or a
`pub` item that only exists when a feature is off (`not(feature)`).

## Package features and profiles

A package declares features in `crux.toml`; `@build::feature("name")` tests them in that package's
code only. A dependency gets the union of what every dependent asks for: its own `default` (unless
that dependent sets `default_features = false`), the dependent's `features = [..]`, and any
`"dep/feature"` entry of an enabled feature.

```toml
[dependencies]
gfx = { path = "../gfx", features = ["vulkan"], default_features = false }

[features]
default = ["fast"]
fast = ["gfx/simd"]
debug_draw = []

[profile.bench]
inherits = "release"
```

- `crux build --features debug_draw`, `--no-default-features`, `--all-features` choose the root's
  features; `--profile bench` builds into `.crux/build/bench` and `@build::profile("release")` is
  true there too.
- `crux.lock` (format 2) records each package's default feature set; CLI choices never rewrite it,
  and `--locked` fails when a manifest change would. A format-1 lock is refused: delete it and run
  `crux fetch`.
- Toggling a feature rebuilds only the modules whose conditions read it (and their importers when
  an interface changes).

## Test builds (`@build::test`)

`@build::test` is a zero-argument build condition active during test builds (`crux test`, `crux check --test`,
`cruxc build --test`, `cruxc check --test`) and in LSP analysis. It combines with `@target::not(build::test)`,
`@target::any(...)`, and `@target::all(...)`.

- Pair `@build::test import ...;` with `@build::test test "..." { ... }` or `@build::test` helper declarations
  (`fn`, `struct`, `enum`, `const`, `impl`) and `@build::test { ... }` blocks so test-only imports and helpers are
  excluded from normal `build` and `check`.
- Unannotated `test "..."` blocks continue to be type-checked in every build.

## `--target` and `capabilities`

```text
cruxc check main.cx --target macos-arm64
cruxc check main.cx --target linux-arm64 --format json
crux check --target linux-x64 --offline --locked
cruxc capabilities
```

- Profiles: `windows-x64`, `windows-arm64`, `linux-x64`, `linux-arm64`, `macos-x64`, `macos-arm64`.
- `--target` selects declarations and checks the program as that target would see it. Only the host target
  links an executable: `cruxc build --target linux-x64` on Windows is `E0901`. Every profile emits objects:
  `cruxc build app.cx --target linux-arm64 --emit-obj -o out` writes `out/cgu-0.o` .. (ELF / COFF / Mach-O for
  that target, runtime symbols left undefined, no link). Checking every profile in CI catches code that only
  compiles on the host.
- `cruxc capabilities` prints JSON: the host, supported features, and one entry per profile with its OS,
  architecture, ABI, pointer width, families and `code_generation` (`host_only` for the host, `codegen_only`
  for the rest: objects, no link).
- `crux fmt` keeps every alternative as written; it never selects for the host.

Not yet: cross linking (objects only), 32-bit / musl / freestanding profiles (ROADMAP H8). For user-defined annotations and `const for` reflection, see [27](27-annotations.md).
See `docs/Crux_Language_Spec.md` for full target profile tables.
