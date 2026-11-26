# PK Packages + C dependencies (design stub)

Status: PK.1 done (`## PK.1 Git dependencies`: git deps D-B16 / D-B17, clean git config D-B18, `crux update` D-B19, workspaces D-B20); PK.2+ still draft (user ask
2026-11-23; planner expands with checks before each). Lane C D range for later steps.

## Problem

C / C++ projects drown in build glue: CMake is a Turing-complete language, every C lib has its own build system and
`find_package` dialect, toolchain / triple / config flags thread by hand through each, configure checks + custom
commands (shaders, assets) pile up. Vortex CMake = the cautionary example. Crux today: `crux.toml` `[package]` + path
`[dependencies]`, `crux.lock` fingerprints, `src/project.cpp`; no Git deps, no workspaces, no user-level C deps
(vendored C pipeline `docs/architecture/vendored-c.md` serves std only); `[c-import.<name>]` (R6a.9e, D-C236/D-C237) = header + include + define + module -> build-time bind-c
(r6a-os-interop.md `### R6a.9e slice 1`).

## Approach: compiler = build system, manifest declares, no scripts by default

1. **Crux deps (Cargo model).** `{ path = }`, `{ git =, rev = }`, later `"1.2"` registry. `crux.lock` pins a content
   hash per dep; content-addressed cache (`~/.crux/cache`), offline after first fetch, `--locked` for CI.
   `crux add` / `crux update`. `[workspace] members = [...]`: one lock + one build dir.
2. **C deps, three tiers, same file.**
   - SDK / system lib (Vulkan, Win32, X11): `[c-import.<name>]` headers + `links = [...]` + optional `sdk_env`
     (`VULKAN_SDK`) for discovery. Link only.
   - Small source lib (stb, cgltf, volk, miniaudio): `[c-source.<name>]` git + rev + `files` + `defines` + `include`;
     cruxc drives clang / cl itself with the active triple + profile flags; objects cached by content hash. Its
     headers feed `[c-import]` -> fetch + compile + bind = one step.
   - Big lib with own build (SDL3, curl, AWS-LC): recipe package = Crux package carrying prebuilt static libs per
     triple (+ hashes, source link) or a declarative recipe; built by the vendored C pipeline (`vendor_c.py`
     reuse: symbol prefix / rename vs clashes, notices).
   - Options = typed booleans in toml -> `-D` defines; no `option()` soup. Triple flows everywhere: cross build
     needs no toolchain file.
3. **Declarative build steps.** `[[build.step]]` tool + inputs glob + outputs pattern + args (`{in}` `{out}`
   `{stem}`); cached, reruns only on changed inputs. Covers shader compile (dxc / glslc), asset pack, codegen.
4. **Escape hatches, last.** `build.cx` (Crux build script, declared inputs / outputs, off by default) and per-dep
   `cmake = {...}` (run once, cached, confined to that dep).

## Limits / risks

- C libs with configure checks (`config.h`): per-target recipe overrides = main ongoing cost -> share recipes.
- C++ libs (VMA, Jolt, imgui): need H9.5 shim + C++ compile in the `c-source` tier.
- Supply chain: fetched code untrusted -> hashes mandatory, scripts opt-in, recipe = source + prebuilt hash;
  manifest / lock / archive parsing = trust boundary (bound sizes / counts, path confinement, no symlink escape),
  security review per global rules.
- Perf: no-op build with N deps must stay ~instant (fast-builds goal): stat-based cache, no network on build.

## Steps (draft; planner sizes + adds checks)

- PK.1 Git deps + content cache + lock hashes + `--locked`/offline [x] (`## PK.1 Git dependencies`);
  workspaces, `crux add --git`, `crux update` [x] (slice 2, `r8-end`).
- PK.2 `[c-source]` tier: cruxc C compile (triple + profile), object cache, header -> `[c-import]` hookup.
- PK.3 `[[build.step]]` declarative steps + cache.
- PK.4 Recipe packages on the vendored C pipeline (prebuilt per triple, rename, notices).
- PK.5 Registry (index format, publish, yank, semver resolve).
- PK.6 `build.cx` + per-dep `cmake` escape hatches.

## Verify (draft)

Rhift deps (volk, Vulkan SDK, an SDL-class lib, dxc shaders) build from clean clone with zero CMake on Win + Linux;
cross build Win -> Linux; no-op rebuild time gate; tampered lock / archive / path-escape fixtures rejected; offline
rebuild after first fetch.

## PK.1 Git dependencies (lane B, RF2.c, 2026-11-25)

Need: Ptah + Rhift take Crux packages by git (ROADMAP G4 go, RF2.c). Slice 1 = git deps + content
cache + lock checksums + `--locked` / `--offline`; slice 2 (`r8-end`) = clean git config, `crux add --git`, `crux update`,
workspaces.

- Manifest: `name = { git = "https://host/repo.git", rev = "<40|64 hex>" }` (+ optional `version`,
  `features`, `default_features`). `path` + `git` together, or `rev` without `git` = PKG0001.
- D-B16 `rev` = full lower-case commit hash only (SHA-1 40 / SHA-256 64). Branch / tag / short
  hash = PKG0001: a name can move, the lock must pin content. Alt: resolve names at fetch, lock the
  hash (Cargo) -> later with `crux update`.
- D-B17 Lock pins a BLAKE3 tree checksum, not the git object hash: digest over sorted (relative
  path, size, bytes) of every regular file of the checkout without `.git` (`tree_checksum`,
  `src/git_source.cpp`). Independent of git's SHA-1, of git itself and of the transport; a
  tampered cache or a server that rewrites history under the same hash fails. Lock row:
  `source = "git"`, `git`, `rev`, `checksum` (no `path`: the lock stays portable). Package id =
  fingerprint(name, version, `git+url#rev`), never the cache location. A package nested in the
  checkout (a multi-package repository: `sub = { path = "sub" }` in the repo's own manifest) is
  `source = "git"` too, with `subdir = "sub"` (path inside the checkout; id adds `/sub`), and
  is found again through `git_location`, which walks up to the registered checkout root.
- Cache: `$CRUX_HOME/git/<key>` (else `%LOCALAPPDATA%\crux\git`, `$XDG_CACHE_HOME/crux/git`,
  `~/.cache/crux/git`), key = BLAKE3(url, rev) prefix. Fetch into `<key>.tmp-<random>`, rename the
  finished tree in (a crash leaves only a scratch dir; a lost race reuses the winner's tree).
- When fetch runs: `crux fetch` / build / run / test without `--offline`. `--offline` + cold cache =
  PKG0002; `check` never fetches (PKG0007 "not prepared", as path deps). `--locked` still fetches
  (Cargo): it forbids lock rewrites, not the network. After the first fetch every command works
  offline and the source repository may vanish.
- Fetch steps (`fetch_into`): `git init` (git directory `repo.git` beside the tree `tree`, no
  `.git` link), `fetch --depth 1 --no-tags -- URL REV` (full fetch fallback for servers refusing
  hash wants), `rev-parse REV^{commit}` must equal REV, `checkout --detach REV`. Every call names
  `--git-dir` + `--work-tree` and the child's environment drops GIT_DIR, GIT_WORK_TREE,
  GIT_INDEX_FILE, GIT_COMMON_DIR, GIT_OBJECT_DIRECTORY, GIT_ALTERNATE_OBJECT_DIRECTORIES,
  GIT_NAMESPACE, GIT_CEILING_DIRECTORIES, GIT_DISCOVERY_ACROSS_FILESYSTEM, GIT_PREFIX, and the
  config injectors GIT_CONFIG, GIT_CONFIG_PARAMETERS, GIT_CONFIG_COUNT, GIT_CONFIG_SYSTEM.
- D-B18 clean git config: every child runs with `GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=<never
  created file>` and `GIT_TERMINAL_PROMPT=0`, so no system / global setting applies (credential
  helper, `url.<base>.insteadOf`, hooks path, aliases, filters) and git never waits on a prompt.
  Private repositories: ssh (keys / agent are not git config; GIT_SSH_COMMAND stays the user's
  environment) or a file:// mirror. Alt: Cargo's `net.git-fetch-with-cli` (user config applies;
  credentials work, rewrites and helpers run) behind an opt-in variable. git older than 2.32
  ignores `GIT_CONFIG_GLOBAL`, so a fetch first runs `git --version` and refuses one (PKG0002;
  unreadable version text too). A discard killed between its rename and removal leaves
  `<key>.old-*`; the first cache open of a process removes those (never `.tmp-*` scratch).

- `crux add ALIAS --git URL --rev HASH` (slice 2): same URL / rev checks as a manifest row before
  anything is written, then fetch + lock rewrite like `--path` (lock staged before the manifest);
  the same source again only re-resolves (fine under `--locked`), another one under `--locked` is
  PKG0007.
- D-B19 `crux update [ALIAS]`: resolves from the manifests alone (the old lock's selections are
  ignored) and rewrites the lock, keeping its `[[c_import]]` rows. Every git package whose (url,
  rev) the old lock pinned must hash to the pinned checksum, else PKG0007 and the lock stays (a
  history rewrite or a tampered cache never re-pins silently). `ALIAS` (a root dependency)
  discards that git dependency's cached checkout first and fetches it again (repairs a damaged
  cache; `--offline` skips the discard). `--locked` = PKG0001. Revs are full hashes (D-B16), so
  update never moves a dependency: it re-pins what the manifests name. Alt: Cargo's update that
  re-resolves branch / tag names (needs named revs, D-B16 alt).

- D-B20 workspaces: a root manifest's `[workspace] members = ["app", "libs/core"]` (with or without
  its own `[package]`; with one, the root package is the first member) shares one `crux.lock` at
  the workspace root. The lock names `members = [ids]` (root package first, then manifest order)
  instead of `root`; paths and ids are relative to the workspace root. A command in a member finds
  the workspace by walking up to the nearest manifest with `[workspace]` that lists it (an
  unlisted package stays standalone with its own lock), reads / writes that lock (`crux add`,
  `crux update`, c-import rows too) and sees only what the member reaches. At a virtual root (no
  `[package]`) only `crux fetch` / `crux update` apply (the whole workspace), others PKG0001
  before any lock write. A broken ancestor manifest (bad TOML, bad `[workspace]`) fails only a
  package it may list (a `members` string naming it, an unreadable list, unparsable text that
  mentions `workspace`); unrelated ones are skipped. A
  changed member list = stale lock. Only `members` (no globs, no `exclude`); each member's build
  dir stays its own `.crux`. Alt: Cargo's shared target dir + `default-members` + globs (later).

### Trust boundary + security review

Untrusted: the manifest's URL / rev, a checked-in `crux.lock`, the fetched tree, the cache dir.

| Threat | Mitigation | Test (`tests/test_project.py`) |
|---|---|---|
| Option / transport injection (`-u...`, `ext::sh -c`) | `valid_git_url`: https / ssh / file only, no leading `-`, printable ASCII without spaces, <= 2048 B; `--` before URL; `protocol.allow=never` + allow-list | `test_git_dependency_rejects_unpinned_and_foreign_sources` |
| Moving / ambiguous refs | full-hash `rev` only; commit verified after fetch | same test (branch, short, upper-case, unknown hash) |
| Code exec at fetch | `core.hooksPath=<never created dir>`, `core.fsmonitor=false`, LFS filters off, `submodule.recurse=false`; no build script exists | `test_git_dependency_path_escape_and_no_hooks` (user `GIT_CONFIG_GLOBAL` hooks; RED without the override) |
| Malformed objects | `transfer.fsckObjects=true` | (git's own) |
| Link / junction escaping the checkout | `core.symlinks=false`; `tree_checksum` refuses any link or special file (PKG0007) | `test_git_dependency_content_and_lock_tampering` |
| Tampered cache content | locked checksum verified before the package's manifest is read | same test |
| Hostile lock rows | git rows: field allow-list, URL / rev checks, 64-hex checksum, no duplicate (url, rev); nothing fetched unless a loaded manifest declares that (url, rev) | same test (checksum, transport, digest, extra `path`) |
| Path escape from a fetched package | its path deps go through `contained` against the enclosing checkout root, at any depth (`git_location`), PKG0001 | `..._path_escape_and_no_hooks` (root + nested) |
| Inherited repository variables (`crux fetch` from a git hook exports GIT_DIR etc.: `init --separate-git-dir` would move the user's repo, cleanup would delete it) | explicit `--git-dir` / `--work-tree` on every call + the child's environment drops every repository-locating GIT_* variable | `test_git_dependency_ignores_inherited_git_environment` |
| Size / count | manifest + lock bounded by `metadata_size_limit` (existing); git output captured <= 64 KiB, 10 min deadline per git step; tree size unbounded (no source-tree caps, memory no-arbitrary-limits) | existing metadata bound tests |
| Untrusted text in diagnostics | lock ids via `shown_key` (H5.5); fetched file names + git stderr via `shown` (<= 256 B printable ASCII) | non-ASCII URL refused |
| Host-dependent bytes (CRLF) | `core.autocrlf=false`, `core.eol=lf` | checksum equality across fetches |
| Hostile `crux add` input / old lock rows in `crux update` | add: `valid_git_url` / `valid_git_rev` before any write; update: old rows only compared (string fields), never opened or fetched | `test_add_git_dependency` (branch, missing rev, both sources, `ext::`), `test_update_rewrites_lock_and_verifies_checksums` (tampered cache refused, foreign URL row never fetched) |
| Workspace members escaping the root / hostile workspace lock (D-B20) | members: only key `members`, strings through `contained` (no absolute path, `..` or link escape), must hold a crux.toml without `[workspace]`, no repeats; lock `members` = string ids that must select the listed member dirs in order (else stale), non-strings PKG0007 | `test_workspace_members_are_checked` |
| User / system git config (credential helper, `insteadOf` rewrite, hooks) and `GIT_CONFIG_COUNT` / `_PARAMETERS` injection (D-B18) | `GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=<never created>`, injectors dropped, `GIT_TERMINAL_PROMPT=0` | `test_git_dependency_ignores_user_git_config` (global file + COUNT injection; plain git follows the rewrite) |
| git < 2.32 silently reads the global config (GIT_CONFIG_GLOBAL unknown) | `git --version` checked once per program per process; older / unreadable = PKG0002 before any fetch | `test_git_dependency_refuses_git_without_clean_config` |

Residual (debt rows): checksum recomputed once per process per checkout (no stat cache yet).
