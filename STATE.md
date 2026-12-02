# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **R10 Runtime Codegen Performance & Fast Release Builds Complete (2026-12-01):**
  - **Runtime codegen (`R10.1`, `R10.2`, `R10.5`, `benchmarks/performance/2026-12-01/windows-r10-ab.json`)**: `noalias`/`readonly`/`nonnull`/`noundef`/`align`/`dereferenceable` on `&mut`/`&`/`Indirect`/`sret`, split `(ptr, i64)` `Slice`/`SliceMut` params, `cold nounwind noreturn @crux_panic`, `!prof` guard branch weights `(1, 2000)`, `inbounds` GEPs, and `add`/`sub`+`icmp ult` unsigned checked ops: `-O2` kernels hit `0.64–1.02×` Clang `-O2` (`ecs_aos` `18.223` vs `18.006` / MSVC `24.767 ms`; `ecs_soa` `3.635` vs `3.568`; `slice_bounds` `48.856 -> 10.428 ms` vs `10.235` / MSVC `52.531 ms`; `map_churn` `10.280` vs `16.174`; `cross_module` `38.902` vs `38.548`).
  - **Release build speed & presets (`R10.3`, `R10.4`, `R10.5`)**: LPT CGU bucketing/scheduling, fast `-O1`/`-O2` instance ownership & bounded cross-unit copying (`vortex` cold `11.7×`/`10.2×`, `100k` `-O2` cold `1499.5 ms` / one-body `293.4 ms`), `--opt-level=3`, `--cpu=native`, `--lto=thin`, `--timings` pass split, and `-O1` `/OPT:NOICF` link tuning.
- **VF Vortex Friction Fixes Complete (`e803e48bf`, 2026-12-01):**
  - `V-003` (`crux test` entry CGU key `crux-cgu-11`), `V-004` (`std::env::current_exe`), `V-005` (`std::time::{SystemTime, DateTime}`), `V-007` (`longPathAware` manifests + `crux --cache-dir`/`CRUX_CACHE_DIR`); **`V-006` (scalar/SIMD noise parity) deferred by user request (`2026-12-01`)**.
- **P2 + P3 Complete & Hardened (`22e83d838`, 2026-12-01):** all serial gates green; `100k O0` one-body `229.6–239.7 ms < 300 ms`.

## Next
- Manual user sign-off checks or next roadmap phase per user direction (`V-006` deferred).

## User Review Pending
- Design calls: `D-P3.21-59`, `79-89`, `120-126`, `140-157`, `160-176`, `180-199`, `200-210`, `220-235`; `D1104-1125`; `D-GX.*`; `D-P2.*` (`docs/architecture/fast-builds-p2.md`, `frontend-crux.md`).
- Test updates: `test_self_x_carried_loans` (`move a`), `bodies-if-expr` (`3` `if-form` punts), `test_async_await_in_if_expression` (`2` accepts), UA test codes (`tests/test_compiler.py`), and CRLF fixtures (`tests/test_frontend_cx.py`).
- Policy/debt: `< 300 ms` 100k one-body acceptance (`budgets.json` unchanged), `1M O2` bench rows decision, slow fast-test relabeling, `crux check` UA2 interface-dispatch debt (`docs/hardening-debt.md`), `crux rename`/`fix` CLI backlog.

## Gotchas
- Main repo has user's uncommitted `examples/overflow.cx` + untracked files: never `git add .`, `commit -a`, `stash`, or `reset`.
- Shared-host gates (`G2/G3/G4/G10`): set `CRUX_LITMUS_MS=60000` and run heavy gates serially.
