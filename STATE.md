# Clynx status (formerly Crux)

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **Clynx Rename + Migration Path & Configurable `[build] dir` / `copy_to` Complete (2026-12-03):**
  - Renamed user-facing brand to **Clynx** (`clynx`, `clynxc`, `clynx.toml`, `clynx.lock`, `.clynx/`, `CLYNX_*`, `clynx migrate`, updated editors + `docs/MIGRATION-CLYNX.md`) while keeping `.cx` extensions and full backwards compatibility (`crux`/`cruxc` aliases, `crux.toml`/`crux.lock`/`.crux/` fallback, `CRUX_*` fallback).
  - Added `[build] dir` / `copy_to`, `--build-dir` / `--copy-to`, `CLYNX_BUILD_DIR`, sidecar artifact copy (including no-op cache hits), and `clean` support for custom build directories.
- **Milestone 4 (`DF.5a`/`DF.5b` Const Generics & `InlineList`/`FixedBitSet`/`SmallList`) Complete (2026-12-03):**
  - Implemented integer const generic parameters (`const N: usize` and integer types) across functions, methods, structs/enums, impls, destructors, and closures (`crux-deep-16`, `"const_generics"` capability), array-length inference, const item args, parametric length arithmetic, `N` as value in bodies, and full `--frontend=crux` self-hosted parity.
  - Added `InlineList<linear T, const N: usize>`, `FixedBitSet<const BITS: usize>`, and `SmallList<linear T, const N: usize>` to `std::collection` (and updated `docs/std-index.md`).
- **DX Polish + Parallel `test` Runner + `c-source` Builtin Fix Complete (2026-12-03):**
  - Rich colored diagnostics, `clean`/`fix`, `--lint`/`--doc-check`, 7 LSP code actions, dynamic parallel `test` workers + `@test::tag`/`@test::serial` + thread-safe `capture_process`, and Windows `c-source` Clang resource headers.

## Next
- Run `R5c.8` / `R5d` benchmarks when targeted and continue standard library / graphics milestones.

## User Review Pending
- Design calls: `D-P3.*`, `D1104-1125`, `D-GX.*`, `D-P2.*`, `D-R5c.10-20`.
- Policy/debt: `docs/hardening-debt.md` items, slow fast-test relabeling, `crux rename`/`fix` CLI backlog.

## Gotchas
- Main repo has user's uncommitted `examples/overflow.cx` + untracked files: never `git add .`, `commit -a`, `stash`, or `reset`.
- Shared-host gates (`G2/G3/G4/G10`): set `CRUX_LITMUS_MS=60000` and run heavy gates serially.
