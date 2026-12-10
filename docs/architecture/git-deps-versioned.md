# Versioned & CPM-Style Git Dependencies (G0.1)

Extends RF2.c PK.1 (`git_source.{hpp,cpp}`, `project.{hpp,cpp}`, `project_main.cpp`).
Today, git dependencies support only `{ git = URL, rev = <full 40/64-hex> }`. G0.1 adds human
selectors (`tag`, `branch`, short `rev`, semver `version`), monorepo member selection (`subdir`,
`package`), moved-tag detection, graph-wide semver constraint resolution, and `clynx add --git`
flags, while preserving every PK.1 security and reproducibility guarantee.

## Manifest Selector Forms

In `[dependencies]`, a git dependency table `{ git = URL, ... }` accepts:

- **Required source**: `git = "<url>"` (`https://`, `ssh://`, or `file://`; at most 2048 bytes of
  printable ASCII without spaces or leading `-`). Cannot be combined with `path`.
- **Ref selector (mutually exclusive: exactly one required)**:
  - `rev = "<hex>"` — full 40-hex (SHA-1) or 64-hex (SHA-256) lower-case commit hash, OR a short
    7..63-hex lower-case commit prefix.
  - `tag = "<tag>"` — exact git tag name (`refs/tags/<tag>`).
  - `branch = "<branch>"` — git branch name (`refs/heads/<branch>`).
  - `version = "<req>"` — SemVer 2.0.0 requirement (e.g. `"^1.2"`, `"~1.2.3"`,
    `">=1.0, <2.0"`, `"=1.2.3"`, `"1.2.3"`, `"*"`). Matches git tags `vX.Y.Z` / `X.Y.Z` (or
    `<pkg>-vX.Y.Z` / `<pkg>-X.Y.Z` when `package` is set; falling back to bare `vX.Y.Z` / `X.Y.Z`
    only when the repository has no `<pkg>-` prefixed semver tags). Picks the highest matching
    non-prerelease semver tag (prerelease tags match only when a comparator explicitly names a
    prerelease on the same `major.minor.patch`).
- **Monorepo selector (optional: at most one)**:
  - `subdir = "<rel/path>"` — safe package-relative path inside the fetched checkout (`/`-separated
    segments, no `.` / `..`, no leading/trailing `/`, no `\`, no drive `:`).
  - `package = "<name>"` — locates the workspace member or nested package inside the fetched
    checkout whose `[package].name == "<name>"`. If root `clynx.toml` / `crux.toml` declares
    `[workspace]`, its `members` (plus the root itself if it declares `[package]`) are searched;
    otherwise, the root and non-hidden/non-vendor/non-test/non-example subdirectories are searched
    within bounded depth and count. Fails `PKG0001` if 0 or >1 packages match.
- **Optional common fields**: `features = [...]`, `default_features = false|true`.

A `path` dependency continues to allow only `path`, optional exact `version`, `features`, and
`default_features`; specifying `rev`, `tag`, `branch`, `subdir`, or `package` on a `path`
dependency is `PKG0001`.

## Security & Input Validation

All manifest and CLI values are untrusted:

- **`tag` and `branch`**: `1..256` bytes; printable ASCII without spaces or control bytes
  (`0x21..0x7e`); never starts with `-` (cannot become a git flag) or `/`; never ends with `/` or
  `.`; no `..`, `//`, `@{`, or git ref metacharacters (`~`, `^`, `:`, `?`, `*`, `[`, `\`).
- **`version`**: `1..256` bytes; printable ASCII without control bytes (`0x20..0x7e`); never starts
  with `-`; no `..`; must parse strictly as 1..16 comma-separated SemVer comparators.
- **`subdir`**: `1..256` bytes; printable ASCII without whitespace or control bytes (`0x21..0x7e`);
  never starts with `-`; `/`-separated segments, none empty, `.`, or `..`, no `\` or `:`.
- **`package`**: `1..256` bytes; `[A-Za-z0-9_-]` only; never starts with `-`; no `..`.
- **PK.1 fetch hardening preserved**:
  - Clean environment (`GIT_DIR`, `GIT_WORK_TREE`, `GIT_CONFIG*`, etc. unset) and clean git config
    (`GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=<nonexistent>`, `GIT_TERMINAL_PROMPT=0`),
    enforcing git >= 2.32.
  - Explicit `-c` flags: `core.hooksPath=<nonexistent>`, `core.fsmonitor=false`,
    `core.symlinks=false`, `core.autocrlf=false`, `core.eol=lf`, LFS filters cleared,
    `submodule.recurse=false`, `transfer.fsckObjects=true`, `protocol.allow=never` with only
    `https`, `ssh`, and `file` enabled.
  - `git ls-remote` runs inside an isolated initialized scratch repo (`--git-dir=...`) so CWD's
    `.git/config` is never discovered, passes `--` before the URL, uses bounded stdout (`4 MiB`)
    and `git_timeout_ms`.
  - Short `rev` resolution fetches `+refs/*:refs/fetched/*` into isolated scratch and runs
    `git rev-parse --verify -q <short>^{commit} --` (strictly `[0-9a-f]{7,64}`), then checks out
    from scratch if not yet cached.
  - Tree checksum (`tree_checksum`) refuses symlinks, junctions, and special files (`PKG0007`) and
    computes BLAKE3 over sorted `(relative path, size, bytes)`.

## Lockfile & Resolution Semantics

- **Manifest vs lock**: `clynx.toml` keeps the human selector (`tag`, `branch`, `version`, short
  `rev`, `package`/`subdir`). `clynx.lock` / `crux.lock` (`format_version = 3`) ALWAYS pins:
  - `source = "git"`
  - `git = "<url>"`
  - `rev = "<full 40/64-hex>"`
  - `checksum = "<64-hex BLAKE3>"`
  - `subdir = "<rel>"` (when nested via `subdir`, `package`, or relative path dep inside checkout)
  - Optional selector metadata `tag` (resolved tag name for `tag` / `version` selectors) and
    `branch` (for `branch` selectors), validated as `valid_git_ref` on lock load.
  - Each parent package's `declaration` digest folds the manifest's dependency selector fields
    (`git`, `rev`/`tag`/`branch`/`version`, `subdir`/`package`, `features`, `default_features`), so
    any manifest edit invalidates the lock.
- **Plain `build` / `fetch` / `check` / `run` / `test`**:
  - When a valid lock exists and matches every manifest's `declaration`, resolution uses the locked
    full `rev` directly (no network `ls-remote`; branches are NEVER re-resolved on a plain build).
  - Warm cache works under `--offline`. Cold cache with `--offline` fails `PKG0002`; `check` with
    cold cache or missing lock fails `PKG0007`.
- **`--locked`**:
  - Refuses (`PKG0007`) if the lock is missing or stale (including manifest ref changes), if a
    cached checkout's BLAKE3 checksum drifted, or — when online (`!offline`) — if any `tag`
    selector (or `version`-pinned tag) now resolves to a different commit SHA on the remote (or is
    missing). `--locked --offline` performs no network `ls-remote` checks.
- **`clynx update` / `crux update [ALIAS]`**:
  - Re-resolves `branch`, `tag`, `version`, and short `rev` from the remote; for `ALIAS`, discards
    its cached checkout at the previously locked `rev` before re-fetching.
  - Compares the newly resolved commit for any `tag` (or `version`-selected tag) against the prior
    lock; if the tag moved to a different commit SHA, emits a clear warning to `stderr` (and in
    JSON `warnings`) and updates the lock to the new commit and checksum.
  - If the resolved full `rev` did not change, verifies its checkout checksum still matches the
    old lock (`PKG0007` on tampering).
  - Respects `--offline`: refuses (`PKG0002`) when any dependency requires remote ref resolution
    (`branch`, `tag`, `version`, short `rev`).
- **Graph-wide `version` & conflict resolution**:
  - Dependencies targeting the same `(git, subdir/package)` across the graph must resolve to a
    single commit.
  - Multiple `version` constraints on the same `(git, subdir/package)` are intersected to find the
    highest matching semver tag satisfying all requirers simultaneously.
  - If two packages in the graph require the same `(git, subdir/package)` with incompatible
    constraints or conflicting resolved `rev`s (e.g. `^1.0` vs `^2.0`, `tag = "v1"` vs `tag = "v2"`
    at different commits, `branch = "main"` vs `rev = ...` at different commits), resolution fails
    with `PKG0001` naming both requirers.

## CLI `add` Interface

```text
clynx add ALIAS --path DIRECTORY
clynx add ALIAS --git URL (--rev HASH | --tag TAG | --branch BRANCH | --version REQ) [--subdir DIR | --package PKG]
```

- `--tag` / `--tag=` is routed to git dependency mode for `add` and remains test-tag filtering for
  `test`.
- `--branch`, `--version`, `--subdir`, `--package` (plus `--flag=val` forms) are accepted for
  `add` and rejected (`PKG0001`) on other commands (top-level `clynx --version` remains unchanged).
- Re-adding an identical git requirement is a no-op even under `--locked`; changing it under
  `--locked` fails `PKG0007` without modifying files.

## Manual Updates (`docs/manual/10-modules.md`)

Update the `## Packages` section of `docs/manual/10-modules.md` to document:
- All git selector forms (`rev` full/short, `tag`, `branch`, `version` semver constraints).
- Monorepo selection (`subdir` and `package`).
- Lockfile pinning, plain builds vs `update`, `--locked` moved-tag checks, and `--offline`.
- `clynx add <alias> --git ...` CLI forms.
