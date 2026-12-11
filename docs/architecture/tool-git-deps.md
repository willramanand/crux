# G0.1 Versioned Git Dependencies (`tool-git-deps`)

> **Status**: Architecture & implementation specification for `cairn` toolchain G0.1 (CPM-style versioned git dependencies).
> Extends RF2.c PK.1 (`src/git_source.{hpp,cpp}`, `src/project.{hpp,cpp}`, `src/project_main.cpp`) and supersedes draft notes in [git-deps-versioned.md](file:///C:/repos/cairn/.claude/worktrees/g11-context/docs/architecture/git-deps-versioned.md).

---

## 1. Current Baseline vs Implementation Scope

G0.1 builds on the existing `cairn` git-dependency subsystem (`src/git_source.cpp`, `src/project.cpp`, `src/project_main.cpp`, `tests/test_project.py`). The table below separates the pre-existing baseline from the Phase B additions and hardening fixes:

| Area | Pre-existing Baseline | Phase B Additions & Hardening |
|---|---|---|
| Manifest & binary naming | Dual-brand: prefers `clynx.toml` / `clynx.lock` / `.clynx`, accepts legacy `crux.toml` / `crux.lock` / `.crux` (`manifest_in`, `lock_path`, `invoked_brand_cli`). | Rewrite [docs/manual/10-modules.md](file:///C:/repos/cairn/.claude/worktrees/g11-context/docs/manual/10-modules.md) §Packages around `clynx` / `clynx.toml` / `clynx.lock` (noting legacy `crux` compatibility). |
| Ref & SemVer selectors | `rev` (`40/64-hex` + `7..63-hex`), `tag`, `branch`, `version` (`^`, `~`, `>=`, `<=`, `>`, `<`, `=`, exact, `,` AND, `*`, pre-release), mutual exclusivity. | Deterministic short-rev disambiguation (`--disambiguate=<prefix>` + `cat-file -t`) with explicit ambiguous-prefix diagnostics; deterministic `subdir`-basename tag-prefix matching. |
| Monorepo selection | `subdir` + bounded `package` discovery (workspace `members` or nested manifests), `contained()` confinement. | `subdir` basename (`packages/weft` -> `weft`) prefix priority with clean fallback to bare SemVer tags. |
| Lock & update semantics | `format_version = 3`, plain-build lock reuse, `--locked` moved-tag check, `update [alias]` moved-tag warning, `--offline`, graph-wide SemVer intersection & `PKG0001` conflict diagnostic naming both requirers. | Explicit annotated-tag peeling verification (`refs/tags/<t>^{}` + `<rev>^{commit}`), verified against annotated tags on bare repos. |
| CLI `add` formatting | `add <alias> --git URL [--rev\|--tag\|--branch\|--version] [--subdir\|--package]`, `--locked` idempotency. | Comment- and formatting-preserving `[dependencies]` editor (handles quoted keys, ignores commented headers, rejects `[dependencies.<alias>]` subtables and dotted keys with `PKG0001`). |
| Security hardening | Clean git env (`GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=<nonexistent>`, unset `GIT_*`, git >= 2.32, hooks/LFS/symlinks/submodules disabled, `--` separator). | Scope `protocol.file.allow=always` strictly to `file://` URLs (`never` elsewhere); forbid `file://` deps inside non-`file://` git checkouts; add strict SCP SSH URL support (`git@host:org/repo.git`) rejecting leading `-` host and `\`. |
| Docs & bare-repo tests | `tests/test_project.py` non-bare `git init` tests (`588-1940`). | Update `docs/manual/10-modules.md`; add bare-repo (`git init --bare`) tests, annotated tag tests, ambiguous short-rev tests, `file://` smuggling rejection, comment-preserving `add` tests, and private SSH URL validation tests. |

---

## 2. Manifest, Binary Naming & Dependency Selector Forms

### 2.1 Manifest, Lockfile, and CLI Naming in `cairn`
- **Manifest discovery** (`src/project.cpp` `manifest_in`, `discover`): checks `clynx.toml` first, falls back to `crux.toml`; having both in one directory fails `PKG0001`.
- **New projects & lock/state paths**: `clynx new` creates `clynx.toml` (`crux new` creates `crux.toml` with deprecation warning). `lock_path()` uses `clynx.lock` when root uses `clynx.toml`, else `crux.lock`. Cache/state dir is `.clynx` vs `.crux`. Missing `clynx.lock` when `crux.lock` exists fails `PKG0007` directing `clynx migrate` or `clynx fetch`.

### 2.2 Manifest Dependency Table Schema (`[dependencies]`)
```toml
[dependencies]
core_lib = { git = "https://example.com/org/core.git", rev = "a1b2c3d" }
math     = { git = "https://example.com/org/math.git", tag = "v1.2.0" }
net_dev  = { git = "https://example.com/org/net.git", branch = "main" }
json     = { git = "https://example.com/org/json.git", version = "^1.2" }
weft     = { git = "git@github.com:org/mono.git", version = "^0.4", package = "weft" }
codec    = { git = "https://example.com/org/mono.git", tag = "codec-v2.1.0", subdir = "packages/codec" }
```
Optional common fields: `features = [...]`, `default_features = false|true`.

### 2.3 Validation & Selector Semantics
1. **Source exclusivity**: `git` and `path` cannot both be set (`PKG0001`). Git-only fields (`rev`, `tag`, `branch`, `subdir`, `package`) on a `path` dependency fail `PKG0001`.
2. **Selector exclusivity (exact cardinality = 1)**: A `git` dependency MUST specify **exactly one** ref selector from `{ rev, tag, branch, version }` (`PKG0001`).
3. **Monorepo exclusivity (cardinality `<= 1`)**: At most one of `{ subdir, package }` may be set (`PKG0001`).
4. **`rev` resolution & short-rev disambiguation**:
   - Format (`valid_git_rev_spec`): `[0-9a-f]{7,64}` lowercase hex only.
   - Full `40` (SHA-1) or `64` (SHA-256) hex fetches/checks out directly.
   - Short `7..63` hex fetches `+refs/*:refs/fetched/*` into an isolated scratch repo, enumerates object candidates via `git rev-parse --disambiguate=<prefix>` (never colliding with branch/tag names that happen to look like hex), and checks each candidate's type via `git cat-file -t -- <oid> == "commit"`:
     - `0` matching commits -> `PKG0002` (`git dependency short rev '<prefix>' not found in <url>`).
     - `> 1` matching commits -> `PKG0002` clear ambiguous-prefix diagnostic (`ambiguous git dependency short rev '<prefix>' in <url>; matches multiple commits: <c1>, <c2>...`).
     - `1` matching commit -> pins the resolved full 40/64-hex commit SHA into `clynx.lock`.
5. **SemVer `version` matching**:
   - Operators: `^`, `~`, `>=`, `<=`, `>`, `<`, `=`, exact `X.Y.Z`, `*`, `,`-separated AND (1..16 comparators), Cargo/SemVer `0.x.y` and `0.0.z` caret semantics.
   - Pre-release tags (`1.2.3-alpha.1`) match only when a comparator explicitly specifies a non-empty pre-release with the exact same `major.minor.patch`.
6. **Deterministic monorepo tag-prefix matching**:
   - When `package = "<pkg>"` is set: if the repo contains any `<pkg>-vX.Y.Z` / `<pkg>-X.Y.Z` SemVer tags, only `<pkg>-` prefixed tags are considered; otherwise falls back to bare `vX.Y.Z` / `X.Y.Z`.
   - When `subdir` is set (and `package` is omitted): let `basename` be the final `/`-separated path component of `subdir` (e.g., `"packages/weft"` -> `"weft"`). If any `<basename>-vX.Y.Z` / `<basename>-X.Y.Z` SemVer tag matches the intersected `version` constraint(s), select the highest matching `<basename>-` prefixed tag; otherwise fall back cleanly to bare `vX.Y.Z` / `X.Y.Z` tags matching the constraint(s).
   - Picks the highest matching SemVer version across all intersected constraints (lexicographic tie-break on tag string).
7. **Monorepo directory selection**:
   - `subdir`: relative path confined via `contained(checkout, spec.subdir)`; directory + manifest required.
   - `package`: searches root `[workspace]` `members` (plus root if `[package]` present), else non-hidden/non-vendor/non-`tests`/non-`examples` subdirs within bounded depth/count. Fails `PKG0001` if 0 or >1 packages match `[package].name == spec.package`.

---

## 3. Lockfile (`clynx.lock` / `crux.lock`) & Resolution Semantics

### 3.1 Manifest vs Lock Pinning & Annotated Tag Peeling
- **Manifest** retains the human selector (`rev` short/full, `tag`, `branch`, `version`, `package`, `subdir`).
- **Lockfile** (`format_version = 3`) pins exact content:
  - `[[packages]]`: `source = "git"`, `git = "<url>"`, `rev = "<full 40/64-hex commit OID>"`, `checksum = "<64-hex BLAKE3>"`, optional `subdir`, and provenance `tag`/`tags`, `branch`/`branches` (validated on load).
  - **Annotated tag peeling**: Every tag resolution — both `git ls-remote --tags` (`refs/tags/<t>^{}` preferred over `refs/tags/<t>`) and local/fetched commit verification (`<rev>^{commit}` + `cat-file -t == commit`) — peels annotated tag objects to their target **commit OID**. Lockfiles always record commit OIDs, never tag object hashes.
  - Parent `declaration` digests fold all dependency selectors (`git`, `rev`, `tag`, `branch`, `version`, `subdir`, `package`, `features`, `default_features`) so any manifest change invalidates the lock.

### 3.2 Command Semantics Matrix
| Command / Flag | Lock Present & Matches Manifest | Lock Missing or Stale | Network Access | Moved-Tag / Tamper Behavior |
|---|---|---|---|---|
| Plain `build` / `run` / `test` / `fetch` | **Uses locked full `rev` directly**. Never silently re-resolves `branch`, `tag`, `version`, or short `rev`. | Resolves fresh graph from selectors and writes lock. | Only missing cache checkouts or fresh resolution. | Fails `PKG0007` on local checkout checksum mismatch. |
| `--locked` (online) | Uses locked `rev`; queries `ls-remote` for every locked `tag` (`tag` or `version`-resolved tag). | **Refuses `PKG0007`** without modifying files. | `ls-remote` tag verification only. | **Refuses `PKG0007`** if remote tag moved/vanished or checksum drifted. |
| `--locked --offline` | Uses locked `rev` + warm cache checksum check. | **Refuses `PKG0007`**. | **Zero network calls**. | Fails `PKG0002` on cold cache; `PKG0007` on checksum mismatch. |
| `--offline` (no `--locked`) | Uses locked `rev` + warm cache. | Fails `PKG0002` if git resolution/fetch needed. | **Zero network calls**. | Fails `PKG0007` on checksum mismatch. |
| `update [alias]` | Re-resolves `branch`, `tag`, `version`, short `rev` (`alias` discards prior cache entry first). | Resolves fresh and writes lock. | Fetches remote refs (`--offline` -> `PKG0002` if remote refs needed). | **Emits stderr + JSON warning** when a `tag` moved to a different commit SHA; updates lock (`PKG0007` if unchanged `rev` checksum drifted). |

### 3.3 Cross-Graph Unification & Conflict Diagnostics
- Identity key: `(git URL, resolved_subdir)` unified across non-nested `package`/`subdir` edges and nested checkout `path` edges.
- Compatible `version` constraints on the same target are intersected (`select_semver_tag` satisfies all constraints simultaneously).
- Incompatible `version` ranges or diverging pinned commits fail with **`PKG0001` naming BOTH requirers and their constraints**. Compatible distinct tags/branches resolving to the same commit unify cleanly.

---

## 4. CLI `add` Interface

### 4.1 Command Syntax & Validation
```text
clynx add <ALIAS> --path <DIRECTORY> [--locked] [--offline]
clynx add <ALIAS> --git <URL> (--rev <HASH> | --tag <TAG> | --branch <BRANCH> | --version <REQ>) [--subdir <DIR> | --package <PKG>] [--locked] [--offline]
```
- Accepts `--flag val` and `--flag=val`. Routes `--tag` to git mode on `add` (kept as test filter on `test`); rejects `--branch`, `--version`, `--subdir`, `--package` on other commands (`PKG0001`).
- Re-adding an identical dependency is a no-op even under `--locked`; changing it under `--locked` fails `PKG0007` cleanly.
- Lockfile and manifest sizes are validated and staged before publish; lockfile is renamed before manifest so failures never leave an out-of-sync manifest.

### 4.2 Comment- & Formatting-Preserving Manifest Editor
Instead of full-DOM serialization (which strips comments and reformats the file), `add_dependency()` performs a structural line/token scan over the raw manifest string:
1. Tracks TOML multiline strings (`"""..."""`, `'''...'''`) and `#` comments so commented `[dependencies]` headers (`# [dependencies]`) and strings containing `[dependencies]` are ignored.
2. Rejects non-inline dependency forms (`PKG0001`):
   - `[dependencies.<alias>]` (bare or quoted `'...'`/`"..."` subtable header), OR
   - Dotted keys matching `<alias>.<field> = ...` (bare or quoted) inside `[dependencies]`.
3. Inside `[dependencies]` (up to the next top-level `[section]` header):
   - Matches existing key `<alias>` whether bare (`alias = ...`), double-quoted (`"alias" = ...`), or single-quoted (`'alias' = ...`), scans balanced inline `{ ... }` / `[ ... ]` / strings through the end of the value, and replaces that entry while preserving any trailing `# comment` and all surrounding lines.
   - If absent, inserts `alias = { ... }` after the last entry in `[dependencies]` (before trailing blank lines preceding the next section).
4. If `[dependencies]` is absent, appends `\n[dependencies]\n<alias> = { ... }\n` at EOF.
5. Re-parses the edited string with `toml++` in memory to guarantee validity before staging.

---

## 5. Security Hardening

1. **Isolated Git Environment (`src/git_source.cpp`)**:
   - Enforces `git >= 2.32` (`GIT_CONFIG_GLOBAL` support).
   - Sets `GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=<nonexistent scratch path>` (works cross-platform on Windows and POSIX), and `GIT_TERMINAL_PROMPT=0`.
   - Unsets `GIT_DIR`, `GIT_WORK_TREE`, `GIT_INDEX_FILE`, `GIT_COMMON_DIR`, `GIT_OBJECT_DIRECTORY`, `GIT_ALTERNATE_OBJECT_DIRECTORIES`, `GIT_NAMESPACE`, `GIT_CEILING_DIRECTORIES`, `GIT_DISCOVERY_ACROSS_FILESYSTEM`, `GIT_PREFIX`, `GIT_CONFIG`, `GIT_CONFIG_PARAMETERS`, `GIT_CONFIG_COUNT`, `GIT_CONFIG_SYSTEM`, `GIT_ALLOW_PROTOCOL`.
   - Runs in isolated scratch `--git-dir` / `--work-tree` with `-c core.hooksPath=<nonexistent>`, `core.fsmonitor=false`, `core.symlinks=false`, `core.autocrlf=false`, `core.eol=lf`, cleared `filter.lfs.*`, `submodule.recurse=false`, `transfer.fsckObjects=true`, `protocol.allow=never`, `protocol.https.allow=always`, `protocol.ssh.allow=always`, `advice.detachedHead=false`.
2. **Protocol Scoping & Remote `file://` Smuggling Prevention**:
   - `run_git()` sets `-c protocol.file.allow=always` **only** when the validated dependency URL starts with `file://`, and `-c protocol.file.allow=never` for all remote URLs (`https://`, `ssh://`, SCP `user@host:path`).
   - Manifest parsing rejects (`PKG0001`) any `{ git = "file://..." }` dependency declared inside a manifest (including via nested `path` dependencies) loaded from a non-`file://` git checkout (`git_location(root)` present and `!here->source->url.starts_with("file://")`), blocking transitive `file://` smuggling from remote repositories.
3. **Option-Injection & Selector Validation**:
   - Passes `--` before URLs on `ls-remote` and `fetch`.
   - `valid_git_ref()`: `1..256` bytes printable ASCII `0x21..0x7e`, no leading `-` or `/`, no trailing `/` or `.`, no `..`, `//`, `@{`, `.lock`, `~`, `^`, `:`, `?`, `*`, `[`, `\`.
   - `valid_semver_req()`: `1..256` bytes `0x20..0x7e`, no leading `-`, no `..`, 1..16 comparators.
   - `valid_package_name()`: `1..256` bytes `[A-Za-z0-9_-]`, no leading `-`, no `..`.
4. **URL & Private SSH Validation (`valid_git_url`)**:
   - Bounded `1..2048` bytes printable ASCII `[0x21..0x7e]` without whitespace, control chars, leading `-`, or `\\` (backslash rejected across all URLs).
   - `file://`: `url.starts_with("file://") && url.size() > 7`, no `\\`.
   - `https://`: `url.starts_with("https://") && url.size() > 8`; authority (optionally `user@host[:port]`) has non-empty host not starting with `-`; no `\\`.
   - `ssh://`: `url.starts_with("ssh://") && url.size() > 6`; authority (`[user@]host[:port]`) requires non-empty host in `[A-Za-z0-9.-]+` with `host.front() != '-'` (no brackets `[...]`, no leading `-host`, optional numeric `:port`), non-empty user if present with `user.front() != '-'`, and non-empty `/path`; no `\\`.
   - SCP-style SSH (`<user>@<host>:<path>`): no `://`, no `\\`, no `[` or `]`; `user` non-empty in `[A-Za-z0-9._-]+` with `user.front() != '-'`; `host` non-empty in `[A-Za-z0-9.-]+` with `host.front() != '-'`; `path` non-empty with `path.front() != '-'`, no `:`, and no `..` traversal segment. Uses `protocol.ssh.allow=always` + `protocol.file.allow=never`.
5. **Filesystem & Output Confinement**:
   - `valid_git_subdir()` + `contained()` confine `subdir` and nested `path` deps inside checkout root (no `\`, `:`, `.`, `..`, symlinks/junctions).
   - `tree_checksum()` rejects symlinks, junctions, and special files (`PKG0007`) and computes BLAKE3 over sorted `(relative_path, size, bytes)`.
   - Git child stdout capped (`64 KiB` / `4 MiB`), `git_timeout_ms = 10 min`, untrusted error text sanitized via `shown()`.

---

## 6. Documentation & Verification Plan

### 6.1 Manual Update (`docs/manual/10-modules.md` §Packages)
Rewrite the `## Packages` git dependency subsections in `docs/manual/10-modules.md` to use `clynx` / `clynx.toml` / `clynx.lock` (noting legacy `crux` support) and document:
- All selectors (`rev` full/short, `tag`, `branch`, `version` SemVer ranges + monorepo `<pkg>-vX.Y.Z`), mutual exclusivity, and `package`/`subdir` monorepo selection.
- Lockfile pinning, plain builds vs `clynx update [alias]` (moved-tag warning), `--locked` moved-tag check, `--offline`.
- `clynx add <alias> --git ...` CLI syntax and private SSH URLs (`ssh://...` and `git@host:org/repo.git`).

### 6.2 Test Matrix (`tests/test_project.py`, local bare & file repos — offline)
1. **Bare repo G0.1 end-to-end (`git init --bare`)**: lightweight & annotated tag peeling, moved-tag `--locked` refusal (`PKG0007`) + `update` warning, `branch` pinned across plain build and new commits until `update`, short `rev` + ambiguous short-rev `PKG0002` diagnostic, SemVer `version = "^1.2"` + cross-graph intersection + incompatible conflict naming BOTH requirers, monorepo `package = "weft"` & `subdir = "packages/weft"` (including `<subdir-basename>-vX.Y.Z` matching + bare fallback) + traversal/symlink rejection, `--offline`.
2. **Comment-preserving `add`**: `add --git` with `--tag`/`--branch`/`--rev`/`--version`/`--package`/`--subdir`, preserving existing TOML comments/formatting, quoted keys, commented `[dependencies]` skip, and rejecting `[dependencies.alias]` subtable & dotted keys (`PKG0001`).
3. **Security & Private SSH suite**: `ssh://` and `git@host:org/repo.git` valid URLs with `GIT_TERMINAL_PROMPT=0`, `--`, `protocol.ssh.allow=always`, `protocol.file.allow=never`; `file://` URLs pass `protocol.file.allow=always`; negative URLs (`-oProxyCommand=a@host:repo`, `ssh://-host/repo`, `git@-host:repo`, `git@[::1]:repo`, `git@host:bad\path`, `git@host:-repo`, `ext::sh -c x`, `git@host:../escape`) rejected `PKG0001`; remote-checkout `file://` smuggling rejected `PKG0001`; option-injection in refs/subdirs rejected `PKG0001`.
