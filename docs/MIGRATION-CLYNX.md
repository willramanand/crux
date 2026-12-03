# Migrating from Crux to Clynx

The language and toolchain are now named **Clynx** (formerly **Crux**).
Source file extensions stay unchanged (`.cx`).

## What Changed

| Component | Previous (Crux) | Current (Clynx) | Backwards Compatibility |
| --- | --- | --- | --- |
| Project CLI | `crux` | `clynx` | `crux` executable kept as a compatibility alias |
| Compiler binary | `cruxc` | `clynxc` | `cruxc` executable kept as a compatibility alias |
| Project manifest | `crux.toml` | `clynx.toml` | `clynx` reads legacy `crux.toml` if no `clynx.toml` is present |
| Lockfile | `crux.lock` | `clynx.lock` | Used automatically alongside `crux.toml` |
| Cache / build dir | `.crux/` | `.clynx/` | Used automatically alongside `crux.toml` |
| `.gitignore` entry | `/.crux/` | `/.clynx/` | Updated automatically by `clynx migrate` |
| Env vars | `CRUX_*` | `CLYNX_*` | `CLYNX_<VAR>` checked first, then falls back to `CRUX_<VAR>` |
| Source files | `*.cx` | `*.cx` | Unchanged |

## Migrating an Existing Project

Run `clynx migrate` inside any package or workspace root:

```sh
# Preview changes without modifying files
clynx migrate --dry-run

# Perform migration (works for single packages and [workspace] repos)
clynx migrate
```

What `clynx migrate` does (without modifying any `.cx` source files):
1. Renames `crux.toml` -> `clynx.toml` (across root and all workspace members).
2. Renames `crux.lock` -> `clynx.lock` (when present).
3. Renames `.crux/` -> `.clynx/` (unless `.clynx/` already exists).
4. Updates `/.crux/` -> `/.clynx/` in `.gitignore` (when present).

If both `clynx.toml` and `crux.toml` exist in the same directory, tools fail closed with `PKG0001` so you can resolve the duplicate explicitly.

## Configurable Build Directory & Post-Build Artifact Copy

Both `[build]` manifest keys (relative or `${ENV_VAR}/subpath`) and CLI overrides work in both `clynx.toml` and legacy `crux.toml`:

```toml
[build]
dir = "out/build"
copy_to = "dist/bin"
```

- Override build root: `--build-dir PATH`, env `CLYNX_BUILD_DIR` (or `CRUX_BUILD_DIR`), `[build] dir`, else `.clynx/build` (or `.crux/build`).
- Override post-build artifact copy destination: `--copy-to PATH`, `[build] copy_to`. Copies executables/libraries plus generated C headers (`--emit-header`) and Windows `.lib`/`.pdb` sidecars when present, including on cached no-op rebuilds.

## Deprecation Notices

When invoking legacy `crux` or `cruxc` interactively on a terminal (or with `CLYNX_DEPRECATION_WARNINGS=always`), a one-line warning is printed to `stderr`.
Set `CLYNX_NO_DEPRECATION_WARNINGS=1` (or `--quiet` / `--format json`) to silence it.
