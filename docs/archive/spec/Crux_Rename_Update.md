# Crux rename update

User request, 2026-11-17: the language is renamed from **Coval** to **Crux**, with source extension **`.cx`**. This is a naming change only. Language semantics, diagnostic codes, protocol shapes, lock format 1 and every approved design decision stay as they were. It follows [Crux_Rename_and_Toolchain_Update.md](Crux_Rename_and_Toolchain_Update.md), the earlier Cairn → Coval rename, and keeps its policy: explicit migration of legacy artifacts, no silent dual formats, and history left intact.

## 1. Names

| Component or artifact | Before | Now |
| --- | --- | --- |
| Language and toolchain | Coval | Crux |
| Compiler executable | `covalc` | `cruxc` |
| Project/package/build tool | `coval` | `crux` |
| Source extension | `.coval` | `.cx` |
| Formatter test goldens | `*.input.coval`, `*.expected.coval` | `*.input.cx`, `*.expected.cx` |
| Project manifest / lockfile | `coval.toml` / `coval.lock` | `crux.toml` / `crux.lock` |
| Formatter configuration | `coval-fmt.toml` | `crux-fmt.toml` |
| Project cache and build directory | `.coval/` | `.crux/` |
| Temporary output names | `.coval-lock`, `.coval-staged-*`, `.coval-fmt-*` | `.crux-lock`, `.crux-staged-*`, `.crux-fmt-*` |
| C++ namespace, header, macros | `coval::`, `src/coval.hpp`, `COVAL_*` | `crux::`, `src/crux.hpp`, `CRUX_*` |
| Runtime and generated symbols | `coval_panic`, `coval_allocate`, `@coval_*`, `%coval_user_*`, `coval_utf8_*` | `crux_panic`, `crux_allocate`, `@crux_*`, `%crux_user_*`, `crux_utf8_*` |
| Resource trace lines | `coval.alloc`, `coval.drop`, `coval.free` | `crux.alloc`, `crux.drop`, `crux.free` |
| CMake settings and environment variables | `COVAL_*` | `CRUX_*` |
| Compiler cache key | `coval-cache-3` (plus `coval-runtime-3`, `coval-build-id-1`) | `crux-cache-3` (plus `crux-runtime-3`, `crux-build-id-1`) |
| Machine-readable `component` | `coval` | `crux` |
| Specification documents | `docs/Coval_*.md` | `docs/Crux_*.md` |
| Remote repository | `github.com/willramanand/coval` | `github.com/willramanand/crux` |

The checkout directory stays `cairn`. The owner renames the GitHub repository; until then, existing remotes keep working through GitHub's redirect.

## 2. Defaults decided

The user set these defaults, and the rename applies each one:

1. **Name.** Coval → Crux in prose, docs, comments, diagnostic text and CLI help.
2. **File names.** `docs/Coval_*.md` → `docs/Crux_*.md`, with every link updated. Other paths containing the old name use `crux`. Dated benchmark JSON under `benchmarks/performance/<date>/` keeps its file names and contents, because those files are measurements. Links to them keep the recorded names. No `benchmarks/README` exists, so this section records the exception.
3. **Extension.** `.coval` → `.cx` everywhere: compiler and project-tool source discovery, the formatter, tests, examples, goldens and fuzz regressions. The project cache directory, which was also spelled `.coval`, becomes `.crux`.
4. **Binaries.** `covalc` → `cruxc`, `coval` → `crux`, covering CMake targets, install names, scripts, the pre-push hook and docs.
5. **Project files.** `coval.toml` / `coval.lock` → `crux.toml` / `crux.lock`. The Cairn rename already carried legacy formats through an explicit migration, so this rename follows that policy (section 3) and does not switch silently.
6. **Identifiers.** C++ namespace, identifiers and macros, runtime and generated symbols, env vars, cache keys and the JSON `component` value all use `crux`. No stdlib package name contained the old name. The diagnostics schema still carried the Cairn identity, because the Cairn rename kept it. Nothing is released yet, so the user decided that every name changes: the `$id` is now `urn:crux:diagnostics:1.0` and the title names Crux. `schema_version` stays `1.0` and the envelope shape is unchanged. The supplied bytes are preserved at `docs/archive/original/diagnostics.schema.json`, and the schema is recorded as an approved amendment in `docs/design_extensions_manifest.json`.
7. **Spec docs.** Every hash-pinned extension doc changed, so every pin in `docs/design_extensions_manifest.json` was refreshed; that file keeps its name. The pinned originals in `docs/design_manifest.json` are unchanged. This amendment is pinned with them.
8. **Validation records.** `docs/validation/*.json` were rewritten mechanically like other docs, so recorded command paths show the current names. The bytes before the rename stay in git history at the parent of the rename commit. Their recorded `design_extensions_manifest.json` digests are historical and are not re-pinned.
9. **Earlier rename doc.** `Coval_Rename_and_Toolchain_Update.md` became `Crux_Rename_and_Toolchain_Update.md`, and its text uses the current names. A history note at its top records the Coval names it originally introduced.
10. **Editor bits.** The main branch has no grammars or file associations yet. The editor and LSP branches get the script before they merge (section 4).

## 3. Migration notes

- **Sources.** Rename `.coval` files to `.cx`. `crux migrate DIRECTORY` does this for the package's source root, `tests/` and `examples/`. It skips nested packages, vendored or third-party data, caches and build trees. If two legacy sources map to one destination, or a `.cx` file already exists, migration stops with an error.
- **Projects.** `crux migrate` accepts `coval.toml` / `coval.lock` as well as the Cairn `cairn.toml` / `cairn.lock` / `.crn` formats. It preserves TOML settings and lock selections and rewrites a legacy `entry` suffix to `.cx`, without re-resolving anything. Lock declarations are re-recorded as the packages read once migrated, so path dependencies can be migrated before or after their dependents; until every package in the lock is migrated, commands on the dependent report the remaining legacy manifest as `PKG0003`. Every other command reports a remaining legacy manifest or lock as `PKG0003` and changes nothing. Two legacy generations in one directory, or legacy and Crux metadata side by side, also fail with `PKG0003`. This support is temporary and exists only to aid migration.
- **Compiler input.** `cruxc` reads `.cx` sources. It still accepts the earlier transitional `.crn` input, but it does not accept `.coval`; run `crux migrate` instead.
- **Binaries and scripts.** Replace `covalc` with `cruxc` and `coval` with `crux` in scripts and shell history. The JSON envelopes now report `"component": "crux"`.
- **Environment and CMake.** Use `CRUX_*` names (`CRUX_CLANG`, `CRUX_LLVM_VERSION`, `CRUX_HOST_INCLUDE`, `CRUX_HOST_LIB`, `CRUX_LLD`, Linux `CRUX_CXX`, `CRUX_BUILD_JOBS`). When a `CRUX_*` setting is unset, a configured `COVAL_*` value applies, then `CAIRN_*`. Other `COVAL_*` variables, such as the fuzz and test switches, are not read any more.
- **Caches.** The cache-key strings changed, so every compiler and runtime cache entry written under the old names misses and is rebuilt. Old `.coval/` cache directories are never read again; delete them by hand (`crux migrate` leaves them alone). Add `/.crux/` to `.gitignore` where `/.coval/` was listed.
- **Formatter configuration.** Rename `coval-fmt.toml` to `crux-fmt.toml`. The formatter has no fallback for the old name.
- **Benchmarks.** `scripts/benchmark_runtime.py --baseline` still matches baselines recorded before the rename, whose checked variant is `coval_checked`.

## 4. Applying the rename to other branches

`scripts/rename_to_crux.py` is idempotent. A branch that predates the rename first takes the script with `git checkout rename-crux-2 -- scripts/rename_to_crux.py` (or from `main` once merged). Lines carrying `rename-crux:keep`, plus this amendment, third-party code, pinned originals and dated benchmark JSON, are never rewritten, so a second run changes nothing. On a branch that predates the rename:

```text
python -I scripts/rename_to_crux.py                # rewrite files, git mv renamed paths
python -I scripts/check_cpp.py --fix-format --format-only
python -I scripts/rename_to_crux.py --refresh-manifest
python -I scripts/rename_to_crux.py --check        # exit 0 = nothing left
```

The script prints each bare `.coval` it resolved (directory → `.crux`, extension → `.cx`); review those lines and the diff by hand.
