# PK Packages + C dependencies (design stub)

Status: stub (user ask 2026-11-23). Planner expands to full doc (steps + checks) before PK.1. Lane C D range.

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

- PK.1 Git deps + content cache + lock hashes + `--locked`/offline; workspaces.
- PK.2 `[c-source]` tier: cruxc C compile (triple + profile), object cache, header -> `[c-import]` hookup.
- PK.3 `[[build.step]]` declarative steps + cache.
- PK.4 Recipe packages on the vendored C pipeline (prebuilt per triple, rename, notices).
- PK.5 Registry (index format, publish, yank, semver resolve).
- PK.6 `build.cx` + per-dep `cmake` escape hatches.

## Verify (draft)

Rhift deps (volk, Vulkan SDK, an SDL-class lib, dxc shaders) build from clean clone with zero CMake on Win + Linux;
cross build Win -> Linux; no-op rebuild time gate; tampered lock / archive / path-escape fixtures rejected; offline
rebuild after first fetch.
