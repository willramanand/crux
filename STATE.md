# Clynx status (formerly Crux)

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **`std::validate`, `std::http` & `std::http::controller` Complete (2026-12-04):**
  - Vendored `llhttp` 9.5.0 (`third_party/vendor/llhttp`, prefixed `crux_llhttp_9_5_*`, `std::sys::vendor::llhttp`), standalone `std::validate` (`@Length`, `@NonBlank`, `@Range`, `@FloatRange`, `Validate`, `ValidationErrors.to_problem_json`), strict HTTP/1.1 `std::http` (`Method`, `Status`, `Headers`, `Uri`, `Request`, `Response` w/ 64 KiB streamed `Response.file`, head-first `HttpReader` w/ lazy body & anti-smuggling framing, `App`, `RequestContext`, `RouteTemplate`, generic `RouteMeta.tags`, Stage 1 policies, Stage 5 after-hooks, mount-time `add_route_check`, `serve_conn`/`serve_one`/`serve_one_tls`), and `std::http::controller` (`@Controller`, `@Route`, `@Path`/`@PathAs`, `@Query`/`@QueryAs`, `@Header`, `@Body`, pre-listen binding checks, fixed pipeline `PreAuth -> Bind -> Validate -> Handler -> AfterHook`).
- **`std::net::tcp` & `std::net::tls` Complete (2026-12-04):**
  - Cross-platform `std::net::tcp` (`TcpListener`, `TcpStream`, `TcpOptions`, `Shutdown`, `resolve_host`, timeouts, non-blocking + `OsReactor` readiness) and standalone TLS 1.2/1.3 `std::net::tls` (`Identity`, `Trust.{system, from_ca_pem, pinned_one, pinned_many}`, `ServerContext`, `ClientContext`, `TlsStream<S: io::Read + io::Write>`, OS trust store via Win32 `crypt32` / POSIX verify paths, SNI + hostname/IP SAN verification, ALPN) over vendored `AWS-LC` 5.12.0 (`libssl` + `libcrypto`).
- **`std::sql` & `std::sql::table` Complete (Design A, 2026-12-04):**
  - Vendored native SQLite 3.54.1 (`third_party/vendor/sqlite`, prefixed `crux_sqlite_3_54_*`, `std::sys::vendor::sqlite`) + dynamic ODBC 3.8 driver bridge (`std::sql::odbc` via `std::dylib`), unified `Connection` + RAII auto-rollback `Tx` + shared `SqlExecutor`, `const for` `decode_row<T>` with checked narrowing and `Option<T>` NULL handling, and `std::sql::table` (`find`, `SelectQuery<T>`, `UpdateQuery<T>`, `DeleteQuery<T>`, `exec_update_all` / `exec_delete_all` explicit guards, SQLite/MSSQL/PostgreSQL/MySQL dialect SQL generation).
- **`std::collection::{Store, Handle}` Complete (`R5.11`, 2026-12-04):**
  - Implemented `std::collection::store::{Store, Handle, StoreEntry, StoreEntryMut, StoreIter, StoreIterMut, StoreHandles}` with process-unique `u64` store identity (`Atomic<u64>`), `u32` index/generation, slot retirement at `u32::MAX`, `get_two_mut` / `try_get_two_mut` (`TwoMut<T>`), `with_first_generation` exhaustion testing, `AllocRef` + `try_*` twins, and promoted `tests/ergonomics/scene_graph/` (bringing ergonomics corpus to **9/10** natural, `0` source workarounds).
- **Game-Dev Ergonomics `GE.1`–`GE.4` Complete (2026-12-03):**
  - Added `TwoMut<T>`, `slice::get_two_mut` / `try_get_two_mut`, sealed `SliceMut.{split_first_mut, split_last_mut, split_at_mut, get_two_mut, try_get_two_mut}`, `ArrayList.{get_two_mut, try_get_two_mut}`, fixed `&mut` field reborrows through `&mut RefStruct` / `own RefStruct`, and fixed Clynx frontend `preserve_type_metadata` const-array length preservation.
  - Implemented Field-Scoped Method Receivers (`D-C118`, `GE.2`): same-module fixpoint inference + `.{...}` syntax, `E0201`/`E0102` checks, interface hash, `crux fmt` & `fmt-cx` support, `W0929` lint, LSP hover + code actions (`"Write inferred receiver view"`, `"Narrow receiver view"`), and `borrow-model` seeds (`0 unsound`).
  - Promoted `ecs_two_stores`, `event_queue`, and `three_borrows` in `tests/ergonomics/` (`8/10` natural), updated `pairwise_collision` to `slice::get_two_mut`, measured `three_borrows/natural_split.cx`, and completed `GE.4` concept ledger (`+0` unbudgeted concepts).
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
