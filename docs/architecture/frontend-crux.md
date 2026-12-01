# P3 Frontend in Crux (S2), data-oriented

Status: plan, P3.0 next. ROADMAP `## P3` (= `## S` S2). Anchors = main 57f15568. Calls D-P3.n.
Scratch `C:\repos\tmp\p3\`. Precedent `crux-fmt-s1.md` (fmt-cx: byte-identical vs C++, CMake-built by cruxc).

## Problem

C++ frontend cold = 3.8-5.2 MB/s/thread on 100k, 1.4-2.4 on Vortex shape (Profile); gate >= 20. P2 closed incremental
(100k one-body 130 ms Linux); still slow: cold builds, CI, `crux check`, LSP full analyses, Vortex cold (8-14 s
serial frontend). Cause = data layout, not algorithm: pointer-graph AST (`unique_ptr<Expr>`, `src/crux.hpp:1098`),
`std::string` per token (`:329`), value `Type` copied everywhere, ~30% CPU in malloc / free, peak RSS ~130x source.
User 2026-11-27: one rewrite, in Crux (dogfoods a ~100k-line program), no C++ relayout.

## Profile

Release, `--debug=none`, cold (`CRUX_NO_INCREMENTAL=1`), 1 thread (`CRUX_FRONTEND_THREADS=1`), `--timings` stage ms,
best of 3-4. Linux = WSL ext4, clang-23 Release `-g` build of 57f15568; Win = p2-b8 `build-release` (b-stack
pre-rebase, same frontend). Host CONTENDED (Win CPU 41-71%, other lanes' ctest / builds): ratios hold, absolutes
+10-40% (Win worst). MB/s = user source / stage (std < 0.7 MB, ignored). 100k = gen seed 1: 3.61 MB, 103k lines, 201
modules. Vortex = `--shape vortex` seed 1: 20.18 MB, 773k lines, 1517 modules, 60.9k `test` blocks. Raw JSON:
`benchmarks/performance/p3-profile/` (CONTENDED; the quiet rerun replaces it, ROADMAP P3.0 carry).

| Stage ms (MB/s/thread) | 100k Linux | 100k Win | Vortex Linux | Vortex Win |
|---|---:|---:|---:|---:|
| read | 2 | 17 | 27-38 | 166-285 |
| lex | 80 (45) | 75 (48) | 674-840 (24-30) | 541-753 (27-37) |
| parse | 151 (24) | 199 (18) | 1343-1524 (13-15) | 1409-1833 (11-14) |
| load_modules (+ probes, validate) | 246 (14.7) | 377 (9.6) | 2462 (8.2) | 3738-5020 (4.0-5.4) |
| check signatures / bodies | 3 / 244 | 5 / 317 | 131-191 / 2641-2791 | 240-280 / 4541-5157 |
| check (`resolve_and_typecheck`) | 250 (14.4) | 328 (11.0) | 2921-3507 (5.8-6.9) | 5071-5635 (3.6-4.0) |
| borrow (`reference_loans`) | 194 (18.6) | 243 (14.9) | 3029-3520 (5.7-6.7) | 3544-3820 (5.3-5.7) |
| frontend sum | 690 (5.2) | 948 (3.8) | 8.4-9.5 s (2.1-2.4) | 12.4-14.5 s (1.4-1.6) |
| summary_verify / summary_write | 8 / 4 | 7 / 13 | 118 / 0 | - |
| `crux check` CPU / peak RSS | 0.75 s / 473 MB (131x) | - | 6.6-8.6 s / 2.56 GB (127x) | - |

- Default threads (Win; b3 prefetch + parallel borrow): 100k load 81, check 461-488, borrow 32; Vortex load 380,
  check 2443, borrow 127 -> serial check bodies = wall floor (D-P2.41 -> P3).
- Warm 100k one-body (Linux, summaries on): 130-143 ms total; frontend ~43 (load 24, check 12, verify 6); link 41-46.
  -> P3 keeps the summary path (P3.3). Its wins: cold / CI / check / LSP / Vortex.
- Hot functions (gprofng 2.42, Linux, `cruxc check` Vortex, 1 thread, ~600 samples = shares only; WPR on Win needs
  elevation): malloc + free + `operator new` incl. ~30%; unresolved libc static 15% excl (string-copy region);
  `Checker::expression_value` incl. 27%; `Parser::module` 20.5% (`expr` 12.6); `BorrowChecker::run` 22%
  (`forward` 9.4, `Liveness` ctor 6.8); `lex_range` 9%; `Type` copy / dtor + `TypeName` ctor ~7.5% excl;
  `Program::~Program` 7% (teardown); `Stmt` dtor 5.3%; `vector<Token>` realloc 2.8%.
- Read: every stage is bound by allocation and copying -> SoA tables, arenas and ids fix it; algorithms can be ported unchanged.

## Approach

New frontend in Crux (`compiler/` package), data-oriented from day one, feeding the existing C++ backend over a C ABI until
S3. C++ frontend = stage0 builder + test oracle, default until P3.7. Each step ports one stage, run **hybrid**: Crux up
to stage N, a bridge rebuilds the C++ structure, C++ does the rest -> whole ctest runs under `CRUX_FRONTEND=crux` from
P3.1 (D-P3.2). Checker + borrow slices run in **shadow** (both engines, compare; Crux `unsupported` = counted skip, 0 at
P3.4c / P3.5) (D-P3.3). One session per step; slices allowed, gate per slice (P2 rule).

### Data layout
- Source: byte slice per file, `FileId` u32, offsets u32 (C++ `Source::validate` already bounds text to u32).
- Tokens SoA: `kind u8`, `start u32`, `end u32` (9 B/token vs ~56 B + heap); text = span; literals decoded on demand.
- AST per file, Zig-style: `tag u8`, `main_token u32`, `lhs u32`, `rhs u32`; children / extra fields in flat
  `extra: ArrayList<u32>` (start, len); `NodeId` u32. Append-only: C++ in-place rewrites (MethodCall -> PointerMethod,
  `desugar_statements`, `replace_self`) = side tables or appended nodes.
- Interner: one per program; per-file local tables during parallel parse, merged in serial unit order (ids =
  serial run), remap pass over u32 columns; keywords pre-interned fixed ids.
- Decls / scopes: `DeclId` per kind table; scope = parent u32 + sorted (symbol, decl) range; locals = fn slots.
- Types: hash-consed `TypeId` u32 (kind + operands in extra) -> equality = id compare, no copies; instance = (template,
  args) key.
- Typed results: per-NodeId side columns (type, decl, link, flag bits); diagnostics table (code, span, message in byte
  arena, related range, sequence = C++ `Source::fail` order).
- Borrow: per-fn dense tables (places, loans, blocks, flat edges), liveness = u64-word bitsets, per-thread scratch
  reset per fn.
- Memory: per-file / per-program arenas freed whole (no teardown walk); target RSS <= 30x source.
- Ids = single-field structs (`struct NodeId { raw: u32 }`; spec has no distinct types); IR check: zero-cost (D-P3.19).

### C ABI seam (minimal per step)
- Types defined once in Crux: `compiler/src/abi.cx` `c struct`s of (ptr, len) columns + `CXF_ABI_VERSION`;
  `--emit-header` writes `build/generated/cxf_abi.h` (D-P3.4). C++ -> Crux = `export C fn cxf_*`; Crux -> C++ =
  fn-pointer vtable `CxfHost` (read, probe, canonical, now_ns, pool submit). No bind-c at build time.
- P3.1 `cxf_lex` -> `src/frontend_cx/tokens.cpp` -> `vector<Token>` at `src/modules.cpp:49`. P3.2 `cxf_parse` ->
  `ast_import.cpp` -> `Module`. P3.3 `cxf_load` (program handle: units, interner, resolution, summary facts in / out).
  P3.4-P3.5 `cxf_check` / `cxf_borrow` (diag table + typed columns, shadow compare). P3.6 `cxf_tables` ->
  `program_import.cpp` rehydrates the typed C++ `Program` that lowering (`src/lowering/sink.hpp:338`),
  `async_transform` (`src/async_transform.cpp:734`) and instances (`src/codegen/instances.cpp:271`, `:286`, `:1368`
  call checker helpers on it) expect (D-P3.1).
- Ownership: Crux owns its tables. C++ copies them on import, then calls `cxf_free(handle)`. Crux keeps no host pointer past the call
  except the vtable. A panic in the Crux code aborts the process; the SIGABRT report in `src/crash.cpp` is an E9000-class ICE (D-P3.18).
- Threads: entry points reentrant, no globals; run on C++ pool threads on the frontend stack (`src/stack.cpp:147`);
  depth caps = C++ (E0002).

### Bootstrap build
- `cruxc0` = today's `cruxc` target (`CMakeLists.txt:391-392`, C++ only). Custom command (fmt-cx precedent
  `:413-424`): `cruxc0 build compiler/src/lib.cx --lib static --emit-header` (`--release` off Debug, cache root in build
  dir) -> `cxfront.lib` / `libcxfront.a` + `cxf_abi.h`. `cruxc` = same objects + `src/frontend_cx/*.cpp` + the lib.
  `crux` builds nothing here: `crux build` spawns its sibling `cruxc` -> cycle (D-P3.5). `compiler/crux.toml` exists for dev
  (`crux check`, `crux test`, LSP).
- Option `CRUX_FRONTEND_CX` (default ON). OFF = C++-only fast loop, and `--frontend=crux` gives E0005.
- Build cost (D-P3.6): lib DEPENDS = `compiler/**.cx` + std + `cruxc0`. Any C++ edit changes the build id
  (`scripts/build_id.cmake`), so the lib cold-builds. Each step records: lib cold build in the Debug and Release trees,
  plus the extra `cruxc` link. Debug tree > 15 s -> `CRUX_CXFRONT_SEED` = a Release `cruxc0`. With the lib linked
  in, the P2 paths must not slow down: noop / one-body / link-only CPU <= 1.02x paired at `--frontend=cxx`. Exe size delta recorded.
- Frontend id joins compiler identity (summary context `src/main.cpp:1174`, CGU key `:1611`) -> crux / cxx never share
  cache entries, no format bump (D-P3.7).

### Differential harness
- `scripts/frontend_diff.py`, grown from `scripts/first_diag_parity.py`, compares `--frontend=cxx` vs `crux` in the same
  `cruxc`. Modes: `tokens`, `ast`, `resolve`, `types`, `diags` (full JSON incl. order + sequence), `summaries` (bytes).
  Corpus: `docs/{conformance,syntax_adjustment,c_interop}_cases.json`, `tests/test_compiler.py` run dirs, `stdlib/`,
  `examples/`, `tools/fmt-cx/`, `compiler/` itself, `tests/fuzz/*/` seeds, gen 10k / 100k / vortex seeds 1-3.
  ctest `frontend-diff` (fast) + `frontend-diff-full`.
- Dumps (test-only, versioned): C++ via `CRUX_INTERNAL_DUMP=<mode>:<path>` (`tests/lex_probe.cpp` tokens, new
  `src/frontend_dump.cpp` AST / types / resolve over `ResolutionIndex` `src/crux.hpp:2691`). Crux side writes the same text.
- Whole suite: `gates.ps1 -GateEnv *:CRUX_FRONTEND=crux` on G2 / G3 / G4 from P3.1. G5 `ir_snapshot`
  (`scripts/gates.ps1:19`) with it from P3.6.
- Fuzz: `tests/fuzz/fuzz_frontend.cpp` stage `diff` (grows per step; Linux ASan), seeds replay ctest. Borrow:
  `tests/borrow_model/` seeds + `tests/borrow_diff.py` under both frontends.
- Perf: `benchmark_builds.py --crux-env CRUX_FRONTEND=crux`, baseline = same exe -> paired, `--clock cpu`. Crux sub-stages
  report as `cx.*` in `--timings`.
- `tests/frontend_diff/pending.txt` lists known diffs, each tied to a port-queue row. The gate fails on any new diff and on any stale entry.

### Churn policy (C++ frontend keeps moving during P3)
- Until P3.7, language changes land in C++ first, with conformance cases as today (parallel lane: L2 tuples, user
  annotations + `const for`, `source::Caller`, TypeId). That lane has no duty to port.
- Lead adds a `## Port queue` row at merge (feature, commit, spec section, owning step, state). If the area is not
  ported yet, the row waits for its step's brief. If the area is ported, the row is drained before the next P3 step
  merges; its cases sit in `pending.txt` until then.
- Drift that skips the queue -> caught by whole-suite `CRUX_FRONTEND=crux` + `frontend-diff`.
- `compiler/` uses only features stage0 compiles (automatic: `cruxc0` builds it).
- After P3.7: language work lands in Crux first; C++ frontend frozen (bug fixes only; oracle until S4 seed policy).

### Language / std the frontend needs
| Need | State @57f15568 | From | Stopgap (port-queue row; swap + A/B when std lands) |
|---|---|---|---|
| fast hash (interner, tables) | SipHash13 only | R5.10b slice 4 | `util/hash.cx` (wyhash-class) + own open-addressing table |
| BitSet | open | R5c.7 | `util/bits.cx` over `ArrayList<u64>` |
| sort (diag order, tables) | open | R5c.3 | `util/sort.cx` merge sort |
| tuples / multi-return | in flight | L2 (parallel lane) | result structs |
| match guards / or-patterns | open | L8 | nested `if` |
| monotonic clock | none (R5.10 carry) | std::time | `CxfHost.now_ns` |
| iterator adaptors | open | R5d.1 | loops |
| arena of Drop types | E0102 (R5.6b) | - | SoA `ArrayList`s + byte arena |
| `c struct` export, callbacks, header, static lib | done | RF2.a / RF2.b | - |
| fs / threads | done (R6a, R8) | - | unused: host vtable + C++ pool |
Each step logs friction in `docs/friction-log.md` (S rule).

## Perf gates (CPU, 1 thread, Release, paired vs C++ stage in same exe, Win + Linux)

| 100k stage | Today Linux | Target | x |
|---|---:|---:|---:|
| lex | 45 MB/s | >= 250 MB/s (14 ms) | 5.5 |
| parse | 24 | >= 100 (36 ms) | 4.2 |
| load + resolve rest (host I/O incl.) | ~15 ms | <= 20 ms | - |
| check | 14.4 | >= 60 (60 ms) | 4.2 |
| borrow | 18.6 | >= 100 (36 ms) | 5.4 |
| frontend | 5.2 | >= 21 (166 ms; cutover gate >= 20) | 4.2 |
Vortex >= 4x C++ (>= 9 MB/s/thread) = gate, 20 = goal (D-P3.13). RSS <= 30x source. Default-thread diags == serial.
P3.6: rehydrate <= 15% of cold wall, cold 100k wall <= 0.6x C++ path, one-body <= 1.0x. A step missing its stage target
-> record + debt; cutover gate is firm. Check / borrow targets exceed ROADMAP's 2-4x: profile says layout-bound.

## Calls (default taken; user may overrule)

- D-P3.1 Seam = rehydrate typed C++ `Program` (lowering unchanged) vs C++ lowering reading Crux tables (= S3 work).
- D-P3.2 Hybrid pipeline each step (bridge -> C++ rest), so whole suite runs Crux stages from P3.1. Bridge cost not gated
  before P3.6.
- D-P3.3 Shadow mode for checker / borrow slices; `unsupported` counter -> 0 by P3.4c / P3.5.
- D-P3.4 ABI source of truth = Crux `abi.cx` + `--emit-header`, vs a C header + bind-c `[c-import]` (needs `crux`, cycle).
- D-P3.5 Build by `cruxc0` single-file mode (`--lib static`), not `crux build`.
- D-P3.6 Lib rebuild on every `cruxc0` change (correct); seed switch only if Debug-tree cost > 15 s.
- D-P3.7 Frontend id in compiler identity: no shared cache entries until S4; no format bump.
- D-P3.8 C++ keeps file I/O + summary file I/O (MAC, `src/summary.hpp:97`); Crux gets bytes / authenticated facts via
  host. Crux never opens cache files. Summary bytes must be identical (diff mode).
- D-P3.9 Lexer forked from `tools/fmt-cx/lex.cx` (already == C++ tokens + errors); fmt-cx switches to it at P3.7.
- D-P3.10 Diagnostics byte-identical: message text, related, order, sequence, not only codes / spans.
- D-P3.11 Borrow work units identical (same E0002 cutoffs; perf-gate `borrow_work` counter comparable).
- D-P3.12 std gaps -> local stopgaps in `compiler/src/util/` (table above), swapped when std lands.
- D-P3.13 Gates: 100k >= 20 MB/s/thread Win + Linux at cutover; Vortex >= 4x C++ gate (20 goal).
- D-P3.14 LSP stays on C++ `AnalysisSession` through P3; P3.7 adds `cxf_recheck` behind env + `lsp_bench.py`
  `edit_diagnostics` row (<= 0.5x C++ p50); full LSP move = S6. `cruxc doc` stays C++ until S6.
- D-P3.15 Churn: C++ first + port queue until P3.7, Crux first after.
- D-P3.16 Parallel checker bodies (D-P2.41) in Crux at P3.4c: per-unit tasks on the host pool, merge in serial order.
- D-P3.17 Cutover flips build / check / run / test only; `--frontend=cxx` oracle stays until S4.
- D-P3.18 Crux panic = abort -> crash report (E9000 class); differential counts any panic as a failure.
- D-P3.19 Ids = single-field structs (no distinct types in spec).
- D-P3.20 Phase split (rule: 5-8 steps): P3a = P3.0-P3.4a, P3b = P3.4b-P3.7. P3.4 has 10 slices -> 3 steps.
- D-P3.21 (P3.0) Seam state = opaque `CxfSession*` per caller thread (`cxf_open` copies the `CxfHost` table, checks
  `abi_version` + `size`); handles = `(generation << 32) | (slot + 1)`, generation bumps on free -> forged, stale,
  double-freed or other-session handles refused (1), never UB. No global state in `cxfront`.
- D-P3.22 (P3.0) Linux runtime panic `_exit(3)` skipped the host CrashGuard -> runtime/panic.c aborts when the host
  defines weak `crux_panic_host_abort` (cruxc's host.cpp does); plain Crux programs keep exit 3.
- D-P3.23 (P3.0) Compiler identity always carries `frontend=<id>` (summary context, CGU keys, link identity); the
  no-op input manifest adds `frontend=` only when not `cxx`, so existing cxx manifests stay valid.
- D-P3.24 (P3.0) `frontend_diff.py diags` (check JSON + exit status) runs live from P3.0 as ctest `frontend-diff-full`
  (no label, ~40 s Debug); fast ctest `frontend-diff` = `version` mode. Stage modes are stubs naming their step.
- D-P3.25 (P3.1) `cxf_lex` results live in the session (columns + per-file interner reused across calls): the
  `CxfTokens` pointers stay valid until that session's next `cxf_lex` / `cxf_close`, no result handle. Hooks use one
  session per thread (`thread_session`, thread_local, closed at thread exit) -> no per-lex alloc, no locks.
- D-P3.30 (P3.2) AST arena schema = C++ field names: one `CxfTag` per `Module` / `Expr` / `Stmt` / `Type` field
  (`scripts/gen_cxf_tags.py`, keywords get a trailing `_`), absent tag = C++ default value -> `ast_import.cpp` is a
  table-driven Reader, new C++ fields = new tags, no hand-kept layout.
- D-P3.31 (P3.2) Bail, never recover: an unported construct or any source the C++ parser would reject stops the Crux
  parse (`unsupported` + token index) and the host reparses with the C++ parser -> parse diagnostics stay the
  reference's by construction (no Crux recovery / error-limit port until the C++ parser retires, P3.7). A lazy body
  the full parse would change -> `refused` (C++ `parse_lazy_body` rule).
- D-P3.32 (P3.3) Resolver shadow first: the C++ loader still loads (I/O, prefetch, summaries); the host passes the
  loaded program's facts (per unit: own string table, module name, package, std / entry flags, declarations,
  pub(std) names, imports + the plan's packages) to `cxf_resolve`; the Crux side merges each unit's table into
  the program interner (remap, unit order) and runs the Loader walk (`visit` / `enter` / `follow` / `request` /
  `symbol`). Import path "available" <=> the program holds a unit under that key (clean loads: same answer as
  the C++ file probes). Real I/O walk + E01xx on failing loads + summary facts = P3.3b.
- D-P3.33 (P3.4a) Checker shadow over exported arenas: before `Phases::prepare` the host exports every unit's
  C++ `Module` with `ast::export_module` (no Crux re-parse, no arena kept from parse) plus program facts (error
  limit, prior budgets, source bytes; per unit exported / std / base diagnostic count / import aliases / builtin
  types) to `cxf_check`; the Crux declare pass writes `crux-types-1`, the C++ side writes the same text after
  `declare`. A unit using an unported construct (or unexportable) prints `unsupported <reason>` and the harness
  takes that section from the crux side (counted per reason, not a diff); later units with C fns follow
  (`c-symbols`: the program-wide C symbol table is no longer the C++ one).
- D-P3.34 (P3.4a carry) Checker facts format 2: per unit + source text (doc-comment markers) + symbol imports as
  `imported_symbol` sees them (alias keys, then path keys no alias shadows; key + `ImportedSymbol::Kind` 0..6), so
  the pass reads interface-ness without the C++ tables. A unit whose spelling the pass cannot compare (alias /
  import / path qualifier) punts: output rewinds to the unit mark, diag count restores, `unsupported <reason>`.
- D-P3.35 (P3.4b) Types dump `crux-types-2`, written at the bounds point (end of the D478 loop in
  `Phases::signatures`; a check stopped before it writes no block): per unit the declare section, then
  `generics <kind> <name> <poisoned>` + `bound` lines per template + that loop's diags. Facts format 3 (+ alias
  target, symbol unit / real name / flags, logical name, import paths) so `exact_member` runs without C++ tables.
  Bounds unit punts rewind only its bounds text (`unsupported <reason>` replaces the whole unit section).
- D-P3.36 (P3.4b) Checker index pass: before any unit declares, `cxf_check` walks every arena once and
  records each unit's interface names (a unit without a valid arena = unknown), so `written_interface`
  resolves `m::I` through `exact_member` when the home unit declares later (unit order = load order:
  `std.math.linalg` before `std.ops`). Messages show written paths via a `display_name` port (`.` -> `::`;
  a leading package identity `p_..` still punts: package spellings are not in the facts).
- D-P3.37 (P3.4b s3) Fields point + tail punt: `crux-types-3` adds per unit, after the unit's struct /
  enum field loops, `fields <struct|enum> <name> <poisoned>` + resolved `field` / `variant` lines + the
  loops' diags. A construct the port lacks inside the field pass writes `unsupported-tail <reason>` and
  stops that unit's section there; frontend_diff compares the prefix (declare + bounds stay exact) and
  splices the C++ rest. Nominal poison crosses units: bounds / field failures poison, a punted or
  undeclared unit's nominals are unknown and using one punts (never guesses a clean type).
- D-P3.38 (P3.4b s5) Lazy aliases + home-unit instances: C++ resolves every alias in Phases::constants;
  Crux resolves an alias on first use (state unresolved / active / resolved / poisoned), and an alias
  that fails punts `alias-fail` (its diag belongs to an earlier phase). Instance fields re-resolve in
  the template's home unit with the params bound (scope frames `sc_bound`), via unit arenas from
  `set_units`. Linear = `linear` param flag only (D-C216); a parametric instance is linear on demand.
  Bounded instances with a param or concrete arg punt `instance-bounds` (satisfies_bound not ported).
- D-P3.39 (P3.4b s4) Signature point: `crux-types-3` adds per unit, after the field lines + field diags,
  `sig <name> <poisoned>` per fn (C++ `end_signatures_unit`, after the fn loop, before globals) + for a
  clean fn its `bound` lines, resolved `param` lines, `result <type> <never>`, then the pass's diags
  (interface requirement diags first, as C++ runs that loop first). The Crux fields pass runs the
  signature pass on the same unit and output buffer, so one `unsupported-tail` covers both. An interface
  of a unit that tails before its requirements resolve is not known clean: its later bound uses punt
  `bound-foreign`. types_parity compares unit by unit like frontend_diff (std units may tail; project
  units only on the `sig-*` reasons a sample names).
- D-P3.40 (P3.4b s4 carry) Facts format 4: one target word after the units (1 = LLP64 `long`,
  2 = unsigned plain `char`, 4 = the program has a target), bounded at 7 (selftest refusal), so the
  Crux resolver maps C scalars exactly as target.cpp c_scalar_type without a target table of its own.
  Statement members are found by the target's written name (first or last dot) and punt sig-member.
- D-P3.41 (P3.4b p3-4b11) Facts format 5: the target word gains 8 = x86_64 and 16 = aarch64, bounded
  at 31 (selftest refusal row past 31), so C records by value pick c_aggregate_rule (Win64 / SysV /
  AAPCS64) on the Crux side. Simd types are scalar-kind table entries named `Simd<T, N>` (the C++
  primitive name), no new kind.
- D-P3.43 (P3.4b s7d) check_associated_consts ports a subset: the interface in this unit and a
  one-unit module (else `conform-consts`), a plain named const type (no `Self`, the C++ E0901 lives
  in the interface's unit), types compared by TypeId; a mismatch reports only when the const is the
  provable literal subset (const_literal), since C++ skips a poisoned const.
- D-P3.44 (P3.4b s7d) A requirement naming `Self.Name` the conformance lacks resolves to void while
  requirements re-resolve and is flagged (rq_missing); only comparing that requirement punts
  (`conform-assoc-self`, the C++ E0102 at match time). A conditional head's bounds run through
  parameter_bounds with tp = no_index (checked, nothing kept or dumped).
- D-P3.45 (P3.4b p3-4b13) Instance requests: the types block now writes after the D478 deferred
  checks (check_instance_bounds), not after the signatures unit loop; per unit `requests <n>` (pending
  nominal + alias uses, no dedup, only n > 0) + that loop's diags. Crux side records a request per
  concrete bounded instantiate (made = 0 when make_instance failed) and replays them after the
  conformance pass, nominal pass first then alias, all-or-nothing per unit; unknown claims (any
  u_claims != 1) tail every unit `instance-unknown`. Punts (all 0 on the corpus): instance-made,
  -plain, -marker (Share / Transfer), -output (output_is_self), -tuple, -ref-bound, -conditional,
  -bound-default (a non-Self default arg), -hint (enum / requirement-less hint).
- D-P3.46 (P3.4b p3-4b14) Late checks: check_unclaimed_consts runs before end_conformances_unit (its E0413
  joins the unit's `conform` diags); begin_late_dump after the unit loop keeps check_c_twins E0611 per unit
  (printed in the instances block). Crux: unclaimed_consts + late_unit twin compare; the cc_const / cc_if
  claim clear moved to conform_unit start (statements + list share claims). HX1.4 import static bind
  E0101 not ported (no path reaches it after the globals loop; 0 hits).
- D-P3.47 (P3.4b p3-4b14) Facts format 6: package spellings after the target word (count, per entry
  identity global, label global, entry word 0/1; count bounded by remaining words / 5, ids nonzero; one
  selftest refusal each). display_name = source.cpp: label + `::`, entry package dotted prefix dropped,
  then `.` -> `::`.
- D-P3.48 (P3.4b p3-4b14) Fn registry: Phases::constants loop 1 split out (Checker::register_functions);
  functions_dump appends its diags (duplicate fn E0101, `static_assert` reserved) to the unit's declare
  section. Crux registry_unit after write_unit reports the same and poisons the fn (sig skipped).
- D-P3.49 (P3.4b p3-4b14) Foreign associated consts: interface declare records each const (name + scalar
  type id); conform_consts on another unit's interface checks scalar-typed consts only, a non-scalar or
  unrecorded type punts `conform-consts`.
- D-P3.50 (P3.4b p3-4b14) Owner Fn bounds in method sigs: an adopted owner parameter's Fn bound drops its
  signature as in C++ (fn_sig_dropped) -> E0102 "needs its signature" at the use, replaces `sig-fn-bound`.
- D-P3.51 (P3.4b p3-4b15) Bounded associated types: sig_interface resolves `type N: B` bounds into the
  `g.bi_*` pool (`at_bnd` 1); each binding queues (`pb_*`) and late_unit checks it (E0414 into the `late`
  diags); a generic binding skips generic / claimed bounds. Marker bounds = traits phase (lane B,
  check_associated_markers).
- D-P3.52 (P3.4b p3-4b15) Requirement `Self.Name`: a bare missing name in the same unit fails E0102 at the
  part (requirement_matches); a compound part or a foreign interface keeps `conform-assoc-self`.
  `conform-args-self` is unreachable (statement target 0 poisons; entry / owner / receiver targets are
  nonzero) -> kept as a defensive punt, no fixture possible.
- D-P3.53 (P3.4b p3-4b15) Qualified order: members sort by (owner, interface, args display text, method);
  interfaces of other homes keep the punt (C++ orders them by Interface* address: not portable).
- D-P3.54 (P3.4b p3-4b15) Owner targets = conformance_target port (module_member / template detection,
  E0901 generic of another module, E0102 bare template, self instance); the E0901 / E0102 branches have no
  fixture (dotted receivers are skipped earlier).
- D-P3.55 (P3.4b p3-4b15) Target gates: select_target drops inactive declarations with their list
  conformances (main's filter_indexed) -> everything the checker sees is active: `conform-conditional`,
  `fields-target`, `alias-target`, `instance-target` punts gone (`instance-variant` stays: an inactive
  variant keeps its place). My own target.cpp fix was dropped at the rebase (main had the same fix).
- D-P3.56 (P3.4b p3-4b15) Ref bounds (D-B8): reads_through_shared_self per interface from its written
  types in its sig pass (`if_rts`; 2 = not computed -> punt); `&T` / `&mut T` meets the bound when a
  struct / enum / scalar T does, else false.
- D-P3.57 (P3.4b p3-4b15) Foreign const types: job_consts resolves the interface's consts in its home unit
  on demand (`ic_type`); messages print the written name (`ic_scalar` = written plain name, any type). A
  placeholder const is skipped (C++ `poisoned` -> continue). Split modules keep `conform-consts` (claimed
  const index is per unit).
- D-P3.58 (P3.4b p3-4b15) Bound defaults: a request bound omitting an arg with a concrete default resolves
  it via job_default in the interface's unit (bound_arguments_text compares the same type).
- D-P3.59 (P3.4b p3-4b15) Conditional requests: each conditional slot keeps its head bounds (`cp_*`, per
  template position); an instance meets it when each arg meets them (satisfies_interface, args ignored as
  in C++). Left instance-* (carry): plain (plain_rule port), marker (marker_type), output (needs the
  claim's associated types: project_associated), tuple, hint (enum instance), made.
- D-P3.60 (P3.3b) Load walk = Crux decides, host answers: ABI 6 `cxf_load(session, CxfLoadInput{facts, context,
  query}, CxfResolved)`; resolve.cx `run_load` runs the slice-1 walk with every file-system question sent to a
  per-call query callback (ops probe / load / report / forget / complete / within; reply = bounded words + bytes,
  copied before the next call). Crux owns key / alias / plan / std-root / E0113 / E0116 / E0112 decisions and all
  E01xx texts; host owns paths, stat, read, size limit, lex + parse (summary lazy spans), the error limit and
  E0002. `stopped` = host said fatal (E0002 / error limit), mirrors C++ `Stop`.
- D-P3.61 (P3.3b) Walk shadow: under --frontend=crux `run_loader` runs the C++ Loader, then the walk on a scratch
  Loader (entry re-parsed, dumps paused). C++ failed -> walk diagnostics replace the C++ load diagnostics (E01xx
  parity by construction checked in test_frontend_cx `crux_load_walk`); C++ succeeded -> any walk diagnostic /
  status = E9000, else the walk dump feeds the resolve dump (no second `cxf_resolve`). No session = C++ result.
- D-P3.62 (P3.3b) Summaries wait for the checker: `<slot>/summaries` records check results (body shapes, async
  frames, P2 b4) -> Crux cannot write them before P3.4 owns check; the read side (MAC, lazy spans) stays host
  (security points: only C++ reads files). `summaries` frontend_diff mode + its reader fuzz move to P3.4 carry.
- D-P3.63 (P3.3b) `ResolutionIndex` is checker-made (references filled during check) -> ported with P3.4, not
  in the resolver.
- D-P3.64 (P3.3b) Shadow cost accepted: the walk's host re-reads + re-parses every unit on one thread (100k:
  ~1.4 s host vs ~9 ms Crux) -> only under --frontend=crux; the walk replaces the C++ Loader at P3.7, where
  host loads reuse the prefetch waves.

## Format-bump plan

- `CXF_ABI_VERSION` 2 (P3.1: `cxf_lex`, `CxfTokens`, `CxfLexStatus`); bump on any `abi.cx` change; startup
  handshake mismatch = E9000.
- Test dumps `crux-tokens-1`, `crux-ast-1`, `crux-types-1`, `crux-resolve-1`, `crux-borrow-1` (text, versioned
  header; bump on change). ABI 7 = `cxf_borrow` (P3.5 B0); ABI 8 = `CxfBorrowInput.body` (B1 body arena).
- Cache formats unchanged: `crux-summary-3`, `crux-cgu-9`, `crux-iface-4`, `crux-deep-14`. Crux must emit the same
  bytes / surface text; a step that must change one bumps per fast-builds-p2.md rules.
- Timings JSON 0.2 additive (`cx.*`), bench JSON `/1` additive (`frontend`). Compiler minor per phase end; cutover = 0.5.0.

## Security review points

- Untrusted source (P3.1-P3.4): size bound before lex (= C++ `source_size_limit`, u32), token count <= bytes + 1,
  node / extra counts checked before u32 narrowing, depth caps + error limit + borrow budget = C++. No recursion
  without a depth counter. Crux bounds checks -> panic = abort (DoS only).
- FFI: every (ptr, len) bounded on entry; opaque handles freed once (double free / forged handle refused); ABI
  version handshake; no retained host pointers.
- Summaries / cache: only C++ reads files (MAC before parse); Crux re-bounds the facts it gets (counts <= bytes / 5,
  ascending ids).
- Tests: one per mitigation (oversize, deep nesting, count overflow, forged handle, ABI mismatch). Fuzz diff under ASan (Crux
  lib `--sanitize=address` + C++ ASan). Review at P3.3 (summary facts in / out) and P3.7 (whole seam).

## File map

- Seams: `src/main.cpp:534-718` (flags: `--frontend=`), `:1188` summary_read, `:1198` load, `:1245` check, `:1275`
  borrow, `:1294` async_transform, `:1539` partition; `src/parser.cpp:253` / `:406` lex, `:4729` parse;
  `src/modules.cpp:49` lex_and_parse (`:215` prefetch, `:850` serial), `:1264-1285` load_program;
  `src/checker.cpp:5114` Checker, `:18293` Phases, `:23191` run_phases; `src/borrowing.cpp:8269` check_borrows;
  `src/crux.hpp:25-43` Diagnostic, `:2161` Program, `:2400` BodySkips.
- Build: `CMakeLists.txt:374` (C++ `crux_frontend`, name taken -> Crux lib = `cxfront`), `:391-392`, `:413-424`.
- New: `compiler/{crux.toml, src/lib.cx, src/abi.cx, src/syntax/, src/names/, src/types/, src/check/, src/borrow/,
  src/diag/, src/util/}`; `src/frontend_cx/{bridge.hpp, host.cpp, tokens.cpp, ast_import.cpp, resolve.cpp, program_import.cpp}`;
  `src/frontend_dump.cpp`, `src/resolve_dump.cpp`; `scripts/frontend_diff.py`; `tests/frontend_diff/pending.txt`; `tests/test_frontend_cx.py`.

## Steps

All [O]: each ports judgement-heavy code. [S] candidates = `pending.txt` cleanups the lead splits out.

Phase P3a:
- P3.0 [O] Skeleton. (1) Quiet rerun of Profile -> JSON committed. (2) `compiler/` package + `abi.cx`
  + `cxf_version` / `cxf_selftest`. (3) CMake `cruxc0` -> `cxfront` -> `cruxc`, `CRUX_FRONTEND_CX`. (4) `--frontend=` +
  `CRUX_FRONTEND` (crux passes it through), frontend id in identity. (5) `frontend_diff.py` corpus collector +
  `pending.txt` + ctest. (6) Cost rows (lib cold build Debug / Release, noop / one-body <= 1.02x, exe size).
  (7) 8 pool threads call `cxf_selftest` (TSan G10 case); panic -> crash report test. Check: `test_frontend_cx.py`
  (handshake, threads, panic, ABI mismatch), G1 G2 G10, rows recorded.
- P3.1 [O] Lexer. (1) fmt-cx lexer -> `syntax/lex.cx` SoA, no per-token allocation, optional trivia, holes. (2) Error codes /
  spans / order == C++ (UTF-8, size bound). (3) Lazy-body tokens (`BodySkips`). (4) `cxf_lex` + `tokens.cpp`
  hybrid hook. (5) `tokens` dump both sides + diff mode. (6) Fuzz stage `lex`. Check: tokens identical on the whole corpus +
  100k + Vortex; G2 / G3 / G4 under `CRUX_FRONTEND=crux` green; fuzz 0 mismatch; lex >= 250 MB/s/thread.
- P3.2 [O] Parser + AST arena. (1) `ast.cx` layout. (2) Declarations, types, annotations, target predicates, tests. (3)
  Statements + expressions (precedence, generic `<`, closures, match, interpolation). (4) Recovery, error limit, depth
  caps, lazy bodies. (5) `ast` dump C++ (`frontend_dump.cpp`) + Crux. (6) `ast_import.cpp` hybrid. (7) Fuzz stage
  `parse`. Check: AST + parse diags identical on corpus / 100k / Vortex; whole suite crux mode; parse >= 100 MB/s
  (AST RSS 10x target dropped 2026-11-28: wall-time only gate).
- P3.3 [O] Modules + resolver + interner (slice 1 done: (1) (3) (4) shadow, D-P3.32; rest = P3.3b). (1) Interner + merge / remap. (2) Loader walk over `CxfHost` I/O: source plan,
  packages, re-exports, cycles, prefetch waves (b3 scheme). (3) Declare + imports / aliases / visibility + scope
  tables. (4) `resolve` dump vs `ResolutionIndex`. (5) Summary facts in / out, lazy bodies; `<slot>/summaries`
  bytes identical. (6) E01xx diags identical. Check: resolve + summaries diff 0; `incremental_fuzz.py` both
  frontends green; load + resolve <= 20 ms (100k); security review (summary facts).
- P3.4a [O] Checker 1 (shadow; slice 1 done: prepare + declare, D-P3.33; rest = P3.4a carry, Notes `### P3.4a`). c1 type table + Phases prepare..layouts (`src/checker.cpp:19171-20253`, `:22672`);
  c2 literals / numerics / operators / casts / let / assign / if / while / for / ranges (spec section 5, 7); c3 structs /
  enums / match / patterns / destructure / optionals / defer (section 7, 9); c4 fails / try / wrap + text / bytes / arrays /
  views / interpolation (section 8, 10). `types` dump (Expr type, link_name, instance_call). Check per slice: diags JSON
  + types identical on in-area cases; `unsupported` trend recorded; phase end P3a (gates, phase_bench, bump).

Phase P3b:
- P3.4b [O] Checker 2. c5 generics / interfaces / conformances / bounds / instance requests (`:7810-8527`,
  `:22297-22948`); c6 closures / dyn / fn pointers (`:7374-7674`, `:8812-9217`, `:9560-10104`); c7 const fn /
  reflect / embed / constants / statics (section 13; `:17286-18024`). Check: as P3.4a.
- P3.4c [O] Checker 3. c8 C interop / unsafe / raw / pointers / atomics / layout annotations (section 14-15;
  `:18351-18611`, `:10540-10938`, `:12375-12705`); c9 async / gen + SIMD / arch / fast-math / target features
  (section 12, App. A; `:13052-13312`, `:11515-11872`, `:5218-5516`); c10 lints / doc-check / surface text (`interface_surface_hash`
  identical) + parallel bodies (D-P3.16). Check: whole-corpus diags identical, `unsupported` 0, check >= 60
  MB/s/thread, parallel == serial (order).
- P3.5 [O] Borrow checker. CFG (`borrow/cfg.cx`), dense places / loans, bitset liveness, transfer, moves / init,
  E02xx text, work units (D-P3.11). Check: E02xx identical on corpus + borrow-model seeds + `borrow_diff.py`;
  `unsupported` 0; borrow >= 100 MB/s/thread; Vortex borrow >= 4x.
- P3.6 [O] Lowering handoff. `program_import.cpp`: declarations eager, bodies lazily per CGU on the pool; async_transform /
  instances / partition unchanged. Check: G5 `ir_snapshot` identical with `CRUX_FRONTEND=crux`; G3 + G4 crux mode;
  rehydrate <= 15% of cold wall; cold 100k <= 0.6x, one-body <= 1.0x.
- P3.7 [O] Cutover. Default flip (D-P3.17); fmt-cx on compiler lexer; `cxf_recheck` + LSP row (D-P3.14); gates: 100k >=
  20 MB/s/thread Win + Linux, Vortex >= 9, RSS <= 30x; security review (whole seam); phase_bench; 0.5.0; ROADMAP S2
  tick + sign-off checklist.

## Verification

- Per commit: targeted ctest + fast tier. Step end: full Debug on tip, `frontend-diff-full`, G2 / G3 / G4 under
  `CRUX_FRONTEND=crux` (from P3.1), fuzz diff replay, paired perf row (CPU, 1 thread) vs C++ stage.
- New guards shown failing on old code (stale `pending.txt` entry, injected token / AST / diag mutation).
- Phase ends: gates, security review points above, phase_bench record, `PERFORMANCE.md` rows.
- User sign-off (P3.7): gen 100k + vortex; `crux build --timings` both frontends (stage ms, diags identical);
  edit one body -> one-body <= C++ path; open a file in the editor and edit it -> diagnostics latency row.

## Port queue

| Feature | Commit | Spec | Owning step | State |
|---|---|---|---|---|
| L2 tuples: `(A, B)` types / literals / `.0`, `let` / `for` / `match` / `if let` destructuring, tuple + struct patterns | l2 `063d1c23..b97e12d7` | Language spec Types (tuples) | P3.2c (parse) done; checker ports onward | tokens / ast / diags / resolve / types: 0 diffs; Crux parser takes every valid tuple form (fallback 0, `tests/frontend_diff/parse/tuple_*.cx`), the E0003 / E0106 tuple errors bail to C++ (D-P3.2c.1) |
| Crux parser: `@runtime` / `@link` / `@layout` builtin annotations | - | 4 | P3.2b | ported (registry via host predicate modes 2-4) |
| Crux parser: closures `fn(..)` / `fn [move ..]`, interpolated `$"..."` | - | 7, 10 | P3.2b | ported (raw `$"""` too); a hole holding a closure / embed falls back |
| Crux parser: explicit owner args (`fn Cell<T: Copy>.get`, `type H<T>.I.X`), legacy impl blocks | - | 6 | P3.2b | owner args ported; legacy `impl` blocks are E0003 rejects (fallback by design, D-P3.2b.1) |
| Crux parser: extern C fn types, `export C const/let/var`, statement `@target {}`, `@build::` conditions | - | 4, 12 | P3.2b | ported (`@build::embed` / `embed_text` too); named fn-type params (E0003), `export C const/let/var` (E0610), `extern C var = init` (E0603) are rejects (D-P3.2b.1) |
| CX-463 prefix operators bind tighter than `as` (`*p as u64` = `(*p) as u64`; C++ parser `prefix_operand` 13) | fric-fix | 20 | P3.2b | ported (grammar.cx `prefix` 13); frontend-diff-ast 0 diffs |
| CX-279 `&&T` / `&&mut T` type = `& &T` / `& &mut T` (parser splits the `&&` token; lexer unchanged) | fric-fix | 5 | P3.2b | ported (grammar.cx `type_head`) |
| UA std::meta builtin bounds + ref generics: `T: Record` / `E: Enum` resolve as builtin bounds (no interface), `<ref A>` annotation params, `reflect_*_annotation` / `*_annotation` builtins | gaps UA `c8f18089`, `976fd20a` | 6, 13.6 | P3.4 checker port | pending: declare.cx prints `std.meta.Record` / `std.meta.Enum` as interfaces and poisons the annotation sigs; 6 types entries in `tests/frontend_diff/pending.txt` |
| RO.7 `ReloadSafe` bound (`S: ReloadSafe`, E0864) | gaps RO `c98b4087` | 12 | P3.4 checker port | partial: `impl unsafe ReloadSafe` is a marker override in declare.cx (E0864 texts, `X<T: ReloadSafe>` heads); the `T: ReloadSafe` bound still punts (`bound-reload-safe` sig tail) and instance E0864 checks are not ported; 3 types entries |
| Foreign / `Option` conditional conformances (`array_list::ArrayList<T: Decode> impl Decode;`, lifts D-C294) | gaps J `7c4b37ba` | 6 | P3.4 checker port | pending: declare.cx E0102 bounded statement head, poisons the methods; 2 types entries |
| NC.1 vendor hook: shipped `std.sys.vendor.*` `extern C fn` imports may name `crux_<lib>_*` | gaps NC `796b9635` | 4 | P3.4 | ported (declare.cx `c_reserved`) |

## Notes

(Each step adds its measured result + implementation notes.)

### P3.0

Built (`p3-0`): `compiler/` package (`crux.toml`, `src/lib.cx`, `src/abi.cx`: `CxfAbiVersion.current = 1`,
`CxfHost { size, context, now_ns }`, exports `cxf_version` / `cxf_open` / `cxf_close` / `cxf_handle_new` /
`cxf_handle_free` / `cxf_selftest` / `cxf_panic_for_test`). CMake: `cruxc_driver` object lib; `cruxc0` = driver +
`src/frontend_cx/absent.cpp`; `cruxc0 build compiler/src/lib.cx --lib static --emit-header` -> `cxfront` +
`generated/cxf_abi.h`; `cruxc` = driver + `src/frontend_cx/host.cpp` + `cxfront`. `CRUX_FRONTEND_CX=OFF` -> cruxc
without the lib, `--frontend=crux` E0005. `--frontend=crux` runs handshake + selftest as stage `cx.start`, then the
C++ frontend. Internal `CRUX_INTERNAL_FRONTEND_SELFTEST=threads|panic|abi-mismatch|forged-handle` drive the tests.
Tests: ctest `frontend-cx` (`tests/test_frontend_cx.py`), `frontend-diff` (version, fast), `frontend-diff-full`
(diags, 203 corpus ids, 0 diffs, 39 s Debug). Calls D-P3.21-D-P3.24.

Cost rows (Windows, 2026-11-28, host CONTENDED: Win CPU 97%, other lanes' ctest / builds; quiet rerun = ROADMAP
P3.0 carry). JSON: `benchmarks/performance/2026-11-28/p3-0-cost-windows.json` (Release cruxc vs Release cruxc0 as
baseline, 100k O0, 7 paired samples, `--clock cpu`).

| Row | Value |
|---|---:|
| `cxfront` lib cold build, Debug tree (ninja log) | 2.4 s (< 15 s: no D-P3.6 seed switch) |
| `cxfront` lib cold build, Release tree | 1.7 s |
| cruxc link, Debug / Release (cruxc0 link 0.9 / 0.8 s) | 1.9 / 0.37 s |
| exe size delta, Debug (cruxc 18 356 224 B vs cruxc0) | +32 768 B (+0.18%) |
| exe size delta, Release (cruxc 11 897 344 B vs cruxc0) | +15 360 B (+0.13%) |
| `cxfront.lib` Debug / Release | 878 492 / 823 446 B |
| noop CPU ratio `--frontend=cxx` vs cruxc0 (<= 1.02x) | 0.92x (wall 1.04x) |
| link-only CPU ratio | 0.97x (wall 1.11x) |
| one-body CPU ratio | 0.98x (wall 0.84x) |

Wall ratios swing with contention (one-body baseline wall 2.8 s vs 0.59 s CPU); CPU ratios pass. `host.cpp`
compiles in 5.0 s Debug (2.75 s Release), the largest new C++ cost.

### P3.1

Built (`p3-1`, velocity mode): `compiler/src/syntax/lex.cx` (port of C++ `lex_range` / `lex_skipping` + the
`source.cpp` literal scans, forked from fmt-cx per D-P3.9; every lexer diagnostic byte-identical, `Msg` enum ->
code / text / note) + `syntax/intern.cx` (per-file interner, keywords pre-interned as ids 1..45). SoA columns
`kinds` (u8) / `starts` / `ends` / `ids` (u32), reused across calls, no per-token allocation. ABI 2: `cxf_lex(session,
text, len, from, to, nesting_limit, skips, skip_count, out)` -> `CxfLexStatus` lexed / failed / refused / invalid,
`CxfTokens` view (D-P3.25). Bounds first: `len >= 2^32 - 1`, `from > to`, `to > len`, `skip_count > len`, null
pointers -> invalid before any read; a skip span outside `[from, to)` -> refused. Hybrid: `crux.hpp set_lex_hook`; `lex()` without trivia, `lex_skipping`,
`parse_lazy_body` go through it; cruxc `--frontend=crux` installs `tokens.cpp lex_crux` after the handshake
(moved before the entry lex), which rebuilds `std::vector<Token>` (lazy body = kind 7) or `Source::fail`s the same
diagnostic. `CRUX_INTERNAL_DUMP=tokens:<path>` dumps each lex (header names the lexer). Tests:
`frontend_diff.py --mode tokens` (ctest `frontend-diff-tokens`, 248 ids incl. 43 lex fixtures
`tests/frontend_diff/lex/`, 0 diffs), selftest `lex` (one check per bound / refusal), test_frontend_cx (hook runs,
lex-error parity, E0002 nesting, skipping + lazy via the hook).

Perf row (Release, 1 thread, gen 100k crux tree 204 files / 3.61 MB / 941 558 tokens, best of 5, single run, Win
CPU 9% at sample, not paired; selftest `lex-bench`, 0 mismatches):

| Lexer | MB/s/thread |
|---|---:|
| C++ `lex()` (vector<Token>, string per token) | 60.6 |
| Crux `cxf_lex` (SoA) | 290.9 (gate >= 250 met) |

Debug tree, 301 files (100k + stdlib + compiler + examples, 1.07 M tokens): 0 mismatches (C++ 2.7, Crux 49 MB/s).

### P3.2

Built (`p3-23`): `compiler/src/syntax/ast.cx` (node arena: kinds / spans / strings / (tag, value) pairs, schema
D-P3.30) + `syntax/grammar.cx` (~4.4k lines, port of C++ `Parser`: types, generic `<` verdicts, expressions +
precedence, statements, match / patterns, declarations, `@target` predicates via host callback
`CxfHost.predicate`, `pub(std)`, conformance statements incl. bounded heads, associated definitions, tests,
static_assert, lazy bodies) + `syntax/parse.cx` (`cxf_parse` driver). ABI: `cxf_parse(session, CxfParseInput, CxfAst)`
-> parsed / unsupported / refused / invalid; view valid until the session's next parse. Host: `ast_import.cpp`
imports the view into a C++ `Module` behind the parse hook; `unsupported` -> C++ parse (D-P3.31).
`CRUX_INTERNAL_PARSE_STATS=1|2` prints fallback counts / sites.

Bounds at the boundary (selftest `parse`, one check each): null session / input / out, `len >= 2^32`, count 0,
mode > 1, null columns, start > end, end past len, kind > 7, End missing / not last, unordered locals -> `invalid`
before any token read; nesting / expression depth past the host limits and syntax errors -> `unsupported` (never
recurse past the limit); lazy body the full parse would change -> `refused`. Importer bounds = selftest `ast`
(E9000 per Reader bound).

Results: `frontend_diff.py --mode ast` 251 runs, 0 diffs (every fallback compares too). Coverage: Crux parser
takes 1597 of 2146 module parses over the corpus (549 fall back, 43 distinct files, causes = Port queue rows).
Tests: test_frontend_cx `crux_parser` (every ported declaration form: fallback 0, same dump + diags) + selftest
`parse`; ctest `frontend-diff-ast`.

Perf row (Release, 1 thread, selftest `parse-bench`, the 162 tracked `.cx` files the Crux parser takes (0.77 MB),
best of 5, single run, CONTENDED: Win CPU 93%):

| Parser | MB/s/thread |
|---|---:|
| C++ `parse_unfinished` (tokens given) | 30.1 |
| Crux `cxf_parse` (arena, no import) | 58.4 (gate >= 100: rerun quiet, P3.2 carry) |

Carries: P3.2b = Port queue parser rows (fallback -> 0); fuzz stage `parse`; 100k / Vortex AST diff; AST RSS
<= 10x source (dropped 2026-11-28, wall-time only); quiet perf rerun incl. import cost.

### P3.2b

Built (`p3-2b`): grammar.cx ports built-in `@ns::name` annotations (registry via host predicate modes 2-4: entry
bits, choice check, reserved namespace), explicit owner args + owner bounds, statement `@target {}` condition
blocks, interpolated `$".."` + raw `$"""` (holes masked to U+0001 as C++ `decode_raw_masked`), closures
(`$closure<N>`, `new fn [move ..]`, generics adoption), `@build::embed` / `embed_text` (k_embed sites).
Coverage: fallback 564 -> 17 of 2212 corpus parses; all 17 are rejects.

- D-P3.2b.1: "fallback 0" counts valid sources. A file the C++ parser rejects (E0003 / E0007 / E0102 / E0603 /
  E0610 ..: hole errors, legacy `impl`, named fn-type params, `export C let`, over-long import, depth fixtures)
  stays a fallback by design (D-P3.31: the Crux parser bails on any error, C++ reports it).
- D-P3.2b.2: tuples (L2) stay a fallback, P3.2c: no corpus file uses them, and the AST format first needs a
  `ty_tuple` recipe plus Destructure `tuple` / `arity` / `indices` / `allow_ref` tags (C++ writer + reader +
  ast.cx), then grammar.cx types / literals / `.N` / binding + match patterns.
- Fuzz stage `parse`: `scripts/frontend_fuzz.py CRUXC --stage parse --runs N --seed S` (seeded mutation of the
  fuzz + examples seeds, both frontends, exit + diags + AST dump must match; run count, D96). Local run: 1000
  runs seed 1, 239 taken whole by the Crux parser, 0 findings.
- 100k / Vortex AST diff (gen seed 1, packages flattened, one `cruxc check` per file per side): 100k 204 files,
  0 diffs, 123 s; Vortex 1511 files (4.3 GB dumped; `main.cx` skipped, its flat-layout check alone > 300 s),
  0 diffs, 1150 s, contended (host load 13% before, 43% after).
- AST RSS (one package merged into a 1.74 MB module, parsed whole): peak 552 MB crux vs 502 MB cxx, +50 MB = ~29x
  source for the arena on top of the imported C++ AST. RSS 10x target dropped (user 2026-11-28: wall-time only gate;
  never trade speed for memory): no arena RSS work.
- Tests: test_frontend_cx `crux_parser` program grew one case per construct (fallback 0, same dump + diags).

### P3.2c

Built (`p3-2c`): L2 tuples in grammar.cx: `(A, B)` types (`ty_tuple` recipe), `$tuple` literals, `.N` / `.N.M` /
`.N.name` access (a `1.a` FloatNumber splits as C++ `second_ident`), `let` / `var` binding patterns (tuple /
struct / typed heads, nesting, `..`, per-element `var`, `: T` annotation; C++ `BindingPattern` = `bp_*` records in
`G.pats`), match sub-patterns (k_match_pattern / k_pattern_entry: `match`, `if let`, `while let`, `ok(..)` /
variant-field payload patterns), `for` patterns + `.enumerate()` (method and dotted-call forms, `for_enumerate`).
AST format: Destructure `indices` / `arity` / `tuple` / `allow_ref`, Stmt `for_enumerate`, MatchArm
`is_struct_pattern` / `pattern` / `payload_patterns`; reader bounds selftested (`pattern-kind`, `tuple-arity`,
recipe 7). Corpus: 4 valid files fall back on 06fb9518 (`:182` / `:344` / `:408` / `:411`), 0 after; 26
`tuple_err_*` files (one C++ error path each) bail to C++ on both.

- D-P3.2c.1: every C++ tuple error (`()` / 1-tuple / named element types + literals, `let _`, destructuring
  assignment, non-decimal `.N`, empty / 1-element / misplaced `..` patterns, `var` in match patterns, `var x:`,
  `var _`, `for (i, v in xs)`) is a bail (D-P3.31), proven by `diags` parity.
- D-P3.2c.2: `k_list` stays the last node kind (patterns = 34 / 35, list = 36): check/view.cx bounds kinds by
  `k_list`, so the Crux checker reads tuple-pattern units unchanged.
- D-P3.2c.3: pattern trees are never shared (reader `owned_pattern`: one fresh MatchPattern per node).
- RSS 10x target dropped (user 2026-11-28: wall-time only gate); no RSS work in P3.2c.
- Friction (fixed 57b29f71): C++ checker reported `match (bool, bool) { (true, true), (true, false), (false, _) }`
  non-exhaustive (E0310); now pattern-matrix usefulness, fixture `_` arm dropped.

### P3.3

Slice 1 built (`p3-23`, D-P3.32): `compiler/src/names/resolve.cx` (~1.3k lines, port of C++ `Loader` visit / enter /
follow / request / load / symbol over facts: program keys incl. `std#` / `<pkg>#entry`, plan dependency aliases,
`std` root rule, module + symbol imports, `pub import` re-export retries + deferral, E0101 / E0110 / E0111 / E0112 /
E0901 messages, StringView / CStr / WStr lang-item builtins, `std.atomic` fences, statics) + `Interner.find` /
`bytes_of` (`syntax/intern.cx`). ABI 4: `cxf_resolve(session, CxfResolveInput{words, bytes}, CxfResolved{dump})` ->
resolved / invalid. Host: `src/frontend_cx/resolve.cpp` (facts from `Program` + `SourcePlan`; entry flag via
`fs::equivalent`, host I/O) behind `set_resolve_hook`; `src/resolve_dump.cpp` writes `crux-resolve-1`
(CRUX_INTERNAL_DUMP=resolve:<path>) from the C++ maps or the hook. Crux diags print as `diag` lines (any = a diff:
the C++ load succeeded).

Bounds at the boundary (selftest `resolve`, one check each): format, plan flag, packages w/o plan, 0 units, units past
`unit_limit`, string past bytes, string ends unordered, local id past table, package index w/o plan,
decl kind > 6, flag > 1, inverted span, count past words left, truncated, trailing words, null session / input /
out / words -> `invalid`, nothing resolved.

Results: `frontend_diff.py --mode resolve` 252 runs, 188 program blocks, 0 diffs. Tests: test_frontend_cx
`crux_resolver` (module / symbol / re-exported / aliased / builtin imports + the `examples/packages` plan: dump ==
C++) + selftest `resolve`; ctest `frontend-diff-resolve`.

Carries (P3.3b): (2) loader walk over `CxfHost` I/O (plan, prefetch waves), (5) summary facts in / out +
`summaries` mode + security review, (6) E01xx parity on failing loads (C++ stops before the dump), `ResolutionIndex`
references (checker-made, with P3.4), perf row load + resolve <= 20 ms (100k), `incremental_fuzz.py` both frontends.

P3.3b built (`p3-3b`, D-P3.60..64): resolve.cx `run_load` / `read_load` / `lrequest` / `lload` / `forget` /
`diag_full` (~830 lines) + `cxf_load` (lib.cx, ABI 6, `CxfReply` / `CxfLoadInput`); host `LoadHost`
(crux.hpp) implemented by the C++ `Loader` (modules.cpp: `open_unit` split out of `load`, `run_walk`,
`shadow_walk`, `run_loader`), facts + query trampoline in frontend_cx/resolve.cpp (`load_facts`, `answer`,
`load_walk_hook`; host exceptions stashed, rethrown after the walk). `DumpPause` keeps the shadow's re-lex /
re-parse out of the tokens / ast dumps.

Load facts format 2: `[2, plan, P, N roots, module_root, std_root|none]`, N root strings, P packages (id, has
entry, deps (alias, pkg), source / package / entry roots), then the entry unit record (slice-1 layout).

Bounds at the boundary (selftest `load`, one check each; all -> `invalid`, nothing resolved): format != 2, plan
flag > 1, packages without plan, 0 roots, roots > `root_limit` (0x0fffffff), module / std root index past the
roots, empty / inverted root string, truncated, trailing words. Replies: word / byte count >= `reply_limit` (0xfffffffe),
null pointer with a count, status outside the op's set, unit record failing the slice-1 bounds, host error
(0xfffffffe; a host exception also returns it and is rethrown), null input. Plan cases (one valid package
first): has-entry flag > 1, dependency count past words left, empty / inverted alias, dependency package past
the packages, source / package root past the roots, entry root without has-entry. Host side (`answer`) checks exact word counts per op, report
layout (related count vs words, text ends ascending within bytes, code <= 9999), unit / span range.

Results: frontend_diff diags / tokens / ast / resolve / types 287 compared, 0 diffs (version ok); test_frontend_cx
`crux_load_walk` (missing module / symbol, E0101 related, std miss, E0112 name mismatch, cycle, private symbol,
std/ shadow E0116, `pub import`, nested miss, parse error; also `--error-limit 2`: crux stderr + exit == cxx) +
selftest `load` (fails on 2df479fb: E0005 unknown mode). Perf (Release, gen_project 100k, 5 runs, host contended
by a parallel fuzz run): Crux walk self time 4.2-15.5 ms (median 9.2 ms) <= 20 ms target; host answers ~1.4 s
(D-P3.64). incremental_fuzz `--reexport` 40 sequences: cxx + CRUX_FRONTEND=crux green.

Carries left: summaries (D-P3.62) + `summaries` mode + reader fuzz + security review -> P3.4; `ResolutionIndex`
(D-P3.63) -> P3.4; host loads reuse prefetch waves / skip re-parse (D-P3.64) -> P3.7.

### P3.4a

Slice 1 built (`p3-4a`, D-P3.33): `compiler/src/check/declare.cx` (port of `Phases::prepare` full-check budgets +
`Phases::declare`: item namespace with placeholders D227, struct / enum nominal types + traits, `@runtime::lang_item`
D780, `declare_type_generics` / `declare_generics` (module alias, builtin shadow, const params), interface params +
members, `adopt_owner_generics` (local owners + sealed view / optional owners via builtin aliases), H6.1
`local_abi_fn`, R6a.7 `c_symbol` (plain identifier, runtime prefix, cross-module duplicate + import twins, generic),
link names; C++ `enter` / `each` / `recover` incl. the error-limit escape), `compiler/src/check/view.cx` (arena view,
validated once), `compiler/src/types/table.cx` (hash-consed TypeId table: nominal + param kinds). ABI 5:
`cxf_check(session, CxfCheckInput{units, words, bytes}, CxfChecked{dump, unsupported, diag_count})`. Host:
`src/frontend_cx/check.cpp` (export + facts) behind `set_check_hook`; `src/types_dump.cpp` (`begin_types_dump` before
prepare, `end_types_dump` after declare, run_phases; full checks only).

Bounds at the boundary (selftest `check`, one check each): format, 0 units, units past `unit_limit`, units vs
facts, exported / std flag > 1, alias / builtin count past words, string past bytes, empty string, truncated,
trailing, exported unit without columns, root not a module, root past nodes, pairs past `extra`, null session /
input / out / words / units -> `invalid`. Unexported unit without columns -> checked, unsupported 1.
Host contract (not checked): `strings` holds `string_ends.back()` bytes (the host owns both).

Results: `frontend_diff.py --mode types` 255 runs, 188 program blocks, 0 diffs; units 916 checked, 647
unsupported (conformance-statement 320, owner-bounds 105, marker-override 61, qualified-member 61, c-symbols 50,
owner-args 47, associated-definition 3). Tests: test_frontend_cx `crux_checker` (every declare diagnostic family +
traits + owner generics, dump == C++, 0 unsupported) + selftest `check`; ctest `frontend-diff-types`.

Carry slice (a) built (`p3-4c`, D-P3.34): `desugar_statements` + statement-member loop, owner bounds,
`reject_explicit_owner_args`, `register_marker_overrides` (doc comment marker port), qualified members (D701 / D721 /
D726: declare under `Type.Interface<A>.member`, claim before unqualified fns, E0003 / E0413), associated definitions,
c-symbols. Facts format 2 (+ source text, symbol imports key + kind; bounds: source past bytes / inverted, symbol
count past words, key past bytes, empty key, kind > Static -> one selftest refusal each). Units 1563 checked, 1
unsupported (qualified-display: `fn Vec2.ops::Mul<f32>.mul` in std/math/linalg.cx), 0 diffs. Test: test_frontend_cx
`CARRY_FILES` (statements, owner_bounds, markers, qualified).

Carries (P3.4a): (a) rest: path qualifiers (`exact_member` across modules), spellings via aliases / imports in
`qualified_match` (punt qualified-statement / qualified-claim), foreign owner args, statement / marker display punts;
(b) Phases constants / signatures / layout_constants / layouts + composite type kinds
in `types/table.cx`; (c) c2-c4 body slices + the `types` dump's Expr type / instance_call; (d) Crux diagnostics
replacing the C++ ones (shadow today: `diag` lines in the dump).

#### Carry (c): function bodies (c2-c4, lane B)

Problem: shadow-check `Checker::body` (checker.cpp `statement` / `expression`) per fn, diff the checked trees.

- D-P3.70 dump: own block `file <path> bodies <frontend>` after `Phases::bodies` (types_dump.cpp
  `begin/end_bodies_dump`; a stopped check writes none). `crux-bodies-1`, per unit `unit <i> <module>`, per
  `module.functions` entry `  body <name>` + ` skipped` (Checker::run checked none) / ` failed` (recover caught a
  Stop) / the checked tree: `s <Stmt::Kind> <name> <type>` (children init, condition, place, expr, statements,
  body, otherwise, increment), `e <Expr::Kind> <text> <start>..<end> <type>` (args; 2 spaces a level), then the
  fn's diagnostics (`diag`; inside its span). Diagnostics in no fn (constants, static asserts) follow `  rest`.
  The Crux text rides after a `crux-bodies-1` line at the end of `c.out`; the host splits it off.
- frontend_diff (types mode): bodies sections match per unit by index and per fn by name; crux
  `body <name> unsupported <reason>` or a C++ `skipped` body takes the other side's section (counted per reason),
  the C++ `rest` section drops (counted), a crux `unit <i> unsupported` takes the whole unit. All else = diff.
- D-P3.71 tables (`compiler/src/check/body.cx`, session field `b`): one fn at a time, dense columns indexed by
  arena node id (u32; synthetic nodes at ids >= node count): expr type (u8 scalar code; c3 widens it to a
  `types/table.cx` TypeId), inserted widening Cast (target code), constant (none / int i64 / float flag), Stmt
  type + range-for annotation override, compound-assign Binary + PlaceValue (synthetic id pairs). Scopes = flat
  (name string, type, mut) arrays + frame marks; loops = a (label, broke, used) stack. No pointer graph; the
  columns keep capacity across fns and calls.
- D-P3.72 punts (the whole fn writes `unsupported <reason>`): a pre-scan of the body refuses every Expr / Stmt
  kind or tag the slice has not ported (calls, members, text, closures, for-in, match, ..) before anything checks;
  the fn itself punts for generics, owner generics, async / gen / const / closure / never fns, methods, statement
  members, annotations, target features, lazy bodies and non-scalar parameter / result types. While checking:
  a name with no local, 128-bit / half types, a constant past i64, a float constant into `as`, a float literal
  with an exponent / prefix / > 30 digits. Crux writes ` skipped` for the C++ run filter (parser poison,
  partial body, extern C, builtin, no body) and ` failed` + the one diag at the first error (C++ Stop).
- c2 = literals, numerics, operators, casts, let, assign, if, while, for, ranges (`Checker` integer / fold /
  hint / coerce / widens ported 1:1). c3 (structs, enums, match, patterns, destructure, optionals, defer) and
  c4 (fails, try, wrap, text, bytes, arrays, views, interpolation) need the declare tables (fields, variants,
  TypeIds): body.cx then reads `C` through read-only accessors (one small declare.cx hook commit).

Verification: frontend_diff every live mode 0 diffs; types-mode stats print bodies checked / unsupported per
reason; test_frontend_cx `BODY_FILES` (each ported diagnostic + a clean body, 0 unsupported, dump == C++).

Implementation notes (c2 landed, 2026-11-28):
- Corpus: 3826 of 32108 bodies equal, 0 diffs. Top punts: result-type 13610 / parameter-type 10486 (non-scalar
  sigs → c3/c4), fn-tag-113 generics 2476, expr-kind-4 calls 564, fn-tag-78 destructors 466, name 315
  (globals / consts / fns as values), annotation 131 (non-scalar `let` types), const-wide 55.
- Tags `tree_depth` / `tree_depth_hi` are parser metadata on every deep Expr: pre-scan ignores them.
- Range-`for` desugar names (`$end`..) are locals: `$` allowed in names; only `.` / `:` punt name-path.
- Crux borrow rules: no `&mut B` → `&B` reborrow at calls, and a call's args may not read `b` while `b` is
  passed mutably → every helper takes `&mut B`, reads hoisted to locals (same pattern as FRICTION(P3.2-1)).
- Not reachable through C++ order (coerce reports first): "logical operators require bool", "logical negation
  requires bool". E0106 (non-place assign) and E0815 (never fns punt) are ported but untested.
- Carry: c3 / c4 as above; constant values past i64 (u64 top half) punt instead of folding in u128.

Implementation notes (c3 part 1, `p3-2e`, 2026-11-28): 3826 → 5278 bodies equal, 0 diffs.
- D-P3.73 recorded sigs: declare.cx keeps each fn's param / result TypeIds; body.cx codes a non-scalar
  type as `t_ref` + index into its `ty_*` table (TypeId, kind, display text), so refs / pointers / structs
  flow through let / assign / return / args. Methods (`Point.keep`) and `never` fns check (E0815 ported).
- D-P3.74 punts stay per reason; new ones: call-* (callee shapes), member-*, borrow-* / deref-*.
- D-P3.75 plain calls: fn_by_name (interned name → record) per unit; arity E0102, args coerce to the
  recorded param types, `never` call ends the path. Callees with generics, async, closures, annotations,
  variadics etc. punt (call-fn-tag-N).
- D-P3.76 field paths: dotted local names expand to synthetic Name / Dereference / Member nodes (expand_name),
  plain structs of this unit only (declare `plain_fields`); E0100 unknown field, E0102 fields on scalars.
- D-P3.77 borrows / derefs / unsafe: `&` / `&mut` (E0106, E0104), `*r` place + mutability via
  through_shared (column `n_thru`), E0102 non-reference, E0830 raw deref / unsafe call outside `unsafe { }`
  (`unsafe_depth` per block). declare accessors `make_type` / `scalar_type`.
- D-P3.78 static calls `T.f(..)` of this unit resolve like plain calls; dotted calls rooted at a local punt
  (call-path-local).
- Tests: test_frontend_cx `BODY_SIG_FILES` (own project: `BODY_FILES` sits at the error cap).
- Top punts left: call-path-local 3158 (method-call paths), expr-kind-8 initializers 2968, fn-tag-113
  generics 2476, expr-kind-26 index 1930, stmt-kind-5 if-let 1744, expr-kind-16 method calls 1670,
  expr-kind-22 try 1493, expr-tag-169 module paths 1177, member-base 942, expr-tag-288 938, expr-kind-10
  null 922, annotation 857, stmt-kind-12 match 833, text-literal 784.
- Carry: c3 rest (method calls + receivers, initializers + field defaults, index, if-let / match / patterns,
  null / optionals, module-qualified calls via other units' records, generics), then c4.

Implementation notes (c3 part 2, `p3-2f`, 2026-11-28, PARTIAL): 5278 → 9683 of 32203 bodies equal, 0 diffs (9520 / 31836 on the
  rebased corpus, main fdd71698).
- D-P3.79 method calls: a dotted call rooted at a local rewrites like checker.cpp (synthetic receiver Name,
  `Struct.m` of this unit, by-value deref + coerce / auto `&` / `&mut`, E0102 / E0104, unsafe + arity in C++
  order); `.len()` on arrays / Slice / SliceMut → Length node (usize).
- D-P3.80 initializers: plain structs of this unit (named or expected type); unknown / duplicate / missing field
  errors in C++ order; a missing field with a default = synthetic Name of `$default$S$f`. Defaults other than
  bool / in-range decimal literals punt (constants phase may have poisoned them); tuple / path / generic punt.
- D-P3.81 index: array / Slice / SliceMut base derefed through refs (Temporary over a non-place base), index as
  usize, constant past fixed length E0501, raw pointer E0830, scalar base E0102. D-P3.82: Index nodes are places
  (assign, borrow). User `ops::Index`, owners, range index (tag 211) punt.
- D-P3.83 parser MethodCall nodes: receiver expression checked, method via receiver type, call tail shared;
  non-place receiver gets a Temporary before its borrow.
- D-P3.84 array literals / repeats vs expected `T[N]` (count + expected-type errors). D-P3.85 binding
  annotations resolve in the body pass (scalars, plain structs, literal-length arrays, views, refs / raw
  pointers over those), so no declare resolve side effects reach other units' dumps.
- D-P3.86 optionals: expression_value presence wrapping (Present nodes), `null` vs expected optional, `move`,
  optional returns. D-P3.87 `if let` on optional / borrowed-optional scrutinees.
- D-P3.88 results: `ok(..)` / `err(..)` rewrite to Variant `.ok` / `.err` (column `n_as`), E0102 no expected
  Result / payload count; `try` needs the enclosing fn's exact error type (E0302), wrap_return no-wrap path;
  try-wrap / try-new / non-Result punt.
- D-P3.89 enum variants: `E.v` / contextual `.v` payloadless variants (E0100 unknown, E0102 no expected enum,
  E0103 missing payload); declare accessor `plain_enum` (same unit, non-generic, non-c enum).
- D-P3.120 text literals: type = StringView lang item (`std.string.view.StringView`), in checks + hints.
- Tests: test_frontend_cx `BODY_CALL_*`, `BODY_MORE_*`, `BODY_OPT_*`, `BODY_RESULT_*` projects.
- Top punts left: member-base 3666 (generic instances; annotated structs 456; other units 426 need declare
  `n_public` + per-field public), expr-tag-169 module calls 2604, fn-tag-113 generics 2476, method-base 1814,
  expr-tag-288 1696 / 287 1476 (type args), name 1079, expr-kind-9 1035, stmt-kind-12 match 972, expr-tag-211
  range index 897, call-path-target 698, expr-kind-29 647, expr-kind-21 601, annotation 508, fn-tag-78 466.
- Carry (exact): (1) module calls `m::f(..)` (Call text `m.f`, tag 169 = 1): declare accessors to resolve the
  prefix to a unit (exact_unit with explicit unit; re-exports via exact_member), find the fn record in that
  unit, record fn visibility (not recorded today) for E0111 "function 'm.f' is private to module m", and give
  body.cx the target unit's View (at_unit pattern; FRICTION P3.4-1: fn cannot return a View) so `callable`
  runs there; messages: E0102 arity, E0100 "unknown function 'm.f'", E0110 "unknown or unimported module path
  'x'", E0830 unsafe, E0003 local root "use '.' for value members; '::' qualifies modules"; body-less targets
  (intrinsics) + builtins (`target::os`) punt. (2) member-base on annotated / other-unit structs. (3) match +
  patterns (stmt 12 / expr 21). (4) range index. (5) generics (113 / 287 / 288). Then c4.

Implementation notes (c3 part 3, `p3-2g`, 2026-11-29, PARTIAL): 9520 → 13278 of 31945 bodies equal, 0 diffs (main
  088f2f90 corpus); 34372 of 75544 on the main d31c4ada corpus after the nested-match coverage fix.
- D-P3.121 module calls `m::f(..)`: declare module-member accessors resolve the prefix (exact_unit / re-exports);
  a per-unit index pass records callable facts for every fn record (`rf_*`), so calls reach other units. C++
  order: local root E0003, unknown path E0110, unknown fn E0100, private E0111, unsafe E0830, arity E0102;
  body-less targets (intrinsics) + builtins punt.
- D-P3.122 members / methods of other units' structs and of built generic instances: field paths + `Struct.m`
  lookup in the struct's module (by-name chain over all units' records); E0111 for private type / field / method.
- D-P3.123 enum match (stmt + expr): plain enums, payload bindings (declare `ne_at` / `ne_type`, payload_type),
  borrowed scrutinees bind `&` / `&mut` fields; E0100 unknown payload field, E0101 duplicate; wildcard over plain
  payloads; arm common type starts at Type{} = void (C++ default). Non-plain payloads / omitted fields punt.
- D-P3.124 range index `xs[a..b]` / `&xs[..]` / `&mut xs[a..=b]` (tag 213 range_index): Subslice (kind 28)
  over a deref'd array place, Slice / SliceMut by expected form or access; E0102 scalar base, E0104 `&mut` of
  a frozen place, E0501 constant range past a fixed length; pointer bases punt.
- D-P3.125 instance methods (`q.put(3)` on `Pair<i32>`): method_of strips `<..>`, finds the template's method,
  binds owner params through the `self` pattern (subst over refs / optionals / pointers / arrays / results /
  other instances via bound_instance = already made instance only), as generic_call(instance) does. Generic
  bodies with a recorded signature are checked.
- D-P3.126 instance bound checks: generic_call's per-param checks have no port yet, so a call passes only when
  instance_plain has nothing to report: concrete args meeting Copy / interface bounds (request_check's tests
  run under the caller's unit), the owner template's own params in its methods, borrowing args only for `ref`,
  linear args / a linear body (own or owner params) only for `linear`; Plain / Share / Transfer / const punt
  method-instance-bound.
- Tests: test_frontend_cx `BODY_MODULE_*`, `BODY_MEMBER_*`, `BODY_MATCH_*`, `BODY_RANGE_*`, `BODY_GENERIC_*`.
- Top punts left: expr-tag-289 type args 3526, expr-tag-290 type args on type 1696, name 1392, expr-kind-9
  1098, call-path-target 1082, method-instance-bound 1011, method-receiver-3 888, expr-kind-29 786,
  match-scrutinee 643, method-sealed 577, method-receiver-9 571, call-assert 571, annotation 491, fn-tag-78
  469, call-fn-tag-113 398, expr-tag-169 388.
- Carry (exact): (1) generic_call for free generic fns (call-fn-tag-113) + explicit type args (289 on the fn,
  290 on the type `Pair<u8>.make()`): resolve written args with local_type (extend it to instances), bind
  generics in C++ order (written args, receiver, expected result, args via hint then expression + unify, E0102
  "cannot infer type parameter"), then the per-param bound loop (port it instead of instance_plain's punts:
  Copy / Plain / Share / Transfer / interfaces E0414 / E0204 / E0102 linear / E0607), subst by (name, arg)
  lists not a `self` pattern so static calls bind too; new instances need a declare make_instance accessor.
  (2) c4 body slices: fails, try-wrap, text, bytes, arrays, views, interpolation.

Implementation notes (c3 part 4, `p3-2h`, 2026-11-29, PARTIAL): 34372 → 37178 bodies equal, 0 diffs (main 8814dcce
  corpus, 75589 bodies).
- D-P3.160 generic_call for free generic fns (`id(3)`, `pick(a, 4)`, `make()` from the expected result,
  `id<u8>(7)`): index keeps generic records whose params / sig the port types (generic_fits: no const params /
  fn bounds, sig params plain or instances); bind order as C++: written args, expected result (trial unify), args
  (hint then expression + unify; bare generic call args wait for the rest), then declare::tparam_plain per param
  (instance_plain's per-param test, shared); args checked against the substituted params, call typed by the
  substituted result. E0102 "takes N type arguments, got W", "'f' is not generic; drop the type arguments",
  "cannot infer type parameter 'T' of 'f'; write it explicitly". Punts: std reflect / meta / dylib queries,
  failing bounds (generic-bound), const / unresolvable written args (generic-type-arg), parametric Result
  results, missing instances (bound_instance only), method type args, constructor type args.
- D-P3.161 Member (expr-kind 9) over non-path bases: base dereferenced (n_over), field lookup shared with path_of
  (field_of), a place iff its base is (is_place at borrow / assign / move / receiver / temporary). Owner /
  pointer bases punt member-base.
- D-P3.162 module constants: a bare non-local name naming one constant of this unit (no other item, no import),
  scalar int / bool annotation, bool or in-range decimal literal: type + constant value (so constant widening
  casts and E0501 match). Other initializers / hex / negative / other-unit constants punt `name`.
- Tests: test_frontend_cx `BODY_GENERIC_FN_*`, `BODY_MEMBER_EXPR_*`, `BODY_CONSTANT_*`.
- Top punts left: expr-tag-290 4034, call-fn-tag-10 2645, expr-tag-289 2495 (non-call type args), call-path-target
  2376 (static calls of imported types `AllocRef.heap()`, generic owners `Cell.new(..)`, builtin statics
  `char.from_u32`), expr-kind-29 2267, annotation 1997, method-receiver-3 1976, method-instance-bound 1897,
  match-scrutinee 1590, method-sealed 1557, generic-type-arg 1528, name 1307, call-assert 1252.
- Carry (exact): (1) method-instance-bound: port satisfies_bound for parameter args (each_named_parameter over
  the caller's params: same interface + written args) so bounded owner params pass in generic bodies.
  (2) call-path-target: checker.cpp find_function `qualified` for `Type.m` where Type is an imported symbol
  (target unit = the symbol's unit, member `Type.m`, E0111 private), then generic owners. (3) 290 type args on
  types (`Pair<u8>.make()`, `ArrayList<u8>.new()`). (4) c4 body slices as above.

Implementation notes (c3 part 5, `p3-2i`, 2026-11-29, PARTIAL): 37186 (of 75609, base corpus) → 40820 of 76815 bodies equal (main 85e74342 corpus), 0 diffs.
- D-P3.163 instance bounds met by scope params (checker.cpp satisfies_bound for a Parameter arg): declare
  scope_bounds_met: the arg's declared param (last same-name non-const param of the fn's pool range,
  fn_tparams + new fn_tparam_count) keeps no plain / share / transfer marks; copy needs a copy / plain mark;
  each interface bound needs a same-name param bounded by that interface (same written args when generic).
  instance_plain / tparam_plain take the scope range (owner + method params) instead of the owner param.
- D-P3.164 static calls on imported types (`AllocRef.heap()`): callee's dotted not-found path resolves the
  root as a symbol import (declare symbol_target: unit + real name), finds `Real.m` there; E0111 private
  across modules. Tparam roots, deeper paths, non-type symbols, internal / bodyless records punt.
- D-P3.165 owner params of static calls: records whose sig adopted owner params (no owner_generics tag) index
  as owner-generic (`Cell.new(null)`); written args on the type bind the owner params ("'X' takes N type
  argument(s) on its type, got W"), args on the method bind its own (0 for an owner method).
- D-P3.166 if expressions (D1107, a Match named `if`): check_if_expression: bool condition, each arm via
  match_arm_body's if-arm rules (statements before the value, value_match_block_arm E0102 / E0901 text,
  "`if` expression arms must have a common type"). void_call_value now also in match expression arms (a void
  call checks without the arms' type, leaves on a `never` fn). `if let` expressions still punt (if-expr).
  Lane C `async-generic` (D1119, D1121): D1119 "every arm .. leaves" + the new arm E0102 texts mirrored;
  arms C++ gives the `if` statement form (nested control flow / `break` before or as the arm's exit, a
  leaving `else if` value) punt `if-form` until the port carries that rewrite (debt `## if expression`).
- D-P3.167 try error wrapping: wrap_variant for this unit's error enum (a `wraps` variant over the operand's
  error), else E0302; a two-step wrap (E0305) punts try-wrap-step. A match / if against an expected optional
  skips the Present (C++ excludes Match), so arms check against the optional.
- Shared declare.cx edits (lane A file): Sig fn_tp_n + fn_tparam_count, scope_bounds_met, symbol_target,
  instance_plain / tparam_plain signatures.
- Tests: test_frontend_cx `BODY_SCOPE_BOUND_*`, `BODY_STATIC_*`, `BODY_ON_TYPE_*`, `BODY_IF_EXPR_*`,
  `BODY_TRY_WRAP_*` (each fails on its base binary).
- Carry (exact): (1) index operator (index-base ~636: `self[i]` on ArrayList etc.): checker.cpp
  index_operator rewrites Index → Dereference(MethodCall index) (+ index_mut on mutable use); the dump shows the
  rewritten tree, so the port must emit it. (2) interpolation (expr-tag-141): concatenate_text folds constant
  holes into one text literal (dump kind changes) + interpolation_handler lowering; no float holes on main yet.
  (3) result-type (69, std.dylib.reload sig results unresolved). (4) `if let` expressions; return-wrap
  (wrap_return). (5) big non-c4 punts: expr-tag-289, call-fn-tag-10 annotations, expr-kind-29 (RawAddress),
  method-receiver-3, match-scrutinee, method-sealed.

Implementation notes (c3 part 6, `p3-2j`, 2026-11-29, PARTIAL): 41253 (index op) → 41644 of 76828 bodies equal (41807 of 77165 on the rebased main corpus), 0 diffs.
- D-P3.168 user index operator (checker.cpp index_operator / mutable_index): `a[i]` on a struct conforming to
  ops::Index becomes `*a.index(i)` (synthetic call, Index node shows as Dereference); a write / `&mut` /
  `&mut self` use flips it to `index_mut` (E0104 "... implements ops::Index but not ops::IndexMut"). Odd
  conformances (non-std path, args, statement form), instances, real `&mut` borrows punt. index-base 665 → 0.
- D-P3.169 constant text folding (concatenate_text): `+` on text and `$"..."` fold into one StringView
  literal (node shows as Integer with the joined text, fx_* side table); runtime holes E0901, runtime `+`
  operands E0102. Format / alignment holes (link_name) still punt; handler lowering not ported (expr-tag-141).
- D-P3.170 RawAddress (`&raw p` / `&raw mut p`): `const T*` / `T*` of a place, E0836 non-place, E0104
  immutable `&raw mut`; a `*ptr` the operand projects through checks as the pointee with no E0830.
- Shared declare.cx edits: none.
- Tests: test_frontend_cx `BODY_INDEX_OP_*`, `BODY_INTERP_*`, `BODY_RAW_*` (each fails on its base binary).
- Carry (exact): (1) result-type 75: declare-side (std.dylib.reload sigs, json typed owner extensions on
  imported generics) + SIMD scalars (`f32x2`, Vec*.to_simd) — not a body fix. (2) `if let` expressions
  (if-expr, 1 body) + return-wrap (wrap_return, 1 body; needs synthetic `ok(try r)` text). (3) call-fn-tag-10
  (3180) = calls of `@runtime::builtin` std::memory fns: port checker.cpp memory_intrinsic (raw_allocation,
  forget, copy / set_bytes, uninit_value, layout_query size_of / align_of needs layouts); result kind
  PointerMethod (30), text = the bare name. (4) expr-tag-289 (3357) = type args on initializers / generic
  static calls in generic owner bodies (`Cell<T> { .. }`, `InteriorMut<T>.new(..)`): needs generic instance
  types in bodies. (5) annotation (2793): binding annotations local_type cannot resolve (named / generic types).

Implementation notes (c3 part 7, `p3-2k`, 2026-11-29): 41807 → 47985 of 77185 bodies equal, 0 diffs (types),
0 new borrow diffs (47864 of 76951 on the rebased main corpus, `d3f39dd1`).
- D-P3.171 memory intrinsics (memory_intrinsic): `@runtime::builtin` std::memory calls show as PointerMethod
  (30) with the bare name; size_of / align_of of a layout-free type, forget, copy / set_bytes, uninit_value,
  raw allocation. Layout queries needing struct layouts punt memory-layout; `T.from_le_bytes` on an integer
  root punts int-static. call-fn-tag-10 3213 → 64.
- D-P3.172 generic instance initializers (`KeyValue<u32, u64> { .. }`): type args resolve via type_arg →
  declare::template_instance (already made instances only); missing field = E0103 (no defaults on generic
  structs). expr-tag-289 3392 → 287 (rest: method calls with type args, names).
- D-P3.173 C scalar binding types (`let n: c_int`): local_type resolves declare::c_scalar; the binding sets
  `spelled` and any diagnostic punts spelled-type, since C++ prints `c_int (= i32)` and the port tracks no
  spellings.
- D-P3.174 Result matches: check_match over a Result scrutinee runs the enumeration order over the synthetic
  ok / err shape (E0311, positional E0102, payload count, duplicates, E0310 witness `ok(_)` / `ok()` /
  `err(_)` / `_`). D-P3.175: named payload bindings check for any type (charge_value_results only spends a
  budget); `_` / omitted / catch-all need plain_value (non-linear own-unit plain struct / enum).
  match-scrutinee 2173 → 1, match-payload 1866 → 21.
- D-P3.176 aliases + generic instance types in annotations: resolved non-generic unit aliases (spelled) and
  own-unit made instances (`Slot<u8>`). annotation 2798 → 197.
- Shared declare.cx edits (lane A note): template_instance (struct or enum, made_instance split from
  bound_instance), c_scalar pub + c_target, nominal_linear, unit_alias.
- Tests: test_frontend_cx `BODY_MEMORY_*`, `BODY_INSTANCE_*`, `BODY_C_SCALAR_*`, `BODY_RESULT_MATCH_*`,
  `BODY_ALIAS_INSTANCE_*` (each fails on its base binary).
- Carry (exact): (1) result-type 28: declare-side sigs + SIMD scalars; opaque wide codes only moved punts.
  (2) if-expr 1 + return-wrap 1. (3) generic-type-arg 1149: imported generic instances (KeyValue, Uninit,
  InteriorMut from std), imported / unresolved aliases (HeaderPtr, BytePtr, SlotPtr, WordPtr), pointer
  compose form 8; body-only instances need declare to make them. (4) memory-layout 374 / memory-size 28 /
  memory-intrinsic 28 / memory-forget 3 / int-static 6. (5) method-type-args 122 + expr-tag-289 287.
  (6) spelled-type: diagnostics naming aliases / C scalars need spelling tracking.

Implementation notes (c3 part 8, `p3-2l`, 2026-11-29): 47864 → 51104 of 77031 bodies equal (rebased main
corpus), 0 new diffs in types / borrow / diags / tokens / ast / resolve.
- D-P3.200 written body types (annotations, call type args) the local table cannot name go through
  declare::body_type = declare's resolve_type in the body's unit + type-parameter scope: imported generic
  instances, plain / generic aliases, C scalars, body-only instances. A resolution that would add a
  diagnostic, punt or queue a new instance request rolls back and the body keeps punting (dumped instance
  list stays C++'s). generic-type-arg 1139 → 0, annotation 196 → 3.
- D-P3.201 size_of / align_of / transmute sizes via declare::layout, a port of laid_out (ir_shape +
  named_body over IrTypes alloc_size / alignment): scalars, pointers, refs, slices, fat refs, optionals,
  results, fixed arrays, plain / built-instance structs + enums ({i32, {payload}...}; fields pass records
  ne_vat / ne_vn). SIMD, odd-width ints, tuples, c / distinct / annotated / opaque records, parametric
  instances punt. memory-layout 370 → 0, memory-size 28 → 0.
- D-P3.202 built-in pointer methods (pointer_method / pointer_method_type): add / sub / offset,
  wrapping_*, diff, addr, with_addr, expose_provenance, cast<U> / cast_mut / cast_const, read* / write*,
  drop_in_place on `T*` / `const T*` receivers (local, path, call result) → PointerMethod (30); unsafe,
  const-write, type-arg, arity, void-pointee rules, then the result type; hint() answers the same;
  cast<U> resolves U as a pointee (body_type `pointee` flag: `void`, `c opaque`). c opaque access (E0607)
  and borrow-holding pointee reads (D665) print display_type → punt. method-receiver-9 1429 → 0,
  method-receiver-10 209 → 0, method-pointer 1031 → 0, method-type-args 122 → 4.
- D-P3.203 memory::forget of a record checks when declare::forget_clear proves no linear value inside
  (element / error chains, fields, instance bound fields, `linear` param args recursively) → neither
  holds_linear nor contains_released_linear fires; else punt. memory-forget 3 (194 once bodies reached
  further) → 0. D-P3.204 memory::c_zeroed<T> of a record via declare::zero_valid (zero_valid_failure's
  accepting paths: numbers, bool / char, sized arrays, `T*?`, c enums, destructor-free concrete structs /
  c unions with zero-valid fields); E0832 reasons name display_type → punt.
- D-P3.205 spelled bodies (`c_int` / alias bindings) punt spelled-type only when the failing message
  prints a type (say_scalar / say_ref / record-name loops set `typed`); type-free diagnostics check.
- Shared declare.cx edits (lane A note): body_type (+ pointee flag), layout, nominal_opaque,
  type_stores_borrow, forget_clear, zero_valid; fields pass ne_vat / ne_vn.
- Tests: test_frontend_cx `BODY_WRITTEN_TYPE_*`, `BODY_LAYOUT_*`, `BODY_POINTER_METHOD_*`,
  `BODY_FORGET_ZEROED_*`, `BODY_SPELLED_*` (each fails on its base binary).
- Carry (exact): (1) result-type 28: std json `ArrayList<T: Decode>` / `Option<T: Decode>` extension
  sigs (Self of an imported / builtin generic owner); needs a std-unit body test. (2) if-expr 1 (`if let`
  expression, D1107) + return-wrap 1. (3) memory-intrinsic 28 + int-static 6 (`T.from_le_bytes` text
  rewrite + int methods). (4) method-type-args 4 + expr-tag-289. (5) deref-pointer 681, coerce-type 126
  (`u8*` → `const u8*`). (6) spelled-type diagnostics that print a type need spelling tracking.

Implementation notes (c3 part 9, `p3-2m`, 2026-11-29): 51104 → 54750 of 78977 bodies equal (rebased main
corpus), 0 new diffs in types / borrow / diags / tokens / ast / resolve.
- D-P3.206 `*p` of a raw pointer (place_ops / raw_root / const_pointer_root): E0830 outside unsafe, E0104
  writes through a `const T*` root, D667 place-operand rule for raw-rooted reads whose type stores a borrow
  (punt deref-borrow); `&raw *p`. deref-pointer 681 → 0 (deref-owner 52 = owner-typed places, new).
- D-P3.207 coerce `T*` → `const T*` (one level); E0102 mismatch prints both types via
  declare::display_text + numeric / optional advice. Closures, interfaces (coerce-interface 96), slice
  reborrows, generic sides (coerce-generic 1) punt. Binary operator over user / pointer operands punts
  operand-type (500, new) instead of coercing to the hint. coerce-type 126 → 0.
- D-P3.208 memory::zeroed / read_from / bytes_of / bytes_of_mut over scalars + arrays (records punt
  memory-plain); a `@runtime::builtin` call as hint yields its written type arg (builtin_hint).
- D-P3.209 std::reflect layout_id<T> / reflect_kind<T> / reflect_descriptor<T> over a type param →
  PointerMethod (reflect_builtin); concrete reflect_descriptor punts reflect-descriptor. memory-intrinsic
  28 → 0. std.reflect sig dump still differs → fixture compares bodies blocks only (std_body_project).
- D-P3.210 assert(cond) / assert(cond, "msg") = checker.cpp assertion: shape E0102, cond vs bool,
  PointerMethod "assert" (dump keeps cond only); a user fn named assert punts call-assert. 2069 → 0.
- Spelled-type punts: 0 left in census (item 4 nothing to do).
- Tests: test_frontend_cx `BODY_DEREF_*`, `BODY_BYTE_VIEW_*`, `BODY_REFLECT_*` (std_body_project),
  `BODY_ASSERT_*` (each fails on base binary). No C++ touched; declare.cx: display_text only.
- Carry (exact): (1) result-type 28: std.json.typed `array_list::ArrayList<T: Decode> impl Decode;` /
  `Option<T: Decode> impl Decode;` → declare statements() E0102 bounded head (port lacks C++
  may_be_foreign_or_opt); past that statement_member → adopt_owner_generics(member) E0419 (port takes owner
  params from local structs only; C++ uses statement_records[..].statement_generics, Self = rec.target);
  sig_body punts sig-member-owner. = declare signature port, not a small edit. (2) int-static 6: C++
  int_method rewrites text to "int.op" + folds. (3) method-type-args 4. (4) if-expr 1 (`if let` expr via
  check_match general path; rebase on main f29ea8d67 if-expr rules). (5) return-wrap 1 (error-enum wrap
  through `ok(try r)`). (6) big buckets (pre-rebase census): name 3279, call-path-target 2232, method-sealed 2168,
  method-receiver-3 2116, method-receiver-11 1503, fn-tag-79 1126, expr-tag-170 987, method-target 899.

### P3.4b

Slice 1 built (`p3-4b`, D-P3.35): c5 template bounds = D478 `resolve_bounds` over struct / enum / alias
generics (Plain / Copy / Share / Transfer / `ref` traits, duplicate / default / Fn-signature / Linear / plain+linear /
unknown / missing-args / too-many-args / private refusals, error-limit recover) + cross-module `exact_unit` /
`exact_member` / `imported_interface`. Facts format 3 (new words bounded: alias target, symbol unit / kind / real name /
flags, logical name, path count / span / unit -> one selftest refusal each). Units 1563 checked, 1 unsupported
(qualified-display, unchanged), 0 bound punts on the corpus, 0 diffs (tokens / ast / resolve / types). Test:
test_frontend_cx `BOUNDS_FILES` (two modules, every refusal + local / imported / dotted bounds).

Slice 2 built (`p3-4b2`, D-P3.36): `display_name` for dotted paths (bound-display punt gone: unknown / private /
arg-count / duplicate refusals show `util::X`; qualified-display gone: `fn Vec2.ops::Mul<f32>.mul` declares
as `Vec2.ops::Mul<f32>.mul`, E0003 shows a qualifier with args), index pass (D-P3.36), scalar bound args
(`T: ops::Mul<f32>`: each arg checked in order, builtin scalar = canonical type). Units 1564 checked, 0
unsupported, 0 diffs (tokens / ast / resolve / types / full). Test: test_frontend_cx `BOUNDS_DISPLAY_FILES`
(every dotted refusal + private + too-many-args + qualified member through a module path + scalar args).

Carries (P3.4b): `bound-args` for a non-scalar written arg (needs resolve_type); `bound-foreign` (home
unit unexported / punted: its poison flags are unknown; 0 on the corpus); a leading `p_..` identity in a
displayed path; rest of c5 (fn bounds, conformances, instance requests), c6, c7. All of c5-rest / c6 / c7
run after `Phases::constants` inside `Phases::signatures` / bodies, interleaved with resolve_type and
constant evaluation, so they wait for P3.4a carry (b) (resolve_type, composite type kinds, constants,
signatures) and (c) (expression checking for const items): plan that port first (planner), then
fn bounds ride the signatures slice. Update (s3): resolve_type core landed in the fields pass; carry
left = plan s4-s8 below + the s3 tail reasons (type args, foreign / punted home units, field
annotations, named array lengths, C layouts, fn / tuple / SIMD / lang / alias / projection types).

Plan (`p3-4bc`, order = C++ `Phases::signatures` order; each slice its own commit + dump facts):
- s3 (D-P3.37) fields point: `crux-types-3` writes at the end of the signatures unit loop; per unit
  `fields <struct|enum> <name> <poisoned>` + `field <name> <type name>` + that loop's diags. resolve_type
  core (scalars, void, never, params, local / imported / dotted nominals, privacy, poison, E0100 family,
  `?` / `&` / `&mut` / `own` / `*` / `const *`, slices, literal-length arrays, results) + composite
  kinds in `types/table.cx`; struct / enum field checks. Rest = tail punt `unsupported-tail <reason>`
  (harness compares the prefix): aliases, type args, fn types, tuples, lang items, C scalars, SIMD,
  projections, named lengths, C layout, directive constants, target conditions.
- s4 fn signatures (params / result / `from`) + fn bounds (resolve_bounds function_bounds) +
  interface requirement types + globals: `sig` lines.
- s5 aliases (resolve_alias) + instances (instantiate_type names, deferred bound checks) + tuples.
- s6 constants: const-item expression subset (c2 literals / arithmetic folding) -> named lengths.
- s7 conformances: check_statements / check_conformances / instance requests (c5 rest).
- s8 c6 (closures / fn pointers / dyn) then c7 (const fn / reflect / embed / statics).

s3 built (D-P3.37): field loops over the resolve_type core. Units 1564 checked, 0 unsupported, 901 with
full fields, 663 tail (type-args 456, type-foreign 132, fields-annotation 33, array-length 21,
fields-c-layout 12, type-form 6, variant / c-scalar / projection 1 each); 0 diffs (types / diags /
resolve / full). Test: test_frontend_cx `FIELDS_FILES` (clean struct of every covered form, ref struct +
borrow rules, void, unknown / private / generic-without-args / bad path / opaque value / string length,
enum variant rules, ref enum). Next: s5 type args first (biggest tail), then s4.

s5 built (D-P3.38): instantiate_type / make_instance / resolve_alias port. Units 1564 checked, 1344
full, 220 tail (instance-bounds 95, type-lang 39, fields-annotation 33, array-length 21,
fields-c-layout 12, type-form 6, type-fn 5, type-foreign 5, fields-variant 2, c-scalar / projection 1
each); 0 diffs. Also fixed a P0004 ICE in reference_interface (u64 -> u32 cast unmasked). Test:
test_frontend_cx `INSTANCE_FILES` (struct / enum / recursive instances, generic + plain + cross-module
aliases, arity, const / void args, non-generic args, bare generic alias, private template / alias,
opaque alias). Carry: instance-bounds (satisfies_bound + markers), type-lang (StringView etc.), tuples
(rebase on P3.2c), display-based E0204 / linear E0102 (punt instance-borrow / instance-linear),
const args (punt). Tuples landed after the P3.2c rebase: make_tuple port, a tuple = templateless instance
(`tuple_nom`); corpus 1610 checked, 222 tail (instance-bounds 97), 0 diffs. Next: s5 carry, then s4.

s5 carry built (p3-4b6): satisfies_bound for param args (template frames map to pool params `sc_tp`;
bounds pass keeps per pool param Copy / Plain / Share / Transfer marks + written interface bounds with
scalar args -> E0102 / E0832 / E0863 / E0414 + C++ "has no `U: X` bound" text); lang types
(StringView / CStr / WStr via builtin imports + ty_nom); resolution.cpp display port (`display_type`)
-> E0204 instance-borrow + E0102 instance-linear messages. Corpus 1610 checked, 86 tail
(fields-annotation 33, array-length 21, fields-c-layout 12, type-form 6, type-fn 5, type-foreign 5,
fields-variant 2, c-scalar 1, projection 1), 0 diffs; instance-bounds 97 -> 0, type-lang 39 -> 0.
Tests: test_frontend_cx `INSTANCE_BOUND_FILES`, `LANG_FILES` (fail on db4c4c56). Still punting (0 in
corpus): concrete args of bounded templates (`instance-bounds`, needs conformances = s7), non-scalar
interface bound args, linear_of 2 (`instance-linear`), display failure (`type-display`). Carry: const
type args (fold_length_value, rides s6), s4 fn signatures + fn bounds + globals, s6 const items + named
lengths (array-length), fields-annotation (`@layout::align` etc., all std.sys.windows: port layout
annotation checks), s7 conformances / instance requests, s8 c6 + c7, `p_` path display, bound-foreign.

s4 built (p3-4b7, D-P3.39): `sigs_run` ports the Phases::signatures fn loop: TypeParameters +
resolve_bounds (owner generics lead, D476), params (E0102 void, E0902 ref-struct ref), result (`never`,
E0902), method owner / receiver / field clash (E0111 / E0101 / E0102), returned-borrow rules (`from`
lists, R4-14; E0204 set), interface requirement types (Self.N E0102, Self arrays E0901, `from`, ref-type
lending), C-ABI part check (fixed-width numbers, raw pointers, native bool / char E0609). Corpus 1610
checked, 838 tail units, 0 diffs (all 5 modes). Fields tails as before (array-length 21,
fields-annotation 33, fields-c-layout 12, fields-variant 2, type-fn 5, type-foreign 7, type-form 7,
type-projection 2); sig tails new: sig-destructor 118, sig-mutable-borrow 110, sig-owner-bounds 103,
sig-member 101 (conformance statement / qualifier methods), type-c-scalar 81 (C scalar params), sig-target
66, sig-sealed 57, sig-arena 53, bound-foreign 48, sig-fn-bound 5, sig-c-abi 4 (records / nullable / fn
pointers / non-C abi), type-dyn 2, sig-owner-generics 1. Test: `SIGS_FILES` (fails on main 18f973b5:
no `sig` lines). Carry (in order): sig-owner-bounds (merge_owner_bounds, checker.cpp:20060),
sig-destructor, sig-member (statement_method_type / statement_structure, needs statement targets),
sig-sealed (sealed std owners), sig-mutable-borrow (contains_mutable_borrow on params / instances),
type-c-scalar, sig-target, sig-arena, globals (static_signature / c_storage), then s6 const items +
named lengths, fields-annotation, s7, s8, `p_` display, bound-foreign.

s4 carry built (p3-4b8, D-P3.40): owner bounds (a fitting re-spell merges its bounds + `linear` into
the adopted params), destructors (E0111 / E0102 / E0609, method rules skipped), mutable_borrows read as
C++ does before Phases::traits (struct / enum instances unsettled = false, tuples settled from their
elements; a parametric tuple punts), sealed built-in owners (`fn Slice.m` / `fn Option.m` adopt a plain
`T`, `Self` = `&T[]` / `&mut T[]` / `T?` / the scalar; E0415 outside shipped std, E0102 / E0101, receiver
read stripped), the arena carriers (sealed_carrier + fresh_loan / carried_view), target-gated fns
(target.cpp drops inactive ones first; the punt guarded nothing), target C scalars. D-P3.40: facts
format 4 appends one target word (1 = LLP64 `long`, 2 = unsigned plain `char`, 4 = has a target;
bounded at 7, selftest refusal case) so `c_int` etc. map as target.cpp c_scalar_type. A `fn T.m` whose
target (first or last dot) has a statement `T impl I;` is a statement member there (sig-member, over-
approximate by written name). Corpus 1611 checked, 838 -> 396 tail units, 0 diffs. Tails now:
sig-member 186, sig-fn-bound 63, bound-foreign 48, fields-annotation 33, array-length 21,
fields-c-layout 13, type-foreign 7, type-form 7, type-fn 6, sig-c-abi 4, fields-variant 2, type-dyn 2,
type-projection 2, sig-async 1, sig-from-field 1. Tests: `DESTRUCTOR_FILES`, `MUTABLE_FILES`,
`SEALED_FILES`, `ARENA_FILES` (std_want), `TARGET_FILES`, `C_SCALAR_FILES`, owner_bounds carry sample
(each fails on 88af8964). Carry (in order): sig-member (statement_method_type / statement_structure),
sig-fn-bound (closure bounds), globals, then s6 const items + named lengths, fields-annotation, s7, s8,
`p_` display, bound-foreign.

s4 sig-member built (p3-4b9): statement targets resolve per unit before its fns (conformance_target:
a generic template of this unit punts sig-member-local, of another E0901); statement members adopt
`Self` = the written target, then statement_method_type (scalar / enum targets share one per-unit
table, E0416 "another conformance"; other non-struct targets poison quietly) or statement_structure
(another module's struct named `m.S`: a global interface_methods table + that module's `S.m` fns +
its fields clash E0416; any unit whose statements never reached fields makes it unknown =
sig-member-struct, as do this-module and qualified struct members); qualified members (`fn T.I.m`) skip
the sealed owner and the dup check, an unclaimed local one is E0413. `from p.field` (R4b b7): each name
a ref struct field (E0204), a borrowed one, exclusive for `&mut`. Corpus 1611 checked, 396 -> 195 tail
units, 0 diffs. Tails now: sig-fn-bound 63, sig-member-struct 33, fields-annotation 33, array-length 21,
fields-c-layout 13, type-foreign 7, type-form 7, type-fn 6, sig-c-abi 4, fields-variant 2, type-dyn 2,
type-projection 2, sig-async 1, bound-foreign 1. Tests: `MEMBER_FILES`, `QUALIFIED_FILES`; the
statements / qualified carry samples and bounds-display lose their sig-member allowance (each fails on
86511f97). Carry (in order): sig-member-struct (interface_methods across tailed units), sig-fn-bound,
globals, then s6 const items + named lengths, fields-annotation, s7, s8, `p_` display, bound-foreign.

s4 closure bounds built (p3-4b9): `parameter_bounds(.., fn_bounds)` ports the C++ Fn-bound path for
sealed and sig generics (template bounds keep refusing them); a `Fn` param's traits follow D766
(closure => ref traits unless `Transfer`), `closure_ref` sets the scope ref bit for method own
generics. Only an owner (`i < owners`) Fn bound still punts sig-fn-bound. Corpus 195 -> 104 tail
units, 0 diffs; sig-fn-bound 63 -> 0, sig-member-struct 33 -> 5 (fewer tailed units), bound-foreign
1 -> 0. Tails now: fields-annotation 33, array-length 21, fields-c-layout 13, type-foreign 7, type-form 7,
type-fn 6, sig-member-struct 5, sig-c-abi 4, type-projection 3, fields-variant 2, type-dyn 2, sig-async 1.
Test: `CLOSURE_FILES` (fails on 86511f97). The fmt-cx harness now reads sources + oracle tables via
`@build::embed` .bin files (declare.cx passed the 1 MiB one-value cap). Globals (`storage` dump lines
+ E0207 / E0204 statics, extern C global name / runtime / duplicate / c_storage_fits) not started on
the Crux side: needs link_symbol / c_symbol_name ports; D-P3.41 still free. Carry (in order):
globals, sig-member-struct 5, owner Fn bounds, Self-mentioning arrays in interfaces (`Slice<Self.Item>`,
`Self.X[N]`: C++ accepts them since fric-assoc, declare.cx still refuses every one), then s6 const items
+ named lengths, fields-annotation, s7, s8 c6 + c7, `p_` display.

p3-4b10 built (slices, one commit each): globals (`storage` dump lines after `sig`; c_storage name /
runtime / duplicate / C storage types / dllimport, static_signature E0207 / E0204, bind E0101; a tailed
unit still claims its extern globals' C symbols; checker.cpp end_signatures_unit moved after the
globals loop), s6 named lengths (fold_length: names, unary -, + - * / with E0501 / E0102 / E0100),
directives (struct / field annotations; bitfields = check_bitfield port E0801 / E0901 / E0842; only a
named directive constant punts, since fold_directive_constants diags never reach the dump), c layout
(nominal `n_c` column; c_compatible + E0609 field / empty-union msgs, E0207 ref struct), nullable
pointers in C sigs (`(T*)?` / `(const T*)?`), Self-mentioning interface arrays (spells_bare_self port:
only bare `Self[..]` refuses). Corpus 104 -> 97 tail units, 0 diffs in 5 modes; array-length 21 -> 0,
fields-annotation 33 -> 0, fields-c-layout 13 -> 3, sig-c-abi 4 -> 0; type-form 7 -> 63 (std.sys.windows
now reaches its fn pointer types, e.g. `ThreadStart = extern C fn(void*): u32`). Tests: `LENGTH_FILES`,
`DIRECTIVE_FILES`, `C_LAYOUT_FILES`, SIGS_FILES `c_null` / `Items` / `Zero` (each fails on 2df479fb).
No D-calls (D-P3.41 free), no friction. Carry (in order): type-form fn pointer types 63, sig-member-struct
5 (im_unknown from earlier tailed units), sig-c-record 4 (c records by value: aggregate rule needs more
target-word bits + selftest bound), fields-c-layout 3 (distinct / generic c / gpu), owner Fn bounds
(0 corpus hits), named directive constants, then s7 conformances / instance requests, s8 c6 + c7,
`p_` display.

p3-4b11 built (slices, one commit each; D-P3.41): fn pointer types (own k_fn kind named by the whole
signature, R6a.7 C parts), interface referents + closure types (k_dyn: `&I`, `&Fn(..)`, `own FnOnce(..)`;
E0111 / E0901 / `&FnOnce` refusal), distinct + generic c struct fields (repr chain, generic c union /
directive / bit-field E0609), facts format 5 target arch bits, C records + distincts by value in C sigs
(c_record_part: tuple / native E0609, zero-size E0609, SysV Simd / f16 parts), associated type
projections (`T.Name`, `Self.X` in requirements, E0100), wraps variants (E0304 / E0305), async fn sigs,
Simd types (`TxN` simd_alias + `Simd<T, N>` with E0850). Corpus 1611 checked, 97 -> 0 tail units, 0 diffs.
Tests: `FN_POINTER_FILES`, `DYN_FILES`, `DISTINCT_FILES`, `C_RECORD_FILES`, `PROJECTION_FILES`, `WRAPS_FILES`,
`ASYNC_FILES`, `SIMD_FILES` (each fails on e6f3198e). Still punting with 0 corpus hits: sig-c-target
(non-x86_64 / aarch64 records, SysV holds), std.ops `Output` projections, typed-interface projections,
type-const-arg, non-scalar bound args, owner Fn bounds, named directive constants, Simd in c storage /
impl targets / C sigs, `p_` display (needs the host's package spellings in the facts). Carry (in order):
s7 conformances (check_statements / check_conformances / instance requests: new dump facts), s8 c6 + c7,
`p_` display, then the 0-hit punts above.

s7 design (p3-4b12, D-P3.42). New dump facts: types_dump.cpp end_conformances_unit (checker.cpp, after
check_conformances): per unit with any, `  conform statement <p>` per statement record, `  conform list
<p>` per list conformance, `  assoc <p>` per module-scope associated definition, then those checks' diags.
declare.cx conform_run (end of sigs_run) ports check_conformances for list conformances first (slice
s7a): loop 1 = resolve_interface error order (E0102 form / unknown / count / value args, E0832 Plain,
E0111 private, Poisoned), check_conformance_safety (E0422 / E0102, continues), conformance_target
(owner's resolve), local E0418; loop 3 per requirement = candidate `fn T.m` (first by name, no
receiver_path / statement) -> E0412 missing, Poisoned, E0413 operator `fails`, signature_matches, E0416
cross-entry, E0413 mismatch, E0417 pub. Requirement types re-resolve in the interface's home unit
(at_unit job_requirements) with `Self` = the target (in_sig + self_type), so compare = TypeId equality
(structural, as requirement_matches over Self / tuples / arrays / compose); borrow sources from written +
resolved parts as sig_interface computes them. Persisted: per unit its conformances' declare poison
(record_unit), each fn's checked signature (sigs_run), per interface `unsafe` + const count. Claims: the
program-wide E0418 can only collide with a statement of an earlier unit (a list target is in its own
module), so a list target whose name matches such a statement's last name punts `conform-claim`. Punts:
statements, associated definitions, qualified members, conditional / generic owners, interface args /
associated types / consts, owner bounds, units not checked here, a requirement whose re-resolve emits a
diagnostic.

p3-4b12 built s7a (list conformances; test `list-conformances`): corpus 852 -> 489 tail units, 0 diffs.

s7b (test `statement-conformances`): conform_statements = check_statements over the unit's statement
records. conform_owners ports desugar_statements' owners_of (each `fn T.m`: the records of T whose
written interface requires m, else T's first) and the definitions' owner (below). Per record:
conform_interface (shared with loop 1) + safety, E0901 kind, E0415 coherence, E0111 primitive alias /
foreign module path / local alias or qualified path, E0418 against the unit's `declared` (dc_*, list
entries join it after), conform_claim, then its methods (E0413 not a requirement / operator `fails` /
mismatch, E0417) and E0412 missing method. Claims (cl_*) are program-wide; an earlier unit whose
claims are unknown (tailed before its conformances) punts conform-claim when it is in the root
module or in the interface's / type's module. Corpus 489 -> 421 tail units, 0 diffs.

s7c (test `assoc-definitions`): `type T.Name = X;`. conform_owners hands each to a record (qualified:
the last record of T naming that interface; else the first whose interface declares Name, else T's
first; a failed statement's target poisons it). A record's definitions: E0413 not declared, then
assoc_type = resolve X (empty scope), E0101 duplicate, E0204 associated_capability_fails; then E0412
per missing one. List definitions (after loop 1, `assoc <p>` lines): the one entry of T declaring Name
(none: Poisoned behind an entry whose interface failed, else E0413; two: E0416), assoc_type into the
entry's types (kept when E0204 refuses it, as the C++ emplace); a poisoned one silences loop 3's E0412
missing associated type. While requirements re-resolve (am_on) `Self.Name` = the conformance's type.
Punts: conform-assoc-qualified, conform-assoc-index (std::ops Index + IndexMut share one Output),
conform-assoc-bound (check_associated_bounds runs later), conform-assoc-ref (`ref type` lending
rules), conform-assoc-self (a requirement naming a type the conformance lacks: C++ E0102 at match
time). Corpus 421 -> 418 tail units, 0 diffs.

Tails left: conform-generic 206, conform-qualified 122, conform-args 72, conform-claim 17 (std.io.error:
std.fmt tails first), conform-assoc-ref 1. Carry (in order): s7d generic owners (template_scope +
conformance_target's parametric `T<P..>`, conformance_key = template name, D476 owner generics in
signature_matches), qualified members (IS1 A6), interface args, then the claim punt drops with them;
consts (check_associated_consts, conform-consts), the s7c punts; instance requests; then s8 c6 + c7,
`p_` display, the 0-hit punts above. Shrink test_frontend_cx S7_TAILS as each lands (now
conform-conditional + conform-qualified).

s7d built (p3-4b12, D-P3.43 / D-P3.44; one commit each): generic owners (template_scope +
parametric target, conformance_key), qualified members (`qualified` map, entry lookup first, E0413
unused in map order; other homes / arg lists punt conform-qualified-order), interface args
(resolve_interface with defaults via job_default, E0102 counts, claims / E0418 by args), associated
consts (D-P3.43), qualified + Index/IndexMut-shared associated definitions, lazy `Self.Name`
(D-P3.44), conditional conformances (list form of the owner, register_conditions E0901, E0419
bounded_requirement_fails), instance interface args. Corpus 1612 checked, 418 -> 0 tail units, 0
diffs; S7_TAILS empty. Tests: `interface-arguments`, `qualified-list-members`, `associated-consts`,
`qualified-associated-types`, `conditional-conformances`, `instance-interface-argument`,
`index-pair-output`. 0-hit punts left: conform-consts (foreign / multi-unit), conform-assoc-bound
(check_associated_bounds), conform-assoc-self, conform-conditional (target_conditions),
conform-qualified-order / -target, conform-args-self. Carry (in order): instance requests
(check_instance_bounds: new dump facts), s8 c6 + c7, `p_` display, the 0-hit punts.

p3-4b13 built (D-P3.45): instance requests (C++ begin/end_instances_dump around check_instance_bounds;
Crux Req log + requests_run: Copy via copyable / copy reason E0102, interfaces via claims + builtin
operators E0414 + missing_bound_hint). Corpus 1616 checked, 0 tails, 0 diffs (4 units carry requests).
Test: `instance-requests`. Body-same 5279 -> 5173 at the rebase is not declare: the fdd71698 binary
already gives 5172 (range 907e1ea9..fdd71698, lane C), lane B bisects. Carry (in order): s8 c6 + c7
(needs a planner slice plan: closures / fn pointers / dyn checks sit in bodies), `p_` display (host
package spellings in the facts), the 0-hit punts (conform-* list above + instance-* of D-P3.45).

s8 plan (p3-4b14; C++ refs = current src/checker.cpp, the `:357` ranges drifted). c6 declaration side
is already ported: fn pointer types + C parts (p3-4b11 k_fn), `&I` / `&Fn(..)` / `own FnOnce(..)` types
(k_dyn), Fn bounds on sealed / sig generics (`parameter_bounds(.., fn_bounds)`, p3-4b9); left = owner Fn
bounds (`sig-fn-bound`, 0 hits, rides the 0-hit punts). c7 declaration side = what runs between
`end_types_dump` and the bodies dump outside an expression; statics (globals loop) are done. Slices:
- L1 late checks (D-P3.46): C++ drops today the diags of check_unclaimed_consts (E0413, per unit after
  end_conformances_unit), check_associated_bounds (E0414), check_c_twins (E0611) and the HX1.4 import
  binds (`import m::S` of a static, bind_static E0101): begin_instances_dump resets the starts. Seam:
  end_conformances_unit moves after check_unclaimed_consts (joins the `conform` diags), a `late` start
  taken after the unit loop prints the rest per unit before `requests`. Crux: conform_run claims
  (unclaimed consts), c_symbol_name twins (signature compare: abi, variadic, never, result + params,
  word-pointer rule D-C371), imported static binds against the scope the globals loop keeps.
- L2 `p_` display (D-P3.47): facts format 6 appends the package spellings (count, per entry identity
  span, label span, entry flag; bounded + one selftest refusal each); display_name ports source.cpp
  display_name (label + `::`, the entry package's dotted prefix dropped).
- L3 0-hit punts, one commit each, each with a fixture failing on 088f2f90: conform-consts,
  conform-assoc-bound + sig-assoc-bound (associated_type_bound + check_associated_bounds into L1's
  `late` diags), conform-assoc-self, conform-args-self, conform-qualified-order / -target,
  conform-conditional, instance-* (D-P3.45 list), sig-fn-bound (owner Fn bounds).
- L4 function registry (Phases::constants loop 1: E0101 duplicate fn / qualified key, `static_assert`
  reserved): today dropped too; `consts` diag point between that loop and the const items.
Lane B carry (body-side, body.cx; not ported here): c6 fn_interface_coercion / interface_coercion /
owned_closure_coercion / boxed_closure (dyn + closure coercions, dyn_refusal, FnOnce / FnMut / all-owned
captures), dyn_method / any_method calls, generic_call + unify + meets_fn_bound + fn_conformance (Fn-bound
args), named_function_value / generic_function_value / function_pointer_of / fn_pointer_call,
refuse_builtin_reference; c7 const items (check_constant / constant(): now / late via layout_constants /
call constants after const fns, const_order, run_const_calls E0835), const_fn_subset E0901, reflect
queries (reflect_descriptor / reflect_kind, symbol tables), `@build::embed` values, static_value
(initializer + Share), static_assert, check_associated_markers (traits phase). Seam: declare hands each
const its resolved type + stage (holds_const_call / holds_layout_query / composite_constant are
spelling walks, lane B ports them with the expression checker). If expression (lane C carry, if-expr /
if-expr-2): `if-form` statement form (D1121), `if let name =` (D1120), await in arms (D1118 / D1124) and the
nested statement-form hoist (D1125, checker.cpp hoist_statement_forms) in body.cx check_if.
Tests: types_parity fixtures per slice (`late-checks`, `package-display`, one per punt), shown failing
on the 088f2f90 binary; gates G1 + G7 + frontend_diff types 0 diffs + ctest frontend-cx / -diff.

p3-4b14 built (D-P3.46-50): L1 late checks (E0413 + E0611 twins; fixture `late-checks`), L2 `p_` display
(facts 6; `package-display` via `crux fetch --offline` + `crux check`), L3 foreign scalar consts
(`foreign-consts`) + owner Fn bounds (`owner-fn-bound`), L4 fn registry (`fn-registry`). Corpus 1616
checked, 0 unsupported, 0 tails, 293 compared, 0 diffs; bodies 9525 same of 31912. Carry (0-hit punts,
in order): conform-assoc-bound + sig-assoc-bound (check_associated_bounds E0414 into the `late` diags),
conform-assoc-self, conform-args-self, conform-qualified-order / -target, conform-conditional,
conform-consts (non-scalar foreign / placeholder / split modules), instance-* (plain needs a plain_rule
port; marker, output, tuple, ref-bound, conditional, bound-default, hint, made). Lane B carry = list above.

p3-4b15 built (D-P3.51-59; rebased on main d31c4ada after `gaps`): bounded associated types + late E0414
(`assoc-bounds`), requirement `Self.Name` E0102 (`assoc-self`), qualified order by args + owner targets
(`qualified-order`), target-gated items (`target-conformances`), D-B8 ref bounds (`ref-bounds`), foreign
non-scalar const types (`foreign-const-types`), concrete bound defaults (`bound-defaults`), conditional
requests (`conditional-requests`); each fixture fails on the base binary (punt, diff or, for
`target-conformances`, the C++ owner assert main fixed). Corpus (main d31c4ada base):
3577 checked / 0 unsupported / 732 tail units (instance-unknown 706, type-fn-c-record 22, bound-reload-safe
3, sig-c-record 1), 358 compared, 0 new diffs, 11 pending. P3.4b stays open: carry (in order)
instance-output (claim associated types for project_associated), instance-plain (plain_rule) +
instance-marker (marker_type; overlaps lane B traits), instance-tuple, instance-hint (enum instance),
instance-made, conform-consts split modules, conform-assoc-self compound / foreign parts, cross-home
qualified order (needs a portable order call), plus the ROADMAP rest list (const type args, non-scalar
bound args, named directive constants, sig-c-target, Output projections).

p3-4b16 built (D-P3.140-145). Root cause of the 732 tails: `requests_run` prints instance-unknown on every
unit once any unit tails earlier (`u_claims != 1`), so the 706 came from three root punts: type-fn-c-record
(560, std crypto / quic), bound-reload-safe (146, hot_reload + std dylib reload), sig-c-record (guest.cx's
later-unit `reload::ReloadInfo`). Calls: D-P3.140 `ReloadSafe` = marker bound unless a scope item (dup
check, `tpm_reload`, param-arg E0864, conditional-head E0901). D-P3.141 C fn pointer types take c struct /
union, c enum, integer distinct (shared `c_distinct_value`), native types E0609 (C++ c_part). D-P3.142 a
later unit's c struct / union in a C sig is ok on aarch64 / x86_64 when `written_record` proves every field
a plain named scalar (`repr_c_record` in n_repr), else sig-c-target. D-P3.143 request Plain / Share /
Transfer / ReloadSafe on leaf + composite args (scalars, pointers, refs, fn pointers, owners, arrays,
optionals, results) with the C++ reason tails; struct / enum args still punt (layout pass, field walks,
opt-in needs). D-P3.144 builtin scalar operator Output = the scalar when every written bound arg is it
(D735); conformance-declared Outputs punt. D-P3.145 a tuple arg takes the conformance_homes path (C++ keeps
tuples as plain structures) + hint by display; a display with a module path punts instance-hint. Fixtures
(each fails on the base binary): `reload-safe`, `c-fn-records`, `later-records`, `marker-args`,
`builtin-output`, `tuple-bound`. Corpus (main 880e7341 base): 3577 checked / 0 unsupported / 0 tail units,
358 compared, 0 new diffs, 11 pending. P3.4b stays open; carry (all 0 corpus hits now, fixture-driven): conformance Outputs (program-wide associated type store keyed like
C++ associated_types: with-args key, exact type, template key; record in conform_statement + conform_check,
last wins), struct / enum Plain (needs layout) + marker (fields, opt-in needs, InteriorMut, borrows) args,
enum-instance hints (C++ instance name vs args unclear: the probe `W<OI>` with `type OI = Opt<i32>`
tails alias-fail on crux and prints no C++ diag), instance-made (does C++ still run the request after a
failed instantiation), split-module consts, compound / foreign Self.Name, cross-home qualified order, plus
the ROADMAP rest list.

p3-4b17 built (D-P3.146-152); closes P3.4b. D-P3.146 conformance Outputs: program-wide associated type
store (C++ program.associated_types keys: with-args, exact type, template; written in conform_statement +
conform_check, last wins), read by the request Output check. D-P3.147 Plain / marker over named struct /
enum args: plain_record (padding, trailing, bool / enum / c union fields, destructor = not Plain) and
marker_nominal (fields walk, opt-ins recorded by marker(), borrows), C++ reason tails. D-P3.148
missing_bound_hint on an enum instance keeps the text after the instance name's last '.' (C++ quirk:
`Opt<main.A>` hints `enum A>`; user review). D-P3.149 signatures run as their own driver pass (pass 4,
`sigs_unit` / `sigs_skip`, body pass now 5) after every unit's fields, as checker.cpp signatures(): an
earlier unit's sig now sees a later unit's fields poison (was a silent dump divergence, no punt). Residual
order gap (0 hits): C++ hoists requirement types for all units and runs conformances after all sigs; the
shadow keeps both inside each unit's sigs_run. D-P3.150 split-module consts check removed (dead: E0112, one
unit per module identity). D-P3.151 instance-made: a poisoned instance keeps its pending bound check
(C++ instance_of set), a never-made one returns ok; no reachable fixture (same-unit failure stops the unit,
cross-unit template poison precedes the request, recursion caught in layout). D-P3.152 compound Self.Name:
the missing name resolves to a `Self.`-named param stand-in, assoc_walk = requirement_matches' walk (tuple
elementwise, array length, result error first, then element; fn / dyn / Named-with-args = mismatch);
first stand-in -> E0102 at the part, earlier shape mismatch -> E0413. Kept punts (0 hits, user review):
foreign Self.Name (diag lands in the interface's unit), cross-home qualified order (C++ sorts by Interface*
address, allocation-dependent: not portable), plus the ROADMAP rest items (const type args, non-scalar
bound args, named directive constants, sig-c-target, Output projections) move to the P3.7 cutover audit.
Fixtures (each fails on base): `conform-output`, `plain-nominal`, `enum-hint`, `later-poison`,
`compound-self`.

P3.5 plan (lane A next after the P3.4b carry; plan only). C++ = src/borrowing.cpp (BorrowChecker, 8.4k
lines) + borrow_cfg / borrow_place / borrow_ssa / borrow_sparse / borrow_undo / borrow_view / borrow_facts;
tests = tests/test_borrow_model.py + tests/borrow_model/ seeds, tests/borrow_diff.py,
test_borrow_harness.py; bench = scripts/borrow_bench.py. Crux tree `compiler/src/borrow/`. Input = the
checked bodies: until lane B's body parity (c2-c7) the Crux borrow pass reads the C++-checked body view
(typed columns, D-P3.3 shadow), so B0-B7 do not wait on lane B; the cutover swaps the input only.
- B0 seam + dump: `cxf_borrow` per program (diag table + per-fn facts), dump `borrow:<file>` per fn
  (blocks, edges, places, loans, liveness hash, diags) on both sides; frontend_diff mode `borrow`;
  `unsupported-fn <reason>` tails like types. Fixture: one fn per construct, C++ side only first.
- B1 CFG (`borrow/cfg.cx`, port borrow_cfg.cpp): SoA blocks (stmt first / count, terminator), flat edge
  pool (succ_first / succ_count / succ), RPO array; dump block + edge counts and RPO -> identical.
- B2 dense places + loans (borrow_place.hpp / borrow_sparse.hpp): place = (local, projection pool range),
  interned per fn; loan = (place, kind shared / mut / owner, origin span); per-thread scratch arena reset
  per fn (no per-fn heap); bounded counts at the seam (security point: per-fn place / loan / block caps =
  representation limits only, no source caps).
- B3 bitset liveness: one u64-word row per block (words = ceil(locals / 64)), backward dataflow over RPO to
  fixpoint, gen / kill per statement; dump live-in hash per block -> identical to C++ sets.
- B4 transfer + conflicts: loan activation / kill along edges, two-phase + reborrow rules, E0201 / E0202 /
  E0205 / E0206 texts byte-identical with related notes in C++ order (D-P3.10).
- B5 moves / init + returned borrows: maybe-moved / maybe-uninit bitsets, linear drops (DF.*), E0208 /
  E0210, E0204 returned-borrow rules (19 C++ sites, `from` lists) -> E02xx set complete.
- B6 work units (D-P3.11): `borrow_work` counter + E0002 cutoffs identical; per-fn parallel on the pool,
  diag order = serial.
- B7 differential + perf: borrow-model seeds under `--frontend=crux` (`borrow_diff.py`), corpus E02xx
  identical, `unsupported` 0; fuzz stage `borrow` (Linux ASan); borrow >= 100 MB/s/thread, Vortex >= 4x
  (perf A/B in B7 only).
Per slice: fixture failing on the base binary, G1 + G7 + frontend_diff `borrow` 0 diffs + ctest
frontend-cx / -diff + touched borrow tests. Risks: borrow_ssa use (B4 decides port vs equivalent),
C++ borrow churn (churn policy: port the tip, re-diff per rebase).

B0 built (`p3-4b17` tip, D-P3.153-157). D-P3.153 dump `crux-borrow-1` (src/borrow_dump.cpp): one block
per full borrow run that finishes (`file <entry> borrow <side>`), `unit <i> <module>`, per checked fn in
check order `fn <link name>` + `work <units>` + its `diag` lines (no related notes yet: B4 adds them with
the E02xx texts); root-only (LSP) runs and runs the error limit stops write none. D-P3.154 while the dump
is on the borrow pass runs serially (like the borrow log), so record order = check order. D-P3.155 seam
`cxf_borrow` (ABI 7: CxfBorrowInput / CxfBorrowed / CxfBorrowStatus): facts format 1 = unit count, per
unit module name + the fns the C++ pass checked (link names); the Crux side
(`compiler/src/borrow/dump.cx`) re-bounds every word / range (trailing words, ranges past the bytes,
counts past the words = invalid; `borrow` selftest one case per bound) and prints each fn
`unsupported not-ported`. B1-B5 widen the facts with the checked body view and replace the tails.
D-P3.156 frontend_diff mode `borrow`: a crux fn `unsupported <reason>` takes the crux line on both sides
when the fn names agree (counted skip); a missing / extra fn stays a diff; ctest `frontend-diff-borrow`.
D-P3.157 fixture `borrow_parity` (test_frontend_cx.py): read / bump / conflict (E0202) / loop / branch /
main, C++ fn list + work + diag lines, Crux same fns unsupported. Corpus: 361 compared, 2205 fns, 0
checked, 2205 not-ported, 0 new diffs.

B1 built (`p3-5b1`, D-P3.180-186). D-P3.180 the dump grows per fn (both sides, before `work`) the two
borrow_cfg graphs: `forward <blocks> <edges>` + per block `b <i> <branch>[@level] [head] succ .. steps
..` (step = Step::Kind letter `ESCPHAGRN` + level, Close `C<level>:<scope>/<count>`) + `scope <i>
<symbols>`, `rank` (forward_rank, `-` unreached), `live <blocks> <edges>` + `b <i> [head] succ ..`
(src/borrow_dump.cpp `cfg_text`; B3 adds the liveness instructions). D-P3.181 ABI 8: CxfBorrowInput
`body` = one body arena per call (facts format 2; src/frontend_cx/borrow.cpp `BodyWriter`): root
k_module with a `body` pair per fn (0 = none), Stmt / Expr / MatchArm nodes (sub = C++ kind) with only
the fields the CFG reads; Expr `constant` = 1 for a nonzero constant condition, new tag `borrow_bits`
(bit 0 = type contains a borrow: the Index operand order). Not the full ast_export writer: checked
bodies carry checker fields it cannot encode. D-P3.182 Crux bounds (`borrow/cfg.cx` `bodies_ok`, once per
call, before any build): view::valid, root = the only k_module with exactly fn-count `body` pairs, node
0 kind 0, every other node a stmt (sub <= 14) / expr (sub <= 30) / arm (sub 0), only the tags its kind
carries, every child id above its parent, of its tag's kind, one parent each -> recursion depth <= node
count, no DAG blowup; a missing required child or a break / continue with no loop (or `loop_depth` past
the stack) = invalid (the C++ deref it mirrors). Selftest: one tamper per bound. D-P3.183 `borrow/cfg.cx`
ports ForwardBuilder / forward_rank / Builder block + edge structure exactly: SoA columns in creation
order, a stable bucket (`group`) gives per-block successors / steps in C++ push order; one `G` per
pass, cleared per fn (no per-fn heap once warm). D-P3.184 frontend_diff `borrow`: a crux section with a
`    unsupported <reason>` line takes it in place of the cxx work / diag lines (partial skip `fn:<reason>`;
CFG lines must match). D-P3.185 fixture `borrow_parity` + match stmt / guard, value match, if let / else,
labeled break, continue, `try`, `never` call, `defer`, for: every fn's CFG lines equal C++ (fails on
base). D-P3.186 fix (B0 bug): both dump sides walked the records as one run per unit in unit order,
but std units are checked first, so every fn after the first out-of-order record was dropped (B0's
2205 fns); now `borrow_dump_by_unit` lists per unit its records in check order (fixture: a text
literal loads std.string.view first, the fn lists must agree incl. std). Corpus: 363 compared, 64677
fns, CFG lines identical in all, work / diag = 64677 `fn:not-ported` partial skips, 0 new diffs.

B2 (static part) + B3 built (`p3-5b2`, D-P3.187-190). D-P3.187 B2 dumps the checker structures a static
walk reproduces: per live block ` ins` = borrow_cfg Builder instructions (`E<sym>` Evaluate, `U<sym>`
Evaluate with no expr = drop / referent use, `K<sym>` Kill, `B` / `A` Before / After, `M` Arm; sym -1 =
none), then `    addressed <syms>` (A, D186) and `    ref <target> <syms>` (D769 referents, one row
per nonempty slot). Places + loans are not static: borrow_place `PlaceIndex::add_loan` runs inside
`evaluate()`, so they move to B4 with the transfer function. D-P3.188 B3 live-in = Crux bitset rows
(words = ceil(used symbols / 64); gen / kill by a reverse walk per block; reverse-block sweep to
fixpoint) vs C++ `borrow_ssa::Liveness::live` at each block's entry point (` in <syms>`, `-` = no
entry point); only symbols some use reads are indexed on both sides (new Liveness hooks
`entry_point` / `used_symbols`). D-P3.189 sets over 16 ids print ` #<count>:<FNV-1a 32 over each id's
4 LE bytes>`. Facts format 3: Stmt `borrow_bits` + `op` (1 = `=`), Expr `link_name` (1 = set), Arm
`types` pairs; type bits 1 contains-borrow / 2 reference / 4 ref struct / 8 drop reads loans.
D-P3.190 referent lookups scan pairs linearly, drop-level pops filter O(entries), bitset rows =
blocks x words, no caps (representation only); perf revisit in B7. Fixture `borrow_parity` + chained
(referent chain, `=` re-point, compound assign), guarded (ref struct with `drop fn`, if let), wide (36
live refs, hashed set), `$drop.G`; asserts `ref`, `U`, `addressed`, `in #` lines (fail on base). Next
= B4: port `evaluate()` (borrowing.cpp transfer) incl. places + loans, then the E0201 / E0202 / E0205 /
E0206 texts.

B4 slice 1 built (`p3-5b3`, D-P3.191-195): `borrow/flow.cx` = borrowing.cpp `analyse()` forward pass
on the loan-free subset; bodies outside it punt with a counted reason. D-P3.191 the dump prints each
diagnostic's related notes (`      related s..e "msg"`, both sides; C++ `borrow_dump_diagnostics`), so
"moved here" is compared too. D-P3.192 frontend_diff `borrow`: a crux section with `    work -` =
checked; the cxx `    work N` is rewritten to `    work -` and the diag / related lines must match (the
work-unit meter + budget is B6; stats `checked`). D-P3.193 slice 1 subset = no loans anywhere (no
param / local / expr type with borrow bits, no call borrow fields, no destructure, Assign place = Name,
no match arms, no `??`): there the C++ sparse and dense engines agree (D182: a sparse reject replays
dense), so Crux runs the dense rank-priority worklist only (joined = unite of predecessor outs in edge
order, loop head `unite(entry, joined)`, skip when joined == entry). Ported: Name read (E0201 Moved /
E0203 MaybeMoved "place was moved" + "moved here", E0205 noncopyable copy / static copy), Member place
(E0205 partial move, base must be Ready), Move (E0205 static move, Moved + move site), Assign `=` and
compound (only `args[1]` is evaluated; E0205 overlapping move/reassignment), `&&` / `||` (constant
left skips the right, else unite), call operand order rotation, scope close erases declared symbols;
first error ends the fn (C++ `failed`). Reasons: `param` (a parameter has borrow bits, 49029 = the
bulk, needs loans), `expr`, `stmt`, `loans`, `place`, `size`. D-P3.194 facts format 4: per fn the
parameter (symbol, type bits) pairs; type bits 16 = not copyable, 32 = contains an obligation; Expr
`constant` 1 nonzero / 2 zero, `is_place`, `borrow_source` = call bits (1 borrow_source, 2 more, 4
store_into, 8 store_result, 16 fresh_loan, 32 carried_view, 64 scoped_spawn, 128
result_constructor), Binary `op` (1 `&&`, 2 `||`, 3 `??`); Stmt `destructure` bits (1 / 2 / 4 =
destructure / end / part). `borrow/cfg.cx` adds per-block branch stmt (`f_stmt`), per-step node
(`s_node`) and predecessor groups (`p_first` / `p_order`). D-P3.195 state = 3 words per local (status,
move start, move end) x (blocks + edges) slots; over 1 << 24 words = counted `size` skip (a
representation limit, no hits in the corpus). Corpus: 364 compared, 64746 fns, 8554 checked (work /
diag lines identical), 56192 counted skips (param 49029, expr 4092, stmt 1815, loans 1110, place 146),
0 new diffs; all other modes 0 new diffs. Fixture `borrow_move_parity` (twice E0201, maybe / looped /
short E0203, field E0201 member, reset accepted reinit + compound assign + `||`, main) + `borrow_parity`
(stop / jumps checked, conflict / bound punt); both fail on base (base prints `unsupported not-ported`). Next
= B4 slice 2: loans (borrow_place PlaceIndex, `add_loan`, E0202 / E0206, liveness points via a
step -> instruction map) to cover the `param` bulk, plus `if let` / `null` / optional-wrap returns
(the `stmt` / `expr` skips), then the sparse engine (B5).

B4 slice 2 notes (`p3-5b4`): plain-reference loans. D-P3.196 subset = every param / local / expr
type has borrow bits 4 / 8 / 32 / 64 clear and bit 1 only with 2 (a plain `&T` / `&mut T` whose
referent is borrow-free; facts format 5 adds bit 64 = a reference whose referent contains a borrow,
Expr `mutable_place` and a non-union Member's `field_indices`). Ported: param signature loans
(Root::parameter, stored at scope 0), `&place` / `&mut place` loans per place path (Name / Member
field path / Dereference through each loan of the reference value; E0202 "exclusive access cannot
be obtained from a shared loan"; E0902 dereference provenance; E0902 loop-carried identity), plain
calls with `&mut` name / member-place arguments reborrowed (source + later temporaries ignored) and
each argument reference's referent accessed per its loan's mut, a borrowed `&T` result = a
static-text loan per site, `len` place reads, the held stack (expression wrapper retain + truncate,
clear at statements / branches / closes), prune at each expression / stmt Before / After point,
store_scan E0204 "cannot escape", close E0204 "would outlive" (first active loan rooted at the
closing level or deeper), require_ready E0902 reference liveness. D-P3.197 a reference = its loan:
loan identity (site, path, mut) carries one fixed permits set (its own bit + the place's permits);
a second reach with other permits punts `loans`; at most 64 loans per body (`size`). D-P3.198 any
access conflict (a live loan outside the place's permits, overlapping, exclusive or meeting a write)
punts `unsupported conflict`: its E0202 names the loan's line:col and the arena has no line table
(conservative: an over-reported conflict only adds a skip). D-P3.199 liveness points: `cfg.cx`
`points` maps (2 * node + After) -> the record instruction (highest block, first index there, as
borrow_ssa.cpp) and keeps per-instruction live-after rows (over 1 << 24 words = `size`); prune
scans every holder (the C++ death-list walk is checked equal under CRUX_INTERNAL_CLOSE_CHECK).
State = 6 words per local (status, move start / end, refs low / high, scope). Still punted: a
borrow-typed return (`return`, verify_return sources), non-Name assign targets of borrow type,
`&r` of a reference, casts / unaries of borrow type, borrow_source calls (`call`). Corpus: 364
compared, 64797 fns, 17208 checked identical (8554 before), counted skips expr 17639, param 14292,
stmt 4765, loans 4008, return 3952, call 1484, place 1447, conflict 1, size 1; 0 new diffs.
Fixture `borrow_loan_parity` (get / bump / twice / local accepted, conflict punts, escape E0204);
fails on base (base punts every reference param `param`). Next = B4 slice 3: borrow-typed returns
(verify_return), `if let` / `null` / optional wraps, conflicts with line:col (a line table in the
arena), then B5.

B4 slice 3 notes (`p3-5b5`): returns, `if let`, optionals, elements. Census first (temp reason
detail, reverted): expr 17639 = PointerMethod 7641, Try 2295, Index 2088, Null 1382, Match expr
1235, ArrayRepeat 863, RawAddress 822, Subslice 469, OptionalTest 285, ArrayLiteral 248, Present
195; stmt = IfLet 2535, Match 1891. D-P3.220 facts format 6: per fn the return facts after the
params (flags 1 fresh_loan / carried_view, 2 borrow_source, 4 `from p.field`, 8 further sources;
source symbol; the E0204 input name text; further-source symbols) + PointerMethod `op` (1 as_ptr /
as_mut_ptr, 2 meta_variant_is, 3 view / anchor methods). verify_return ported (no source: static
text only, else Root::parameter of the source / a further source / static text; both E0204 texts);
a `from p.field` source punts `return` (verify_split_return, B5). D-P3.221 presence is syntactic:
`null` = absent only, `Present` = present only, anything else both (store_value keeps borrow-free
values as unknown(type), Member / Index reads are unknown, so no stored presence exists in the
subset); `if let` = branch_if (borrowed scrutinee: `&mut` name reborrowed as scrutinee_value, a
loan per referent at path + optional_payload, both edges; else then-edge iff may be present, else
iff may be absent; payload at scope + 1, prune at Before(body)); `??` = the C++ Binary (left never
absent skips the right, never present takes the right state, else union, left `mine`); an `if let`
scrutinee that is a `??` punts `stmt` (nested-optional presence). D-P3.222 element places: `a[i]`
needs is_place + a place base; place_paths = the base paths with a shared loan each held while the
index runs, mut &= mutable_place; reads access the whole base; E0205 copy / E0206 `move a[i]`;
borrow-typed or non-place elements punt `place`. D-P3.223 pointer methods: op 3 punts `expr`;
meta_variant_is reads args[0] (inspected iff a `&mut` name), as_ptr / as_mut_ptr inspect, the rest
read; `&raw` = places() only (move state, no access / loan). D-P3.224 E0202 conflict line:col still
punts (1 corpus hit; needs a line table + certain / may tracking + notes). Corpus: 364 compared,
64825 fns on the rebased tip (+8 = the new flow.cx fns, +20 = lane B's c3 part 8), 27647 checked
identical (17208 before), skips param 14305, loans 8329, expr 7536, call 2930, stmt 2576, place
1497, size 4, conflict 1, return 0; 0 new diffs.
Fixture `borrow_slice3_parity` (pick / first / opt / shared / elems / raw accepted, wrong + stray
E0204, copied E0205, moved E0206); fails on base (every fn punts). Next = B5: the `loans` bucket
(Variant of borrow type, ref-struct calls), ref-struct params (`param` 5 / 29), borrow_source calls
(`call`), Try / Match (obligations), then the sparse engine.

B4 slice 4 + B5 slice 1 notes (`p3-5b6`): E0202 line:col, `from` calls, views, casts. D-P3.225
facts format 7: each unit header carries the unit's source text (words name s, e, text s, e, fn
count); line = 1 + newlines before the byte, column = 1 + UTF-8 lead bytes from the line start
(Source::position). Conflicts follow access_explicit: the first conflicting loan by ascending id;
E0902 for a loop-carried identity, else E0202 certain ("conflicts with") when the loan is in
`live_certain` and the place is certain, else "may conflict ... on a path through". Certainty:
a holder with one reference, a held entry (`held_certain` bit 0x100 on the held id) from a
one-reference value, a Name / global place, a Deref / reached loan place of a one-reference
value. Notes in C++ order: loan taken here, the `for` head note (the first `$s` head containing
the loan start), the iterator note (text `.iter_mut(` / `.iter()`). D-P3.226 a `for` head binding
= destructure bit 8 (borrow.cpp), not a new tag. D-P3.227 a conflict with a signature loan (no
site) still punts `conflict` (0 corpus hits). D-P3.228 call_bits 256 = a `from p.field` /
carried source, bits 9 and up = the borrow_source argument index (0x7fffffff = too large: punts
`call`). D-P3.229 a returned origin field = 0x80000000 | the call's node id, a split origin =
0x40000000 | node id (only equality matters; node ids at the top punt). D-P3.230 a `from` call
whose result gets no loan (C++: an unreachable state) punts `call`. D-P3.231 pointer_method op
3 = `bytes_of[_mut]`, 4 = `meta_variant_field[_mut]` (an optional result: punts `expr`), 5 =
`from_raw_parts[_mut]` (unanchored needs a place pointer, a chain root punts), 6 = split.
D-P3.232 a Cast to `&I` / `own Fn(..)` carries op 1 (keeps the operand's loans); other
borrow-typed casts / unaries are loan-free reads. D-P3.233 `from p.field` returns
(verify_split_return) stay carry: every such fn has a ref-struct or carried param (punted
`param`), so they land with the per-reference `at` projections. Subslice = borrowing.cpp
`subslice` (a shared / consumed view through `*r` inherits, else a shared reservation per base
path held over the bounds, then a borrow per path). Census after the subslice port (temp
reason detail, reverted): param 14311 = carried referent (`&T`, T holds a borrow) 7689 + ref
struct 6615 + other 7; loans 8984 = obligation Variant 3426, ref-struct Initializer 2094,
obligation Call 1329, the rest ref-struct / obligation bindings and nodes; expr 6378 = pointer
views 2401 (ported here but meta_variant_field / chain roots), Try 2495, Match expr 1365, borrow
casts 95 (ported), New 21. Corpus (rebased on main f29ea8d67): 364 compared, 66722 fns, 32321 checked identical (27647
of 64825 before), skips param 14990, loans 9267, expr 5476, stmt 2909, place 1647, call 104,
size 8; 0 new diffs in every mode. Fixtures
`borrow_slice4_parity`, `borrow_calls_parity`, `borrow_views_parity`, `borrow_raw_views_parity`,
`borrow_casts_parity`; each fails on base (the fns punt). Next = B5 slice 2: per-reference `at`
projections (ref structs, carried referents), then obligations (Try / Result / linear, E0301)
and Match (tags + arm patterns).

B5 slice 2 design (value model, D-P3.234): a reference is borrowing.cpp `Reference` (loan,
permits, projection `at`), not its loan. flow.cx interns references in a per-body table
(`rf_loan`, `rf_permits`, `at` range in `rf_pool`; at most 64, past it `unsupported size`); a
value / state slot / held entry holds reference ids (bitset, held low byte). Value walks follow
the C++ RefSet order (loan, `at` lexicographic, permits as ascending-id sequences: `next_ref`).
Permits leave the loan table: one loan reached through different references gets one reference
each (the D-P3.197 `loans` punt goes). `certain_reference` = one reference with an empty `at`
(a non-empty `at` needs tags: ref enums / variants stay punted). Ref-struct values carry their
fields' references at the field path (Member reads project, Initializers embed, calls borrow per
result path); `&R` parameters add borrowing.cpp `carried_parameters` (one carried loan per inner
borrow path, a child of the outer loan) read through `(*r).f`. Facts format 8 carries the
per-parameter borrow paths and the paths of borrowed non-reference results.

B5 slice 2 part 1 notes (`p3-5b7`, PARTIAL): refactor first (`intern` / `next_ref` /
`sure` / `single`, permits off the loan table; corpus identical, same skips), then ref-struct
values (D-P3.235): facts format 8 (borrow_bits 128 = borrow paths not plain struct fields: an
optional / Result / ref enum / `ref T` step, of the type or of a carried referent; a param with
bits 4 / 64 is followed by two path lists, A = its own `borrow_paths`, B = its referent's,
0xffffffff = carried_nested; per path (len << 1 | mut) + the projection; Member / Initializer /
Variant nodes carry `field_indices`; a Call of a plain ref-struct type carries its paths as
`fields` words). flow.cx: a ref-struct param gets one signature loan per path, rooted at the
path, its reference at it; a borrowed Member read on a local member chain = access + project the
local's value at the fields (non-place base: evaluate, project at field 0), E0205 / E0902 for a
noncopyable read; an Initializer embeds each arg at its field (`reroot`); a ref-struct call
result borrows each input reference once per result path (`borrow_at`, a mut path from a shared
loan skipped, an uncovered path = `call` punt as `available` fails); static text one shared
borrow per non-mut path. Corpus: 36063 of 66749 fns checked identical (was 32326 on the
refactor tip), 0 new diffs; skips call 260, expr 6811, loans 9192, param 9757, place 1686, size
16, stmt 2964 (param was 14990: ref structs gone, carried referents (bit 64) the rest; call /
expr / size grew as fns get past the param gate). Fixture `borrow_ref_structs_parity` (params,
field reads, initializers, call results, E0202 x3, E0204) fails on base. Carry (B5 slice 2
part 2): `&R` carried params (`carried_parameters` / `carried_nested`, `deref_carried`,
`borrowed_carried`: borrowing.cpp 2245-2268, 2553-2640), bit 128 types, obligations (Try /
Result / linear, E0301), Match (tags + arm patterns), `from p.field` returns,
meta_variant_field; then B6-B7.

### P3.7 Cutover & Full-Gate Hardening (`harden-full-gates`, 2026-12-01)
- `--frontend=crux` is default and hardened across the full matrix (`51d923164`): G1 PASS, G8 PASS (148 files), G2 PASS (154/154), G7 PASS (1/1), G12 PASS, G3 PASS (202/202), G4 PASS (196/196), G10 TSan PASS (196/196, 0 TSan warnings).
- Key hardening fixes:
  - Interpolated string collection + concatenation in `compiler/src/syntax/{ast,lex,grammar}.cx` and `compiler/src/check/body.cx` made linear-time (`test_interpolated_nesting_linear` + `test_raw_interpolated_nesting_linear` 1.83s combined).
  - Standalone `crux` rehydration (`src/frontend_cx/program_import.cpp`, `src/frontend_cx/resolve.cpp`, `src/checker.cpp`, `src/lint.cpp`, `src/main.cpp`) aligned across tuple structures, `Type::Parameter` preservation, `Stmt::ConstFor` bounds, `f16`/`bf16` fallback, receiver snapshots, and deduplicated `Stage::check` progress.
  - `src/borrowing.cpp`: hoisted `match_arm_possible`'s per-arm struct-pattern scan out of the match-arm loop (`widematch` linear on Linux & Windows).
  - `src/codegen/emit.cpp` + `src/main.cpp`: added main-thread `warm_llvm_parallel_emit` (emitting a minimal `-O2` `.debug_loclists` module once via `std::call_once` before `run_pool` spawns workers when `workers > 1`), eliminating the `libLLVM-23.so` `DWARFExpression::Operation::extract` 18360-byte heap table initialization warning under TSan.
  - `src/lowering/{sink.hpp,text_sink.cpp}` + `src/codegen/{llvm_api.def,llvm_sink.cpp}`: `TextSink` now buffers `named_type` into `type_defs` emitted before globals, and `LlvmSink::init_value` uses `LLVMConstNamedStruct` for named structs so `@.reflect.ann.*` constant globals pass `CRUX_INTERNAL_SINK_CHECK=1`.
- LSP 100k latency gate (`lsp_bench.py --cases 100k`): `cold_first_diagnostics` p95 `124.45 ms`, `workspace_index_warm` p95 `3055.94 ms`, `completion` p95 `33.58 ms`, `edit_diagnostics` p95 `36.25 ms`, RSS `717.0 MiB` (all 100k budgets met).
- Pending design calls for user review: `D-P3.21-59`, `D-P3.79-89`, `D-P3.120-126`, `D-P3.140-157`, `D-P3.160-176`, `D-P3.180-199`, `D-P3.200-210`, `D-P3.220-235`.
